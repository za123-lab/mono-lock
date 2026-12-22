import test from "node:test";
import assert from "node:assert/strict";
import { encode, decode, LineSplitter, replyMatchesRequest, MAX_BYTES } from "../src/frame.js";

test("v5 PING 互操作向量与编解码", () => {
  const wire = encode(1, "request", "PING", []);
  assert.equal(Buffer.from(wire, "utf8").toString("hex"), "1e5b352c312c2272657175657374222c2250494e47222c5b5d5d0a");
  const body = wire.slice(1, -1);
  const frame = decode(body);
  assert.equal(frame.cmd, "PING");
  assert.equal(frame.kind, "request");
  assert.equal(frame.data, "PONG");
});

test("按字节拆包、中文姓名与超长丢弃后恢复", () => {
  const splitter = new LineSplitter();
  const wire = encode(3, "request", "USER", ["ADD", "7", "张 三"]);
  const lines = [];
  for (const byte of Buffer.from(wire, "utf8")) {
    lines.push(...splitter.push(Buffer.from([byte])).lines);
  }
  assert.equal(lines.length, 1);
  assert.equal(lines[0], JSON.stringify([5, 3, "request", "USER", ["ADD", "7", "张 三"]]));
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
  assert.equal(decode('[5,1,"request","USER",["ADD","7","张 三"]]')?.cmd, "USER");
  assert.equal(decode('[5,1,"reply","FPLIST",["3,1","5,--"]]')?.cmd, "FPLIST");
  assert.equal(decode('[5,1,"reply","FPLIST",["5,--","3,1"]]'), null);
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
