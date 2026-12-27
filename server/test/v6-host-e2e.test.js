// v0.4.0/N1、N3 主机互通端到端：
//   网页实际 Link → 真实 Node 网关（TLS1.3 双向证书 + 指纹 + HELLO 身份）
//   → 主机设备适配（tools/v6-host-device.mjs）→ 真实 C lock_integ 管理 API fixture
// 覆盖：连接/身份/同步/STAT 就绪、管理登录、SETPW、CARDADD/CARDDEL、FPADD/FPDEL、
//       UNLOCK、WAIT 与终态、未就绪/失效会话/重连不误执行、无写操作重放。
//
// 运行：先 bash tools/run-net-admin-fixture.sh，再 node --test server/test/v6-host-e2e.test.js
import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import tls from "node:tls";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { execFileSync, spawn } from "node:child_process";
import { fileURLToPath } from "node:url";
import { WebSocket } from "ws";
import { NetAdminFixture, HostV6Device } from "../../tools/v6-host-device.mjs";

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

async function waitFor(fn, ms = 5000, step = 40) {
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
  for (const name of ["device", "device2"]) {
    openssl(["req", "-newkey", "rsa:2048", "-nodes", "-keyout", `${name}.key`, "-out", `${name}.csr`, "-subj", `/CN=${name}`], dir);
    openssl(["x509", "-req", "-in", `${name}.csr`, "-CA", "ca.crt", "-CAkey", "ca.key", "-CAcreateserial", "-out", `${name}.crt`, "-days", "2"], dir);
  }
  const fpOut = execFileSync("openssl", ["x509", "-in", "device.crt", "-noout", "-fingerprint", "-sha256"], { cwd: dir, encoding: "utf8" });
  const fingerprint = fpOut.trim().split("=")[1];
  return {
    ca: path.join(dir, "ca.crt"),
    serverCert: path.join(dir, "server.crt"),
    serverKey: path.join(dir, "server.key"),
    deviceCert: path.join(dir, "device.crt"),
    deviceKey: path.join(dir, "device.key"),
    device2Cert: path.join(dir, "device2.crt"),
    device2Key: path.join(dir, "device2.key"),
    fingerprint,
  };
}

