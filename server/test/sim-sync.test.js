// 05 离线事件补传协议适配测试：D1~D4（docs/27 §6）。
//
// 先用虚构事件源独立验证 Node 侧 SYNC 传输，再通过真实 DeviceLink（docs/04
// 本机 mock TCP）完成 HELLO→SYNC→STAT 与断线重连；不启动固件进程，不修改
// server/index.js 或共享协议文件。真实 C 事件窗口由
// firmware/src/app/lock_event_window.c 单独以主机 gcc 验证。
import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import { once, EventEmitter } from "node:events";
import { DeviceLink } from "../src/device.js";
import { decode } from "../src/frame.js";
import {
  SimSyncDevice,
  DeviceEventDeduper,
  normalizeWindowEvent,
  windowEventToWire,
  encodeWindowEvent,
  EVENT_ID_MAX,
  EVENT_TIME_MAX,
} from "../src/sim-sync.js";

const DEVICE_ID = "lock-01";
const T0 = 1798761600000;

/** 虚构 C 事件窗口：仅测试用，接口与真实 C 窗口/06B 进程桥约定一致。 */
class FictionalWindowSource {
  constructor(capacity = 8) {
    this.capacity = capacity;
    this.events = [];
    this.nextId = 1;
    this.evictedThrough = 0;
    this.listeners = new Set();
    this.gapCount = 0;
    this.lastGap = null;
    this.state = { state: 0, cards: 12, fps: 3 };
  }

  record(input) {
    const id = input.id ?? this.nextId;
    this.nextId = Math.max(this.nextId, id + 1);
    const kind = input.kind ?? (input.method === undefined ? "STATE"
      : (input.result === "deny" ? "DENY" : "UNLOCK"));
    const ev = { ...input, id, kind };
    this.events.push(ev);
    if (this.events.length > this.capacity) {
      const old = this.events.shift();
      this.evictedThrough = Math.max(this.evictedThrough, old.id);
    }
    for (const fn of this.listeners) fn({ ...ev });
    return ev;
  }

  syncSnapshot(afterId) {
    if (afterId !== 0 && this.evictedThrough !== 0 && afterId < this.evictedThrough) {
      this.gapCount++;
      this.lastGap = { from: afterId + 1, to: this.evictedThrough };
      return { code: 10, count: 0, events: [], gap: { ...this.lastGap } };
    }
    const retained = afterId === 0
      ? this.events.slice()
      : this.events.filter((e) => e.id > afterId);
    return {
      code: 0,
      count: retained.length,
      events: retained.map((e) => ({ ...e })),
    };
  }

  stat() { return { ...this.state }; }

  subscribe(fn) {
    this.listeners.add(fn);
    return () => this.listeners.delete(fn);
  }
}

async function waitFor(fn, label = "condition", timeout = 3000) {
  const start = Date.now();
  while (!fn()) {
    if (Date.now() - start > timeout) throw new Error(`timeout waiting for ${label}`);
    await new Promise((r) => setTimeout(r, 5));
  }
}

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
    syncTimeoutMs: 3000,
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

