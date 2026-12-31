// docs/42 §4 最小验收 S1～S6（网关端无真板）：真实 DeviceLink + Store + Protocol + BrowserHub，
// 假设备对端按计划回应 SYNC/STAT/PING/TIME。逐条覆盖异源拒绝自动归零、同源超窗回放、
// 重复回放去重与考勤不重复、空窗待新事件、尾帧 STATE 游标、写失败不提前就绪、恢复鉴权。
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
const DEV = "mock-01";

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
const evt = (id, op, args, ts) => encode(id, "event", op, args, ts ?? Date.now());

/** 假设备：HELLO 后按 plan 回应。plan.onSync(sock,f,after)、plan.onStat 等。 */
function connectFake(tcpPort, plan) {
  const sock = net.connect(tcpPort, "127.0.0.1");
  const sp = new LineSplitter();
  sock.on("data", (chunk) => {
    for (const line of sp.push(chunk).lines) {
      const f = decode(line);
      if (!f || f.kind !== "request") continue;
      if (f.cmd === "SYNC") plan.onSync(sock, f, Number(f.args[0]));
      else if (f.cmd === "STAT") (plan.onStat ?? ((s, x) => s.write(encode(x.seq, "reply", "STAT", ["0", "0", "0"]))))(sock, f);
      else if (f.cmd === "PING") sock.write(encode(f.seq, "reply", "PING", []));
      else if (f.cmd === "TIME") sock.write(encode(f.seq, "reply", "TIME", []));
    }
  });
  sock.on("connect", () => sock.write(encode(1, "request", "HELLO", [DEV, "1.0.0"])));
  return { sock };
}

async function makeEnv(opts = {}) {
  const tcpPort = await freePort();
  const dir = await fs.mkdtemp(path.join(os.tmpdir(), `lock-s16-${opts.tag ?? "t"}-`));
  const store = await new Store(dir, { maxRecords: 2000 }).init();
  if (opts.records) store.records.push(...opts.records.map((r) => structuredClone(r)));
  if (opts.cursor != null) await store.commitCursor(DEV, opts.cursor);
  if (opts.overrideSave) store.save = async () => false;
  const link = new DeviceLink({
    mock: true, tcpPort, deviceId: DEV, pingMs: 800, deviceSilenceMs: 5000,
    cmdTimeoutMs: 800, cmdRetries: 0, timeSyncMs: 60000, sessionMs: 300000,
    cursor: store.getCursor(DEV) ?? 0, syncTimeoutMs: 1500,
  }, store);
  const out = [];
  const protocol = new Protocol(store, link, (m) => out.push(m));
  link.on("event", (f) => protocol.handleEvent(f));
  let hub = null;
  if (opts.withHub) {
    hub = new BrowserHub(
      { webPort: 0, host: "127.0.0.1", sessionMs: 300000, allowedOrigins: [], maintPassword: MAINT },
      { device: link, protocol, store },
    );
  }
  await link.start();
  const cleanup = async () => {
    link.stop();
    // 仿 Windows CI：等待在途保存与断线回调收尾后再删临时目录
    await new Promise((r) => setTimeout(r, 50));
    await store.flush().catch(() => {});
    await fs.rm(dir, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 });
  };
  return { tcpPort, dir, store, link, protocol, out, hub, cleanup };
}

test("S1 异源：G=42 而设备仅 1..9，回放未前进 → 拒绝自动归零、保持 CONFLICT 未就绪", async () => {
  const env = await makeEnv({ cursor: 42, tag: "s1" });
  const fake = connectFake(env.tcpPort, {
    onSync: (sock, f, after) => {
      if (after === 0) { // 异源：设备窗口 1..9 全部小于网关游标 42
        sock.write(encode(f.seq, "reply", "SYNC", ["9"]));
        for (const id of [1, 2, 3, 4, 5, 6, 7, 8, 9]) sock.write(evt(id, "UNLOCK", ["P", "--"]));
      } else {
        sock.write(encode(f.seq, "error", "SYNC", ["10"])); // 游标 42 缺口
      }
    },
  });
  try {
    assert.ok(await waitFor(() => env.link.syncError === "CONFLICT"), "初始应报缺口");
    env.link.resyncFromZero();
    await sleep(1200);
    assert.equal(env.link.ready, false, "回放未带来更高事件号不得就绪");
    assert.equal(env.link.syncError, "CONFLICT", "疑似序号倒退应保持 CONFLICT 转人工");
  } finally { fake.sock.destroy(); await env.cleanup(); }
});

