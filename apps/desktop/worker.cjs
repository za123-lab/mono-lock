const {parentPort}=process;
const { pathToFileURL } = require("node:url");
const path = require("node:path");
const root = path.resolve(__dirname, require("node:fs").existsSync(path.join(__dirname,"server")) ? "." : "../..");
const load = file => import(pathToFileURL(path.join(root,"server/src",file)).href);
let running, stopping;
async function boot(env) {
  Object.assign(process.env, env);
  const { loadConfig } = await load("config.js");
  const { startGateway } = await load("runtime.js");
  const cfg = loadConfig([]);
  if (cfg.lan.enabled) {
    const cert = new (require("node:crypto").X509Certificate)(require("node:fs").readFileSync(cfg.lan.cert));
    if (!cert.checkIP(cfg.lan.bind) || Date.now() < Date.parse(cert.validFrom) || Date.now() > Date.parse(cert.validTo))
      throw Error("手机证书已失效或不包含所选 IP");
  }
  const gateway = await startGateway(cfg);
  if (!stopping) parentPort.postMessage({ready:true});
  return gateway;
}
function stop() {
  if (stopping) return;
  stopping = true;
  Promise.resolve(running).then(g => g?.stop()).then(() => process.exit(0), () => process.exit(1));
}
parentPort.on("message", ({data}) => {
  if (data.stop) return stop();
  if (!running) {
    running = boot(data.env);
    running.catch(err => parentPort.postMessage({error:err.message}));
  }
});
parentPort.on("close", stop);