async function connectDevice(port, source, extra = {}) {
  const socket = net.createConnection({ host: "127.0.0.1", port });
  await once(socket, "connect");
  const logs = [];
  const dev = new SimSyncDevice({
    socket,
    deviceId: DEVICE_ID,
    firmware: "0.3.7-demo",
    source,
    onLog: (level, msg) => logs.push({ level, msg }),
    ...extra,
  });
  dev.start();
  await waitFor(() => dev.helloDone, "HELLO reply");
  return { socket, dev, logs };
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

test("D1 断网本地继续记录，恢复后补传两次成功一次拒绝，STATE 不算开锁", async () => {
  const source = new FictionalWindowSource(8);
  let gw = await startGateway(0);
  let dev;
  try {
    ({ dev } = await connectDevice(gw.port, source));
    await waitFor(() => gw.link.ready, "initial ready");
    assert.deepEqual(gw.statArgs, [0, 12, 3]);

    // 在线记录游标：一条密码开锁成功。
    source.record({ occurredMs: T0, method: "P", personId: 100, result: "ok", timeTrusted: true });
    await waitFor(() => gw.events.length === 1, "online event");
    assert.equal(gw.events[0].id, 1);
    assert.equal(gw.link.lastEvent, 1);
    const cursorOnline = gw.link.lastEvent;

    // 断开模拟设备 TCP：C 进程/本地时钟继续，source 照常产生离线事件。
    dev.close();
    await waitFor(() => !gw.link.online, "gateway sees disconnect");
    assert.equal(gw.link.lastEvent, cursorOnline);
    assert.equal(gw.link.adminSessionAt, 0);

    const offline = [
      { occurredMs: T0 + 1000, method: "R", credentialRef: 0x936A6516, personId: 101, result: "ok", timeTrusted: true },
      { occurredMs: T0 + 1100, method: "P", personId: 0, result: "deny", timeTrusted: true },
      { occurredMs: T0 + 1200, method: "P", personId: 100, result: "ok", timeTrusted: true },
      { occurredMs: T0 + 1300, kind: "STATE", state: 0, timeTrusted: true },
    ];
    for (const ev of offline) source.record(ev);

    // 网页/网关在断网期间不提前看到结果。
    await sleep(60);
    assert.equal(gw.events.length, 1);
    assert.equal(gw.link.lastEvent, cursorOnline);

    // 断线重连：重新 HELLO、SYNC afterId=游标、STAT。
    const second = await connectDevice(gw.port, source);
    dev = second.dev;
    await waitFor(() => gw.link.ready, "ready after reconnect");

    assert.deepEqual(gw.events.map((e) => e.id), [1, 2, 3, 4, 5]);
    const replays = gw.events.slice(1);
    assert.deepEqual(replays, [
      { id: 2, kind: "event", cmd: "UNLOCK", args: ["R", "936A6516", "101"], ts: T0 + 1000, payload: { method: "R", uid: "936A6516", userId: 101 } },
      { id: 3, kind: "event", cmd: "DENY", args: ["P", "--"], ts: T0 + 1100, payload: { method: "P", userId: null } },
      { id: 4, kind: "event", cmd: "UNLOCK", args: ["P", "100"], ts: T0 + 1200, payload: { method: "P", userId: 100 } },
      { id: 5, kind: "event", cmd: "STATE", args: ["0"], ts: T0 + 1300, payload: { state: 0 } },
    ]);
    const unlocks = replays.filter((e) => e.cmd === "UNLOCK");
    const denies = replays.filter((e) => e.cmd === "DENY");
    assert.equal(unlocks.length, 2);
    assert.equal(denies.length, 1);
    assert.equal(replays.filter((e) => e.cmd === "STATE").length, 1, "STATE 不是开锁");
    assert.equal(second.dev.stats.snapshotEventsSent, 4);
    assert.equal(second.dev.stats.conflicts, 0);
    assert.equal(second.dev.stats.hellos, 1);
    assert.equal(second.dev.stats.statReplies, 1);
    assert.deepEqual(gw.statArgs, [0, 12, 3]);
    assert.equal(gw.link.syncError, null);
  } finally {
    dev?.close();
    gw.link.stop();
  }
});

test("D2 重复回放同一批按设备+事件号去重，同毫秒不同编号均保留", async () => {
  const source = new FictionalWindowSource(8);
  source.record({ occurredMs: T0, method: "P", personId: 100, result: "ok", timeTrusted: true });
  source.record({ occurredMs: T0 + 1, method: "F", credentialRef: 3, personId: 101, result: "ok", timeTrusted: true });
  source.record({ occurredMs: T0 + 2, method: "P", personId: 0, result: "deny", timeTrusted: true });

  const deduper = new DeviceEventDeduper();
  let gw1 = await startGateway(0);
  let gw2 = await startGateway(0);
  let dev;
  try {
    // 第一次连接：游标 0 拉取全部 3 条。
    ({ dev } = await connectDevice(gw1.port, source));
    await waitFor(() => gw1.link.ready, "gw1 ready");
    assert.deepEqual(gw1.events.map((e) => e.id), [1, 2, 3]);
    let accepted = 0;
    for (const e of gw1.events) if (deduper.accept(DEVICE_ID, e.id)) accepted++;
    assert.equal(accepted, 3);
    dev.close();
    await waitFor(() => !gw1.link.online, "gw1 offline");
    gw1.link.stop();

    // 新网关（模拟游标为 0 / 人工重拉）重复回放同一批：接收端按设备+事件号去重。
    ({ dev } = await connectDevice(gw2.port, source));
    await waitFor(() => gw2.link.ready, "gw2 ready");
    assert.deepEqual(gw2.events.map((e) => e.id), [1, 2, 3], "设备重发同一批快照");
    assert.equal(dev.stats.snapshotEventsSent, 3);
    let duplicates = 0;
    for (const e of gw2.events) if (!deduper.accept(DEVICE_ID, e.id)) duplicates++;
    assert.equal(duplicates, 3, "重复回放不新增记录");
    assert.equal(deduper.size, 3);

    // 插入同毫秒不同事件号的两条事件：必须都保留（禁止按时刻去重）。
    const sameMs = T0 + 500;
    source.record({ occurredMs: sameMs, method: "P", personId: 100, result: "ok", timeTrusted: true });
    source.record({ occurredMs: sameMs, method: "P", personId: 0, result: "deny", timeTrusted: true });
    await waitFor(() => gw2.events.length === 5, "same-ms events delivered");
    const pair = gw2.events.slice(3);
    assert.deepEqual(pair.map((e) => e.id), [4, 5]);
    assert.equal(pair[0].ts, sameMs);
    assert.equal(pair[1].ts, sameMs);
    assert.notEqual(pair[0].id, pair[1].id);
    for (const e of pair) assert.equal(deduper.accept(DEVICE_ID, e.id), true);
    assert.equal(deduper.size, 5);

    // 同号再次喂给接收端：重复不增加；同毫秒不同号不受影响。
    assert.equal(deduper.accept(DEVICE_ID, 4), false);
    assert.equal(deduper.accept(DEVICE_ID, 5), false);
    assert.equal(deduper.accept("lock-02", 4), true, "去重键包含设备身份");
    assert.equal(deduper.size, 6);
  } finally {
    dev?.close();
    gw1.link.stop();
    gw2.link.stop();
  }
});

test("D3 回放期间新增事件：旧快照先到，新增随后到，STAT 为最终状态", async () => {
  const source = new FictionalWindowSource(8);
  source.record({ occurredMs: T0, method: "P", personId: 100, result: "ok", timeTrusted: true });
  source.record({ occurredMs: T0 + 10, method: "F", credentialRef: 3, personId: 101, result: "ok", timeTrusted: true });
  source.state = { state: 4, cards: 12, fps: 3 };

  let injected = false;
  const order = [];
  let gw = await startGateway(0);
  let dev;
  try {
    const conn = await connectDevice(gw.port, source, {
      afterEventSent(ev) {
        order.push(ev.id);
        if (!injected && ev.id === 1) {
          injected = true;
          // 回放第一条旧快照期间产生新事件，此时尚未发完旧快照。
          source.record({ occurredMs: T0 + 20, method: "P", personId: 102, result: "ok", timeTrusted: true });
          source.state = { state: 0, cards: 12, fps: 3 }; // 模拟已到时回锁后的最终状态
        }
      },
    });
    dev = conn.dev;
    await waitFor(() => gw.link.ready, "ready after replay");
    assert.equal(injected, true);

    // 设备侧发送顺序：快照 1、2，随后才是回放期间新增的 3。
    assert.deepEqual(order, [1, 2, 3]);
    assert.deepEqual(gw.events.map((e) => e.id), [1, 2, 3]);
    assert.equal(dev.stats.snapshotEventsSent, 2);
    assert.equal(dev.stats.liveEventsSent, 1);
    assert.equal(dev.stats.lastSyncCount, 2, "SYNC 应答 count 只计快照时点旧事件");
    assert.equal(gw.events[2].cmd, "UNLOCK");

    // STAT 显示最终状态（由 C 快照提供，不是回放时点旧值）。
    assert.deepEqual(gw.statArgs, [0, 12, 3]);
    assert.equal(gw.link.ready, true);
  } finally {
    dev?.close();
    gw.link.stop();
  }
});

test("D4 游标早于已淘汰事件返回 CONFLICT 并记录缺口，人工确认后 afterId=0 拉取保留窗口", async () => {
  const source = new FictionalWindowSource(4);
  for (let i = 1; i <= 6; i++) {
    source.record({
      occurredMs: T0 + i,
      method: i % 2 ? "P" : "R",
      ...(i % 2 ? { personId: 100 + i } : { credentialRef: 0x11112222 + i, personId: 100 + i }),
      result: "ok",
      timeTrusted: true,
    });
  }
  assert.equal(source.evictedThrough, 2);
  assert.deepEqual(source.events.map((e) => e.id), [3, 4, 5, 6]);

  let gw1 = await startGateway(1); // 游标 1 早于已淘汰事件 2
  let gw2 = await startGateway(0); // 人工确认后从 0 重拉
  let dev1;
  let dev2;
  try {
    const first = await connectDevice(gw1.port, source);
    dev1 = first.dev;
    await waitFor(() => dev1.stats.conflicts === 1, "device reports conflict");
    await sleep(40);
    assert.equal(gw1.link.ready, false);
    assert.equal(gw1.link.syncError, "CONFLICT");
    assert.equal(gw1.events.length, 0, "CONFLICT 不发送任何事件");
    assert.deepEqual(dev1.lastConflict, { afterId: 1, from: 2, to: 2 });
    assert.equal(source.gapCount, 1);
    assert.deepEqual(source.lastGap, { from: 2, to: 2 });
    assert.ok(first.logs.some((l) => l.msg.includes("CONFLICT afterId=1 gap=2..2")));
    dev1.close();
    await waitFor(() => !gw1.link.online, "gw1 offline");
    gw1.link.stop();

    const second = await connectDevice(gw2.port, source);
    dev2 = second.dev;
    await waitFor(() => gw2.link.ready, "ready after afterId=0 re-pull");
    assert.deepEqual(gw2.events.map((e) => e.id), [3, 4, 5, 6]);
    assert.equal(dev2.stats.snapshotEventsSent, 4);
    assert.equal(dev2.stats.conflicts, 0);
    assert.equal(source.gapCount, 1, "缺口记录保留供审计");
    assert.equal(gw2.link.syncError, null);
  } finally {
    dev1?.close();
    dev2?.close();
    gw1.link.stop();
    gw2.link.stop();
  }
});

test("远程开锁门禁：未就绪/无有效期/已过期均拒绝，且不生成认证事件；断线不携带旧命令", async () => {
  const source = new FictionalWindowSource(8);
  let gw = await startGateway(0);
  let dev;
  let cold;
  try {
    // 仅建立连接、未开始 HELLO/握手：未就绪必须拒绝。
    const coldSocket = net.createConnection({ host: "127.0.0.1", port: gw.port });
    await once(coldSocket, "connect");
    cold = new SimSyncDevice({ socket: coldSocket, deviceId: DEVICE_ID, source });
    assert.deepEqual(cold.gateRemoteUnlock(2000, 1500),
      { ok: false, code: 1, reason: "NOT_READY" });
    cold.close();
    cold = null;
    await waitFor(() => !gw.link.online, "cold socket closed");

    ({ dev } = await connectDevice(gw.port, source));
    await waitFor(() => gw.link.ready, "ready");
    const before = gw.events.length;
    assert.deepEqual(dev.gateRemoteUnlock(undefined, 1500),
      { ok: false, code: 7, reason: "NO_EXPIRY" });
    assert.deepEqual(dev.gateRemoteUnlock(1000, 1001),
      { ok: false, code: 9, reason: "EXPIRED" });
    assert.deepEqual(dev.gateRemoteUnlock(2000, 1500),
      { ok: true, code: 0, reason: "ALLOW_DELEGATE_TO_C_AUTH" });
    await sleep(30);
    assert.equal(gw.events.length, before, "门禁不自行生成认证结果");
    assert.equal(source.events.length, 0);

    // 断线后旧连接门禁立即失效，不携带任何待执行命令。
    dev.close();
    assert.deepEqual(dev.gateRemoteUnlock(9999999999999, 1),
      { ok: false, code: 6, reason: "DISCONNECTED" });
    await sleep(20);
    assert.equal(gw.events.length, before);
  } finally {
    cold?.close();
    dev?.close();
    gw.link.stop();
  }
});

test("事件映射与校验：未绑定人员省略/--，不可信时间发送 ts=0，非法事件不编码", () => {
  const okP = normalizeWindowEvent({
    id: 9, occurredMs: T0, method: "P", personId: 100, result: "ok", timeTrusted: true,
  });
  const wireP = encodeWindowEvent(okP);
  assert.ok(wireP.startsWith('\x1e{"v":6,"id":9,"kind":"event","op":"UNLOCK","payload":{"method":"P","userId":100},"ts":'));
  const deny = normalizeWindowEvent({
    id: 10, occurredMs: T0, method: "P", personId: 0, result: "deny", timeTrusted: false,
  });
  assert.equal(deny.kind, "DENY");
  const wireDeny = encodeWindowEvent(deny);
  assert.ok(wireDeny.includes('"op":"DENY","payload":{"method":"P","userId":null},"ts":0'));
  assert.throws(() => normalizeWindowEvent({ id: 0, occurredMs: T0, method: "P", result: "ok" }));
  assert.throws(() => normalizeWindowEvent({ id: 1, occurredMs: T0, method: "R", result: "ok" }));
  assert.throws(() => normalizeWindowEvent({ id: 1, occurredMs: T0, method: "P", result: "ok", kind: "DENY" }));
  assert.throws(() => DeviceEventDeduper.key("", 1));
});


function makeFakeDevice(source, deviceId = DEVICE_ID) {
  const writes = [];
  const socket = new EventEmitter();
  socket.destroyed = false;
  socket.write = (raw) => {
    writes.push(decode(String(raw).slice(1, -1)));
    return true;
  };
  socket.destroy = () => { socket.destroyed = true; };
  const logs = [];
  const dev = new SimSyncDevice({
    socket, deviceId, firmware: "0.3.7-demo", source,
    onLog: (level, msg) => logs.push({ level, msg }),
  });
  dev.helloDone = true; // 直接测试 SYNC/STAT 状态机，跳过 HELLO 帧往返
  return { dev, writes, logs };
}

function makeWindowSource(initial = []) {
  let events = initial.map((e) => ({ ...e }));
  let mode = "normal";
  let conflictGap = { from: 1, to: 2 };
  const listeners = new Set();
  return {
    get events() { return events; },
    setMode(next, gap) { mode = next; if (gap) conflictGap = gap; },
    add(raw) { events.push(raw); for (const fn of listeners) fn({ ...raw }); },
    setAll(list) { events = list.map((e) => ({ ...e })); },
    syncSnapshot(afterId) {
      if (mode === "conflict") {
        return { code: 10, count: 0, events: [], gap: { ...conflictGap } };
      }
      const list = afterId === 0 ? events.slice() : events.filter((e) => e.id > afterId);
      return { code: 0, count: list.length, events: list.map((e) => ({ ...e })) };
    },
    stat() { return { state: 0, cards: 12, fps: 3 }; },
    subscribe(fn) { listeners.add(fn); return () => listeners.delete(fn); },
  };
}

const P_OK_1 = { id: 1, occurredMs: T0, kind: "UNLOCK", method: "P", result: "ok", personId: 42, timeTrusted: true };
const F_PAGE_3 = { id: 2, occurredMs: T0 + 5, kind: "UNLOCK", method: "F", result: "ok", personId: 43, timeTrusted: true, credentialRef: 3 };
const R_UID_7 = { id: 3, occurredMs: T0 + 9, kind: "UNLOCK", method: "R", result: "ok", personId: 44, timeTrusted: true, uid: "01020304050607" };
const R_UID_10 = { id: 4, occurredMs: T0 + 10, kind: "UNLOCK", method: "R", result: "ok", personId: 0, timeTrusted: true, uid: "112233445566778899AA" };

test("严格事件校验：缺 kind/result、非法 timeTrusted、缺页号、非法 UID 一律拒绝，不生成成功事件", () => {
  const base = {
    id: 9, occurredMs: T0, kind: "UNLOCK", method: "P", result: "ok", personId: 42, timeTrusted: true,
  };
  const ok = normalizeWindowEvent(base);
  assert.equal(ok.personId, 42);
  assert.equal(ok.kind, "UNLOCK");
  assert.equal(ok.result, "ok");
  assert.equal(ok.timeTrusted, true);
  assert.equal(normalizeWindowEvent({ ...base, timeTrusted: 1 }).timeTrusted, true);
  assert.equal(normalizeWindowEvent({ ...base, timeTrusted: 0 }).timeTrusted, false);
  const noKindResult = { ...base };
  delete noKindResult.kind; delete noKindResult.result;
  assert.throws(() => normalizeWindowEvent(noKindResult), /missing kind\/result/);
  assert.throws(() => normalizeWindowEvent({ ...base, kind: undefined, result: undefined }), /missing kind\/result/);
  delete base.kind; delete base.result;
  assert.equal(normalizeWindowEvent({ ...base, result: "ok" }).kind, "UNLOCK");
  assert.equal(normalizeWindowEvent({ ...base, result: "deny" }).kind, "DENY");
  assert.equal(normalizeWindowEvent({ ...base, kind: "UNLOCK" }).result, "ok");
  assert.equal(normalizeWindowEvent({ ...base, kind: "DENY" }).result, "deny");

  const authBase = { ...base, kind: "UNLOCK", result: "ok" };
  // 仅有 id/method 或字段类型错误，一律拒绝。
  assert.throws(() => normalizeWindowEvent({ id: 4, method: "P" }));
  assert.throws(() => normalizeWindowEvent({ id: 5, method: "P", result: "ok", occurredMs: 200, timeTrusted: "false" }), /timeTrusted/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, timeTrusted: 2 }), /timeTrusted/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, timeTrusted: null }), /timeTrusted/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, occurredMs: "200" }));
  assert.throws(() => normalizeWindowEvent({ ...authBase, occurredMs: undefined }), /occurredMs/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, result: "true" }), /result/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, result: 1 }), /result/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, result: "ok", kind: "DENY" }), /mismatch/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, kind: undefined, result: undefined }), /kind\/result/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, kind: "OK" }), /kind/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, method: "X" }), /method/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, personId: undefined }), /personId/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, personId: "u#42" }), /personId/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, personId: 0x100000000 }), /personId/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, personId: -1 }), /personId/);
  assert.throws(() => normalizeWindowEvent(null));
  assert.throws(() => normalizeWindowEvent([]));

  // 指纹页：缺失/非法拒绝；显式 0 是合法页号。
  const fBase = { ...authBase, method: "F", kind: "UNLOCK", result: "ok" };
  assert.throws(() => normalizeWindowEvent(fBase), /credentialRef/);
  assert.throws(() => normalizeWindowEvent({ ...fBase, credentialRef: null }), /page/);
  assert.throws(() => normalizeWindowEvent({ ...fBase, credentialRef: "0" }), /page/);
  assert.throws(() => normalizeWindowEvent({ ...fBase, credentialRef: 1000 }), /page/);
  assert.throws(() => normalizeWindowEvent({ ...fBase, credentialRef: 0, uid: "01020304" }), /uid/);
  const f0 = normalizeWindowEvent({ ...fBase, credentialRef: 0 });
  assert.equal(f0.credentialRef, 0);
  assert.deepEqual(windowEventToWire(f0).args, ["F", "0", "42"]);
  assert.throws(() => normalizeWindowEvent({ ...authBase, method: "P", credentialRef: 1 }), /credentialRef/);

  // 刷卡 UID：4/7/10 字节（8/14/20 位大写十六进制）支持，其他长度明确拒绝不截断。
  for (const uid of ["01020304", "01020304050607", "112233445566778899AA"]) {
    const ev = normalizeWindowEvent({ ...authBase, method: "R", uid });
    assert.equal(ev.uid, uid);
    assert.deepEqual(windowEventToWire(ev).args, ["R", uid, "42"]);
  }
  for (const bad of ["0102", "010203", "0102030405", "010203040506", "0102030405060708",
    "010203040506070809", "0102030405060708090A0B", "0102030405060708090A0B0C", ""]) {
    assert.throws(() => normalizeWindowEvent({ ...authBase, method: "R", uid: bad }), /uid/i, bad);
  }
  assert.throws(() => normalizeWindowEvent({ ...authBase, method: "R", uid: "0102030g" }), /uid/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, method: "R", uid: "0102030a" }), /uid/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, method: "R", uid: 123 }), /uid/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, method: "R", uid: ["01", "02", "03", "04"] }), /uid/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, method: "R" }), /uid/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, method: "R", uid: "01020304", credentialRef: 1 }), /uid only/);
  // 兼容旧 JS 源的 4 字节数值写法：完整无损转 8 位大写，不截断 7/10 字节（那些只能用 uid 串）。
  const legacyR = normalizeWindowEvent({ ...authBase, method: "R", credentialRef: 0x936A6516 });
  assert.equal(legacyR.uid, "936A6516");
  assert.throws(() => normalizeWindowEvent({ ...authBase, method: "R", credentialRef: 0 }), /uid/);
  assert.throws(() => normalizeWindowEvent({ ...authBase, method: "R", credentialRef: 0x100000000 }), /credentialRef/);

  // DENY：不携带输入值（UID/页号不进入线上参数），未绑定用 --。
  const denyR = normalizeWindowEvent({
    ...base, method: "R", kind: "DENY", result: "deny", uid: "01020304050607", personId: 0,
  });
  const denyWire = windowEventToWire(denyR);
  assert.deepEqual(denyWire.args, ["R", "--"]);
  assert.ok(!encodeWindowEvent(denyR).includes("01020304050607"));
  assert.ok(!JSON.stringify(denyWire).includes("credentialRef"));

  // STATE 不接受认证字段，状态码 0..8。
  assert.equal(normalizeWindowEvent({ id: 7, occurredMs: T0, kind: "STATE", state: 8, timeTrusted: true }).state, 8);
  assert.throws(() => normalizeWindowEvent({ id: 7, occurredMs: T0, kind: "STATE", state: 9, timeTrusted: true }), /state/);
  assert.throws(() => normalizeWindowEvent({ id: 7, occurredMs: T0, kind: "STATE", state: 0, timeTrusted: true, method: "P" }), /STATE/);
  assert.throws(() => normalizeWindowEvent({ id: 7, occurredMs: T0, kind: "STATE", state: 0, timeTrusted: true, result: "ok" }), /STATE|mismatch/);
  assert.throws(() => normalizeWindowEvent({ id: 7, occurredMs: T0, kind: "STATE", state: 0, timeTrusted: true, personId: 42 }), /STATE/);
});

