// 05 整改联调测试：真实 C 事件窗口输出 → Node 适配器 → 真实 TCP 网关。
//
// 不同于手工构造 JS 事件的 sim-sync.test.js，本文件通过子进程驱动
// firmware/test/host/lock_event_window_bridge_fixture.c：该单进程内只有
// 一个 lock_event_window_t 实例，事件行是 lock_event_window_format_event()
// 的原始 JSON 输出，由 Node 直接 JSON.parse 后送入 normalizeWindowEvent /
// SimSyncDevice，经真实 DeviceLink 本机 TCP 完成 HELLO→SYNC→STAT。
// 覆盖：人员归属、4/7/10 字节 UID、指纹页 0、时间可信度、同毫秒不同编号、
// 断网期间单 C 进程继续记录、重连补传、重复回放去重、真实窗口淘汰 CONFLICT
// 与 afterId=0 重拉、单实例 source 生命周期（close 只退订不停 C 进程）。
import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import fs from "node:fs";
import path from "node:path";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { fileURLToPath } from "node:url";
import { DeviceLink } from "../src/device.js";
import {
  SimSyncDevice,
  DeviceEventDeduper,
  normalizeWindowEvent,
} from "../src/sim-sync.js";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const DEVICE_ID = "lock-01";
const T0 = 1798761600000;

function fixturePath() {
  if (process.env.LOCK_EVENT_FIXTURE) return process.env.LOCK_EVENT_FIXTURE;
  const name = process.platform === "win32"
    ? "lock_event_window_fixture.exe"
    : "lock_event_window_fixture";
  return path.join(ROOT, "firmware", "build", "native", name);
}

/* 无本地 C fixture（例如 GitHub CI 未编译该可执行）时跳过依赖子进程的用例，避免误报失败；
 * 本地执行 tools/run-lock_event_window_c.sh 生成 fixture 后会全量运行。 */
const fixtureReady = fs.existsSync(fixturePath());

/** 在同一 C 模拟器进程实例上提供 syncSnapshot/stat/subscribe 的 Node 侧桥。 */
class CWindowProcess {
  constructor(exe = fixturePath()) {
    if (!fs.existsSync(exe)) {
      throw new Error(`C fixture missing: ${exe} (run tools/run-lock_event_window_c.sh or set LOCK_EVENT_FIXTURE)`);
    }
    this.exe = exe;
    this.proc = spawn(exe, [], { stdio: ["pipe", "pipe", "pipe"], windowsHide: true });
    this.buf = "";
    this.lines = [];
    this.waiters = [];
    this.listeners = new Set();
    this.stderr = "";
    this.exit = null;
    this.proc.stdout.setEncoding("utf8");
    this.proc.stderr.setEncoding("utf8");
    this.proc.stdout.on("data", (chunk) => this._onData(chunk));
    this.proc.stderr.on("data", (chunk) => { this.stderr += chunk; });
    this.proc.on("exit", (code, signal) => {
      this.exit = { code, signal };
      for (const w of this.waiters.splice(0)) {
        w.reject(new Error(`C fixture exited (${code}/${signal}): ${this.stderr}`));
      }
    });
  }

  get pid() { return this.proc.pid; }
  get alive() { return this.exit === null; }
  get listenerCount() { return this.listeners.size; }

  _onData(chunk) {
    this.buf += chunk;
    for (;;) {
      const idx = this.buf.indexOf("\n");
      if (idx < 0) break;
      let line = this.buf.slice(0, idx);
      this.buf = this.buf.slice(idx + 1);
      if (line.endsWith("\r")) line = line.slice(0, -1);
      if (!line) continue;
      if (this.waiters.length) this.waiters.shift().resolve(line);
      else this.lines.push(line);
    }
  }

  _nextLine(timeoutMs = 3000) {
    if (this.lines.length) return Promise.resolve(this.lines.shift());
    return new Promise((resolve, reject) => {
      const waiter = {
        resolve: (line) => { clearTimeout(timer); resolve(line); },
        reject: (err) => { clearTimeout(timer); reject(err); },
      };
      const timer = setTimeout(() => {
        const i = this.waiters.indexOf(waiter);
        if (i >= 0) this.waiters.splice(i, 1);
        reject(new Error(`C fixture response timeout; stderr=${this.stderr}`));
      }, timeoutMs);
      this.waiters.push(waiter);
    });
  }

  async _cmd(text) {
    if (!this.alive) throw new Error(`C fixture not running: ${this.stderr}`);
    this.proc.stdin.write(`${text}\n`);
    const line = await this._nextLine();
    if (!line.startsWith("#C ")) throw new Error(`unexpected C control line: ${line}`);
    return JSON.parse(line.slice(3));
  }

