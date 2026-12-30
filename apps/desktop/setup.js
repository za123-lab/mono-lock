const el = id => document.getElementById(id);
const fields = el("form").elements;
for (const [name,title] of Object.entries({LOCK_CA:"设备 CA",LOCK_CERT:"设备服务端证书",LOCK_KEY:"设备服务端私钥",LAN_CERT:"手机 HTTPS 证书链",LAN_KEY:"手机 HTTPS 私钥"})) {
  const label = document.createElement("label");
  const input = document.createElement("input");
  input.name = name;
  input.placeholder = "点击选择文件";
  input.readOnly = true;
  input.onclick = async () => input.value = await mono.choose() || input.value;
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
async function refresh() {
  const {config,ips,running,error,url,qr} = await mono.state();
  fields.ip.replaceChildren(...ips.map(ip => new Option(ip,ip)));
  for (const [key,value] of Object.entries(config)) {
    if (fields[key]) fields[key].value = value;
  }
  fields.lan.checked = !!config.lan;
  sync();
  el("inputs").disabled = running;
  el("start").hidden = el("start").disabled = running;
  el("actions").hidden = !running;
  el("error").textContent = error || "";
  el("status").textContent = running ? (config.mode === "mock" ? "演示网关运行中":"实板网关运行中") : "网关已停止";
  el("qr").hidden = !qr;
  if(qr) el("qr").src = qr;
  if(url) el("address").textContent = url;
}
el("form").onsubmit = async event => {
  event.preventDefault();
  const data = Object.fromEntries(new FormData(event.target));
  fields.password.value = "";
  el("start").disabled = true;
  el("status").textContent = "正在启动…";
  el("error").textContent = await mono.start(data);
  await refresh();
};
for (const key of ["open","stop","quit"]) el(key).onclick = () => mono[key]();
refresh();