test("64 位事件号/游标跨 2^32 无损：规范化、组帧、解码、去重与 UID 全长度", () => {
  const bigId = 4294967297; // 2^32 + 1，uint32 会回绕成 1
  const ev = normalizeWindowEvent({
    id: bigId, occurredMs: T0, kind: "UNLOCK", method: "R", result: "ok",
    personId: 42, timeTrusted: 1, uid: "112233445566778899AA",
  });
  assert.equal(ev.id, bigId);
  assert.equal(ev.uid.length, 20);
  const wire = encodeWindowEvent(ev);
  const frame = decode(wire.slice(1, -1));
  assert.ok(frame, "大事件号事件帧必须可通过 v6 编解码");
  assert.equal(frame.seq, bigId);
  assert.equal(frame.payload.uid, "112233445566778899AA");
  assert.equal(frame.payload.userId, 42);

  const maxEv = normalizeWindowEvent({
    id: EVENT_ID_MAX, occurredMs: EVENT_TIME_MAX, kind: "DENY", method: "P", result: "deny",
    personId: 0xffffffff, timeTrusted: true,
  });
  assert.equal(maxEv.id, 9007199254740991);
  assert.ok(decode(encodeWindowEvent(maxEv).slice(1, -1)));
  assert.throws(() => normalizeWindowEvent({ ...maxEv, id: EVENT_ID_MAX + 1 }), /event id/);
  assert.throws(() => normalizeWindowEvent({ ...maxEv, occurredMs: EVENT_TIME_MAX + 1 }), /occurredMs/);

  const d = new DeviceEventDeduper();
  assert.equal(d.accept(DEVICE_ID, bigId), true);
  assert.equal(d.accept(DEVICE_ID, 1), true, "2^32+1 与 1 是不同事件号");
  assert.equal(d.accept(DEVICE_ID, bigId), false);
  assert.equal(d.size, 2);
  assert.throws(() => d.accept(DEVICE_ID, EVENT_ID_MAX + 1));
});

