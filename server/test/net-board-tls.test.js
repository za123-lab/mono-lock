// 板端链路主机验证（本轮新增代码）：
//   C 侧 net_tls.c + net_board.c + net_auth.c + vendored Mbed TLS 3.6.8 最小配置
//   → 真实 Node 网关（TLS 1.3 双向证书 + 指纹 + HELLO/SYNC/STAT 就绪）
//   → 网页 Link 发 AUTH / SETPW / CARDADD / CARDDEL / FPADD / FPDEL / UNLOCK。
//
// 说明：主机用 socket 代替 ESP-01 + net_esp_sta；管理结果用脚本化回调代替 01 的
//       rtos_admin/lock_integ（真实 C 管理链路见 v6-host-e2e.test.js）；不替代实板验收。
// 运行：bash tools/run-net-v6-tests.sh（先构建 net_host_client），再
//       node --test server/test/net-board-tls.test.js
import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import crypto from "node:crypto";
import { execFileSync, spawn } from "node:child_process";
import { fileURLToPath } from "node:url";
import { WebSocket } from "ws";
import { createPki, pbkdf2 } from "../../tools/net-provision.mjs";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const ADMIN_PASS = "board-net-admin-2026";

function clientExe() {
  const name = process.platform === "win32" ? "net_host_client.exe" : "net_host_client";
  return path.join(ROOT, "firmware", "build", "sim", name);
}
const CLIENT_EXE = clientExe();
/* 干净 CI（GitHub Actions server job）不构建 C fixture：缺失时明确跳过，不把缺夹具误报为失败。 */
const CLIENT_SKIP = fs.existsSync(CLIENT_EXE)
  ? false : "net_host_client 未构建；先运行 bash tools/run-net-v6-tests.sh";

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

