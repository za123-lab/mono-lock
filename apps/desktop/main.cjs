const { utilityProcess, app, BrowserWindow, Tray, Menu, ipcMain, dialog } = require("electron");
const fs = require("node:fs");
const path = require("node:path");
const os = require("node:os");
const {pathToFileURL} = require("node:url");
const QR = require("qrcode");

const icon = path.join(__dirname,"mono.ico");
const local = pathToFileURL(path.join(__dirname,"setup.html")).href;
const profile = app.getPath("userData");
const settings = path.join(profile,"gateway.json");
let setup, panel, tray, worker, config={}, error="", url="", qr="", running=false, quitting=false;
const ips = () => Object.values(os.networkInterfaces()).flat().filter(i =>
  !i.internal && i.family === "IPv4" && /^(10\.|192\.168\.|172\.(1[6-9]|2\d|3[01])\.)/.test(i.address)
).map(i=>i.address);

function show() {
  const w = panel || setup;
  if (!w) return;
  if(w.isMinimized()) w.restore();
  w.show();
  w.focus();
}
function lock() {
  // Destroy the renderer so its sessionStorage cannot be restored from the tray.
  panel?.destroy();
  panel = null;
  setup.hide();
}
function windowFor(isSetup) {
  const win = new BrowserWindow({
    icon, width:isSetup?960:1360, height:isSetup?810:900, minWidth:820, minHeight:620,
    autoHideMenuBar:false, backgroundColor:"#f5f4ef",
    webPreferences:{sandbox:true, contextIsolation:true, nodeIntegration:false,
      partition:isSetup?"setup":"business",
      preload:isSetup?path.join(__dirname,"preload.cjs"):undefined}
  });
  win.webContents.setWindowOpenHandler(()=>({action:"deny"}));
  for(const name of ["will-navigate","will-redirect"]) win.webContents.on(name,e=>e.preventDefault());
  win.webContents.session.setPermissionRequestHandler((_w,_p,cb)=>cb(false));
  win.webContents.session.setPermissionCheckHandler(()=>false);
  win.on("close", e=>{ if(!quitting){ e.preventDefault(); lock(); }});
  return win;
}
function open() {
  if(!running) return;
  if(!panel) {
    panel = windowFor(false);
    panel.on("closed",()=>{panel=null;});
    panel.loadURL("http://127.0.0.1:"+config.web+"/").catch(()=>setup.show());
    panel.webContents.on("page-title-updated",e=>e.preventDefault());
    panel.setTitle("门序 MONO · "+(config.mode==="mock"?"演示门锁":"实板管理"));
  }
  setup.hide();
  show();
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
async function start(input) {
  if(worker) return "网关正在运行";
  error="";
  const {password,...safe}=input;
  config=safe;
  try {
    const env=validate(input);
    const child=utilityProcess.fork(path.join(app.isPackaged?process.resourcesPath:__dirname,"worker.cjs"),[],
      {env:{SystemRoot:process.env.SystemRoot,TEMP:os.tmpdir(),TMP:os.tmpdir()},serviceName:"Mono Gateway"});
    worker=child;
    child.once("exit",code=>{
      worker=null;
      if(!child.expected && !error) error="网关意外退出，请检查配置并重新启动";
      if(code && child.expected && !error) error="网关未正常关闭，请核对数据";
      running=false;
      url=qr="";
      panel?.destroy();
      panel=null;
      if(!quitting){ setup.reload(); setup.show(); }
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
    fs.writeFileSync(settings,JSON.stringify(safe));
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
      dialog.showErrorBox("门序 MONO",error);
      child.kill();
    },10000);
    child.once("exit",()=>{ clearTimeout(timeout); resolve(); });
    child.postMessage({stop:true});
  });
}
async function confirmStop(exit) {
  if(quitting) return;
  if(worker && dialog.showMessageBoxSync({type:"question",message:"停止网关将断开手机。请先核对未完成操作，避免重复授权。",buttons:["取消","停止网关"],defaultId:0,cancelId:0})!==1) return;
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
    setup=windowFor(true);
    handle("state",()=>({config,ips:ips(),running,error,url,qr}));
    handle("choose",async()=> (await dialog.showOpenDialog(setup,{properties:["openFile"]})).filePaths[0]);
    handle("start",start);
    handle("stop",()=>confirmStop(false));
    handle("quit",()=>confirmStop(true));
    handle("open",open);
    setup.loadURL(local);
    tray=new Tray(icon);
    tray.setToolTip("门序 MONO");
    tray.on("double-click",show);
    const items=[{label:"管理台",click:()=>running?open():show()},
      {label:"网关设置与二维码",click:()=>{setup.show();setup.focus();}},
      {label:"锁定并隐藏",click:lock},{label:"退出",click:()=>confirmStop(true)}];
    tray.setContextMenu(Menu.buildFromTemplate(items));
    Menu.setApplicationMenu(Menu.buildFromTemplate([{label:"门序",submenu:items}]));
  });
}