test("重新 SYNC 开始即撤销旧就绪；CONFLICT/早到 STAT 不得进入 ready，当前 SYNC+STAT 后才恢复", async () => {
  const source = makeWindowSource([P_OK_1, F_PAGE_3]);
  const { dev, writes } = makeFakeDevice(source);
  try {
    await dev._handleFrame({ kind: "request", cmd: "SYNC", seq: 1, args: ["0"] });
    assert.equal(dev.synced, true);
    assert.equal(dev.syncAccepted, true);
    assert.equal(dev.calibrated, false, "SYNC 完成必须先等当前 STAT 校准");
    assert.equal(dev.ready, false);
    await dev._handleFrame({ kind: "request", cmd: "STAT", seq: 2, args: [] });
    assert.equal(dev.ready, true);
    assert.equal(writes.filter((f) => f.kind === "event").length, 2);

    // 同连接再次 SYNC 返回 CONFLICT：旧就绪立即撤销且不得恢复。
    source.setMode("conflict", { from: 1, to: 2 });
    await dev._handleFrame({ kind: "request", cmd: "SYNC", seq: 3, args: ["0"] });
    assert.equal(dev.synced, false);
    assert.equal(dev.syncAccepted, false);
    assert.equal(dev.calibrated, false);
    assert.equal(dev.ready, false);
    assert.equal(dev.stats.conflicts, 1);
    assert.deepEqual(dev.lastConflict, { afterId: 0, from: 1, to: 2 });
    const last = writes[writes.length - 1];
    assert.equal(last.kind, "error");
    assert.equal(last.cmd, "SYNC");
    assert.equal(last.code, 10);
    assert.equal(writes.filter((f) => f.kind === "event").length, 2, "CONFLICT 不再发送任何事件");

    // 冲突后到达的 STAT 不能把连接标成就绪。
    await dev._handleFrame({ kind: "request", cmd: "STAT", seq: 4, args: [] });
    assert.equal(dev.calibrated, false);
    assert.equal(dev.ready, false);

    // 新 SYNC 成功：仍须等本次 STAT 才能 ready。
    source.setMode("normal");
    await dev._handleFrame({ kind: "request", cmd: "SYNC", seq: 5, args: ["0"] });
    assert.equal(dev.synced, true);
    assert.equal(dev.syncAccepted, true);
    assert.equal(dev.calibrated, false);
    assert.equal(dev.ready, false);
    await dev._handleFrame({ kind: "request", cmd: "STAT", seq: 6, args: [] });
    assert.equal(dev.calibrated, true);
    assert.equal(dev.ready, true);
  } finally {
    dev.close();
  }
});

