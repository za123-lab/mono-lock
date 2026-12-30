const { utilityProcess, app, BrowserWindow, WebContentsView, Tray, Menu, ipcMain, dialog } = require("electron");
const fs = require("node:fs");
const path = require("node:path");
const os = require("node:os");
const {pathToFileURL} = require("node:url");
const QR = require("qrcode");

const board = require("./board.cjs");
let busy=false, realConfig={mode:"real"};
const icon = path.join(__dirname,"mono.ico");
const local = pathToFileURL(path.join(__dirname,"setup.html")).href;
const profile = app.getPath("userData");
const settings = path.join(profile,"gateway.json");
let setup, panel, tray, worker, config={}, error="", url="", qr="", running=false, quitting=false;
const ips = () => Object.values(os.networkInterfaces()).flat().filter(i =>
  !i.internal && i.family === "IPv4" && /^(10\.|192\.168\.|172\.(1[6-9]|2\d|3[01])\.)/.test(i.address)
).map(i=>i.address);

let inPanel = false;
function show() {
  if (!setup) return;
  if (setup.isMinimized()) setup.restore();
  setup.show();
  setup.focus();
}
function settingsPage() {
  inPanel = false;
  panel?.setVisible(false);
  setup.webContents.send("section",false);
  show();
}
function destroyPanel() {
  if (!panel) return;
  const previous = panel;
  panel = null;
  inPanel = false;
  setup.contentView.removeChildView(previous);
  previous.webContents.close();
}
function lock() {
  destroyPanel();
  setup.webContents.send("section",false);
  setup.hide();
}
function resizePanel() {
  if(!panel) return;
  const [width,height]=setup.getContentSize();
  panel.setBounds({x:0,y:48,width,height:Math.max(0,height-48)});
}
function guard(contents) {
  contents.setWindowOpenHandler(()=>({action:"deny"}));
  for(const name of ["will-navigate","will-redirect"]) contents.on(name,e=>e.preventDefault());
  contents.session.setPermissionRequestHandler((_w,_p,cb)=>cb(false));
  contents.session.setPermissionCheckHandler(()=>false);
}
function createWindow() {
  const win=new BrowserWindow({
    icon,width:1250,height:850,minWidth:840,minHeight:620,frame:false,
    backgroundColor:"#f5f5f2",
    webPreferences:{sandbox:true,contextIsolation:true,nodeIntegration:false,
      partition:"setup",preload:path.join(__dirname,"preload.cjs")}
  });
  guard(win.webContents);
  win.on("resize",resizePanel);
  for(const name of ["maximize","unmaximize"])
    win.on(name,()=>win.webContents.send("maximized",win.isMaximized()));
  win.on("close", e=>{if(!quitting){e.preventDefault();lock();}});
  return win;
}
function open() {
  if(!running) return;
  if(!panel) {
    const view = new WebContentsView({webPreferences:{
      sandbox:true,contextIsolation:true,nodeIntegration:false,partition:"business"
    }});
    guard(view.webContents);
    panel=view;
    setup.contentView.addChildView(view);
    resizePanel();
    view.webContents.loadURL("http://127.0.0.1:"+config.web+"/").catch(()=>{
      if(panel!==view) return;
      destroyPanel();
      error="管理台加载失败，请检查网关后重试";
      settingsPage();
    });
  }
  panel.setVisible(true);
  inPanel=true;
  setup.webContents.send("section",true);
  show();
  panel.webContents.focus();
}
function handle(name, callback) {
  ipcMain.handle(name,(e,arg)=>{
    if(e.sender!==setup.webContents || e.senderFrame!==setup.webContents.mainFrame || e.senderFrame.url!==local)
      throw Error("拒绝非设置页请求");
    return callback(arg);
  });
}
function validate(c) {
  if(!["mock","real"].includes(c.mode)) throw Error("请选择模式");
  const ports = [c.tcp,c.web,...(c.lan?[c.port]:[])];
  if(ports.some(p=>!/^\d{1,5}$/.test(p)||+p<1||+p>65535) || new Set(ports.map(Number)).size!==ports.length)
    throw Error("端口必须在 1～65535 范围内，且不能重复");
  if(c.lan && +c.port===443) throw Error("手机端口需显式显示，请改用 8443 或 28443");
  if(c.lan && !ips().includes(c.ip)) throw Error("请选择当前电脑的局域网 IP");
  const env={PORT_TCP:String(+c.tcp),PORT_WEB:String(+c.web),DATA_DIR:path.join(profile,c.mode==="mock"?"mock-u32":"device-u32")};
  if(c.mode==="mock") Object.assign(env,{MOCK:"1",MOCK_ADMIN_PASSWORD:c.password});
  else {
    if(!c.LOCK_ID?.trim() || !/^([\da-f]{2}:){31}[\da-f]{2}$/i.test(c.LOCK_SHA256)) throw Error("请检查设备 ID 和 SHA-256 指纹");
    for(const k of ["LOCK_ID","LOCK_SHA256","LOCK_CA","LOCK_CERT","LOCK_KEY"]) env[k]=c[k];
  }
  if(c.lan) Object.assign(env,{LAN_MANAGEMENT:"1",LAN_BIND:c.ip,LAN_HTTPS_PORT:String(+c.port),
    LAN_KEY:c.LAN_KEY,LAN_CERT:c.LAN_CERT,LAN_ORIGINS:"https://"+c.ip+":"+Number(c.port)});
  return env;
}
function withIdentity(input) {
  const c={...input};
  if(c.mode==="real" && c.LOCK_CA===realConfig.LOCK_CA && realConfig.imported) c.imported=true;
  if(c.LAN_CERT===realConfig.LAN_CERT && realConfig.phoneCA) c.phoneCA=realConfig.phoneCA;
  return c;
}
async function exclusive(fn) {
  if(worker||busy) return "请先停止网关或等待检测完成";
  busy=true;
  try {return await fn();}
  catch(e){ return e.message; }
  finally {busy=false;}
}
async function importBoard() {
  const prior=realConfig.imported ? path.resolve(path.dirname(realConfig.LOCK_CA),"../../..") : null;
  let root=board.locate(prior);
  if(!root){
    const result=await dialog.showOpenDialog(setup,{title:"选择含 .security 和 _scratch 的项目根目录",properties:["openDirectory"]});
    if(result.canceled) return {cancelled:true};
    root=result.filePaths[0];
  }
  const c=board.readBoard(root,ips(),path.join(process.env.LOCALAPPDATA,"MonoClassroom","app63"));
  validate(c);
  let report=await board.inspect(c);
  if(c.LAN_CERT) {
    try {
      const phone={...c,lan:true};
      validate(phone);
      report=await board.inspect(phone);
      if(realConfig.lan) c.lan="on";
    } catch(e) {
      if(realConfig.lan) throw e;
      report+="。手机访问未启用："+e.message;
    }
  }
  const info=board.migrate(root,profile,c.LOCK_ID);
  fs.writeFileSync(settings,JSON.stringify(c));
  realConfig=c;
  config=c;
  error="";
  const action=info.existing?"保留已有实板库，未覆盖":"已备份并迁移原库";
  return {report:action+" · "+info.users+" 人 · "+info.records+" 条通行记录 · 游标 "+info.cursor+"。"+report};
}
async function start(input) {
  if(worker) return "网关正在运行";
  error="";
  const {password,...safe}=input;
  config=safe;
  try {
    const env=validate(input);
    await board.inspect(input);
    const child=utilityProcess.fork(path.join(app.isPackaged?process.resourcesPath:__dirname,"worker.cjs"),[],
      {env:{SystemRoot:process.env.SystemRoot,TEMP:os.tmpdir(),TMP:os.tmpdir()},serviceName:"Mono Gateway"});
    worker=child;
    child.once("exit",code=>{
      worker=null;
      if(!child.expected && !error) error="网关意外退出，请检查配置并重新启动";
      if(code && child.expected && !error) error="网关未正常关闭，请核对数据";
      if(running && config.mode==="mock") config=realConfig;
      running=false;
      url=qr="";
      destroyPanel();
      if(!quitting){ setup.reload(); show(); }
    });
    await new Promise((resolve,reject)=>{
      const timer=setTimeout(()=>reject(Error("网关启动超时")),15000);
      const done=fn=>value=>{clearTimeout(timer);fn(value);};
      child.once("error",done(reject)); child.once("message",done(m=>m.ready?resolve():reject(Error(m.error))));
      child.once("exit",done(()=>reject(Error("网关进程提前退出"))));
      child.postMessage({env});
    });
    if(env.LAN_ORIGINS) {
      url=env.LAN_ORIGINS+"/";
      qr=await QR.toDataURL(url,{width:360,margin:4});
    }
    if(worker!==child) throw Error("网关已退出");
    if(safe.mode==="real") {
      fs.writeFileSync(settings,JSON.stringify(safe));
      realConfig=safe;
    }
    running=true;
    open();
  } catch(err) {
    error=err.message;
    if(worker) await shutdown();
  }
  return error;
}
function shutdown() {
  if(!worker) return Promise.resolve();
  const child=worker;
  child.expected=true;
  return new Promise(resolve=>{
    const timeout=setTimeout(()=>{
      error="网关关闭超时，请核对记录与同步状态";
      if(quitting) dialog.showErrorBox("门序 MONO",error);
      child.kill();
    },10000);
    child.once("exit",()=>{ clearTimeout(timeout); resolve(); });
    child.postMessage({stop:true});
  });
}
async function confirmStop(exit,confirmed=false) {
  if(quitting) return;
  if(worker && !confirmed) {
    settingsPage();
    setup.webContents.send("confirm-stop",exit);
    return;
  }
  quitting=exit;
  await shutdown();
  if(exit) app.quit();
}
if(!app.requestSingleInstanceLock()) app.quit();
else {
  app.on("second-instance",show);
  app.on("before-quit",e=>{if(!quitting){e.preventDefault();confirmStop(true);}});
  app.whenReady().then(()=>{
    if(fs.existsSync(settings)) {
      try { config=JSON.parse(fs.readFileSync(settings,"utf8")); }
      catch { error="无法读取上次配置，请重新填写"; }
    }
    if(config.mode==="real") realConfig=config;
    config=realConfig;
    setup=createWindow();
    handle("state",()=>({config,ips:ips(),running,error,url,qr,inPanel}));
    handle("choose",async()=> (await dialog.showOpenDialog(setup,{properties:["openFile"]})).filePaths[0]);
    handle("start",data=>exclusive(()=>start(withIdentity(data))));
    handle("importBoard",()=>exclusive(importBoard));
    handle("inspect",data=>exclusive(async()=>{
      const c=withIdentity(data);
      validate(c);
      return {report:await board.inspect(c)};
    }));
    handle("min",()=>setup.minimize());
    handle("max",()=>setup.isMaximized()?setup.unmaximize():setup.maximize());
    handle("hide",lock);
    handle("switch",()=>inPanel?settingsPage():open());
    handle("confirm",exit=>confirmStop(exit===true,true));
    handle("stop",()=>confirmStop(false));
    handle("quit",()=>confirmStop(true));
    handle("open",open);
    setup.loadURL(local);
    tray=new Tray(icon);
    tray.setToolTip("门序 MONO");
    tray.on("double-click",show);
    const items=[{label:"管理台",click:()=>running?open():show()},
      {label:"网关设置与二维码",click:()=>{settingsPage();}},
      {label:"锁定并隐藏",click:lock},{label:"退出",click:()=>confirmStop(true)}];
    tray.setContextMenu(Menu.buildFromTemplate(items));
    Menu.setApplicationMenu(null);
  });
}
