const test=require("node:test");
const assert=require("node:assert/strict");
const fs=require("node:fs");
const path=require("node:path");
const os=require("node:os");
const net=require("node:net");
const board=require("./board.cjs");
test("先备份、后迁移，二次导入保留新库，身份不匹配时拒绝",t=>{
  const root=fs.mkdtempSync(path.join(os.tmpdir(),"mono-db-"));
  t.after(()=>fs.rmSync(root,{recursive:true,force:true}));
  const db=path.join(root,board.legacy),profile=path.join(root,"profile");
  fs.mkdirSync(db,{recursive:true});
  const deviceId="fixture";
  const seed={"gateway-meta":{mode:"real",v:1,deviceId},"sync-cursor":{deviceId,eventId:9},
    users:[],records:[{deviceId,eventId:9}],alerts:[],operations:[],
    "last-user-id":0,attendance:{},"fingerprint-attendance":{},labels:{}};
  for(const [key,value] of Object.entries(seed)) fs.writeFileSync(path.join(db,key+".json"),JSON.stringify(value));
  assert.throws(()=>board.migrate(root,profile,"wrong"),/不匹配/);
  const result=board.migrate(root,profile,deviceId);
  const dest=path.join(profile,"device-u32");
  for(const dir of [db,dest,path.join(result.backup,"data")])
    assert.deepEqual(board.snapshot(dir,deviceId).hashes,result.hashes);
  fs.writeFileSync(path.join(dest,"users.json"),"[{}]");
  const second=board.migrate(root,profile,deviceId);
  assert.equal(second.existing,true);
  assert.equal(second.users,1);
  fs.writeFileSync(path.join(db,"users.json"),"{");
  assert.throws(()=>board.migrate(root,path.join(root,"other"),deviceId),/格式错误/);
});
test("占用的端口和不可读的证书明确报错",async t=>{
  const s=net.createServer();
  await new Promise(r=>s.listen(0,"127.0.0.1",r));
  t.after(()=>s.close());
  await assert.rejects(board.inspect({mode:"mock",tcp:0,web:s.address().port}),/EADDRINUSE/);
  await assert.rejects(board.inspect({mode:"real",tcp:0,web:0,LOCK_CA:"not-a-cert"}),/设备 CA/);
});