test("回放事件必须严格大于 afterId 且升序；错误来源返回旧/倒序/缺字段/计数不符全部拒绝且不发事件", async () => {
  const ev1 = { ...P_OK_1, id: 1 };
  const ev2 = { ...F_PAGE_3, id: 2 };
  const ev3 = { ...R_UID_7, id: 3 };
  const ev4 = { ...R_UID_10, id: 4 };
  const scripts = [];
  const source = {
    syncSnapshot: () => scripts.shift(),
    stat: () => ({ state: 0, cards: 12, fps: 3 }),
    subscribe: () => () => {},
  };
  const { dev, writes, logs } = makeFakeDevice(source);
  try {
    // afterId=2，错误源却返回 1..3：旧事件 1、2 必须导致整份快照被拒绝。
    scripts.push({ code: 0, count: 3, events: [ev1, ev2, ev3] });
    await dev._handleFrame({ kind: "request", cmd: "SYNC", seq: 10, args: ["2"] });
    assert.equal(writes.filter((f) => f.kind === "event").length, 0, "过期回放不得发送");
    assert.equal(dev.stats.snapshotEventsSent, 0);
    assert.equal(dev.stats.rejectedSnapshots, 1);
    assert.equal(dev.syncAccepted, false);
    assert.equal(dev.ready, false);
    assert.equal(writes[writes.length - 1].kind, "error");
    assert.equal(writes[writes.length - 1].code, 7);
    assert.ok(logs.some((l) => l.msg.includes("<= afterId")));

    // 倒序返回 [3,2]，afterId=1：拒绝。
    scripts.push({ code: 0, count: 2, events: [ev3, ev2] });
    await dev._handleFrame({ kind: "request", cmd: "SYNC", seq: 11, args: ["1"] });
    assert.equal(writes.filter((f) => f.kind === "event").length, 0);
    assert.equal(dev.stats.rejectedSnapshots, 2);
    assert.ok(logs.some((l) => l.msg.includes("ascending")));

    // count 与实际条数不符：拒绝。
    scripts.push({ code: 0, count: 2, events: [ev3] });
    await dev._handleFrame({ kind: "request", cmd: "SYNC", seq: 12, args: ["1"] });
    assert.equal(writes.filter((f) => f.kind === "event").length, 0);
    assert.equal(dev.stats.rejectedSnapshots, 3);

    // 快照内出现缺 result/kind 的非法事件：拒绝整份，不推断为 UNLOCK。
    scripts.push({ code: 0, count: 1, events: [{ id: 3, method: "P" }] });
    await dev._handleFrame({ kind: "request", cmd: "SYNC", seq: 13, args: ["1"] });
    assert.equal(writes.filter((f) => f.kind === "event").length, 0);
    assert.equal(dev.stats.rejectedSnapshots, 4);
    assert.equal(dev.stats.snapshotEventsSent, 0);

    // events 非数组 / 缺 code：拒绝。
    scripts.push({ code: 0, count: 0 });
    await dev._handleFrame({ kind: "request", cmd: "SYNC", seq: 14, args: ["0"] });
    assert.equal(dev.stats.rejectedSnapshots, 5);
    scripts.push({ count: 0, events: [] });
    await dev._handleFrame({ kind: "request", cmd: "SYNC", seq: 15, args: ["0"] });
    assert.equal(dev.stats.rejectedSnapshots, 6);

    // 正确快照：afterId=2 只回 3、4，按序发送。
    scripts.push({ code: 0, count: 2, events: [ev3, ev4] });
    await dev._handleFrame({ kind: "request", cmd: "SYNC", seq: 16, args: ["2"] });
    assert.deepEqual(writes.filter((f) => f.kind === "event").map((f) => f.seq), [3, 4]);
    assert.equal(dev.syncAccepted, true);
    assert.equal(dev.cursor, 4);
  } finally {
    dev.close();
  }
});

