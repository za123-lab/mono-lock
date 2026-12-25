import test from "node:test";
import assert from "node:assert/strict";
import { validateCmdLine, resolveSimCmd, SIM_WS_PATH, ROOT } from "../src/sim-bridge.js";

test("SIM_WS_PATH 与 v6 的 /v6/ws 隔离", () => {
  assert.equal(SIM_WS_PATH, "/sim/ws");
});

test("resolveSimCmd 返回可执行文件/参数/工作目录", () => {
  const cmd = resolveSimCmd();
  assert.equal(typeof cmd.file, "string");
  assert.ok(Array.isArray(cmd.args));
  assert.equal(cmd.cwd, ROOT);
});

test("接受合法本机模拟命令", () => {
  const okLines = [
    "key 1",
    "key 0",
    "key #",
    "key *",
    "key A",
    "press 5",
    "release",
    "card present A",
    "card present 11223344",
    "card remove",
    "finger match",
    "finger miss",
    "finger none",
    "door far",
    "door near",
    "advance 5000",
    "status",
    "reset",
  ];
  for (const line of okLines) {
    const v = validateCmdLine(line);
    assert.equal(v.ok, true, `应接受：${line}`);
    assert.equal(v.line, line.trim());
  }
});

test("拒绝空命令与纯空白", () => {
  assert.equal(validateCmdLine("").ok, false);
  assert.equal(validateCmdLine("   ").ok, false);
  assert.equal(validateCmdLine(null).ok, false);
  assert.equal(validateCmdLine(undefined).ok, false);
});

test("拒绝非白名单前缀（含大小写与近似词）", () => {
  for (const line of ["unlock", "UNLOCK X", "hello", "keyboard 1", "x", "clear"]) {
    assert.equal(validateCmdLine(line).ok, false, `应拒绝：${line}`);
  }
});

test("拒绝 shell 元字符与换行，防注入到子进程", () => {
  const bad = [
    "key 1; rm -rf /",
    "key 1 && echo hi",
    "key 1 | cat",
    "key 1 `id`",
    "key 1 $(id)",
    "key 1\nkey 2",
    "key 1\r\nkey 2",
    "status > /tmp/x",
  ];
  for (const line of bad) {
    assert.equal(validateCmdLine(line).ok, false, `应拒绝：${JSON.stringify(line)}`);
  }
});

test("拒绝超长命令", () => {
  const long = "key " + "1".repeat(200);
  assert.equal(validateCmdLine(long).ok, false);
});