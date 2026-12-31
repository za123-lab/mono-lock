// CONFLICT 维护恢复真实入口联合测试（P0-1 整改）。
// 真实 DeviceLink(mock) + 假设备对端制造真实 CONFLICT，经真实 BrowserHub._onMessage
// 走「维护口令/管理员会话 -> confirm -> SYNC(0) -> 回放 -> STAT -> ready」全过程。
import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";

import { DeviceLink } from "../src/device.js";
import { BrowserHub } from "../src/ws.js";
import { Store } from "../src/store.js";
import { Protocol } from "../src/protocol.js";
import { encode, decode, LineSplitter } from "../src/frame.js";

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const MAINT = "maint-secret-passphrase-2026";
const ADMIN = "admin-test-passphrase";

function freePort() {
  return new Promise((resolve, reject) => {
    const s = net.createServer();
    s.once("error", reject);
    s.listen(0, "127.0.0.1", () => { const { port } = s.address(); s.close(() => resolve(port)); });
  });
}
async function waitFor(fn, ms = 4000) {
  const t0 = Date.now();
  while (Date.now() - t0 < ms) { if (fn()) return true; await sleep(20); }
  return false;
}
function evt(id, op, args) { return encode(id, "event", op, args, Date.now()); }

/** 假设备对端：HELLO 后所有 SYNC 交给 plan.onSync(sock, f, after)。 */
function connectFake(tcpPort, plan) {
  const sock = net.connect(tcpPort, "127.0.0.1");
  const sp = new LineSplitter();
  sock.on("data", (chunk) => {
    for (const line of sp.push(chunk).lines) {
      const f = decode(line);
      if (!f || f.kind !== "request") continue;
      if (f.cmd === "SYNC") plan.onSync(sock, f, Number(f.args[0]));
      else if (f.cmd === "STAT") plan.onStat(sock, f);
      else if (f.cmd === "PING") sock.write(encode(f.seq, "reply", "PING", []));
      else if (f.cmd === "TIME") sock.write(encode(f.seq, "reply", "TIME", []));
    }
  });
  sock.on("connect", () => sock.write(encode(1, "request", "HELLO", ["mock-01", "1.0.0"])));
  return { sock };
}

async function makeEnv(extra = {}) {
  const tcpPort = await freePort();
  const link = new DeviceLink({
    mock: true, tcpPort, deviceId: "mock-01", pingMs: 1000, deviceSilenceMs: 5000,
    cmdTimeoutMs: 800, cmdRetries: 0, timeSyncMs: 60000, sessionMs: 300000,
    cursor: 100, syncTimeoutMs: 1200, ...extra,
  });
  await link.start();
  const dir = await fs.mkdtemp(path.join(os.tmpdir(), "lock-recover-"));
  const store = await new Store(dir, { maxRecords: 2000 }).init();
  const protocol = new Protocol(store, link, () => {});
  link.on("event", (f) => protocol.handleEvent(f)); // 真实入库链路：回放事件经 Protocol 落库
  const hub = new BrowserHub(
    { webPort: 0, host: "127.0.0.1", sessionMs: 300000, allowedOrigins: [], maintPassword: MAINT },
    { device: link, protocol, store },
  );
  const sent = [];
  const ws = {
    readyState: 1, remote: "127.0.0.1", authed: false, sessionToken: null, session: null,
    isAlive: true, windowStart: Date.now(), windowCount: 0,
    send: (s) => sent.push(JSON.parse(s)), close: () => { ws.closed = true; },
  };
  const msgOf = (pred) => sent.find(pred);
  const send = async (o) => hub._onMessage(ws, Buffer.from(JSON.stringify(o)));
  const cleanup = async () => {
    link.stop();
    // 等待断线回调/在途落盘结束，避免 Windows 上目录仍被临时文件占用导致 ENOTEMPTY
    await sleep(50);
    await store.flush().catch(() => {});
    await fs.rm(dir, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 });
  };
  return { tcpPort, link, hub, store, dir, sent, ws, msgOf, send, cleanup };
}

