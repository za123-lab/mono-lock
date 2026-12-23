import { readFileSync } from "node:fs";
import test from "node:test";
import assert from "node:assert/strict";
import { encode, decode, LineSplitter, replyMatchesRequest, MAX_BYTES } from "../src/frame.js";

test("v6 PING 互操作向量与编解码", () => {
  const wire = encode(1, "request", "PING", []);
  assert.equal(wire, '\x1e{"v":6,"id":1,"kind":"request","op":"PING","payload":{}}\n');
  const body = wire.slice(1, -1);
  const frame = decode(body);
  assert.equal(frame.cmd, "PING");
  assert.equal(frame.kind, "request");
  assert.deepEqual(frame.payload, {});
});

test("按字节拆包、中文姓名与超长丢弃后恢复", () => {
  const splitter = new LineSplitter();
  const wire = encode(3, "request", "USER", ["ADD", "7", "张 三"]);
  const lines = [];
  for (const byte of Buffer.from(wire, "utf8")) {
    lines.push(...splitter.push(Buffer.from([byte])).lines);
  }
  assert.equal(lines.length, 1);
  assert.deepEqual(JSON.parse(lines[0]).payload, {action:"ADD",userId:7,name:"张 三"});
  const decoded = decode(lines[0]);
  assert.equal(decoded.args[2], "张 三");

  const tooLong = Buffer.concat([
    Buffer.from([0x1e]),
    Buffer.from("a".repeat(MAX_BYTES + 10), "utf8"),
    Buffer.from("\n", "utf8"),
    Buffer.from(wire, "utf8"),
  ]);
  const r = splitter.push(tooLong);
  assert.ok(r.dropped >= 1);
  assert.equal(r.lines.length, 1);
  assert.equal(decode(r.lines[0]).cmd, "USER");
});

test("非法 UTF-8 与非法结构拒绝", () => {
  const splitter = new LineSplitter();
  const r = splitter.push(Buffer.from([0x1e, 0xff, 0x0a]));
  assert.equal(r.lines.length, 0);
  assert.equal(r.dropped, 1);

  assert.equal(decode('[4,1,"request","UNLOCK",[]]'), null);
  assert.equal(decode('[5,1,"request","UNLOCK",["x"]]'), null);
  assert.equal(decode('[5,1,"request","USER",["ADD","7","张 三"]]'), null);
  assert.throws(() => encode(1,"reply","FPLIST",["5,--","3,1"]));
  assert.equal(decode('{"v":6,"id":1,"id":2,"kind":"request","op":"PING","payload":{}}'),null);
  for (const id of ["0","01","-1","4294967296"]) assert.throws(() => encode(1,"request","USER",[id]));
  for (const id of ["100","4294967295"]) {
    const wire = encode(1,"event","UNLOCK",["F","999",id],100);
    assert.equal(decode(wire.slice(1,-1)).payload.userId,Number(id));
  }
  assert.throws(() => encode(1,"request","CARDDEL",["0"]));
  for (const n of [4,7,10]) assert.ok(encode(1,"request","CARDDEL",["AB".repeat(n)]));
  assert.equal(replyMatchesRequest("FPLIST",["19"],["19,--"]),false);

});

test("请求子操作与应答形状关联检查", () => {
  assert.equal(replyMatchesRequest("USER", ["ADD", "7", "张三"], []), true);
  assert.equal(replyMatchesRequest("USER", ["ADD", "7", "张三"], ["7"]), false);
  assert.equal(replyMatchesRequest("USER", ["LIST"], ["1"]), true);
  assert.equal(replyMatchesRequest("USER", ["7"], ["张三"]), true);
  assert.equal(replyMatchesRequest("TEMPPW", ["ADD", "123456", "1999999999", "1"], []), true);
  assert.equal(replyMatchesRequest("TEMPPW", ["0"], ["t0123456789abcdef", "1999999999", "2", "1"]), true);
  assert.equal(replyMatchesRequest("MODE", ["PEEK"], ["1"]), true);
  assert.equal(replyMatchesRequest("MODE", ["PEEK", "1"], []), true);
  assert.equal(replyMatchesRequest("MODE", ["PEEK"], []), false);
});

test("v6 类型约束、管理口令与分页帧预算", () => {
  assert.throws(() => encode(1, "request", "AUTH", ["123456"]));
  assert.ok(encode(1, "request", "AUTH", ["密".repeat(64)]));
  assert.throws(() => encode(1, "request", "AUTH", ["密".repeat(65)]));
  const cards = Array.from({length:32}, (_,i) => String(i).padStart(20,"0") + ",4294967295");
  const wire = encode(Number.MAX_SAFE_INTEGER, "reply", "CARDLIST", cards);
  assert.ok(Buffer.byteLength(wire) <= MAX_BYTES);
  assert.deepEqual(decode(wire.slice(1,-1)).args, cards);
  assert.equal(decode('{"v":6,"id":1,"kind":"request","op":"FPDEL","payload":{"page":"3"}}'),null);
  assert.throws(() => encode(1, "request", "USER", ["ADD","1","张".repeat(25)]));
  assert.ok(encode(1, "request", "USER", ["ADD","1","张".repeat(24)]));
});

test("04 文档示例逐字节互操作，固件版本与帧预算同步", () => {
  const doc = readFileSync(new URL("../../docs/04-通信协议.md", import.meta.url),"utf8");
  const vectors = doc.split("\n").filter(line => line.startsWith('{"v":')).map(line => line.trim());
  assert.ok(vectors.length >= 6);
  for (const line of vectors) {
    const frame = decode(line);
    assert.ok(frame, line);
    assert.equal(encode(frame.seq, frame.kind, frame.cmd, frame.args, frame.ts), "\x1e" + line + "\n");
  }
  const header = readFileSync(new URL("../../firmware/include/lock_protocol.h",import.meta.url),"utf8");
  assert.ok(header.includes("#define LOCK_PROTOCOL_VERSION " + JSON.parse(vectors[0]).v + "u"));
  assert.ok(header.includes("#define LOCK_RECORD_BYTES " + MAX_BYTES + "u"));
});
