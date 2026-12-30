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

    const page=await app.firstWindow();
    page.setDefaultTimeout(10000);
    page.on("pageerror",err=>console.error(err.message));
    await page.locator('[name=tcp]').fill(String(ports[0]));
    await page.locator('[name=web]').fill(String(ports[1]));
    if(process.env.MONO_PREVIEW) await page.screenshot({path:path.join(process.env.MONO_PREVIEW,"setup.png")});
    assert(await page.locator("#maintenance").isHidden());
    assert(await page.locator("[name=LOCK_ID]").isVisible());
    await page.locator("#entry").click({clickCount:5});
    await page.locator("[value=mock]").click();
    const start=async()=>{
      await page.locator("[name=password]").fill(pass);
      await page.locator("#start").click();
    };
    await start();
    await page.waitForFunction(()=>document.querySelector("#error").textContent.includes("EADDRINUSE"),null,{timeout:12000});
    conflict.close();
    console.log("PASS conflict");
    await start();
    const business=code=>app.evaluate(({webContents},source)=>{
      const w=webContents.getAllWebContents().find(w=>w.getURL().startsWith("http://127.0.0.1:"));
      return w?.executeJavaScript(source);
    },code);
    async function waitFor(expression){
      for(let i=0;i<100;i++){
        if(await business(expression)) return;
        await page.waitForTimeout(150);
      }
      throw Error("管理台初始化或登录超时");
    }
    await waitFor('document.querySelector("#login-btn")?.disabled===false');
    await business('document.querySelector("#login-pwd").value='+JSON.stringify(pass)+'; document.querySelector("#login-btn").click()');
    await waitFor('document.querySelector("#gate")?.hidden');
    await page.locator("#gateway").click();
    await page.locator("#open").click();
    assert(await business('document.querySelector("#gate").hidden'));
    console.log("PASS switch while authenticated");
    assert.equal(await business('document.querySelectorAll("#att-rule-form .picker__trigger").length'),4);
    const timeTest=await business(`(() => {
      const input=document.querySelector("#att-rule-form input[type=time]");
      input.value="08:35";
      input.disabled=false;
      input._pickerSync();
      input.parentElement.querySelector("button").click();
      document.querySelector(".cal__step-btn").click();
      document.querySelector(".cal__link--primary").click();
      return input.value;
    })()`);
    assert.equal(timeTest,"09:35");
    console.log("PASS time picker");
    for(const asset of ["xlsx.mjs","roster.mjs","api/health"])
      assert((await fetch("http://127.0.0.1:"+ports[1]+"/"+asset)).ok);
    assert(!fs.existsSync(path.join(dir,"gateway.json")), "演示配置不得写入实板配置文件");
    console.log("PASS mock login, assets, config");
    await page.locator("#gateway").click();
    await page.locator("#stop").click();
    await page.locator("#accept").click();
    await page.waitForFunction(()=>document.querySelector("#status").textContent.includes("已停止"));
    for(const port of ports) (await listen(port)).close();
    console.log("PASS shutdown");
  } finally {
    conflict.close();
    for(const w of app.windows()) console.log(w.url(),(await w.locator("body").innerText({timeout:1500}).catch(()=>"")).slice(0,160));
    await app.evaluate(({app})=>app.exit(0)).catch(()=>{});
  }
})().catch(e=>{console.error(e);process.exitCode=1;});