test("实时与回放缓冲事件校验游标：过期不发送、重复忽略、新事件按序发出", async () => {
  const ev1 = { ...P_OK_1, id: 1 };
  const ev2 = { ...F_PAGE_3, id: 2 };
  const ev3 = { ...R_UID_7, id: 3 };
  const ev4 = { ...R_UID_10, id: 4 };
  const listeners = new Set();
  const source = {
    syncSnapshot: (afterId) => {
      const all = [ev1, ev2, ev3].filter((e) => e.id > afterId);
      return { code: 0, count: all.length, events: all.map((e) => ({ ...e })) };
    },
    stat: () => ({ state: 0, cards: 12, fps: 3 }),
    subscribe: (fn) => { listeners.add(fn); return () => listeners.delete(fn); },
  };
  const { dev, writes, logs } = makeFakeDevice(source);
  try {
    dev.start();
    await dev._handleFrame({ kind: "request", cmd: "SYNC", seq: 1, args: ["0"] });
    assert.deepEqual(writes.filter((f) => f.kind === "event").map((f) => f.seq), [1, 2, 3]);
    assert.equal(dev.cursor, 3);
    // 已发送过的同号重复推送（ev3 已在 sentIds）：静默忽略，不重发也不计过期。
    const before = writes.filter((f) => f.kind === "event").length;
    listeners.forEach((fn) => fn({ ...ev3 }));
    assert.equal(dev.stats.staleEvents, 0);
    assert.equal(writes.filter((f) => f.kind === "event").length, before);
    // 构造真正过期且非已发 ID：cursor=3 时清空 sentIds 模拟跨源注入 id=2，必须拒绝并告警。
    dev.sentIds.clear();
    listeners.forEach((fn) => fn({ ...ev2 }));
    assert.equal(dev.stats.staleEvents, 1);
    assert.ok(logs.some((l) => l.msg.includes("拒绝过期/倒序实时事件")));
    assert.equal(writes.filter((f) => f.kind === "event").length, before);
    // 新事件按序发出；再次推送同一新号静默忽略。
    listeners.forEach((fn) => fn({ ...ev4 }));
    assert.equal(writes.filter((f) => f.kind === "event").length, before + 1);
    assert.equal(writes[writes.length - 1].seq, 4);
    assert.equal(dev.cursor, 4);
    listeners.forEach((fn) => fn({ ...ev4 }));
    assert.equal(dev.stats.staleEvents, 1, "已发送同号重复推送不告警不重发");
    assert.equal(writes.filter((f) => f.kind === "event").length, before + 1);
    // 非法实时事件拒绝且不发送、不推进游标。
    const badCount = dev.stats.invalidEvents;
    listeners.forEach((fn) => fn({ id: 5, method: "P" }));
    assert.equal(dev.stats.invalidEvents, badCount + 1);
    assert.equal(dev.cursor, 4);
    assert.equal(writes.filter((f) => f.kind === "event").length, before + 1);
  } finally {
    dev.close();
  }
});

