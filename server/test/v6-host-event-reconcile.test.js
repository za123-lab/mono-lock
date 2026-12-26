// v0.4.0/N2 主机对账：真实固件事件窗口 → 网络组 HostV6Device（含 SYNC 修复）
// → 真实 TLS 网关 DeviceLink → Protocol → Store 去重入库 → 网页 Link 记录展示。
//
// 覆盖：
//   1) 在线真实认证事件（P/R/F 成功与拒绝）逐条入库，人员/方式/结果/时间可信标记一致；
//   2) 拒绝事件不携带 UID/页号等输入值；
//   3) 设备断线期间产生的认证事件，重连后按 SYNC 补传，记录不丢不重；
//   4) 网关重启后从落盘记录恢复游标，同批事件不重复入库，新事件继续入库；
//   5) 重复事件帧（同设备+同事件号）被网关去重，管理台记录条数不变；
//   6) 旧游标早于已淘汰事件时设备返回 CONFLICT，网关不就绪并给出 syncError；
//   7) Store/Protocol 层按 (deviceId,eventId) 去重，同毫秒不同号保留，DENY 不泄露输入。
//
// 运行：先 bash tools/run-net-admin-fixture.sh，再 node --test server/test/v6-host-event-reconcile.test.js
import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import tls from "node:tls";
import fs from "node:fs";
import fsp from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { execFileSync, spawn } from "node:child_process";
import { fileURLToPath } from "node:url";
import { WebSocket } from "ws";
import { NetAdminFixture, HostV6Device } from "../../tools/v6-host-device.mjs";
import { encode } from "../src/frame.js";
import { Store } from "../src/store.js";
import { Protocol } from "../src/protocol.js";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function fixturePath() {
  const name = process.platform === "win32" ? "net_admin_fixture.exe" : "net_admin_fixture";
  return path.join(ROOT, "firmware", "build", "sim", name);
}
const FIXTURE_EXE = fixturePath();
/* 干净 CI（GitHub Actions server job）不构建 C fixture：缺失时明确跳过，不把缺夹具误报为失败。 */
const FIXTURE_SKIP = fs.existsSync(FIXTURE_EXE)
  ? false : "net_admin_fixture 未构建；先运行 bash tools/run-net-admin-fixture.sh";

function freePort() {
  return new Promise((resolve, reject) => {
    const s = net.createServer();
    s.once("error", reject);
    s.listen(0, "127.0.0.1", () => {
      const { port } = s.address();
      s.close(() => resolve(port));
    });
  });
}

async function waitFor(fn, ms = 6000, step = 40) {
  const start = Date.now();
  for (;;) {
    const v = await fn();
    if (v) return v;
    if (Date.now() - start > ms) throw new Error("waitFor timeout");
    await sleep(step);
  }
}

function openssl(args, cwd) {
  execFileSync("openssl", args, { cwd, stdio: ["ignore", "ignore", "pipe"] });
}

function makeCerts(dir) {
  openssl(["req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", "ca.key", "-out", "ca.crt", "-days", "2", "-subj", "/CN=Lock Host Test CA"], dir);
  fs.writeFileSync(path.join(dir, "server.ext"), "subjectAltName=DNS:localhost,IP:127.0.0.1\n");
  openssl(["req", "-newkey", "rsa:2048", "-nodes", "-keyout", "server.key", "-out", "server.csr", "-subj", "/CN=localhost"], dir);
  openssl(["x509", "-req", "-in", "server.csr", "-CA", "ca.crt", "-CAkey", "ca.key", "-CAcreateserial", "-out", "server.crt", "-days", "2", "-extfile", "server.ext"], dir);
  openssl(["req", "-newkey", "rsa:2048", "-nodes", "-keyout", "device.key", "-out", "device.csr", "-subj", "/CN=device"], dir);
  openssl(["x509", "-req", "-in", "device.csr", "-CA", "ca.crt", "-CAkey", "ca.key", "-CAcreateserial", "-out", "device.crt", "-days", "2"], dir);
  const fpOut = execFileSync("openssl", ["x509", "-in", "device.crt", "-noout", "-fingerprint", "-sha256"], { cwd: dir, encoding: "utf8" });
  return {
    ca: path.join(dir, "ca.crt"),
    serverCert: path.join(dir, "server.crt"),
    serverKey: path.join(dir, "server.key"),
    deviceCert: path.join(dir, "device.crt"),
    deviceKey: path.join(dir, "device.key"),
    fingerprint: fpOut.trim().split("=")[1],
  };
}

