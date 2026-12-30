const el = id => document.getElementById(id);
const fields = el("form").elements;
for (const [name,title] of Object.entries({LOCK_CA:"设备 CA",LOCK_CERT:"设备服务端证书",LOCK_KEY:"设备服务端私钥",LAN_CERT:"手机 HTTPS 证书链",LAN_KEY:"手机 HTTPS 私钥"})) {
  const label = document.createElement("label");
  const input = document.createElement("input");
  input.name = name;
  input.placeholder = "点击选择文件";
  input.readOnly = true;
  input.onclick = async () => {
    input.value = await mono.choose() || input.value;
    el("report").textContent="";
  };
  input.onkeydown = e=>{if(e.key==="Enter"){e.preventDefault();input.click();}};
  label.append(title,input);
  el(name.startsWith("LAN") ? "mobile":"real").append(label);
}
function sync() {
  el("real").hidden = fields.mode.value !== "real";
  el("mock").hidden = !el("real").hidden;
  fields.password.disabled = el("mock").hidden;
  el("mobile").hidden = !fields.lan.checked;
}
el("form").onchange = sync;
el("form").oninput = ()=>el("report").textContent="";
function maintenance(visible) {
  if(el("inputs").disabled) return;
  el("maintenance").hidden=!visible;
  if(!visible) {
    fields.mode.value="real";
    fields.password.value="";
    el("report").textContent="";
    sync();
  }
}
let hits=0, last=0;
el("entry").onclick=()=>{
  const now=Date.now();
  hits=now-last<800?hits+1:1;
  last=now;
  if(hits===5){hits=0;maintenance(true);}
};
document.addEventListener("keydown",e=>{
  if(e.ctrlKey && e.shiftKey && e.code==="KeyM") maintenance(true);
});
el("done").onclick=()=>maintenance(false);
function data(){
  const values=Object.fromEntries(new FormData(el("form")));
  if(values.mode==="mock") for(const k of Object.keys(values)) if(k.startsWith("LOCK_")) delete values[k];
  return values;
}
async function check(importing){
  const values=data();
  delete values.password;
  el("error").textContent="";
  el("report").textContent=importing?"正在核对实板配置与数据库…":"正在检测…";
  el("inputs").disabled=el("start").disabled=el("inspect").disabled=true;
  try {
    const result=importing?await mono.importBoard():await mono.inspect(values);
    if(result?.report && importing) {
      fields.password.value="";
      el("maintenance").hidden=true;
      await refresh();
    }
    el("report").textContent=result?.report || "";
    el("error").textContent=typeof result==="string"?result:"";
  } finally {
    el("inputs").disabled=el("start").disabled=el("inspect").disabled=false;
  }
}
el("inspect").onclick=()=>check(false);
el("import").onclick=()=>check(true);
async function refresh() {
  const {config,ips,running,error,url,qr,inPanel} = await mono.state();
  el("addresses").replaceChildren(...ips.map(ip=>{
    const b = document.createElement("button");
    b.textContent=ip;
    b.type="button";
    b.onclick=()=>{ el("report").textContent=""; chooseIP(ip); togglePicker(false); el("pick").focus(); };
    return b;
  }));
  for (const [key,value] of Object.entries(config)) {
    if (fields[key]) fields[key].value = value;
  }
  chooseIP(ips.includes(config.ip)?config.ip:ips[0] || "");
  fields.lan.checked = !!config.lan;
  el("inspect").hidden=running;
  if(running) el("maintenance").hidden=true;
  el("gateway").hidden=!running;
  section(inPanel);
  el("mode").textContent=running?(config.mode==="mock"?"演示门锁":"实板管理"):"网关设置";
  el("status").classList.toggle("on",running);
  el("mode").hidden=!running;
  sync();
  el("mock").hidden ||= running;
  el("inputs").disabled = running;
  el("start").hidden = el("start").disabled = running;
  el("actions").hidden = !running;
  el("error").textContent = error || "";
  el("status").textContent = running ? (config.mode === "mock" ? "演示网关运行中":"实板网关运行中") : "网关已停止";
  el("qr").hidden = !qr;
  if(qr) el("qr").src = qr;
  el("address").textContent = url || (running ? "手机入口已关闭":"");
  el("address").hidden = !url && !running;
  el("hint").textContent = url ? "用门序 App 扫码，核对上方地址后登录。" : "启用手机访问需要与所选 IP 匹配的 HTTPS 证书。";
  document.querySelector(".qrMark").toggleAttribute("hidden",!!qr);
}
el("form").onsubmit = async event => {
  event.preventDefault();
  const values=data();
  el("inspect").disabled=true;
  el("report").textContent="";
  fields.password.value = "";
  el("inputs").disabled=true;
  el("start").disabled = true;
  el("status").textContent = "正在启动…";
  el("error").textContent = await mono.start(values);
  el("inspect").disabled=false;
  await refresh();
};
for (const key of ["open","stop","quit"]) el(key).onclick = () => mono[key]();
function chooseIP(ip) {
  fields.ip.value=ip;
  el("pick").textContent=ip || "暂无可用网络";
  for(const b of el("addresses").children) b.setAttribute("aria-pressed",String(b.textContent===ip));
}
function togglePicker(value) {
  el("addresses").hidden=!value;
  el("pick").setAttribute("aria-expanded",String(value));
}
el("pick").onclick=()=>togglePicker(el("addresses").hidden);
document.addEventListener("click",e=>{if(!e.target.closest(".picker")) togglePicker(false);});
document.addEventListener("keydown",e=>{if(e.key==="Escape") togglePicker(false);});
function section(inside) {
  document.querySelector("main").hidden=inside;
  el("gateway").querySelector("span").textContent=inside?"网关":"返回管理台";
}
for(const key of ["min","max","hide"]) el(key).onclick=()=>mono[key]();
el("gateway").onclick=()=>mono.switch();
mono.watch((key,value)=>{
  if(key==="section") section(value);
  if(key==="maximized"){
    el("max").setAttribute("aria-label",value?"还原":"最大化");
    el("max").querySelector("svg").innerHTML=value?'<path d="M9 7V4h11v11h-3"/><rect x="4" y="9" width="11" height="11" rx="1"/>':'<rect x="5" y="5" width="14" height="14" rx="1"/>';
  }
  if(key==="confirm-stop") {
    const d=el("confirm");
    if(d.open) return;
    d.returnValue="";
    el("question").textContent=value?"退出门序？":"停止网关？";
    el("accept").textContent=value?"确认退出":"停止网关";
    d.onclose=()=>{if(d.returnValue==="stop") mono.confirm(value);};
    d.showModal();
  }
});
refresh();