async function startGateway(certs, tcpPort, webPort, dataDir, deviceId) {
  const child = spawn(process.execPath, [
    "server/index.js", "--tcp", String(tcpPort), "--web", String(webPort), "--data", dataDir,
  ], {
    cwd: ROOT,
    env: {
      ...process.env,
      MOCK: "",
      LOCK_ID: deviceId,
      LOCK_CA: certs.caCert,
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

function spawnClient({ port, certDir, deviceId, deviceCert, deviceKey, extra = [] }) {
  const args = [
    "--host", "127.0.0.1",
    "--port", String(port),
    "--ca", path.join(certDir, "ca.crt"),
    "--cert", deviceCert ?? path.join(certDir, "device.crt"),
    "--key", deviceKey ?? path.join(certDir, "device.key"),
    "--server-name", "lock-gateway.local",
    "--device-id", deviceId,
    "--firmware", "0.4.0-mcu",
    "--pw-salt", globalThis.__netSalt,
    "--pw-hash", globalThis.__netHash,
    "--pw-iter", "4096",
    ...extra,
  ];
  const child = spawn(clientExe(), args, { stdio: ["ignore", "pipe", "pipe"] });
  let stdout = "";
  let stderr = "";
  child.stdout.on("data", (d) => { stdout += d; });
  child.stderr.on("data", (d) => { stderr += d; });
  const exited = new Promise((resolve) => {
    child.once("exit", (code, signal) => resolve({ code, signal }));
  });
  return { child, exited, stdout: () => stdout, stderr: () => stderr };
}

test("net-provision 工具：本地生成 EC 证书与配对头（不落明文管理口令/密钥不入库路径）", () => {
  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "lock-prov-"));
  const outDir = path.join(tmp, "secrets");
  const header = path.join(tmp, "net_provision.local.h");
  const cli = path.join(ROOT, "tools", "net-provision.mjs");
  const run = (args) => execFileSync(process.execPath, [cli, ...args], { cwd: ROOT, encoding: "utf8" });

  run([
    "init", "--out", outDir, "--header", header,
    "--device-id", "lock-net-01", "--firmware", "0.4.0-mcu",
    "--gateway-host", "127.0.0.1", "--gateway-port", "4001", "--gateway-name", "lock-gateway.local",
    "--ssid", "DemoWiFi", "--wifi-password", "demo-wifi-pass", "--admin-password", ADMIN_PASS,
  ]);
  assert.ok(fs.existsSync(header));
  const h1 = fs.readFileSync(header, "utf8");
  assert.ok(!h1.includes(ADMIN_PASS), "头文件不得包含管理口令明文");
  assert.ok(h1.includes("#define NET_PROVISION_ENABLED 1"));
  assert.ok(h1.includes("#define NET_CFG_ADMIN_SALT_HEX"));
  assert.ok(h1.includes("#define NET_CFG_ADMIN_HASH_HEX"));
  assert.ok(h1.includes("BEGIN CERTIFICATE") && h1.includes("BEGIN EC PRIVATE KEY"));
  assert.ok(h1.includes("NET_CFG_WIFI_SSID \"DemoWiFi\""));
  const salt1 = h1.match(/NET_CFG_ADMIN_SALT_HEX "([0-9A-F]+)"/)[1];
  const hash1 = h1.match(/NET_CFG_ADMIN_HASH_HEX "([0-9A-F]+)"/)[1];
  assert.equal(hash1.length, 64);

  // wifi 更新：改 SSID/口令但保留管理哈希与设备证书。
  run(["wifi", "--out", outDir, "--header", header, "--ssid", "NewWiFi", "--wifi-password", "new-wifi-pass-123"]);
  const h2 = fs.readFileSync(header, "utf8");
  assert.ok(h2.includes("NET_CFG_WIFI_SSID \"NewWiFi\""));
  assert.ok(h2.includes("NET_CFG_WIFI_PASSWORD \"new-wifi-pass-123\""));
  assert.equal(h2.match(/NET_CFG_ADMIN_SALT_HEX "([0-9A-F]+)"/)[1], salt1);
  assert.equal(h2.match(/NET_CFG_ADMIN_HASH_HEX "([0-9A-F]+)"/)[1], hash1);
  assert.ok(fs.existsSync(path.join(outDir, "gateway.env")));
});

test("板端 C 链路（net_tls + net_board + net_auth）：真实 TLS1.3 双向认证 + v6 管理链路", { skip: CLIENT_SKIP }, async (t) => {
  const exe = CLIENT_EXE;
  assert.ok(fs.existsSync(exe), `缺少 ${exe}（先运行 bash tools/run-net-v6-tests.sh）`);

  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), "lock-board-tls-"));
  const certDir = path.join(tmp, "certs");
  const deviceId = "lock-net-01";
  const pki = createPki(certDir, { deviceId, gatewayHost: "127.0.0.1", gatewayName: "lock-gateway.local" });
  const salt = crypto.randomBytes(16);
  const hash = pbkdf2(ADMIN_PASS, salt, 4096);
  globalThis.__netSalt = salt.toString("hex").toUpperCase();
  globalThis.__netHash = hash.toString("hex").toUpperCase();

  const [tcpPort, webPort] = await Promise.all([freePort(), freePort()]);
  const gw = await startGateway(pki, tcpPort, webPort, path.join(tmp, "data"), deviceId);
  const children = [];
  const spawnC = (opts) => {
    const c = spawnClient({ port: tcpPort, certDir, deviceId, ...opts });
    children.push(c);
    return c;
  };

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
  link.on("hello", (m) => { if (m.device) states.push({ ...m.device }); });

  let dev = null;
  try {
    // 1. 未可信时间：TLS 层必须拒绝握手（NET_TLS_ERR_TIME=-3）。
    {
      const c = spawnC({ extra: ["--untrusted-time"] });
      const r = await Promise.race([c.exited, sleep(4000).then(() => null)]);
      if (r === null) c.child.kill();
      assert.ok(r !== null && r.code === 3, `untrusted-time 应以 3 退出，实际 ${JSON.stringify(r)}`);
      assert.match(c.stdout(), /TLS_ERROR -3/);
    }

    // 2. 服务端名称不匹配：证书名称校验失败，必须断开。
    {
      const c = spawnC({ extra: ["--server-name", "wrong-name.local"] });
      const r = await Promise.race([c.exited, sleep(4000).then(() => null)]);
      if (r === null) c.child.kill();
      assert.ok(r !== null && r.code === 3, `错误 server-name 应以 3 退出，实际 ${JSON.stringify(r)}`);
      assert.match(c.stdout(), /TLS_ERROR/);
    }

    // 3. 未登记指纹的设备证书（CA 合法）：网关握手后按指纹断开，板端不得就绪。
    {
      const d2 = path.join(tmp, "dev2");
      fs.mkdirSync(d2, { recursive: true });
      execFileSync("openssl", ["ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", "device.key"], { cwd: d2 });
      execFileSync("openssl", ["req", "-new", "-key", "device.key", "-out", "device.csr", "-subj", "/CN=other-device"], { cwd: d2 });
      fs.writeFileSync(path.join(d2, "ext"), "basicConstraints=CA:FALSE\nkeyUsage=digitalSignature\nextendedKeyUsage=clientAuth\n");
      execFileSync("openssl", ["x509", "-req", "-in", "device.csr", "-CA", path.join(certDir, "ca.crt"),
        "-CAkey", path.join(certDir, "ca.key"), "-CAcreateserial", "-out", "device.crt", "-days", "2",
        "-sha256", "-extfile", "ext"], { cwd: d2 });
      const c = spawnC({ extra: ["--cert", path.join(d2, "device.crt"), "--key", path.join(d2, "device.key")] });
      const r = await Promise.race([c.exited, sleep(5000).then(() => null)]);
      if (r === null) c.child.kill();
      assert.ok(r !== null && r.code === 3, "未登记指纹证书不得保持连接");
    }

    // 4. 真机路径：TLS 1.3 双向认证 → HELLO → SYNC → STAT → ready。
    dev = spawnC({});
    await waitFor(() => dev.stdout().includes("STATE BOARD_READY"), 8000);
    assert.match(dev.stdout(), /pool_max=\d+/);
    link.connect();
    try {
      await waitFor(() => states.some((s) => s.online === true && s.ready === true), 6000);
    } catch (e) {
      throw new Error(`ready wait failed\nstates=${JSON.stringify(states)}\ndev=${dev.stdout()}\ndev_err=${dev.stderr()}\ngw=${gw.output()}`);
    }

    const stat0 = await link.cmd("STAT");
    assert.equal(stat0.ok, true);
    assert.deepEqual(stat0.args, ["0", "2", "1"]);

    // 未登录不得执行管理指令。
    const unauth = await link.cmd("SETPW", ["123456"]);
    assert.equal(unauth.ok, false);
    assert.equal(unauth.code, 8);

    // 5. 管理登录：错误口令 8；正确口令成功（AUTH 由板端 PBKDF2 验证）。
    const badLogin = await link.login("wrong-admin-pass-2026");
    assert.equal(badLogin.ok, false);
    assert.equal(badLogin.code, 8);
    const login = await link.login(ADMIN_PASS);
    assert.equal(login.ok, true);
    assert.match(dev.stdout(), /SESSION_OPEN/);

    // 6. SETPW：真实终态后才回包；PWINFO 反映绑定用户；失败错误码映射。
    assert.equal((await link.cmd("SETPW", ["123456"])).ok, true);
    assert.deepEqual((await link.cmd("PWINFO")).args, ["--"]);
    assert.equal((await link.cmd("SETPW", ["654321", "7"])).ok, true);
    assert.deepEqual((await link.cmd("PWINFO")).args, ["7"]);
    const badPin = await link.cmd("SETPW", ["000000"]);
    assert.equal(badPin.ok, false);
    assert.equal(badPin.code, 7);
    const badUser = await link.cmd("SETPW", ["111111", "999"]);
    assert.equal(badUser.ok, false);
    assert.equal(badUser.code, 13);
    const failedSave = await link.cmd("SETPW", ["111111", "998"]);
    assert.equal(failedSave.code, 14);
    assert.deepEqual((await link.cmd("PWINFO")).args, ["7"]);
    assert.equal((await link.cmd("CARDCLR")).code, 15);

    // 7. CARDADD：先 WAIT，终态事件到达；期间其他管理指令 BUSY。
    events.length = 0;
    const cardAdd = await link.cmd("CARDADD", ["7"]);
    assert.equal(cardAdd.ok, true);
    assert.deepEqual(cardAdd.args, ["WAIT"]);
    assert.equal(cardAdd.payload?.status, "WAIT");
    const busy = await link.cmd("SETPW", ["222222"]);
    assert.equal(busy.ok, false);
    assert.equal(busy.code, 1);
    const cardDone = await waitFor(() => events.find((e) => e.name === "CARDADD"), 3000);
    assert.deepEqual(cardDone.args, ["OK", "1A2B3C4D"]);
    assert.equal((await link.cmd("STAT")).args[1], "3");

    // 8. CARDDEL：成功与不存在错误码。
    assert.deepEqual((await link.cmd("CARDDEL", ["1A2B3C4D"])).args, []);
    assert.equal((await link.cmd("STAT")).args[1], "2");
    const delMiss = await link.cmd("CARDDEL", ["00000000"]);
    assert.equal(delMiss.ok, false);
    assert.equal(delMiss.code, 4);

    // 9. FPADD：WAIT + 终态事件；FPDEL：等真实终态后才回包。
    events.length = 0;
    const fpAdd = await link.cmd("FPADD");
    assert.equal(fpAdd.ok, true);
    assert.deepEqual(fpAdd.args, ["WAIT"]);
    const fpDone = await waitFor(() => events.find((e) => e.name === "FPADD"), 3000);
    assert.deepEqual(fpDone.args, ["OK", "3"]);
    assert.equal((await link.cmd("STAT")).args[2], "2");
    const fpDel = await link.cmd("FPDEL", ["3"], 5000);
    assert.equal(fpDel.ok, true);
    assert.deepEqual(fpDel.args, []);
    assert.equal((await link.cmd("STAT")).args[2], "1");
    const fpDelMiss = await link.cmd("FPDEL", ["999"], 5000);
    assert.equal(fpDelMiss.ok, false);
    assert.equal(fpDelMiss.code, 5);

    // 10. UNLOCK：转共享入口，待机受理。
    const unlock = await link.cmd("UNLOCK");
    assert.equal(unlock.ok, true);
    assert.deepEqual(unlock.args, []);

    // 10b. MODE PEEK + TEMPPW 全命令（板端 op8..14，经真实 C net_board.c 协议 + 真实 Node 网关）：
    //      查询/设置、ADD/LIST/详情/DEL/CLR、长码透传与冲突错误映射。
    assert.deepEqual((await link.cmd("MODE", ["PEEK"])).args, ["0"], "MODE 默认关闭");
    assert.deepEqual((await link.cmd("MODE", ["PEEK", "1"])).args, [], "MODE 设置开启空结果");
    assert.deepEqual((await link.cmd("MODE", ["PEEK"])).args, ["1"], "MODE 查询反映设置");
    // 12 位含前导零临时码：设备已声明 -p12，完整透传。
    assert.deepEqual((await link.cmd("TEMPPW", ["ADD", "001234567890", "1798300000", "5"])).args, []);
    assert.deepEqual((await link.cmd("TEMPPW", ["LIST"])).args, ["1"]);
    assert.deepEqual((await link.cmd("TEMPPW", ["0"])).args, ["t0123456789abcdef", "1798300000", "5", "5"]);
    // 旧六位兼容：旧码同样可签发。
    assert.deepEqual((await link.cmd("TEMPPW", ["ADD", "123456", "1798300000", "0"])).args, []);
    assert.deepEqual((await link.cmd("TEMPPW", ["LIST"])).args, ["2"]);
    const tempDup = await link.cmd("TEMPPW", ["ADD", "999999", "1798300000", "0"]);
    assert.equal(tempDup.ok, false);
    assert.equal(tempDup.code, 10, "重复临时码 → CONFLICT 10");
    assert.deepEqual((await link.cmd("TEMPPW", ["DEL", "t0123456789abcdef"])).args, []);
    const tempGone = await link.cmd("TEMPPW", ["0"]);
    assert.equal(tempGone.ok, false);
    assert.equal(tempGone.code, 4, "删除后详情不存在 → CARD_NF 4");
    assert.deepEqual((await link.cmd("TEMPPW", ["CLR"])).args, []);
    assert.deepEqual((await link.cmd("TEMPPW", ["LIST"])).args, ["0"]);

    // 11. 重连：断线清会话/待决；重连重新 HELLO/SYNC/STAT，不重放旧写操作与终态事件。
    const eventCountBefore = events.length;
    const oldPid = dev.child.pid;
    const seenBase = states.length;
    dev.child.kill();
    await dev.exited;
    await waitFor(() => states.slice(seenBase).some((s) => s.online === false), 5000).catch(() => null);
    dev = spawnC({});
    await waitFor(() => dev.stdout().includes("STATE BOARD_READY"), 8000);
    // 只依据「重连后新增的 state」判定新连接就绪：须先出现 down，再出现 online+ready。
    // 原实现用累计 ready 次数（>=2），旧连接的旧 ready 记录可能被计入，存在时序竞态（docs/42 §8.5）。
    await waitFor(() => {
      const seq = states.slice(seenBase);
      const last = seq[seq.length - 1];
      return seq.some((s) => s.online === false) &&
        Boolean(last && last.online === true && last.ready === true);
    }, 8000);
    await sleep(400);
    assert.equal(events.length, eventCountBefore, "重连不得重放旧的终态事件");
    assert.deepEqual((await link.cmd("STAT")).args, ["0", "2", "1"], "重连后状态不变，未重放写指令");
    // 旧会话不得继续使用：未重新登录时管理指令被拒。
    const stale = await link.cmd("SETPW", ["333333"]);
    assert.equal(stale.ok, false);
    assert.equal(stale.code, 8);
    assert.notEqual(dev.child.pid, oldPid);

    // 12. AUTH 连续失败 5 次锁定：第 5 次 code 11；锁定期内正确口令也 11。
    const codes = [];
    for (let i = 0; i < 5; i++) {
      const r = await link.login("wrong-admin-pass-2026");
      codes.push(r.ok ? 0 : r.code);
    }
    assert.deepEqual(codes, [8, 8, 8, 8, 11]);
    const locked = await link.login(ADMIN_PASS);
    assert.equal(locked.ok, false);
    assert.equal(locked.code, 11);

    // 重启板端进程（主机替身锁定在内存；板端由 BKP DR2/DR3 持久化，见 port 实现与单测）。
    const seenBase2 = states.length;
    dev.child.kill();
    await dev.exited;
    dev = spawnC({});
    await waitFor(() => dev.stdout().includes("STATE BOARD_READY"), 8000);
    await waitFor(() => {
      const seq = states.slice(seenBase2);
      const last = seq[seq.length - 1];
      return seq.some((s) => s.online === false) &&
        Boolean(last && last.online === true && last.ready === true);
    }, 8000);
    const relogin = await link.login(ADMIN_PASS);
    assert.equal(relogin.ok, true);
  } finally {
    for (const c of children) {
      try { c.child.kill(); } catch { /* ignore */ }
    }
    try { link.close?.(); } catch { /* ignore */ }
    gw.child.kill();
    globalThis.WebSocket = oldWs;
    globalThis.location = oldLocation;
  }
});