test("S2 同源超窗：G=42 保留 50..55，回放 6 条就绪并持久续传到 55", async () => {
  const env = await makeEnv({ cursor: 42, tag: "s2" });
  const fake = connectFake(env.tcpPort, {
    onSync: (sock, f, after) => {
      if (after === 0) {
        sock.write(encode(f.seq, "reply", "SYNC", ["6"]));
        for (const id of [50, 51, 52, 53, 54, 55]) sock.write(evt(id, "UNLOCK", ["P", "1"]));
      } else {
        sock.write(encode(f.seq, "error", "SYNC", ["10"]));
      }
    },
  });
  try {
    assert.ok(await waitFor(() => env.link.syncError === "CONFLICT"));
    env.link.resyncFromZero();
    assert.ok(await waitFor(() => env.link.ready === true), "回放 50..55 后应就绪");
    assert.equal(env.store.getCursor(DEV), 55, "持久游标应推进到 55");
    const ids = env.store.records.map((r) => r.eventId).sort((a, b) => a - b);
    assert.deepEqual(ids, [50, 51, 52, 53, 54, 55]);
    // 模拟网关重启：新 Store 从磁盘读回同一持久游标 55。
    const reloaded = await new Store(env.dir, { maxRecords: 2000 }).init();
    assert.equal(reloaded.getCursor(DEV), 55, "重启后应从持久游标 55 续传");
  } finally { fake.sock.destroy(); await env.cleanup(); }
});

test("S3 重复回放：SYNC(0) 回 40..45 已提交至 42，仅新增 3 条且考勤不重复", async () => {
  const ts0 = Date.now() - 10_000;
  const pre = [40, 41, 42].map((id) => ({
    ts: ts0, deviceId: DEV, eventId: id, kind: "UNLOCK", method: "F", id: "5",
    user: "1", result: "ok", source: "event", timeStatus: "ok",
  }));
  const env = await makeEnv({ cursor: 42, records: pre, tag: "s3" });
  const punchIds = [];
  const recordPunch = env.store.recordPunch.bind(env.store);
  env.store.recordPunch = (rec) => { punchIds.push(rec.eventId); return recordPunch(rec); };
  const fake = connectFake(env.tcpPort, {
    onSync: (sock, f, after) => {
      if (after === 0) {
        sock.write(encode(f.seq, "reply", "SYNC", ["6"]));
        for (const id of [40, 41, 42, 43, 44, 45]) {
          const ts = id <= 42 ? ts0 : ts0 + id; // 40..42 与预置内容一致
          sock.write(evt(id, "UNLOCK", ["F", "5", "1"], ts));
        }
      } else sock.write(encode(f.seq, "error", "SYNC", ["10"]));
    },
  });
  try {
    assert.ok(await waitFor(() => env.link.syncError === "CONFLICT"));
    env.link.resyncFromZero();
    assert.ok(await waitFor(() => env.link.ready === true), "重复回放也应就绪");
    const ids = env.store.records.map((r) => r.eventId).sort((a, b) => a - b);
    assert.deepEqual(ids, [40, 41, 42, 43, 44, 45], "重复帧去重后仅新增 43/44/45");
    assert.equal(env.store.records.length, 6);
    assert.deepEqual(punchIds, [43, 44, 45], "只处理新增指纹事件的考勤");
    assert.equal(env.out.filter((m) => m.type === "attendanceChanged").length, 3);
  } finally { fake.sock.destroy(); await env.cleanup(); }
});

test("S4 空窗口：G=42 窗口空进入待新事件，产生 56 后恢复并持久到 56", async () => {
  const env = await makeEnv({ cursor: 42, tag: "s4" });
  const fake = connectFake(env.tcpPort, {
    onSync: (sock, f, after) => {
      if (after === 0) sock.write(encode(f.seq, "reply", "SYNC", ["0"])); // 窗口空
      else sock.write(encode(f.seq, "error", "SYNC", ["10"]));
    },
  });
  try {
    assert.ok(await waitFor(() => env.link.syncError === "CONFLICT"));
    env.link.resyncFromZero();
    assert.ok(await waitFor(() => env.link.recovery !== null), "空窗口应进入待取得新事件态");
    assert.equal(env.link.ready, false, "空窗口不得宣告就绪");
    // 设备产生同源新事件 56（> 原游标 42），主动推送后应恢复。
    fake.sock.write(evt(56, "UNLOCK", ["P", "1"]));
    assert.ok(await waitFor(() => env.link.ready === true), "新事件 56 落盘后应恢复就绪");
    assert.equal(env.store.getCursor(DEV), 56, "持久游标应推进到 56");
    const reloaded = await new Store(env.dir, { maxRecords: 2000 }).init();
    assert.equal(reloaded.getCursor(DEV), 56, "重启从 56 续传");
  } finally { fake.sock.destroy(); await env.cleanup(); }
});

