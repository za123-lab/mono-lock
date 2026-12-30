import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import net from "node:net";
import {once} from "node:events";
import {loadConfig} from "../src/config.js";
import {startGateway} from "../src/runtime.js";

test("桌面网关：端口冲突清理、同目录重启、重复停止和真实模式缺项",async t=>{
  const dir=await fs.mkdtemp(path.join(os.tmpdir(),"mono-runtime-"));
  t.after(()=>fs.rm(dir,{recursive:true,force:true}));
  const cfg={...loadConfig([]),mock:true,mockPassword:"integration-test-only",deviceId:"mock-01",
    dataDir:dir,lan:{enabled:false},tcpPort:0,webPort:0};
  const occupied=net.createServer().listen(0,"127.0.0.1");
  await once(occupied,"listening");
  const probe=net.createServer().listen(0,"127.0.0.1");
  await once(probe,"listening");
  cfg.tcpPort=probe.address().port;
  probe.close();
  cfg.webPort=occupied.address().port;
  try {await assert.rejects(startGateway(cfg),{code:"EADDRINUSE"});}
  finally {occupied.close();}
  for(let i=0;i<2;i++){
    const app=await startGateway({...cfg});
    try {
      assert.equal(app.lanPort,undefined);
      assert.equal((await fetch("http://127.0.0.1:"+app.webPort+"/api/health")).status,200);
    } finally {
      const stopping=app.stop();
      assert.equal(app.stop(),stopping);
      await stopping;
    }
  }
  await assert.rejects(startGateway({...cfg,mock:false,ca:null,dataDir:path.join(dir,"real")}),/LOCK_CA/);
});