function connectTls(port, certs) {
  return new Promise((resolve, reject) => {
    const socket = tls.connect({
      host: "127.0.0.1", port, servername: "localhost",
      ca: fs.readFileSync(certs.ca),
      cert: fs.readFileSync(certs.deviceCert),
      key: fs.readFileSync(certs.deviceKey),
      minVersion: "TLSv1.3",
      rejectUnauthorized: true,
    }, () => resolve(socket));
    socket.once("error", reject);
  });
}

async function startGateway(certs, tcpPort, webPort, dataDir, deviceId) {
  const child = spawn(process.execPath, [
    "server/index.js", "--tcp", String(tcpPort), "--web", String(webPort), "--data", dataDir,
  ], {
    cwd: ROOT,
    env: {
      ...process.env,
      MOCK: "",
      LOCK_ID: deviceId,
      LOCK_CA: certs.ca,
      LOCK_CERT: certs.serverCert,
      LOCK_KEY: certs.serverKey,
      LOCK_SHA256: certs.fingerprint,
      PING_MS: "3000",
      CMD_TIMEOUT_MS: "2500",
      SYNC_TIMEOUT_MS: "15000",
      SESSION_MS: "300000",
      LOG_LEVEL: "warn",
    },
    stdio: ["ignore", "pipe", "pipe"],
  });
  let output = "";
  child.stdout.on("data", (d) => { output += d; });
  child.stderr.on("data", (d) => { output += d; });
  const base = `http://127.0.0.1:${webPort}`;
  let ready = false;
  for (let i = 0; i < 120; i++) {
    if (child.exitCode !== null) break;
    try {
      const res = await fetch(`${base}/api/health`);
      if (res.ok) { ready = true; break; }
    } catch { /* retry */ }
    await sleep(80);
  }
  if (!ready) {
    child.kill();
    throw new Error(`gateway failed to start:\n${output}`);
  }
  return { child, base, output: () => output };
}

async function stopGateway(gw) {
  gw.child.kill();
  await sleep(200);
  if (gw.child.exitCode === null) gw.child.kill("SIGKILL");
}

/** 真实事件窗口事件 → 网关 Store 记录预期（主机无 RTC，timeTrusted=0 → ts=0 → 时间待核）。 */
function expectedRecord(ev, deviceId) {
  const user = ev.personId ? String(ev.personId) : "--";
  const ts = ev.timeTrusted ? ev.occurredMs : 0;
  const base = {
    ts,
    deviceId,
    eventId: ev.id,
    method: ev.method,
    user,
    result: ev.result,
    source: "event",
    timeStatus: ts ? "ok" : "unknown",
  };
  if (ev.kind === "UNLOCK") {
    return {
      ...base,
      kind: "UNLOCK",
      id: ev.method === "R" ? ev.uid : ev.method === "F" ? String(ev.credentialRef) : null,
    };
  }
  return { ...base, kind: "DENY", id: null };
}

function recordKey(r) {
  return `${r.deviceId}\u0000${r.eventId}`;
}

/** 通过网页同一网络层 Link 登录并收集消息。 */
async function openLink(base) {
  globalThis.WebSocket = WebSocket;
  globalThis.location = new URL(base);
  const { Link, bindReplies } = await import("../../web/ws.js");
  const link = new Link();
  bindReplies(link);
  const events = [];
  const states = [];
  const errors = [];
  const records = [];
  const attendance = [];
  link.on("event", (m) => events.push(m));
  link.on("state", (m) => states.push(m));
  link.on("hello", (m) => { if (m.device) states.push({ ...m.device }); });
  link.on("error", (m) => errors.push(m));
  link.on("records", (m) => records.push(m));
  link.on("attendance", (m) => attendance.push(m));
  link.connect();
  return {
    link, events, states, errors, records, attendance,
    close() {
      link.close();
    },
  };
}

