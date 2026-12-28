import { readFileSync } from "node:fs";
import test from "node:test";
import assert from "node:assert/strict";
import { pack, unpack } from "../../web/contract.mjs";
import { encode, decode, replyMatchesRequest, userName } from "../src/frame.js";

const vectors = JSON.parse(readFileSync(new URL("../../docs/53-人员管理共同向量.json", import.meta.url), "utf8"));

test("53 共同向量：全部请求/应答 pack-unpack 往返与请求应答关联", () => {
  let seq = 1;
  for (const c of vectors.cases) {
    const reqArgs = unpack("request", c.op, c.payload, false);
    const reqLine = encode(seq, "request", c.op, reqArgs).slice(1, -1);
    const req = decode(reqLine);
    assert.ok(req, `${c.case} 请求解码失败`);
    assert.deepEqual(req.args, reqArgs, `${c.case} 请求参数往返`);
    if (c.reply !== undefined) {
      const repArgs = unpack("reply", c.op, c.reply, false);
      const repLine = encode(seq, "reply", c.op, repArgs).slice(1, -1);
      const rep = decode(repLine);
      assert.ok(rep, `${c.case} 应答解码失败`);
      assert.equal(replyMatchesRequest(c.op, reqArgs, repArgs), true, `${c.case} 应答形状应匹配请求`);
    }
    seq += 1;
  }
  assert.equal(vectors.cases.length, 23);
});

test("USER NEXT 请求与应答字段顺序、类型与结束空对象", () => {
  assert.deepEqual(unpack("request", "USER", { action: "NEXT" }, false), ["NEXT"]);
  assert.deepEqual(unpack("request", "USER", { action: "NEXT", afterUserId: 99 }, false), ["NEXT", "99"]);
  assert.deepEqual(unpack("reply", "USER", { userId: 100, name: "张 三", enabled: true }, false), ["100", "张 三", "1"]);
  assert.deepEqual(unpack("reply", "USER", {}, false), []);
  assert.equal(replyMatchesRequest("USER", ["NEXT", "100"], []), true);
  assert.equal(replyMatchesRequest("USER", ["NEXT"], ["100", "张 三", "1"]), true);
  assert.equal(replyMatchesRequest("USER", ["NEXT"], ["100", "张 三"]), false);
  assert.equal(replyMatchesRequest("USER", ["LIST"], []), false);
  assert.equal(replyMatchesRequest("USER", ["ADD", "100", "张 三"], ["100"]), false);
});

test("浏览器 ADD 不传编号、设备 ADD 必须带编号；指定编号被拒", () => {
  const browser = { action: "ADD", name: "张 三" };
  assert.deepEqual(unpack("request", "USER", browser, true), ["ADD", "张 三"]);
  assert.deepEqual(pack("request", "USER", ["ADD", "张 三"], true), browser);
  assert.throws(() => unpack("request", "USER", { action: "ADD", userId: 100, name: "张 三" }, true), /invalid/);
  assert.deepEqual(unpack("request", "USER", { action: "ADD", userId: 100, name: "张 三" }, false),
    ["ADD", "100", "张 三"]);
});

test("enabled 只收 JSON 布尔；字符串/数字/缺字段都不能冒充 false", () => {
  assert.deepEqual(unpack("request", "USER", { action: "SET_ENABLED", userId: 100, enabled: false }, true),
    ["SET_ENABLED", "100", "0"]);
  for (const bad of ["false", "0", 0, 1, "true", null, undefined]) {
    assert.throws(() => unpack("request", "USER", { action: "SET_ENABLED", userId: 100, enabled: bad }, true),
      /invalid/, `enabled=${String(bad)} 必须拒绝`);
  }
  assert.throws(() => unpack("request", "USER", { action: "SET_ENABLED", userId: 100 }, true), /invalid/);
});

test("CARDBIND/FPBIND/PINBIND 只允许显式 null 解绑", () => {
  assert.deepEqual(unpack("request", "CARDBIND", { uid: "1A2B3C4D", userId: null }, true), ["1A2B3C4D", "--"]);
  assert.deepEqual(pack("request", "CARDBIND", ["1A2B3C4D", "--"], true), { uid: "1A2B3C4D", userId: null });
  // 浏览器调用 Link.cmd 时传入的是 JS null，必须与内部 "--" 等价。
  assert.deepEqual(pack("request", "CARDBIND", ["1A2B3C4D", null], true), { uid: "1A2B3C4D", userId: null });
  assert.deepEqual(unpack("request", "FPBIND", { page: 3, userId: null }, true), ["3", "--"]);
  assert.deepEqual(unpack("request", "PINBIND", { userId: null }, true), ["--"]);
  assert.throws(() => unpack("request", "CARDBIND", { uid: "1A2B3C4D", userId: "null" }, true), /invalid/);
  assert.throws(() => unpack("request", "CARDBIND", { uid: "1A2B3C4D" }, true), /invalid/);
  assert.throws(() => unpack("request", "FPBIND", { page: 3, userId: "0" }, true), /invalid/);
  // 帧层拒绝用 0 / 空串 / 数字字符串冒充 null
  assert.throws(() => encode(1, "request", "PINBIND", ["0"]));
  assert.throws(() => encode(1, "request", "PINBIND", [""]));
  assert.throws(() => encode(1, "request", "CARDBIND", ["1A2B3C4D", "null"]));
});

test("姓名边界：1～24 码点、无首尾空格、保留同名与字符串数字", () => {
  assert.equal(userName("张 三"), true);
  assert.equal(userName("001"), true, "姓名 001 是字符串，不是数字");
  assert.equal(userName("张".repeat(24)), true);
  assert.equal(userName("张".repeat(25)), false);
  assert.equal(userName(" 张"), false);
  assert.equal(userName("张 "), false);
  assert.equal(userName(""), false);
  assert.equal(userName("张\t三"), false);
  assert.throws(() => encode(1, "request", "USER", ["ADD", "100", "张".repeat(25)]));
});

test("未知 USER 动作与非对象 payload 拒绝", () => {
  assert.throws(() => unpack("request", "USER", { action: "FOO", userId: 100 }, false), /invalid/);
  assert.throws(() => unpack("request", "USER", [], false), /invalid/);
  assert.throws(() => unpack("request", "USER", null, false), /invalid/);
});

test("USER NEXT userId 必须是 1～4294967295，0 与溢出拒绝", () => {
  for (const id of ["0", "4294967296", "01", "-1"]) {
    assert.throws(() => encode(1, "reply", "USER", [id, "张 三", "1"]));
  }
  assert.ok(encode(1, "reply", "USER", ["4294967295", "张 三", "1"]));
});