  async syncSnapshot(afterId) {
    const ctl = await this._cmd(`SYNC ${afterId}`);
    if (ctl.code === 0) {
      const events = [];
      for (let i = 0; i < ctl.count; i++) {
        // 原始 C format_event 行直接交给 Node 解析，不做字段补齐。
        const event = JSON.parse(await this._nextLine());
        // 每条都必须能通过严格校验；否则测试立即失败。
        normalizeWindowEvent(event);
        events.push(event);
      }
      return { code: 0, count: events.length, events };
    }
    if (ctl.code === 10) {
      return { code: 10, count: 0, events: [], gap: { from: ctl.gapFrom, to: ctl.gapTo } };
    }
    return { code: ctl.code, count: 0, events: [] };
  }

  async stat() {
    const ctl = await this._cmd("STAT");
    return { state: ctl.state, cards: ctl.cards, fps: ctl.fps };
  }

  subscribe(listener) {
    this.listeners.add(listener);
    return () => this.listeners.delete(listener);
  }

  /** 向同一 C 进程发 RECORD/RECORD_UID；真实 C 行转给当前订阅者。 */
  async recordRaw(command) {
    const ctl = await this._cmd(command);
    if (!ctl.ok || !ctl.id) return { ok: false, id: 0, raw: null };
    const raw = JSON.parse(await this._nextLine());
    for (const listener of [...this.listeners]) listener(raw);
    return { ok: true, id: ctl.id, raw };
  }

  async dispose() {
    if (this.exit) return;
    try { this.proc.stdin.write("QUIT\n"); } catch { /* 已退出 */ }
    await new Promise((resolve) => {
      const timer = setTimeout(() => {
        try { this.proc.kill(); } catch { /* 已退出 */ }
        resolve();
      }, 1000);
      this.proc.once("exit", () => { clearTimeout(timer); resolve(); });
    });
  }
}

