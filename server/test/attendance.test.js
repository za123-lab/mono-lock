import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { Store } from "../src/store.js";
import { Protocol } from "../src/protocol.js";
import { BrowserHub } from "../src/ws.js";
import { DEFAULT_RULE, describeDay, ruleFor, validRule } from "../src/attendance.js";

const day = "2020-01-02";
const at = (h,m=0,s=0) => new Date(2020,0,2,h,m,s).getTime();
async function setup(t) {
  const dir = await fs.mkdtemp(path.join(os.tmpdir(),"fp-day-"));
  const store = await new Store(dir,{maxRecords:2000}).init();
  t.after(async () => { await store.flush(); await fs.rm(dir,{recursive:true,force:true}); });
  for (let i=0;i<2;i++) store.upsertUser(await store.reserveUserId(),"同名");
  const protocol = new Protocol(store,{cfg:{deviceId:"door"}},()=>{});
  const punch = (seq,ts,args=["F","3","1"]) => protocol.handleEvent({name:"UNLOCK",seq,ts,args});
  return {store,dir,punch};
}

test("刷卡、密码、临时码、远程和时间异常仅记通行，重建也只取指纹",async t=>{
  const {store,dir,punch}=await setup(t);
  punch(1,at(7),["R","12345678","1"]);
  punch(2,at(8,45));
  punch(3,at(19),["R","12345678","1"]);
  for(const [i,m] of ["P","T","U"].entries()) punch(4+i,at(20),[m,"1"]);
  punch(7,at(21),["F","4","--"]);
  punch(8,0);
  punch(9,Date.now()+86400000);
  punch(2,at(8,45));
  assert.equal(store.records.length,9);
  assert.equal(store.attendance[day][1].in,at(8,45));
  assert.equal(store.attendance[day][1].out,null);
  assert.equal(store.recordPunch({...store.records[1],kind:"DENY",eventId:10}),false);
  await store.flush();
  const old=path.join(dir,"attendance.json");
  await fs.writeFile(old,'{"old":{}}');
  await fs.unlink(store.files.attendance);
  const copy=await new Store(dir,{maxRecords:2000}).init();
  assert.deepEqual(copy.attendance,store.attendance);
  assert.equal(await fs.readFile(old,"utf8"),'{"old":{}}');
});

test("同人多指按事件时间排序，同名分开，同毫秒不同事件计两次，跨日重置",async t=>{
  const {store,punch}=await setup(t);
  punch(1,at(18,1)); punch(2,at(8,29),["F","6","1"]); punch(3,at(12));
  punch(4,at(10),["F","7","2"]); punch(5,at(10),["F","7","2"]);
  punch(6,at(24,1));
  const rows=BrowserHub.prototype.attendanceFor.call({store},day);
  assert.deepEqual(rows.map(r=>[r.userId,r.inStatus,r.outStatus,r.minutes]),[[1,"早到","加班",572],[2,"迟到","早退",0]]);
  const entry=store.attendance["2020-01-03"][1];
  assert.equal(describeDay(entry,DEFAULT_RULE,day,day).outStatus,"待签退");
  assert.equal(describeDay(entry,DEFAULT_RULE,day,"2020-01-04").outStatus,"缺下班卡");
});

test("按分钟含边界，规则重启有效且不追溯，过期会话无法保存",async t=>{
  const {store,dir}=await setup(t);
  for(const [a,b] of [[at(8,30),at(17,30)],[at(9,0,59),at(18,0,59)]]) {
    const r=describeDay({in:a,out:b},DEFAULT_RULE,day,day);
    assert.deepEqual([r.inStatus,r.outStatus],["正常","正常"]);
  }
  const rule={...DEFAULT_RULE,inEnd:"10:00"};
  assert.equal(validRule({...rule,outStart:"24:00"}),false);
  await assert.rejects(store.setAttendanceRule(day,{...rule,inEnd:"17:30"}));
  let result;
  await BrowserHub.prototype._setAttendanceRule.call({store,_send:(_,r)=>result=r,
    _isSessionValid:BrowserHub.prototype._isSessionValid},{authed:false},{rule});
  assert.equal(result.ok,false);
  assert.deepEqual(store.rules,{});
  await store.setAttendanceRule(day,rule);
  await store.flush();
  const copy=await new Store(dir,{maxRecords:2000}).init();
  assert.deepEqual(ruleFor(copy.rules,"2020-01-01"),DEFAULT_RULE);
  assert.deepEqual(ruleFor(copy.rules,day),rule);
});

test("拒绝旧密码绑定和带归属改密，均不下发设备",async ()=>{
  const hub={_send:(_,r)=>assert.equal(r.code,7)};
  for(const [cmd,args] of [["PINBIND",["1"]],["PINBIND",["--"]],["SETPW",["123456","1"]]]) {
    await BrowserHub.prototype._runCmd.call(hub,{},null,{id:1,cmd,args});
  }
});

test("保存失败保留既有时段，成功时广播并按网关日期查询",async t=>{
  const {store,dir}=await setup(t);
  const messages=[];
  const hub={store,_send:(_,r)=>messages.push(r),_isSessionValid:()=>true,
    broadcast:r=>messages.push(r),attendanceFor:BrowserHub.prototype.attendanceFor};
  const save=rule=>BrowserHub.prototype._setAttendanceRule.call(hub,{},{rule});
  const rule={...DEFAULT_RULE,inEnd:"09:30"};
  await save(rule);
  assert.equal(messages[0].ok,true);
  assert.equal(messages[1].type,"attendanceChanged");
  store.ruleFile=path.join(dir,"nonexistent","rules.json");
  await save(DEFAULT_RULE);
  assert.equal(messages[2].ok,false);
  BrowserHub.prototype._onAttendance.call(hub,{},{date:""});
  assert.equal(messages[3].date,messages[3].today);
  assert.deepEqual(messages[3].rule,rule);
});