test("S5a 尾帧仅 STATE：事件号仍推进持久游标（不因不落盘记录而偏小）", async () => {
  const env = await makeEnv({ cursor: 42, tag: "s5a" });
  const fake = connectFake(env.tcpPort, {
    onSync: (sock, f, after) => sock.write(encode(f.seq, "reply", "SYNC", ["0"])), // 无新事件直接就绪
  });
  try {
    assert.ok(await waitFor(() => env.link.ready === true), "游标对齐后应就绪");
    fake.sock.write(evt(105, "STATE", ["0"])); // 仅状态变化，不写记录
    assert.ok(await waitFor(() => env.store.getCursor(DEV) === 105, 3000), "STATE 尾帧也应推进持久游标到 105");
    assert.equal(env.store.records.length, 0, "STATE 不落记录");
  } finally { fake.sock.destroy(); await env.cleanup(); }
});

test("S5b 写失败：业务落盘失败不得提前就绪", async () => {
  const env = await makeEnv({ cursor: 42, overrideSave: true, tag: "s5b" });
  const fake = connectFake(env.tcpPort, {
    onSync: (sock, f, after) => {
      if (after === 0) {
        sock.write(encode(f.seq, "reply", "SYNC", ["3"]));
        for (const id of [50, 51, 52]) sock.write(evt(id, "UNLOCK", ["P", "1"]));
      } else sock.write(encode(f.seq, "error", "SYNC", ["10"]));
    },
  });
  try {
    assert.ok(await waitFor(() => env.link.syncError === "CONFLICT"));
    env.link.resyncFromZero();
    await sleep(1000);
    assert.equal(env.link.ready, false, "业务写失败不得就绪");
    assert.equal(env.link.syncError, "STORE", "应标记存储失败");
  } finally { fake.sock.destroy(); await env.cleanup(); }
});

test("S6 恢复鉴权：未授权/缺 confirm 均被拒，维护口令方可通过", async () => {
  const env = await makeEnv({ cursor: 42, withHub: true, tag: "s6" });
  const fake = connectFake(env.tcpPort, {
    onSync: (sock, f, after) => {
      if (after === 0) {
        sock.write(encode(f.seq, "reply", "SYNC", ["2"]));
        // 延迟回放，制造「恢复进行中」窗口以便验证重复点击被拒。
        setTimeout(() => {
          sock.write(evt(101, "UNLOCK", ["P", "1"]));
          sock.write(evt(102, "DENY", ["P", "--"]));
        }, 250);
      } else sock.write(encode(f.seq, "error", "SYNC", ["10"]));
    },
  });
  const sent = [];
  const ws = {
    readyState: 1, remote: "127.0.0.1", authed: false, sessionToken: null, session: null,
    isAlive: true, windowStart: Date.now(), windowCount: 0,
    send: (s) => sent.push(JSON.parse(s)), close: () => {},
  };
  const send = (o) => env.hub._onMessage(ws, Buffer.from(JSON.stringify(o)));
  const msgOf = (p) => sent.find(p);
  try {
    assert.ok(await waitFor(() => env.link.syncError === "CONFLICT"));
    await send({ type: "resolveConflict", confirm: true });
    assert.equal(msgOf((m) => m.type === "conflictResult" && m.code === 8)?.code, 8, "未授权恢复应 code8");
    await send({ type: "resolveConflict", confirm: false, password: MAINT });
    assert.equal(msgOf((m) => m.type === "conflictResult" && m.code === 7)?.code, 7, "缺 confirm 应 code7");
    await send({ type: "resolveConflict", confirm: true, password: MAINT });
    assert.ok(msgOf((m) => m.type === "conflictResult" && m.ok === true), "维护口令应被接受");
    // 重复点击同一冲突应被拒绝（连接代次+冲突标识校验）。
    await send({ type: "resolveConflict", confirm: true, password: MAINT });
    assert.ok(msgOf((m) => m.type === "conflictResult" && m.code === 1 && m.msg.includes("重复")), "重复提交应被拒");
    assert.ok(await waitFor(() => env.link.ready === true), "恢复后应就绪");
  } finally { fake.sock.destroy(); await env.cleanup(); }
});