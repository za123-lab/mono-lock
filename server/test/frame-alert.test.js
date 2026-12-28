// ALERT（门久开）事件 v6 编解码往返与非法输入测试（Agent C，docs/04 §4.2）。
import test from "node:test";
import assert from "node:assert/strict";

import { encode, decode } from "../src/frame.js";

function lineOf(wire) {
  // encode 返回 "\x1e" + json + "\n"；decode 只吃中间 JSON 文本。
  return wire.slice(1, -1);
}

test("ALERT active 编解码往返", () => {
  const ts = 1798761600123;
  const f = decode(lineOf(encode(7, "event", "ALERT", ["door_long", "active"], ts)));
  assert.ok(f);
  assert.equal(f.kind, "event");
  assert.equal(f.cmd, "ALERT");
  assert.deepEqual(f.args, ["door_long", "active"]);
  assert.equal(f.ts, ts);
  assert.deepEqual(f.payload, { type: "door_long", status: "active" });
});

test("ALERT recovered 编解码往返（refId 数字）", () => {
  const ts = 1798761660000;
  const f = decode(lineOf(encode(9, "event", "ALERT", ["door_long", "recovered", "7"], ts)));
  assert.ok(f);
  assert.deepEqual(f.args, ["door_long", "recovered", "7"]);
  assert.deepEqual(f.payload, { type: "door_long", status: "recovered", refId: 7 });
  assert.equal(f.ts, ts);
});

test("ALERT 非法输入被编码拒绝", () => {
  // active 不得带 refId
  assert.throws(() => encode(1, "event", "ALERT", ["door_long", "active", "5"], 1));
  // recovered 必须带 refId
  assert.throws(() => encode(1, "event", "ALERT", ["door_long", "recovered"], 1));
  // refId 不允许前导零
  assert.throws(() => encode(1, "event", "ALERT", ["door_long", "recovered", "07"], 1));
  // 未知状态
  assert.throws(() => encode(1, "event", "ALERT", ["door_long", "closed"], 1));
  // 未知 type
  assert.throws(() => encode(1, "event", "ALERT", ["bogus", "active"], 1));
});

test("ALERT 非法 decode 返回 null（不静默接受）", () => {
  const bad1 = JSON.stringify({ v: 6, id: 9, kind: "event", op: "ALERT", payload: { type: "door_long", status: "weird" }, ts: 1 });
  assert.equal(decode(bad1), null);
  const bad2 = JSON.stringify({ v: 6, id: 9, kind: "event", op: "ALERT", payload: { type: "door_long", status: "active", refId: 5 }, ts: 1 });
  assert.equal(decode(bad2), null);
  // 字段顺序/多余字段被 contract 拒绝
  const bad3 = JSON.stringify({ v: 6, id: 9, kind: "event", op: "ALERT", payload: { status: "active", type: "door_long" }, ts: 1 });
  assert.equal(decode(bad3), null);
});