test("门久开 ALERT 窗口事件：active/recovered 归一化与线上帧编码，缺字段/混入认证字段拒绝", () => {
  const active = {
    id: 101, occurredMs: T0, alert: "door_long", status: "active", timeTrusted: true,
  };
  const rec = {
    id: 102, occurredMs: T0 + 6000, alert: "door_long", status: "recovered", refId: 101, timeTrusted: 1,
  };
  const nAct = normalizeWindowEvent(active);
  assert.equal(nAct.kind, "ALERT");
  assert.equal(nAct.status, "active");
  assert.equal(nAct.timeTrusted, true);
  assert.deepEqual(windowEventToWire(nAct), { op: "ALERT", args: ["door_long", "active"], ts: T0 });

  const nRec = normalizeWindowEvent(rec);
  assert.equal(nRec.kind, "ALERT");
  assert.equal(nRec.status, "recovered");
  assert.equal(nRec.refId, 101);
  assert.deepEqual(windowEventToWire(nRec), { op: "ALERT", args: ["door_long", "recovered", "101"], ts: T0 + 6000 });

  // 时间不可信时 ts=0；active 不得带 refId；recovered 必须带合法 refId。
  const untrusted = normalizeWindowEvent({ ...active, timeTrusted: 0 });
  assert.equal(windowEventToWire(untrusted).ts, 0);
  assert.throws(() => normalizeWindowEvent({ ...active, refId: 1 }), /refId/);
  assert.throws(() => normalizeWindowEvent({ ...rec, refId: 0 }), /refId/);
  assert.throws(() => normalizeWindowEvent({ ...rec, refId: undefined }), /refId/);
  assert.throws(() => normalizeWindowEvent({ ...active, alert: "lockout" }), /alert/);
  assert.throws(() => normalizeWindowEvent({ ...active, status: "other" }), /status/);
  // ALERT 不复用认证字段。
  for (const [k, v] of Object.entries({ kind: "UNLOCK", result: "ok", method: "P", personId: 0, uid: "01020304", credentialRef: 0 })) {
    assert.throws(() => normalizeWindowEvent({ ...active, [k]: v }), /ALERT|kind\/result/);
  }
});
