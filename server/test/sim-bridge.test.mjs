import test from "node:test";
import assert from "node:assert/strict";
import {
  validateCmdLine,
  resolveSimCmd,
  SIM_WS_PATH,
  ROOT,
  isLoopbackHostname,
  isLoopbackAddress,
  parseHostHeader,
  isAllowedWsRequest,
  SimBridge,
} from "../src/sim-bridge.js";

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
  for (const line of ["unlock", "UNLOCK X", "hello", "keyboard 1", "x", "clear", "advance 5000"]) {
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

test("本机回环地址与主机名判定", () => {
  for (const h of ["127.0.0.1", "127.8.9.10", "localhost", "::1", "[::1]"]) {
    assert.equal(isLoopbackHostname(h), true, `应视为回环：${h}`);
  }
  for (const h of ["0.0.0.0", "::", "192.168.1.2", "evil.example", "127.0.0.256", ""]) {
    assert.equal(isLoopbackHostname(h), false, `应拒绝：${h}`);
  }
  assert.equal(isLoopbackAddress("127.0.0.1"), true);
  assert.equal(isLoopbackAddress("::1"), true);
  assert.equal(isLoopbackAddress("::ffff:127.0.0.1"), true);
  assert.equal(isLoopbackAddress("10.0.0.5"), false);
  assert.equal(isLoopbackAddress(undefined), false);
});

test("Host 头解析支持 IPv6 与端口", () => {
  assert.deepEqual(parseHostHeader("127.0.0.1:18450"), { host: "127.0.0.1", port: "18450", portNumber: 18450 });
  assert.deepEqual(parseHostHeader("[::1]:18450"), { host: "::1", port: "18450", portNumber: 18450 });
  assert.equal(parseHostHeader("127.0.0.1:99999"), null);
  assert.deepEqual(parseHostHeader("example.test:80"), { host: "example.test", port: "80", portNumber: 80 });
});

test("/sim/ws 只接受回环对端与同源回环浏览器 Origin", () => {
  const req = (o = {}) => ({
    socket: { remoteAddress: o.remote ?? "127.0.0.1" },
    headers: {
      host: o.host ?? "127.0.0.1:18450",
      ...(o.origin !== undefined ? { origin: o.origin } : {}),
    },
  });
  assert.equal(isAllowedWsRequest(req({ origin: "http://127.0.0.1:18450" })), true);
  assert.equal(isAllowedWsRequest(req({})), true, "本机非浏览器客户端无 Origin 时允许");
  assert.equal(isAllowedWsRequest(req({ host: "localhost:18450", origin: "http://localhost:18450" })), true);
  assert.equal(isAllowedWsRequest(req({ remote: "::1", host: "[::1]:18450", origin: "http://[::1]:18450" })), true);
  assert.equal(isAllowedWsRequest(req({ origin: "http://evil.example:18450" })), false);
  assert.equal(isAllowedWsRequest(req({ origin: "http://127.0.0.1:18451" })), false);
  assert.equal(isAllowedWsRequest(req({ origin: "https://127.0.0.1:18450" })), false);
  assert.equal(isAllowedWsRequest(req({ origin: "null" })), false);
  assert.equal(isAllowedWsRequest(req({ host: "evil.example:18450", origin: "http://127.0.0.1:18450" })), false);
  assert.equal(isAllowedWsRequest(req({ host: "localhost:18450", origin: "http://127.0.0.1:18450" })), false);
  assert.equal(isAllowedWsRequest(req({ remote: "192.168.1.20", origin: "http://127.0.0.1:18450" })), false);
  assert.equal(isAllowedWsRequest(req({ remote: "::ffff:10.0.0.2" })), false);
});

function fakeWs() {
  return {
    readyState: 1,
    sent: [],
    send(text) {
      this.sent.push(JSON.parse(text));
    },
    on() {},
  };
}

test("桥统一维护暂停与持卡状态，按变化广播 state", () => {
  const bridge = new SimBridge({ noSim: true });
  bridge.alive = true;
  bridge.instance = 2;
  const ws = fakeWs();
  const writes = [];
  const broadcasts = [];
  bridge._write = (line) => {
    writes.push(line);
    return true;
  };
  bridge._broadcast = (msg) => broadcasts.push(msg);
  const send = (msg) => bridge._onMessage(ws, Buffer.from(JSON.stringify(msg)));

  send({ type: "cmd", line: "card present 11223344" });
  assert.equal(bridge.cardPresent, true);
  assert.deepEqual(broadcasts.at(-1), {
    type: "state",
    alive: true,
    paused: false,
    cardPresent: true,
    instance: 2,
    simError: null,
  });
  const countAfterPresent = broadcasts.length;
  send({ type: "cmd", line: "card present A" });
  assert.equal(broadcasts.length, countAfterPresent, "已持卡时重复贴卡不重复广播");

  send({ type: "pause", paused: true });
  assert.equal(bridge.paused, true);
  assert.equal(broadcasts.at(-1).paused, true);

  send({ type: "skip", ms: 5000 });
  assert.equal(writes.at(-1), "advance 5000", "暂停中仍可手动推进模拟时间");

  send({ type: "cmd", line: "card remove" });
  assert.equal(bridge.cardPresent, false);
  assert.equal(broadcasts.at(-1).cardPresent, false);

  send({ type: "cmd", line: "card present B" });
  assert.equal(bridge.cardPresent, true);
  send({ type: "cmd", line: "reset" });
  assert.equal(bridge.cardPresent, false, "reset 清除持卡状态");
  const countAfterReset = broadcasts.length;
  send({ type: "cmd", line: "reset" });
  assert.equal(broadcasts.length, countAfterReset, "未持卡时 reset 不重复广播");
  assert.equal(writes.some((line) => /^unlock\b/.test(line)), false);
});

test("hello 携带暂停/持卡/实例并重放最近快照；停止后新连接不静默重启", () => {
  const bridge = new SimBridge({ noSim: false, prebuilt: true });
  bridge.alive = true;
  bridge.paused = true;
  bridge.cardPresent = true;
  bridge.instance = 3;
  bridge.lastSnapshot = { seq: 7, event: "snapshot" };
  bridge.child = {};
  let spawns = 0;
  bridge._spawn = () => {
    spawns += 1;
  };
  const writes = [];
  bridge._write = (line) => {
    writes.push(line);
    return true;
  };
  const ws = fakeWs();
  bridge._onConnection(ws);
  assert.deepEqual(ws.sent[0], {
    type: "hello",
    source: "firmware-host",
    wsPath: SIM_WS_PATH,
    simAlive: true,
    simError: null,
    paused: true,
    cardPresent: true,
    instance: 3,
  });
  assert.deepEqual(ws.sent[1], { type: "sim", data: { seq: 7, event: "snapshot" } });
  assert.deepEqual(writes, ["status"]);
  assert.equal(spawns, 0, "已有子进程时连接不重复拉起");

  bridge.child = null;
  bridge.alive = false;
  bridge.awaitingRestart = true;
  const ws2 = fakeWs();
  bridge._onConnection(ws2);
  assert.equal(spawns, 0, "退出后等待显式 restart，新连接不自动拉起新实例");
  assert.equal(ws2.sent[0].type, "hello");
});
