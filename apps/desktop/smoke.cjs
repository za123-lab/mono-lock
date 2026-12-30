const { _electron } = require("playwright-core");
const fs=require("node:fs");
const path=require("node:path");
const os=require("node:os");
const net=require("node:net");
const assert=require("node:assert/strict");
const {randomBytes}=require("node:crypto");
function listen(port=0) {
  return new Promise((resolve,reject)=>{
    const s=net.createServer();
    s.on("error",reject);
    s.listen(port,"127.0.0.1",()=>resolve(s));
  });
}
(async()=>{
  const dir=fs.mkdtempSync(path.join(os.tmpdir(),"门序 smoke "));
  const exe=process.argv[2] || path.resolve(__dirname,"dist/win-unpacked/MonoLock.exe");
  const app=await _electron.launch({executablePath:exe==="dev"?require("electron"):exe,args:[...(exe==="dev"?["."]:[]),"--user-data-dir="+dir],timeout:25000});
  const pass=randomBytes(14).toString("hex");
  const conflict=await listen(), tcp=await listen();
  const ports=[tcp.address().port,conflict.address().port];
  tcp.close();
  try {
    await app.evaluate(({dialog})=>{dialog.showMessageBoxSync=()=>1;});
    const page=await app.firstWindow();
    page.setDefaultTimeout(10000);
    page.on("pageerror",err=>console.error(err.message));
    await page.locator('[name=tcp]').fill(String(ports[0]));
    await page.locator('[name=web]').fill(String(ports[1]));
    const start=async()=>{
      await page.locator("[name=password]").fill(pass);
      await page.locator("#start").click();
    };
    await start();
    await page.waitForFunction(()=>document.querySelector("#error").textContent.includes("EADDRINUSE"),null,{timeout:12000});
    conflict.close();
    console.log("PASS conflict");
    await start();
    const panel=await app.waitForEvent("window",{timeout:16000}).catch(()=>app.windows()[1]);
    assert(panel,"missing panel");
    await panel.locator("#login-pwd").fill(pass);
    await panel.locator("#login-btn").click({timeout:12000});
    await panel.locator("#gate").waitFor({state:"hidden",timeout:10000});
    for(const asset of ["xlsx.mjs","roster.mjs","api/health"])
      assert((await fetch("http://127.0.0.1:"+ports[1]+"/"+asset)).ok);
    assert(!fs.readFileSync(path.join(dir,"gateway.json"),"utf8").includes(pass));
    console.log("PASS mock login, assets, config");
    await page.evaluate(()=>window.mono.stop());
    await page.waitForFunction(()=>document.querySelector("#status").textContent.includes("已停止"));
    for(const port of ports) (await listen(port)).close();
    console.log("PASS shutdown");
  } finally {
    conflict.close();
    for(const w of app.windows()) console.log(w.url(),(await w.locator("body").innerText({timeout:1500}).catch(()=>"")).slice(0,160));
    await app.close();
  }
})().catch(e=>{console.error(e);process.exitCode=1;});