async function queryRecords(ui, expectedCount) {
  const from = ui.records.length;
  ui.link.send({ type: "records", limit: 200 });
  const msg = await waitFor(
    () => ui.records.slice(from).find((m) => !m.live && (expectedCount == null || m.items.length === expectedCount)),
    4000,
  );
  return msg.items;
}

test("v0.4.0 N2 主机：真实事件窗口入库、补传、去重与管理台记录", { skip: FIXTURE_SKIP }, async (t) => {
  const exe = FIXTURE_EXE;
  assert.ok(fs.existsSync(exe), `缺少主机 fixture：${exe}（先运行 bash tools/run-net-admin-fixture.sh）`);

  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "lock-v6-n2-"));
  const certs = makeCerts(tmp);
  const [tcpPort, webPort] = await Promise.all([freePort(), freePort()]);
  const dataDir = path.join(tmp, "data");
  const deviceId = "lock-net-01";
  const adminPass = "host-net-admin-2026";
  const gw = await startGateway(certs, tcpPort, webPort, dataDir, deviceId);

  let ui = await openLink(gw.base);
  const oldWs = globalThis.WebSocket;
  const oldLocation = globalThis.location;
  let fixture = null;
  let dev = null;
  let sock = null;

  const connectDevice = async () => {
    sock = await connectTls(tcpPort, certs);
    dev = new HostV6Device({ socket: sock, fixture, deviceId, adminPassword: adminPass, pollMs: 20 });
    dev.start();
    await waitFor(() => ui.states.some((s) => s.online === true && s.ready === true), 8000);
  };

  const disconnectDevice = async () => {
    dev?.close();
    dev = null;
    sock = null;
    await waitFor(() => ui.states.some((s) => s.online === false), 4000);
  };

  try {
    fixture = new NetAdminFixture(exe, { LOCK_TEST_ADMIN_PASSWORD: adminPass });
    assert.equal((await fixture.ping()).ok, 1);
    await connectDevice();

    // 管理登录后改密并绑定用户 1（复用 §4 改密入口）。
    const login = await ui.link.login(adminPass);
    assert.equal(login.ok, true);
    assert.equal((await fixture.userAdd(1, "HostUser")).rc, 0);
    const setpw = await ui.link.cmd("SETPW", ["654321", "1"]);
    assert.equal(setpw.ok, true);
    assert.deepEqual((await ui.link.cmd("PWINFO")).args, ["1"]);

    // 1) 密码成功（P，用户 1）
    await fixture.type("654321");
    await fixture.advance(800);
    await waitFor(() => ui.records.some((m) => m.items.some((r) => r.kind === "UNLOCK" && r.method === "P")), 4000);
    await fixture.advance(6500);

    // 2) 密码拒绝（P，未绑定；不携带输入 PIN）
    await fixture.type("000000");
    await fixture.advance(800);
    await waitFor(() => ui.records.some((m) => m.items.some((r) => r.kind === "DENY" && r.method === "P")), 4000);
    await fixture.advance(2500);

    // 3) 登记测试卡绑定用户 1，刷卡成功（R，完整 UID，用户 1）
    const cardAdd = await ui.link.cmd("CARDADD", ["1"]);
    assert.equal(cardAdd.ok, true);
    assert.deepEqual(cardAdd.args, ["WAIT"]);
    await fixture.card("A1B2C3D4");
    await fixture.advance(300);
    await waitFor(() => ui.events.some((m) => m.name === "CARDADD" && m.args?.[0] === "OK"), 4000);
    await fixture.cardRemove();
    await fixture.advance(300);
    await waitFor(async () => (await ui.link.cmd("STAT")).args?.[1] === "5", 4000);

    await fixture.card("A1B2C3D4");
    await fixture.advance(300);
    await waitFor(() => ui.records.some((m) => m.items.some((r) => r.kind === "UNLOCK" && r.method === "R")), 4000);
    await fixture.cardRemove();
    await fixture.advance(6500);

    // 4) 陌生卡拒绝（R；记录与推送都不得携带卡号）
    await fixture.card("11223344");
    await fixture.advance(300);
    await waitFor(() => ui.records.some((m) => m.items.some((r) => r.kind === "DENY" && r.method === "R")), 4000);
    await fixture.cardRemove();
    await fixture.advance(2500);

    // 5) 录入测试指纹（绑定用户 0，真实 C 选空闲页 1），指纹成功与拒绝（F）
    const fpAdd = await ui.link.cmd("FPADD");
    assert.equal(fpAdd.ok, true);
    assert.deepEqual(fpAdd.args, ["WAIT"]);
    await fixture.advance(300);
    const fpDone = await waitFor(() => ui.events.find((m) => m.name === "FPADD" && m.args?.[0] === "OK"), 5000);
    assert.equal(fpDone.args[1], "1");
    await waitFor(async () => (await ui.link.cmd("STAT")).args?.[2] === "2", 4000);

    await fixture.fingerPage(1);
    await fixture.advance(300);
    await waitFor(() => ui.records.some((m) => m.items.some((r) => r.kind === "UNLOCK" && r.method === "F")), 4000);
    await fixture.advance(6500);

    await fixture.finger("fail");
    await fixture.advance(300);
    await waitFor(() => ui.records.some((m) => m.items.some((r) => r.kind === "DENY" && r.method === "F")), 4000);
    await fixture.advance(2500);

    // 从真实固件事件窗口取全部认证事件，与网关入库记录逐条对账。
    const window1 = await fixture.events(0);
    assert.equal(window1.code, 0);
    assert.ok(window1.events.length >= 6, "应产生 P/R/F 成功与拒绝事件");
    const expected1 = window1.events.map((ev) => expectedRecord(ev, deviceId));
    const got1 = await queryRecords(ui, expected1.length);
    assert.equal(got1.length, expected1.length);
    const byId = new Map(got1.map((r) => [recordKey(r), r]));
    assert.equal(byId.size, got1.length, "记录不得重复");
    for (const exp of expected1) {
      const got = byId.get(`${deviceId}\u0000${exp.eventId}`);
      assert.ok(got, `缺少事件 ${exp.eventId}`);
      assert.deepEqual(got, exp, `事件 ${exp.eventId} 与固件窗口不一致`);
    }

    for (const r of got1.slice().sort((a, b) => a.eventId - b.eventId)) {
      t.diagnostic(`HOST-ONLINE event=${r.eventId} kind=${r.kind} method=${r.method} user=${r.user} cred=${r.id ?? "-"} ts=${r.ts} time=${r.timeStatus}`);
    }

    // 拒绝事件不携带输入值：R 拒绝记录无 uid/credentialRef，推送 payload 仅 method/userId。
    const denyR = got1.find((r) => r.kind === "DENY" && r.method === "R");
    assert.ok(denyR);
    assert.equal(Object.hasOwn(denyR, "uid"), false);
    assert.equal(Object.hasOwn(denyR, "credentialRef"), false);
    const denyPush = ui.events.find((m) => m.name === "DENY" && m.payload?.method === "R");
    assert.ok(denyPush);
    assert.deepEqual(Object.keys(denyPush.payload).sort(), ["method", "userId"]);
    assert.equal(denyPush.payload.userId, null);

    // 主机无 RTC：时间不可信 → ts=0、timeStatus=unknown、不计考勤。
    assert.ok(got1.every((r) => r.ts === 0 && r.timeStatus === "unknown"));
    const attFrom = ui.attendance.length;
    ui.link.send({ type: "attendance", date: new Date().toISOString().slice(0, 10) });
    const att = await waitFor(() => ui.attendance.slice(attFrom).find((m) => Array.isArray(m.items)), 3000);
    assert.deepEqual(att.items, [], "时间不可信的成功开锁不得计入考勤");

    // 6) 断网期间产生真实认证事件（成功 + 拒绝），重连后 SYNC 补传。
    const beforeOfflineIds = new Set(got1.map((r) => r.eventId));
    await disconnectDevice();
    await fixture.card("A1B2C3D4");
    await fixture.advance(300);
    await fixture.cardRemove();
    await fixture.advance(6500);
    await fixture.type("000000");
    await fixture.advance(300);
    await fixture.advance(2500);
    const windowOffline = await fixture.events(0);
    const offlineEvents = windowOffline.events.filter((ev) => !beforeOfflineIds.has(ev.id));
    assert.ok(offlineEvents.length >= 2, "断网期间应产生至少两条认证事件");

    // 重连（网页会话因设备断开被撤销，需要重新登录）。
    ui.states.length = 0;
    await connectDevice();
    const login2 = await ui.link.login(adminPass);
    assert.equal(login2.ok, true);
    const expectedAll = windowOffline.events.map((ev) => expectedRecord(ev, deviceId));
    const got2 = await queryRecords(ui, expectedAll.length);
    assert.equal(got2.length, expectedAll.length, "补传后记录数应等于窗口事件数");
    assert.equal(new Set(got2.map(recordKey)).size, got2.length, "补传不得产生重复记录");
    const ids2 = got2.map((r) => r.eventId).sort((a, b) => a - b);
    assert.deepEqual(ids2, windowOffline.events.map((ev) => ev.id).sort((a, b) => a - b));
    for (const exp of offlineEvents.map((ev) => expectedRecord(ev, deviceId))) {
      const got = got2.find((r) => r.eventId === exp.eventId);
      assert.deepEqual(got, exp, `断网补传事件 ${exp.eventId} 不一致`);
      t.diagnostic(`HOST-OFFLINE event=${got.eventId} kind=${got.kind} method=${got.method} user=${got.user} cred=${got.id ?? "-"} ts=${got.ts} time=${got.timeStatus}`);
    }

    // 7) 重复事件帧（同设备+同事件号）在网关链路层被去重，记录条数不变。
    const dupEv = windowOffline.events[0];
    const dupWire = encode(dupEv.id, "event", dupEv.kind === "UNLOCK" ? "UNLOCK" : "DENY",
      dupEv.kind === "UNLOCK"
        ? (dupEv.method === "R" ? ["R", dupEv.uid, ...(dupEv.personId ? [String(dupEv.personId)] : [])]
          : dupEv.method === "F" ? ["F", String(dupEv.credentialRef), ...(dupEv.personId ? [String(dupEv.personId)] : [])]
            : [dupEv.method, ...(dupEv.personId ? [String(dupEv.personId)] : [])])
        : [dupEv.method, dupEv.personId ? String(dupEv.personId) : "--"],
      dupEv.timeTrusted ? dupEv.occurredMs : 0);
    sock.write(dupWire);
    await sleep(250);
    const got3 = await queryRecords(ui, expectedAll.length);
    assert.equal(got3.length, expectedAll.length, "重复事件不得重复入库");

    // 7b) 同一游标再连接一次：网关按当前游标 SYNC，设备无新事件，记录仍各一条。
    await disconnectDevice();
    ui.states.length = 0;
    await connectDevice();
    assert.equal((await ui.link.login(adminPass)).ok, true);
    const got3b = await queryRecords(ui, expectedAll.length);
    assert.equal(got3b.length, expectedAll.length, "同一游标重同步不得重复入库");
    assert.equal(new Set(got3b.map(recordKey)).size, expectedAll.length);

    // 8) 网关重启：从落盘记录恢复游标，同批事件不重复入库，新事件继续入库。
    await disconnectDevice();
    ui.close(); // 先主动关闭网页连接，避免旧网关停止后触发重连定时器
    await stopGateway(gw);
    const [tcp2, web2] = await Promise.all([freePort(), freePort()]);
    const gw2 = await startGateway(certs, tcp2, web2, dataDir, deviceId);
    const ui2 = await openLink(gw2.base);
    let sock2 = null;
    let dev2 = null;
    try {
      sock2 = await connectTls(tcp2, certs);
      dev2 = new HostV6Device({ socket: sock2, fixture, deviceId, adminPassword: adminPass, pollMs: 20 });
      dev2.start();
      await waitFor(() => ui2.states.some((s) => s.online === true && s.ready === true), 8000);
      const login3 = await ui2.link.login(adminPass);
      assert.equal(login3.ok, true);
      const got4 = await queryRecords(ui2, expectedAll.length);
      assert.equal(got4.length, expectedAll.length, "重启后记录应从落盘恢复且不重复");

      // 新事件继续入库，事件号严格大于重启前游标。
      const maxBefore = Math.max(...got4.map((r) => r.eventId));
      await fixture.type("654321");
      await fixture.advance(800);
      const newEv = await waitFor(async () => {
        const w = await fixture.events(maxBefore);
        return w.code === 0 ? w.events.find((e) => e.id > maxBefore) : null;
      }, 3000);
      await waitFor(() => ui2.records.some((m) => m.live && m.items.some((r) => r.eventId === newEv.id)), 4000);
      const got5 = await queryRecords(ui2, expectedAll.length + 1);
      assert.equal(got5.length, expectedAll.length + 1);
      const newest = got5.slice().sort((a, b) => b.eventId - a.eventId)[0];
      assert.equal(newest.kind, "UNLOCK");
      assert.equal(newest.method, "P");
      assert.ok(newest.eventId > maxBefore, "重启后新事件号应继续递增");
      t.diagnostic(`HOST-RESTART event=${newest.eventId} kind=${newest.kind} method=${newest.method} user=${newest.user} cred=${newest.id ?? "-"} ts=${newest.ts} time=${newest.timeStatus} maxBefore=${maxBefore}`);
    } finally {
      dev2?.close();
      sock2?.destroy();
      ui2.close();
      await stopGateway(gw2);
    }

    // 网关日志不得泄漏管理口令。
    assert.equal(gw.output().includes(adminPass), false);
  } finally {
    dev?.close();
    sock?.destroy();
    fixture?.stop();
    ui.close();
    await stopGateway(gw);
    globalThis.WebSocket = oldWs;
    globalThis.location = oldLocation;
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

test("v0.4.0 N2 主机：旧游标早于已淘汰事件返回 CONFLICT，网关不就绪并报告缺口", { skip: FIXTURE_SKIP }, async () => {
  const exe = FIXTURE_EXE;
  assert.ok(fs.existsSync(exe), `缺少主机 fixture：${exe}`);
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "lock-v6-conflict-"));
  const certs = makeCerts(tmp);
  const [tcpPort, webPort] = await Promise.all([freePort(), freePort()]);
  const dataDir = path.join(tmp, "data");
  const deviceId = "lock-net-conflict";
  const adminPass = "host-net-admin-2026";
  let fixture = null;
  let dev = null;
  let sock = null;
  let ui = null;
  let gw = null;

  try {
    await fsp.mkdir(dataDir, { recursive: true });
    // 预置一份「旧游标=1」的落盘记录；设备窗口随后淘汰到 2 之前，SYNC(1) 应报 CONFLICT。
    await fsp.writeFile(path.join(dataDir, "records.json"), JSON.stringify([{
      ts: 0, deviceId, eventId: 1, kind: "UNLOCK", method: "P", id: null,
      user: "--", result: "ok", source: "event", timeStatus: "unknown",
    }]));
    await fsp.writeFile(path.join(dataDir, "users.json"), "[]");
    await fsp.writeFile(path.join(dataDir, "attendance.json"), "{}");
    await fsp.writeFile(path.join(dataDir, "labels.json"), JSON.stringify({ cards: {}, fps: {}, users: {} }));
    await fsp.writeFile(path.join(dataDir, "last-user-id.json"), "0");

    fixture = new NetAdminFixture(exe, { LOCK_TEST_ADMIN_PASSWORD: adminPass });
    // 真实 C 产生 66 条认证拒绝事件，窗口容量 64 → 淘汰事件 1、2（evicted_through=2）。
    for (let i = 0; i < 66; i++) {
      await fixture.card("11223344");
      await fixture.advance(200);
      await fixture.cardRemove();
      await fixture.advance(2300);
    }
    const oldCursor = await fixture.events(1);
    assert.equal(oldCursor.code, 10, "旧游标应返回 CONFLICT");
    assert.equal(oldCursor.gapFrom, 2);
    assert.equal(oldCursor.gapTo, 2);
    const fromZero = await fixture.events(0);
    assert.equal(fromZero.code, 0, "afterId=0 仍可取保留窗口");
    assert.equal(fromZero.events.length, 64);

    gw = await startGateway(certs, tcpPort, webPort, dataDir, deviceId);
    ui = await openLink(gw.base);
    await waitFor(() => ui.states.length >= 1, 4000); // 等网页先收到 hello，再接入设备观察 CONFLICT 状态推送
    sock = await connectTls(tcpPort, certs);
    dev = new HostV6Device({ socket: sock, fixture, deviceId, adminPassword: adminPass, pollMs: 20 });
    dev.start();

    const st = await waitFor(() => ui.states.find((s) => s.online === true && s.syncError === "CONFLICT"), 8000);
    assert.equal(st.ready, false, "CONFLICT 时不得进入就绪");
    const login = await ui.link.login(adminPass);
    assert.equal(login.ok, false);
    assert.equal(login.code, 6, "未就绪不得登录");
  } finally {
    dev?.close();
    sock?.destroy();
    fixture?.stop();
    ui?.close();
    if (gw) await stopGateway(gw);
    globalThis.WebSocket = undefined;
    globalThis.location = undefined;
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

test("Store/Protocol 按 (deviceId,eventId) 去重：同毫秒不同号保留，DENY 不泄露输入", async () => {
  const dir = await fsp.mkdtemp(path.join(os.tmpdir(), "lock-n2-store-"));
  try {
    const store = await new Store(dir, { maxRecords: 2000 }).init();
    const device = { cfg: { deviceId: "lock-01" }, stat: { state: 0, cards: null, fps: null, at: 0 }, state() { return {}; } };
    const out = [];
    const protocol = new Protocol(store, device, (msg) => out.push(msg));

    // 同毫秒、不同事件号：均保留。
    const ts = Date.now();
    protocol.handleEvent({ name: "UNLOCK", args: ["P", "1"], ts, seq: 1 });
    protocol.handleEvent({ name: "UNLOCK", args: ["P", "1"], ts, seq: 2 });
    assert.equal(store.records.length, 2);

    // 同设备同事件号重复：丢弃且不重复广播。
    const broadcastCount = out.length;
    protocol.handleEvent({ name: "UNLOCK", args: ["P", "1"], ts, seq: 1 });
    assert.equal(store.records.length, 2);
    assert.equal(out.length, broadcastCount);

    // 另一设备使用相同事件号：保留。
    device.cfg.deviceId = "lock-02";
    protocol.handleEvent({ name: "UNLOCK", args: ["P", "1"], ts, seq: 1 });
    assert.equal(store.records.length, 3);

    // DENY 记录不携带输入值（uid/credentialRef/id 均不得出现）。
    device.cfg.deviceId = "lock-01";
    protocol.handleEvent({ name: "DENY", args: ["R", "--"], ts: 0, seq: 3 });
    const deny = store.records.find((r) => r.kind === "DENY");
    assert.equal(deny.result, "deny");
    assert.equal(deny.id, null);
    assert.equal(deny.timeStatus, "unknown");
    assert.equal(Object.hasOwn(deny, "uid"), false);
    assert.equal(Object.hasOwn(deny, "credentialRef"), false);
    const denyEvent = out.find((m) => m.type === "event" && m.name === "DENY");
    assert.deepEqual(denyEvent.args, ["R", "--"]);
    await store.flush();
  } finally {
    await fsp.rm(dir, { recursive: true, force: true });
  }
});
