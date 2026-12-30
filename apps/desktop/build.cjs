const fs=require("node:fs");
const os=require("node:os");
const path=require("node:path");
const {build,Platform,Arch}=require("electron-builder");
const output=fs.mkdtempSync(path.join(os.tmpdir(),"mono-nsis-"));
(async()=>{
  // NSIS bootstraps its uninstaller by running an EXE from the output path.
  const artifacts=await build({targets:Platform.WINDOWS.createTarget(["nsis"],Arch.x64),
    config:{directories:{output}}});
  for(const dep of ["ws","@e965/xlsx"])
    fs.accessSync(path.join(output,"win-unpacked/resources/server/node_modules",dep,"package.json"));
  fs.mkdirSync("dist",{recursive:true});
  for(const file of artifacts.filter(p=>p.endsWith(".exe")))
    fs.copyFileSync(file,path.join("dist",path.basename(file)));
  const src=path.join(output,"win-unpacked");
  for(const entry of fs.readdirSync(src,{recursive:true,withFileTypes:true})){
    const file=path.join(entry.parentPath,entry.name);
    const to=path.join("dist/win-unpacked",path.relative(src,file));
    if(entry.isDirectory()) fs.mkdirSync(to,{recursive:true});
    else fs.copyFileSync(file,to);
  }
  console.log("NSIS output",output);
})().catch(error=>{console.error(error);process.exitCode=1;});