async function waitFor(fn, label = "condition", timeout = 5000) {
  const start = Date.now();
  while (!fn()) {
    if (Date.now() - start > timeout) throw new Error(`timeout waiting for ${label}`);
    await new Promise((r) => setTimeout(r, 5));
  }
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function startGateway(cursor = 0) {
  const link = new DeviceLink({
    mock: true,
    tcpPort: 0,
    host: "127.0.0.1",
    deviceId: DEVICE_ID,
    cursor,
    pingMs: 60000,
    deviceSilenceMs: 120000,
    timeSyncMs: 3600000,
    cmdTimeoutMs: 1500,
    cmdRetries: 0,
    syncTimeoutMs: 5000,
    sessionMs: 300000,
  });
  await link.start();
  const port = link.server.address().port;
  const events = [];
  const gw = { link, port, events, statArgs: null };
  link.on("event", (frame) => {
    events.push({
      id: frame.seq,
      kind: frame.kind,
      cmd: frame.cmd,
      args: frame.args,
      ts: frame.ts,
      payload: frame.payload,
    });
  });
  link.on("stat", (args) => { gw.statArgs = args.map(Number); });
  return gw;
}

async function connectDevice(port, source) {
  const socket = net.createConnection({ host: "127.0.0.1", port });
  await once(socket, "connect");
  const logs = [];
  const dev = new SimSyncDevice({
    socket,
    deviceId: DEVICE_ID,
    firmware: "0.3.7-demo",
    source,
    onLog: (level, msg) => logs.push({ level, msg }),
  });
  dev.start();
  await waitFor(() => dev.helloDone, "HELLO reply");
  return { socket, dev, logs };
}

test("C-B1 真实 C 输出经 TCP 补传：人员/UID 4-7-10 字节/指纹页 0/时间可信全部保真", { skip: fixtureReady ? false : "C fixture not built; run tools/run-lock_event_window_c.sh" }, async () => {
  const c = new CWindowProcess();
  let gw = await startGateway(0);
  let dev;
  const offlineRaw = [];
  try {
    const first = await connectDevice(gw.port, c);
    dev = first.dev;
    await waitFor(() => gw.link.ready, "initial ready");
    assert.deepEqual(gw.statArgs, [0, 12, 3]);
    assert.equal(c.listenerCount, 1, "单一 C 实例只挂一个订阅");

    // 在线记录一条 4 字节卡（真实 C 窗口 → 原始 JSON → Node → TCP）。
    const online = await c.recordRaw(`RECORD_UID ${T0} 42 01020304 ok 1`);
    assert.equal(online.ok, true);
    assert.equal(online.id, 1);
    assert.equal(online.raw.personId, 42);
    assert.equal(online.raw.uid, "01020304");
    await waitFor(() => gw.events.length === 1, "online C event");
    assert.equal(gw.events[0].cmd, "UNLOCK");
    assert.equal(gw.events[0].args.join(","), "R,01020304,42");
    assert.deepEqual(gw.events[0].payload, { method: "R", uid: "01020304", userId: 42 });
    assert.equal(gw.events[0].ts, T0);
    assert.equal(gw.link.lastEvent, 1);

    // 断开模拟设备 TCP：同一 C 进程与本地认证继续，窗口继续记录。
    dev.close();
    await waitFor(() => !gw.link.online, "gateway sees disconnect");
    assert.equal(c.alive, true, "断开 TCP 不得停止 C 模拟器进程");
    assert.equal(c.listenerCount, 0, "close 只退订当前连接");
    assert.equal(gw.link.lastEvent, 1);

    const cmds = [
      `RECORD_UID ${T0 + 1} 42 01020304050607 ok 1`,
      `RECORD_UID ${T0 + 2} 0 0102030405060708090A ok 1`,
      `RECORD ${T0 + 3} F 42 0 ok 1`,
      `RECORD ${T0 + 4} P 0 0 deny 1`,
      `RECORD ${T0 + 5} P 42 0 ok 0`,
      `RECORD ${T0 + 6} P 42 0 deny 0`,
    ];
    for (const cmd of cmds) {
      const res = await c.recordRaw(cmd);
      assert.equal(res.ok, true, cmd);
      offlineRaw.push(res.raw);
    }
    assert.deepEqual(offlineRaw.map((e) => e.id), [2, 3, 4, 5, 6, 7]);
    assert.deepEqual(offlineRaw.map((e) => e.occurredMs),
      [T0 + 1, T0 + 2, T0 + 3, T0 + 4, T0 + 5, T0 + 6]);
    assert.equal(offlineRaw[0].uid, "01020304050607");
    assert.equal(offlineRaw[1].uid, "0102030405060708090A");
    assert.equal(offlineRaw[2].credentialRef, 0, "指纹页 0 必须显式保留");
    assert.equal(offlineRaw[4].timeTrusted, 0);

    await sleep(60);
    assert.equal(gw.events.length, 1, "断网期间网页侧不提前出现结果");
    assert.equal(gw.link.lastEvent, 1);

    // 重连：新建 SimSyncDevice 复用同一个 C 进程 source，HELLO→SYNC(afterId=1)→STAT。
    const second = await connectDevice(gw.port, c);
    dev = second.dev;
    await waitFor(() => gw.link.ready, "ready after reconnect");
    assert.equal(c.listenerCount, 1);
    assert.deepEqual(gw.events.map((e) => e.id), [1, 2, 3, 4, 5, 6, 7]);

    const replay = gw.events.slice(1);
    assert.equal(replay[0].cmd, "UNLOCK");
    assert.deepEqual(replay[0].payload, { method: "R", uid: "01020304050607", userId: 42 });
    assert.equal(replay[0].ts, T0 + 1);
    // 未绑定人员：协议成功事件省略 userId（不伪造绑定）。
    assert.deepEqual(replay[1].payload, { method: "R", uid: "0102030405060708090A" });
    assert.equal(replay[1].args.join(","), "R,0102030405060708090A");
    assert.equal(replay[1].ts, T0 + 2);
    assert.equal(replay[2].cmd, "UNLOCK");
    assert.deepEqual(replay[2].payload, { method: "F", page: 0, userId: 42 });
    assert.equal(replay[2].args.join(","), "F,0,42");
    assert.equal(replay[2].ts, T0 + 3);
    assert.equal(replay[3].cmd, "DENY");
    assert.equal(replay[3].args.join(","), "P,--", "DENY 不得携带任何输入值");
    assert.equal(replay[3].payload.userId, null);
    assert.equal(replay[3].ts, T0 + 4);
    assert.equal(replay[4].cmd, "UNLOCK");
    assert.deepEqual(replay[4].payload, { method: "P", userId: 42 });
    assert.equal(replay[4].ts, 0, "时间不可信必须发 ts=0，不能补造可信时间");
    assert.equal(replay[5].cmd, "DENY");
    assert.equal(replay[5].ts, 0);
    assert.equal(replay.filter((e) => e.cmd === "UNLOCK").length, 4);
    assert.equal(replay.filter((e) => e.cmd === "DENY").length, 2);

    assert.equal(dev.stats.snapshotEventsSent, 6);
    assert.equal(dev.stats.conflicts, 0);
    assert.equal(dev.stats.statReplies, 1);
    assert.deepEqual(gw.statArgs, [0, 12, 3]);
    assert.equal(gw.link.syncError, null);
  } finally {
    dev?.close();
    gw.link.stop();
    await c.dispose();
  }
});

test("C-B2 真实 C 同毫秒不同编号均保留；重复回放同一批按设备+事件号去重", { skip: fixtureReady ? false : "C fixture not built; run tools/run-lock_event_window_c.sh" }, async () => {
  const c = new CWindowProcess();
  const gw1 = await startGateway(0);
  const gw2 = await startGateway(0);
  let dev;
  try {
    const a = await c.recordRaw(`RECORD ${T0} P 42 0 ok 1`);
    const b = await c.recordRaw(`RECORD ${T0} P 0 0 deny 1`);
    assert.deepEqual([a.id, b.id], [1, 2]);
    assert.equal(a.raw.occurredMs, b.raw.occurredMs);
    assert.equal(a.raw.kind, "UNLOCK");
    assert.equal(b.raw.kind, "DENY");

    const deduper = new DeviceEventDeduper();
    ({ dev } = await connectDevice(gw1.port, c));
    await waitFor(() => gw1.link.ready, "gw1 ready");
    assert.deepEqual(gw1.events.map((e) => e.id), [1, 2]);
    assert.equal(gw1.events[0].ts, T0);
    assert.equal(gw1.events[1].ts, T0);
    for (const e of gw1.events) assert.equal(deduper.accept(DEVICE_ID, e.id), true);
    assert.equal(deduper.size, 2);
    dev.close();
    dev = null;
    await waitFor(() => !gw1.link.online, "gw1 offline");
    gw1.link.stop();

    // 第二个网关游标仍为 0：同一 C 窗口重复回放同一批。
    ({ dev } = await connectDevice(gw2.port, c));
    await waitFor(() => gw2.link.ready, "gw2 ready");
    assert.deepEqual(gw2.events.map((e) => e.id), [1, 2]);
    let duplicates = 0;
    for (const e of gw2.events) if (!deduper.accept(DEVICE_ID, e.id)) duplicates++;
    assert.equal(duplicates, 2, "重复回放不新增记录/考勤");
    assert.equal(deduper.size, 2);
    // 同毫秒不同事件号仍被接收端视为两条独立事件。
    assert.equal(deduper.has(DEVICE_ID, 1), true);
    assert.equal(deduper.has(DEVICE_ID, 2), true);
  } finally {
    dev?.close();
    gw1.link.stop();
    gw2.link.stop();
    await c.dispose();
  }
});

test("C-B3 真实 C 窗口淘汰后 CONFLICT 记录缺口，ready 撤销；afterId=0 重拉保留 64 条", { skip: fixtureReady ? false : "C fixture not built; run tools/run-lock_event_window_c.sh" }, async () => {
  const c = new CWindowProcess();
  let gw1;
  let gw2;
  let dev;
  try {
    const filled = await c._cmd("FILL 70");
    assert.equal(filled.ok, 1);
    assert.equal(filled.last, 70);
    assert.equal(filled.retained, 64);

    // 游标 2 早于已淘汰事件 1..6：C sync_plan 返回 CONFLICT(10) + 缺口 3..6。
    gw1 = await startGateway(2);
    const first = await connectDevice(gw1.port, c);
    dev = first.dev;
    await waitFor(() => dev.stats.conflicts === 1, "device reports conflict");
    await sleep(50);
    assert.equal(dev.ready, false);
    assert.equal(dev.syncAccepted, false);
    assert.equal(gw1.link.ready, false);
    assert.equal(gw1.link.syncError, "CONFLICT");
    assert.equal(gw1.events.length, 0, "CONFLICT 不发送任何事件");
    assert.deepEqual(dev.lastConflict, { afterId: 2, from: 3, to: 6 });
    assert.ok(first.logs.some((l) => l.msg.includes("CONFLICT afterId=2 gap=3..6")));
    dev.close();
    dev = null;
    await waitFor(() => !gw1.link.online, "gw1 offline");
    gw1.link.stop();

    // 人工确认后 afterId=0 重拉：返回 C 当前保留的 7..70 共 64 条。
    gw2 = await startGateway(0);
    const second = await connectDevice(gw2.port, c);
    dev = second.dev;
    await waitFor(() => gw2.link.ready, "ready after real C afterId=0", 10000);
    assert.equal(gw2.events.length, 64);
    assert.deepEqual(gw2.events.map((e) => e.id),
      Array.from({ length: 64 }, (_, i) => i + 7));
    assert.equal(dev.stats.snapshotEventsSent, 64);
    assert.equal(dev.stats.conflicts, 0);
    assert.equal(gw2.link.syncError, null);
    assert.ok(gw2.events.every((e) => e.cmd === "DENY"), "FILL 事件全部为真实 C DENY");
    assert.ok(gw2.events.every((e) => e.payload.method === "P" && e.payload.userId === null));
    assert.equal(gw2.events[0].ts, 1700000000000 + 6, "补传保留 C 原始发生时间");
  } finally {
    dev?.close();
    gw1?.link.stop();
    gw2?.link.stop();
    await c.dispose();
  }
});
