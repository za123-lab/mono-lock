// Local maintenance operations. Never evaluate shell scripts or copy a key into the database.
const fs = require("node:fs");
const path = require("node:path");
const net = require("node:net");

const {X509Certificate,createPrivateKey,createHash,randomUUID} = require("node:crypto");

function readCertificate(file, label) {
  let cert;
  try { cert = new X509Certificate(fs.readFileSync(file)); }
  catch { throw Error(label+"无法读取或格式无效，请重新选择 PEM 文件"); }
  if (Date.now()<Date.parse(cert.validFrom) || Date.now()>=Date.parse(cert.validTo))
    throw Error(label+"尚未生效或已过期");
  return cert;
}
function signed(cert,ca,label) {
  if(!ca.ca || !cert.checkIssued(ca) || !cert.verify(ca.publicKey))
    throw Error(label+"不属于所选 CA");
}
function serverIdentity(file,key,label) {
  const cert=readCertificate(file,label);
  if(cert.ca || (cert.keyUsage && !cert.keyUsage.includes("1.3.6.1.5.5.7.3.1")))
    throw Error(label+"用途不是 TLS 服务端");
  let privateKey;
  try { privateKey=createPrivateKey(fs.readFileSync(key)); }
  catch { throw Error(label+"私钥无法读取或格式无效"); }
  if(!cert.checkPrivateKey(privateKey)) throw Error(label+"与私钥不匹配");
  return cert;
}
function probe(host,port,label) {
  return new Promise((resolve,reject)=>{
    const socket=net.createServer(s=>s.destroy());
    socket.once("error",err=>reject(Error(label+" "+host+":"+port+" 无法监听（"+err.code+"），请检查占用或地址")));
    socket.listen({host,port:Number(port),exclusive:true},()=>socket.close(()=>resolve(label+" "+port+" 可用")));
  });
}
async function inspect(c) {
  const messages=[], errors=[];
  function check(fn) {
    try {messages.push(fn());} catch(e) {errors.push(e.message);}
  }
  const ports = [[c.mode==="mock"?"127.0.0.1":"0.0.0.0",c.tcp,"设备端口"],["127.0.0.1",c.web,"管理端口"]];
  if(c.lan) ports.push([c.ip,c.port,"手机端口"]);
  for(const [host,port,label] of ports){
    try { messages.push(await probe(host,port,label)); } catch(e){errors.push(e.message);}
  }
  if(c.mode==="real") {
    check(()=>{
      const ca=readCertificate(c.LOCK_CA,"设备 CA");
      const server=serverIdentity(c.LOCK_CERT,c.LOCK_KEY,"实板服务端证书");
      signed(server,ca,"实板服务端证书");
      if(!server.checkHost("lock-gateway.local")) throw Error("实板服务端证书缺少 lock-gateway.local");
      return "实板 CA、主机名与密钥匹配，证书有效至 "+new Date(server.validTo).toISOString().slice(0,10);
    });
    check(()=>{
      const file=path.join(path.dirname(c.LOCK_CA),"device.crt");
      if(!fs.existsSync(file)) {
        if(c.imported) throw Error("缺少登记的 device.crt，无法复核设备指纹");
        return "缺少本地设备公钥证书，指纹待握手核验";
      }
      const device=readCertificate(file,"设备证书");
      signed(device,readCertificate(c.LOCK_CA,"设备 CA"),"设备证书");
      if(device.ca || (device.keyUsage && !device.keyUsage.includes("1.3.6.1.5.5.7.3.2")) ||
          device.toLegacyObject().subject.CN!==c.LOCK_ID || device.fingerprint256!==c.LOCK_SHA256.toUpperCase())
        throw Error("设备 ID、证书用途或 SHA-256 指纹与 device.crt 不符");
      return "设备 ID 与指纹一致";
    });
  }
  if(c.lan) check(()=>{
    const cert=serverIdentity(c.LAN_CERT,c.LAN_KEY,"手机 HTTPS 证书");
    if(!cert.checkIP(c.ip)) throw Error("手机证书不包含 "+c.ip+"，换网后需要重新签发");
    if(c.phoneCA) signed(cert,readCertificate(c.phoneCA,"手机 CA"),"手机证书");
    return "手机证书 IP、有效期与密钥匹配";
  });
  if(errors.length) throw Error(errors.join("；"));
  return messages.join(" · ");
}