function connectTls(port, certs, cert = certs.deviceCert, key = certs.deviceKey) {
  return new Promise((resolve, reject) => {
    const socket = tls.connect({
      host: "127.0.0.1", port, servername: "localhost",
      ca: fs.readFileSync(certs.ca),
      cert: fs.readFileSync(cert),
      key: fs.readFileSync(key),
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

test("v0.4.0 N1/N3 主机互通：真实 TLS 网关 + 真实 C lock_integ 管理链路", { skip: FIXTURE_SKIP }, async (t) => {
  const exe = FIXTURE_EXE;
  assert.ok(fs.existsSync(exe), `缺少主机 fixture：${exe}（先运行 bash tools/run-net-admin-fixture.sh）`);

  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "lock-v6-e2e-"));
  const certs = makeCerts(tmp);
  const [tcpPort, webPort] = await Promise.all([freePort(), freePort()]);
  const dataDir = path.join(tmp, "data");
  const deviceId = "lock-net-01";
  const adminPass = "host-net-admin-2026";
  const gw = await startGateway(certs, tcpPort, webPort, dataDir, deviceId);

  const oldWs = globalThis.WebSocket;
  const oldLocation = globalThis.location;
  globalThis.WebSocket = WebSocket;
  globalThis.location = new URL(gw.base);
  const { Link, bindReplies } = await import("../../web/ws.js");
  const link = new Link();
  bindReplies(link);
  const events = [];
  const states = [];
  const errors = [];
  link.on("event", (m) => events.push({ name: m.name, args: m.args, ts: m.ts }));
  link.on("state", (m) => states.push(m));
  link.on("hello", (m) => { if (m.device) states.push({ ...m.device }); });
  link.on("error", (m) => errors.push(m));

  let fixture = null;
  let dev = null;
  let rawSocket = null;
  let badSocket = null;

  try {
    // 1. 身份校验：CA 合法但非登记指纹的客户端证书必须被网关直接断开。
    badSocket = await connectTls(tcpPort, certs, certs.device2Cert, certs.device2Key);
    const badClosed = await new Promise((resolve) => {
      badSocket.once("close", () => resolve(true));
      setTimeout(() => resolve(false), 1500);
    });
    assert.equal(badClosed, true, "未登记指纹的设备证书应被 TLS 层拒绝");

    // 2. 未就绪：正确证书只发 HELLO、不完成 SYNC/STAT → 网页不得登录/执行管理指令。
    rawSocket = await connectTls(tcpPort, certs);
    rawSocket.write("\x1e" + JSON.stringify({ v: 6, id: 1, kind: "request", op: "HELLO", payload: { deviceId, fw: "0.4.0" } }) + "\n");
    link.connect();
    await waitFor(() => states.some((s) => s.online === true && s.ready === false), 4000);
    const notReadyLogin = await link.login(adminPass);
    assert.equal(notReadyLogin.ok, false);
    assert.equal(notReadyLogin.code, 6);
    const notReadyCmd = await link.cmd("SETPW", ["123456"]);
    assert.equal(notReadyCmd.ok, false);
    assert.equal(notReadyCmd.code, 8);
    rawSocket.destroy();
    rawSocket = null;
    await sleep(150);

    // 3. 真机路径：TLS1.3 双向证书 + 指纹 + HELLO → SYNC → STAT → ready。
    fixture = new NetAdminFixture(exe, { LOCK_TEST_ADMIN_PASSWORD: adminPass });
    assert.equal((await fixture.ping()).ok, 1);
    const sock = await connectTls(tcpPort, certs);
    dev = new HostV6Device({ socket: sock, fixture, deviceId, adminPassword: adminPass });
    dev.start();
    await waitFor(() => states.some((s) => s.online === true && s.ready === true), 6000);

    // STAT 校准来自真实 C 状态：初始 4 张演示卡、1 枚演示指纹。
    const stat0 = await link.cmd("STAT");
    assert.equal(stat0.ok, true);
    assert.deepEqual(stat0.args, ["0", "4", "1"]);

    // 未登录不得执行管理指令；设备侧也不得改密。
    const unauth = await link.cmd("SETPW", ["123456"]);
    assert.equal(unauth.ok, false);
    assert.equal(unauth.code, 8);

    // 4. 管理登录：错误口令 8；正确口令成功。
    const badLogin = await link.login("wrong-admin-pass-2026");
    assert.equal(badLogin.ok, false);
    assert.equal(badLogin.code, 8);
    const login = await link.login(adminPass);
    assert.equal(login.ok, true);

    // 5. SETPW：真实 C 改密 + 绑定用户 + 真实本地 PIN 认证验证。
    const setpw1 = await link.cmd("SETPW", ["123456"]);
    assert.equal(setpw1.ok, true);
    assert.deepEqual((await link.cmd("PWINFO")).args, ["--"]);

    assert.equal((await fixture.userAdd(1, "HostUser")).rc, 0);
    const setpw2 = await link.cmd("SETPW", ["654321", "1"]);
    assert.equal(setpw2.ok, true);
    assert.deepEqual((await link.cmd("PWINFO")).args, ["1"]);

    await fixture.type("654321");
    await fixture.advance(800);
    const pinUnlock = await waitFor(() => events.find((e) => e.name === "UNLOCK" && e.args[0] === "P"), 3000);
    assert.equal(pinUnlock.args[1], "1", "新 PIN 开锁事件应携带绑定用户 1");
    await fixture.advance(6500);

    // 6. CARDADD：先 WAIT（受理≠完成），录入期间 BUSY，贴卡后真实终态事件。
    events.length = 0;
    const cardAdd = await link.cmd("CARDADD", ["1"]);
    assert.equal(cardAdd.ok, true);
    assert.deepEqual(cardAdd.args, ["WAIT"]);
    assert.equal(cardAdd.payload?.status, "WAIT");
    await sleep(250);
    assert.equal(events.some((e) => e.name === "CARDADD"), false, "WAIT 后未贴卡不得出现完成事件");
    const busy = await link.cmd("SETPW", ["222222"]);
    assert.equal(busy.ok, false);
    assert.equal(busy.code, 1, "录入期间其他管理指令应 BUSY");

    await fixture.card("A1B2C3D4");
    await fixture.advance(300);
    const cardDone = await waitFor(() => events.find((e) => e.name === "CARDADD"), 5000);
    assert.deepEqual(cardDone.args, ["OK", "A1B2C3D4"]);
    await fixture.cardRemove();
    await fixture.advance(300);
    await waitFor(async () => {
      const s = await link.cmd("STAT");
      return s.ok && s.args[1] === "5";
    }, 3000);
    const list1 = await link.cmd("CARDLIST", ["0"]);
    assert.equal(list1.ok, true);
    assert.ok(list1.args.includes("A1B2C3D4,1"));

    // 7. CARDDEL：同步终态。
    const cardDel = await link.cmd("CARDDEL", ["A1B2C3D4"]);
    assert.equal(cardDel.ok, true);
    assert.deepEqual(cardDel.args, []);
    const list2 = await link.cmd("CARDLIST", ["0"]);
    assert.equal(list2.args.some((x) => x.startsWith("A1B2C3D4,")), false);
    assert.equal((await link.cmd("STAT")).args[1], "4");

    // 8. FPADD：WAIT 与完成分开，真实 C 选空闲页并回报 FPADD OK <page>。
    events.length = 0;
    await fixture.fpDelay(150);
    const fpAdd = await link.cmd("FPADD");
    assert.equal(fpAdd.ok, true);
    assert.deepEqual(fpAdd.args, ["WAIT"]);
    assert.equal(events.some((e) => e.name === "FPADD"), false, "WAIT 不等于录入完成");
    const fpDone = await waitFor(() => events.find((e) => e.name === "FPADD"), 6000);
    assert.deepEqual(fpDone.args, ["OK", "1"]);
    assert.equal((await link.cmd("STAT")).args[2], "2");
    assert.ok((await link.cmd("FPLIST", ["0"])).args.includes("1,--"));
    await fixture.fpDelay(0);

    // 9. FPDEL：协议成功结果为空，设备必须等真实删除终态后才回包；无 FPADD 事件。
    events.length = 0;
    await fixture.fpDelay(150);
    const fpDel = await link.cmd("FPDEL", ["1"], 5000);
    assert.equal(fpDel.ok, true);
    assert.deepEqual(fpDel.args, []);
    assert.equal(events.some((e) => e.name === "FPADD"), false);
    assert.equal((await link.cmd("STAT")).args[2], "1");
    assert.equal((await link.cmd("FPLIST", ["0"])).args.includes("1,--"), false);
    await fixture.fpDelay(0);

    // 10. UNLOCK：待机受理，真实 C U 路径产生 UNLOCK 事件（不伪造成功）。
    events.length = 0;
    await waitFor(async () => (await fixture.stat()).state === 0, 3000);
    const unlock = await link.cmd("UNLOCK");
    assert.equal(unlock.ok, true);
    assert.deepEqual(unlock.args, []);
    const unlockEv = await waitFor(() => events.find((e) => e.name === "UNLOCK"), 3000);
    assert.equal(unlockEv.args[0], "U");
    await fixture.advance(6500);

    // 11. 失效会话：设备侧会话被清除后，管理指令不得执行；网关撤销授权。
    events.length = 0;
    await fixture.sessionClear();
    const stale = await link.cmd("SETPW", ["333333"]);
    assert.equal(stale.ok, false);
    assert.equal(stale.code, 8);
    assert.ok(errors.some((e) => e.code === 8), "会话失效应通知页面重新登录");
    assert.deepEqual((await fixture.pwinfo()).user, 1, "失效会话的改密不得落到设备");

    // 12. 重连不误执行：WAIT 待决期间断开设备 → 取消真实 C 管理操作，重连后不重放旧写指令。
    const login2 = await link.login(adminPass);
    assert.equal(login2.ok, true);
    events.length = 0;
    const pendingAdd = await link.cmd("CARDADD", []);
    assert.equal(pendingAdd.ok, true);
    assert.deepEqual(pendingAdd.args, ["WAIT"]);
    dev.close();
    await sleep(200);
    assert.equal((await fixture.adminStatus()).active, 0, "断开后设备侧异步管理操作应取消");
    assert.equal((await fixture.adminStatus()).lastRc, -20);

    // 重连：新连接重新 HELLO/SYNC/STAT 就绪；旧 WAIT 不产生完成事件、不重发。
    const sock2 = await connectTls(tcpPort, certs);
    dev = new HostV6Device({ socket: sock2, fixture, deviceId, adminPassword: adminPass });
    dev.start();
    await waitFor(() => states.filter((s) => s.ready === true).length >= 2, 6000);
    await sleep(400);
    assert.equal(events.some((e) => e.name === "CARDADD"), false, "重连后不得补发旧录入完成事件");
    assert.equal((await fixture.stat()).cards, 4, "旧 CARDADD 不得在重连后误执行");
    const login3 = await link.login(adminPass);
    assert.equal(login3.ok, true);
    assert.deepEqual((await link.cmd("PWINFO")).args, ["1"]);

    // 网关日志不得泄漏管理口令。
    assert.equal(gw.output().includes(adminPass), false);
  } finally {
    dev?.close();
    rawSocket?.destroy();
    badSocket?.destroy();
    fixture?.stop();
    link.close();
    globalThis.WebSocket = oldWs;
    globalThis.location = oldLocation;
    gw.child.kill();
    await sleep(200);
    if (gw.child.exitCode === null) gw.child.kill("SIGKILL");
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

// 第 43 轮跨模块联调（N3/L2）：真实网页 Link → Node 网关（TLS1.3 双向认证 + 指纹）
// → 主机设备适配 → 真实 C lock_integ（lock_access / lock_pin_policy / 夹具 SIM 持久存储）。
// 覆盖：管理认证、普通改密（6→12 位前导零）、MODE PEEK 防窥开关、TEMPPW ADD/LIST/详情/DEL/CLR、
// 临时码有限次扣减与耗尽、重启（模拟断电复位）后凭据/防窥/余量保持，以及网关日志不泄漏口令。
test("v0.4.0 L2/N3 主机互通：临时码/防窥/长码改密/重启持久化（真实 TLS 网关 + 真实 C）", { skip: FIXTURE_SKIP }, async (t) => {
  const exe = FIXTURE_EXE;
  assert.ok(fs.existsSync(exe), `缺少主机 fixture：${exe}（先运行 bash tools/run-net-admin-fixture.sh）`);

  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "lock-v6-admin-temp-"));
  const certs = makeCerts(tmp);
  const [tcpPort, webPort] = await Promise.all([freePort(), freePort()]);
  const dataDir = path.join(tmp, "data");
  const deviceId = "lock-net-01";
  const adminPass = "host-net-admin-2026";
  const gw = await startGateway(certs, tcpPort, webPort, dataDir, deviceId);

  const oldWs = globalThis.WebSocket;
  const oldLocation = globalThis.location;
  globalThis.WebSocket = WebSocket;
  globalThis.location = new URL(gw.base);
  const { Link, bindReplies } = await import("../../web/ws.js");
  const link = new Link();
  bindReplies(link);
  const events = [];
  const states = [];
  link.on("event", (m) => events.push({ name: m.name, args: m.args, ts: m.ts }));
  link.on("state", (m) => states.push(m));
  link.on("error", () => {});

  let fixture = null;
  let dev = null;

  const unlockBy = (method) => waitFor(() => events.find((e) => e.name === "UNLOCK" && e.args[0] === method), 3000);
  const denyOnce = () => waitFor(() => events.find((e) => e.name === "DENY"), 3000);

  try {
    fixture = new NetAdminFixture(exe, { LOCK_TEST_ADMIN_PASSWORD: adminPass });
    assert.equal((await fixture.ping()).ok, 1);
    const sock = await connectTls(tcpPort, certs);
    // firmware 后缀 -p12：网关对已认证 HELLO 放行 6～12 位 PIN（与板端一致）。
    dev = new HostV6Device({ socket: sock, fixture, deviceId, firmware: "0.4.0-host-p12", adminPassword: adminPass });
    dev.start();
    link.connect();
    await waitFor(() => states.some((s) => s.online === true && s.ready === true), 6000);

    // 1) 管理认证：错误口令 8，正确口令登录。
    const bad = await link.login("wrong-admin-pass-2026");
    assert.equal(bad.ok, false);
    assert.equal(bad.code, 8);
    const login1 = await link.login(adminPass);
    assert.equal(login1.ok, true);

    // Simulate an actual persistence rejection in the C management path.
    await fixture.storeFail(1);
    assert.equal((await link.cmd("MODE", ["PEEK", "1"])).code, 14);
    assert.deepEqual((await link.cmd("MODE", ["PEEK"])).args, ["0"]);
    assert.equal((await link.cmd("SETPW", ["001243"])).code, 14);
    await fixture.storeFail(0);

    // 2) 普通码先设为 6 位（旧版兼容长度），本地键盘验证。
    let r = await link.cmd("SETPW", ["246810"]);
    assert.equal(r.ok, true);
    events.length = 0;
    await fixture.type("246810");
    await fixture.advance(800);
    await unlockBy("P");
    await fixture.advance(6500);

    // 3) 防窥默认关闭；未登录/未开启不得改变。
    r = await link.cmd("MODE", ["PEEK"]);
    assert.equal(r.ok, true);
    assert.deepEqual(r.args, ["0"]);

    // 4) 临时码签发：与普通码同值或包含完整普通码 → CONFLICT 10（即使防窥关闭）。
    const nowSec = Math.floor(Date.now() / 1000);
    const expire = String(nowSec + 600);
    r = await link.cmd("TEMPPW", ["ADD", "99246810", expire, "2"]);
    assert.equal(r.ok, false);
    assert.equal(r.code, 10);
    r = await link.cmd("TEMPPW", ["ADD", "246810", expire, "2"]);
    assert.equal(r.ok, false);
    assert.equal(r.code, 10);

    // 5) 签发带前导零的 8 位临时码；LIST / 详情（按索引，绝不回显 PIN）。
    r = await link.cmd("TEMPPW", ["ADD", "00098765", expire, "2"]);
    assert.equal(r.ok, true);
    assert.deepEqual(r.args, []);
    r = await link.cmd("TEMPPW", ["LIST"]);
    assert.deepEqual(r.args, ["1"]);
    r = await link.cmd("TEMPPW", ["0"]);
    assert.equal(r.ok, true);
    const ref = r.args[0];
    assert.match(ref, /^t[0-9a-f]{16}$/);
    assert.deepEqual(r.args.slice(1), [expire, "2", "2"]);

    // 6) 开启防窥：混串输入按普通码真实长度滑窗命中；查询与设置一致。
    r = await link.cmd("MODE", ["PEEK", "1"]);
    assert.equal(r.ok, true);
    assert.deepEqual(r.args, []);
    r = await link.cmd("MODE", ["PEEK"]);
    assert.deepEqual(r.args, ["1"]);
    events.length = 0;
    await fixture.type("9124681088"); // 16 位内，含连续 246810 窗口
    await fixture.advance(800);
    await unlockBy("P");
    await fixture.advance(6500);

    // 7) 临时码本地认证：精确匹配，仅扣一次并记 T 事件（不走防窥）。
    events.length = 0;
    await fixture.type("00098765");
    await fixture.advance(800);
    await unlockBy("T");
    await fixture.advance(6500);
    r = await link.cmd("TEMPPW", ["0"]);
    assert.deepEqual(r.args.slice(1), [expire, "2", "1"]);

    // 8) 模拟断电复位（SIM store 保留）：重新对时并登录后，防窥/临时码余量/普通码均保持。
    await fixture.reset();
    await fixture.clock(nowSec, 1);
    const login2 = await link.login(adminPass);
    assert.equal(login2.ok, true);
    r = await link.cmd("MODE", ["PEEK"]);
    assert.deepEqual(r.args, ["1"]);
    r = await link.cmd("TEMPPW", ["0"]);
    assert.deepEqual(r.args, [ref, expire, "2", "1"]);

    // 9) 用掉最后一次后耗尽并拒绝；重启后不复活。
    events.length = 0;
    await fixture.type("00098765");
    await fixture.advance(800);
    await unlockBy("T");
    await fixture.advance(6500);
    r = await link.cmd("TEMPPW", ["LIST"]);
    assert.deepEqual(r.args, ["0"]);
    events.length = 0;
    await fixture.type("00098765");
    await fixture.advance(800);
    await denyOnce();
    await fixture.advance(2500);

    // 10) 新增两条 → 删除其中一条 → 不存在 ref 返回 4 → CLR 清空，普通码不受影响。
    r = await link.cmd("TEMPPW", ["ADD", "111000", expire, "0"]);
    assert.equal(r.ok, true);
    r = await link.cmd("TEMPPW", ["ADD", "222000", expire, "0"]);
    assert.equal(r.ok, true);
    r = await link.cmd("TEMPPW", ["LIST"]);
    assert.deepEqual(r.args, ["2"]);
    r = await link.cmd("TEMPPW", ["0"]);
    assert.equal(r.ok, true);
    const refA = r.args[0];
    assert.deepEqual(r.args.slice(1), [expire, "0", "0"]); // 不限次 left 为 0
    r = await link.cmd("TEMPPW", ["1"]);
    assert.equal(r.ok, true);
    const refB = r.args[0];
    assert.notEqual(refB, refA);
    r = await link.cmd("TEMPPW", ["DEL", refA]);
    assert.equal(r.ok, true);
    assert.deepEqual(r.args, []);
    r = await link.cmd("TEMPPW", ["LIST"]);
    assert.deepEqual(r.args, ["1"]);
    r = await link.cmd("TEMPPW", ["0"]);
    assert.equal(r.args[0], refB);
    r = await link.cmd("TEMPPW", ["DEL", refA]);
    assert.equal(r.ok, false);
    assert.equal(r.code, 4);
    r = await link.cmd("TEMPPW", ["CLR"]);
    assert.equal(r.ok, true);
    assert.deepEqual(r.args, []);
    r = await link.cmd("TEMPPW", ["LIST"]);
    assert.deepEqual(r.args, ["0"]);

    // 11) 普通改密到 12 位带前导零：旧码拒绝、新码生效。
    r = await link.cmd("SETPW", ["000123456789"]);
    assert.equal(r.ok, true);
    events.length = 0;
    await fixture.type("246810");
    await fixture.advance(800);
    await denyOnce();
    await fixture.advance(2500);
    events.length = 0;
    await fixture.type("000123456789");
    await fixture.advance(800);
    await unlockBy("P");
    await fixture.advance(6500);

    // 12) 再次重启后新码仍有效（持久化）；关闭防窥并重启后设置保持关闭。
    await fixture.reset();
    await fixture.clock(nowSec, 1);
    const login3 = await link.login(adminPass);
    assert.equal(login3.ok, true);
    events.length = 0;
    await fixture.type("000123456789");
    await fixture.advance(800);
    await unlockBy("P");
    await fixture.advance(6500);
    r = await link.cmd("MODE", ["PEEK", "0"]);
    assert.equal(r.ok, true);
    await fixture.reset();
    await fixture.clock(nowSec, 1);
    const login4 = await link.login(adminPass);
    assert.equal(login4.ok, true);
    r = await link.cmd("MODE", ["PEEK"]);
    assert.deepEqual(r.args, ["0"]);
    events.length = 0;
    await fixture.type("9124681088");
    await fixture.advance(800);
    await denyOnce();
    await fixture.advance(2500);

    // 网关日志不得泄漏管理口令或 PIN。
    assert.equal(gw.output().includes(adminPass), false);
    assert.equal(gw.output().includes("00098765"), false);
    assert.equal(gw.output().includes("000123456789"), false);
  } finally {
    dev?.close();
    fixture?.stop();
    link.close();
    globalThis.WebSocket = oldWs;
    globalThis.location = oldLocation;
    gw.child.kill();
    await sleep(200);
    if (gw.child.exitCode === null) gw.child.kill("SIGKILL");
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});