test("P0-1 全流程：未就绪→登录code6→未授权code8→缺confirm code7→普通命令拒→维护恢复就绪→历史去重→断线会话失效", async () => {
  const env = await makeEnv();
  const { link, hub, store, ws, msgOf, send, cleanup } = env;
  const state = { sawSync0: false };
  const fake = connectFake(env.tcpPort, {
    onSync: (sock, f, after) => {
      if (after === 0) {
        state.sawSync0 = true;
        sock.write(encode(f.seq, "reply", "SYNC", ["2"]));
        sock.write(evt(101, "UNLOCK", ["R", "1A2B3C4D", "1"]));
        sock.write(evt(102, "DENY", ["P", "--"]));
      } else {
        sock.write(encode(f.seq, "error", "SYNC", ["10"]));
      }
    },
    onStat: (sock, f) => sock.write(encode(f.seq, "reply", "STAT", ["0", "2", "1"])),
  });
  try {
    assert.ok(await waitFor(() => link.syncError === "CONFLICT"), "应进入 CONFLICT");
    assert.equal(link.ready, false, "缺口期间保持未就绪");

    await send({ type: "login", password: ADMIN });
    assert.equal(msgOf((m) => m.type === "auth" && m.ok === false).code, 6, "登录应因未就绪被拒 code6");

    await send({ type: "resolveConflict", confirm: true });
    assert.equal(msgOf((m) => m.type === "conflictResult").code, 8, "未授权恢复 code8");

    await send({ type: "resolveConflict", confirm: true, password: "wrong-passphrase-000000" });
    assert.ok(msgOf((m) => m.type === "conflictResult" && m.code === 8 && m.msg.includes("未授权")), "错误维护口令 code8");

    await send({ type: "resolveConflict", confirm: false, password: MAINT });
    assert.equal(msgOf((m) => m.type === "conflictResult" && m.code === 7).code, 7, "缺 confirm code7");

    const before = env.sent.length;
    await send({ type: "cmd", id: 1, cmd: "UNLOCK", payload: {} });
    assert.ok(await waitFor(() => env.sent.slice(before).some((m) => m.type === "error" && m.code === 8)), "未就绪普通命令被拒");

    await send({ type: "resolveConflict", confirm: true, password: MAINT });
    const okRes = msgOf((m) => m.type === "conflictResult" && m.ok === true);
    assert.ok(okRes, "维护口令应被接受");
    assert.equal(okRes.mode, "maintenance");
    assert.ok(okRes.gap && okRes.gap.afterId === 100, "记录缺口审计 afterId=100");

    assert.ok(await waitFor(() => link.ready === true), "回放+STAT 后恢复就绪");
    assert.equal(link.syncError, null);
    assert.ok(state.sawSync0, "应从 0 重拉");

    // 完整入库链路：回放事件经 Protocol.handleEvent 落入 store
    assert.ok(store.records.some((r) => r.eventId === 101 && r.kind === "UNLOCK"), "101 应已入库");
    assert.ok(store.records.some((r) => r.eventId === 102 && r.kind === "DENY"), "102 应已入库");

    const nRec = store.records.length;
    assert.equal(store.addRecord({ deviceId: "mock-01", eventId: 101, kind: "UNLOCK", result: "ok", ts: 1 }), false, "重复回放去重（Protocol 已入库 101）");
    assert.equal(store.records.length, nRec);

    // 旧会话断线失效
    ws.authed = true; ws.sessionToken = "tok"; ws.session = { expiresAt: Date.now() + 10000 };
    hub.sessions.set("tok", ws.session);
    assert.equal(hub._isSessionValid(ws), true);
    link.socket?.destroy();
    assert.ok(await waitFor(() => link.online === false), "设备应断开");
    assert.equal(hub._isSessionValid(ws), false, "断线后旧会话失效");
  } finally {
    fake.sock.destroy();
    await cleanup();
  }
});

test("P0-1：无缺口时维护恢复被拒绝（code1）", async () => {
  const env = await makeEnv();
  const { link, msgOf, send, cleanup } = env;
  const fake = connectFake(env.tcpPort, {
    onSync: (sock, f) => sock.write(encode(f.seq, "reply", "SYNC", ["0"])), // 任何游标均 0 条、无缺口
    onStat: (sock, f) => sock.write(encode(f.seq, "reply", "STAT", ["0", "0", "0"])),
  });
  try {
    assert.ok(await waitFor(() => link.ready === true), "无缺口应正常就绪");
    assert.equal(link.syncError, null);
    await send({ type: "resolveConflict", confirm: true, password: MAINT });
    const r = msgOf((m) => m.type === "conflictResult");
    assert.equal(r.ok, false);
    assert.equal(r.code, 1, "无缺口恢复 code1");
  } finally {
    fake.sock.destroy();
    await cleanup();
  }
});

test("P0-1：恢复期间 STAT 失败不误报就绪", async () => {
  const env = await makeEnv();
  const { link, msgOf, send, cleanup } = env;
  const fake = connectFake(env.tcpPort, {
    onSync: (sock, f, after) => {
      if (after === 0) {
        sock.write(encode(f.seq, "reply", "SYNC", ["2"]));
        sock.write(evt(101, "UNLOCK", ["R", "1A2B3C4D", "1"]));
        sock.write(evt(102, "DENY", ["P", "--"]));
      } else {
        sock.write(encode(f.seq, "error", "SYNC", ["10"]));
      }
    },
    onStat: (sock, f) => sock.write(encode(f.seq, "error", "STAT", ["5"])), // STAT 失败
  });
  try {
    assert.ok(await waitFor(() => link.syncError === "CONFLICT"), "应进入 CONFLICT");
    await send({ type: "resolveConflict", confirm: true, password: MAINT });
    assert.ok(msgOf((m) => m.type === "conflictResult" && m.ok === true));
    await sleep(900);
    assert.equal(link.ready, false, "STAT 失败不得就绪");
  } finally {
    fake.sock.destroy();
    await cleanup();
  }
});
test("P0-1：恢复期间未完成回放（超时）不误就绪", async () => {
  const env = await makeEnv({ syncTimeoutMs: 500 });
  const { link, msgOf, send, cleanup } = env;
  const fake = connectFake(env.tcpPort, {
    onSync: (sock, f, after) => {
      if (after === 0) {
        // 回「2 条」但故意不发送任何回放事件 -> 触发回放超时
        sock.write(encode(f.seq, "reply", "SYNC", ["2"]));
      } else {
        sock.write(encode(f.seq, "error", "SYNC", ["10"]));
      }
    },
    onStat: (sock, f) => sock.write(encode(f.seq, "reply", "STAT", ["0", "2", "1"])),
  });
  try {
    assert.ok(await waitFor(() => link.syncError === "CONFLICT"), "应进入 CONFLICT");
    await send({ type: "resolveConflict", confirm: true, password: MAINT });
    assert.ok(msgOf((m) => m.type === "conflictResult" && m.ok === true));
    await sleep(900); // > syncTimeoutMs(500)
    assert.equal(link.ready, false, "回放超时不得就绪");
  } finally {
    fake.sock.destroy();
    await cleanup();
  }
});