const legacy="_scratch/lab-board-cbf3cc3/data";
const envFile=".security/net/gateway.env";
function locate(root) {
  for(const base of [root,process.cwd(),__dirname,path.dirname(process.execPath)]) {
    if(!base) continue;
    let dir=path.resolve(base);
    while(true) {
      if(fs.existsSync(path.join(dir,envFile))) return dir;
      const parent=path.dirname(dir);
      if(parent===dir) break;
      dir=parent;
    }
  }
}
function readBoard(root,ips,phoneDir) {
  const file=path.join(root,envFile);
  if(!fs.existsSync(file)) throw Error("请选择含 .security/net/gateway.env 的项目根目录");
  const env={};
  for (const line of fs.readFileSync(file,"utf8").split(/\r?\n/)) {
    const match=line.trim().match(/^(?:export )?(LOCK_ID|LOCK_SHA256|PORT_TCP|PORT_WEB)=(.+)$/);
    if(match) env[match[1]]=match[2].trim().replace(/^["']|["']$/g,"");
  }
  const certs=path.join(root,".security/net/certs");
  const compat=path.join(root,"_scratch/people-060/certs/server-060.crt");
  const c={mode:"real",imported:true,LOCK_ID:env.LOCK_ID,LOCK_SHA256:env.LOCK_SHA256,
    LOCK_CA:path.join(certs,"ca.crt"),LOCK_KEY:path.join(certs,"server.key"),
    LOCK_CERT:fs.existsSync(compat)?compat:path.join(certs,"server.crt"),
    tcp:env.PORT_TCP||"4001",web:env.PORT_WEB||"8080",port:"28443",ip:ips[0]||""};
  if(phoneDir) {
    const file=path.join(phoneDir,"gateway.pem");
    if(fs.existsSync(file)) {
      c.LAN_CERT=file;
      c.LAN_KEY=path.join(phoneDir,"gateway.key");
      c.phoneCA=path.join(phoneDir,"res/raw/mono_ca.pem");
      try {
        const cert=readCertificate(file,"手机证书");
        c.ip=ips.find(ip=>cert.checkIP(ip))||c.ip;
      } catch { /* Optional LAN is checked separately. */ }
    }
  }
  return c;
}
function snapshot(dir,deviceId) {
  if(fs.lstatSync(dir).isSymbolicLink()) throw Error("数据目录不能是链接");
  const hashes={}, data={};
  for(const name of fs.readdirSync(dir).sort()){
    const file=path.join(dir,name);
    if(!/^[\w-]+\.json$/.test(name)||!fs.lstatSync(file).isFile()) throw Error("数据库中有临时文件或非数据项，请先停止旧网关并核对");
    const bytes=fs.readFileSync(file);
    hashes[name]=createHash("sha256").update(bytes).digest("hex");
    try {data[name.slice(0,-5)]=JSON.parse(bytes);} catch {throw Error(name+" 格式错误");}
  }
  const meta=data["gateway-meta"],cursor=data["sync-cursor"];
  if(meta?.v!==1 || meta.mode!=="real" || meta.deviceId!==deviceId || cursor?.deviceId!==deviceId ||
    !Number.isInteger(cursor.eventId) || cursor.eventId<0) throw Error("原库模式、设备 ID 或同步游标不匹配");
  for(const key of ["users","records","alerts","operations"])
    if(!Array.isArray(data[key])) throw Error("原库缺少有效的 "+key+".json");
  for(const key of ["last-user-id","attendance","fingerprint-attendance","labels"])
    if(data[key]==null) throw Error("原库缺少 "+key+".json");
  if(data.records.some(r=>r.deviceId && r.deviceId!==deviceId)) throw Error("原库包含其他设备记录");
  return {hashes,users:data.users.length,records:data.records.length,alerts:data.alerts.length,
    operations:data.operations.length,cursor:cursor.eventId};
}
function migrate(root,profile,id) {
  const source=path.join(root,legacy);
  const dest=path.join(profile,"device-u32");
  fs.mkdirSync(profile,{recursive:true});
  if(fs.existsSync(dest) && fs.readdirSync(dest).length) {
    const old=snapshot(dest,id);
    return {existing:true,...old};
  }
  if(!fs.existsSync(source)) throw Error("未找到旧实板数据库，请核对项目根目录。未创建空库");
  const original=snapshot(source,id);
  const stamp=new Date().toISOString().replace(/[:.]/g,"-");
  const backup=path.join(profile,"backups",stamp+"-"+randomUUID().slice(0,8));
  const stage=path.join(profile,".migration-"+randomUUID());
  function verify(dir) {
    if(JSON.stringify(snapshot(dir,id))!==JSON.stringify(original))
      throw Error("数据在复制时发生变化，已中止，请核对旧网关是否停止");
  }
  function copy(from,to){
    fs.mkdirSync(to,{recursive:true});
    for(const name of Object.keys(original.hashes))
      fs.copyFileSync(path.join(from,name),path.join(to,name),fs.constants.COPYFILE_EXCL);
    verify(to);
  }
  copy(source,path.join(backup,"data"));
  fs.writeFileSync(path.join(backup,"manifest.json"),JSON.stringify(original,null,2),{flag:"wx"});
  copy(path.join(backup,"data"),stage);
  verify(source);
  if(fs.existsSync(dest)) {
    if(fs.lstatSync(dest).isSymbolicLink()||fs.readdirSync(dest).length) throw Error("目标已发生变化，停止迁移");
    fs.rmdirSync(dest); // Only the verified empty destination; never remove a populated database.
  }
  fs.renameSync(stage,dest);
  verify(dest);
  return {backup,...original};
}
module.exports={inspect,readBoard,locate,migrate,snapshot,legacy};
