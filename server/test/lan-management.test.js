// 受控局域网管理入口测试（v0.5.0 P2/P3）：默认关闭、HTTPS/WSS、来源与权限隔离、
// 双端事件一致、重复开锁无额外动作、改密双端撤权。仅使用临时数据目录与临时自签证书。
import { pack } from "../../web/contract.mjs";
import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import https from "node:https";
import { spawn, execFileSync } from "node:child_process";
import { fileURLToPath } from "node:url";
import { WebSocket } from "ws";
import { loadConfig } from "../src/config.js";

const serverDir = fileURLToPath(new URL("..", import.meta.url));
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const ADMIN_PW = "test-admin-passphrase";
const NEW_PW = "new-admin-passphrase-2026";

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

/** 生成一次性测试证书（私钥只在临时目录，不进入仓库）。 */
async function makeCert(dir) {
  const key = path.join(dir, "lan.key");
  const cert = path.join(dir, "lan.crt");
  execFileSync("openssl", [
    "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-sha256",
    "-keyout", key, "-out", cert, "-days", "1",
    "-subj", "/CN=127.0.0.1",
    "-addext", "subjectAltName=IP:127.0.0.1",
    "-addext", "basicConstraints=critical,CA:TRUE",
  ], { stdio: "ignore" });
  return { keyPath: key, certPath: cert, certPem: await fs.readFile(cert, "utf8") };
}

function httpsRequest(port, ca, pathname, { method = "GET", headers = {}, insecure = false } = {}) {
  const options = { hostname: "127.0.0.1", port, path: pathname, method, headers };
  if (insecure) options.rejectUnauthorized = false;
  else Object.assign(options, { ca });
  return new Promise((resolve, reject) => {
    const req = https.request(options, (res) => {
      let body = "";
      res.setEncoding("utf8");
      res.on("data", (d) => { body += d; });
      res.on("end", () => resolve({ status: res.statusCode, headers: res.headers, body }));
    });
    req.on("error", reject);
    req.end();
  });
}

async function withLanServer(fn) {
  const [tcpPort, webPort, lanPort] = await Promise.all([freePort(), freePort(), freePort()]);
  const dataDir = await fs.mkdtemp(path.join(os.tmpdir(), "lock-lan-"));
  const { keyPath, certPath, certPem } = await makeCert(dataDir);
  const child = spawn(process.execPath, [
    "index.js", "--mock",
    "--tcp", String(tcpPort), "--web", String(webPort), "--data", dataDir,
    "--lan-enable", "--lan-bind", "127.0.0.1", "--lan-port", String(lanPort),
    "--lan-cert", certPath, "--lan-key", keyPath,
    "--lan-origin", `https://127.0.0.1:${lanPort}`,
  ], {
    cwd: serverDir,
    env: { ...process.env, MOCK_ADMIN_PASSWORD: ADMIN_PW, LOG_LEVEL: "warn", SESSION_MS: "300000" },
    stdio: ["ignore", "pipe", "pipe"],
  });
  let output = "";
  child.stdout.on("data", (d) => { output += d; });
  child.stderr.on("data", (d) => { output += d; });
  let lastError = "";
  let ready = false;
  for (let i = 0; i < 150; i++) {
    if (child.exitCode !== null) break;
    try {
      const local = await fetch(`http://127.0.0.1:${webPort}/api/health`);
      const lan = await httpsRequest(lanPort, certPem, "/api/health");
      if (local.ok && lan.status === 200) { ready = true; break; }
    } catch (err) {
      lastError = err?.message ?? String(err);
    }
    await sleep(80);
  }
  if (!ready) {
    child.kill();
    await fs.rm(dataDir, { recursive: true, force: true });
    throw new Error(`LAN server failed to start（exit=${child.exitCode}, last=${lastError}）:\n${output}`);
  }
  try {
    return await fn({ tcpPort, webPort, lanPort, cert: certPem, child, dataDir });
  } finally {
    child.kill();
    await sleep(150);
    if (child.exitCode === null) child.kill("SIGKILL");
    await fs.rm(dataDir, { recursive: true, force: true });
  }
}

function openWs(url, options = {}) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(url, options);
    const msgs = [];
    ws.on("message", (raw) => {
      try { msgs.push(JSON.parse(raw.toString("utf8"))); } catch { /* ignore */ }
    });
    ws.once("open", () => {
      const send = ({ args, ...msg }) => {
        if (args) msg.payload = pack("request", msg.cmd, args, true);
        ws.send(JSON.stringify(msg));
      };
      const waitFor = async (pred, ms = 15000, from = 0) => {
        const start = Date.now();
        while (Date.now() - start < ms) {
          const hit = msgs.slice(from).find(pred);
          if (hit) return hit;
          await sleep(25);
        }
        return null;
      };
      const waitReady = async (ms = 15000) => {
        const start = Date.now();
        while (Date.now() - start < ms) {
          const hit = msgs.find((m) =>
            (m.type === "hello" && m.device?.ready === true) ||
            (m.type === "state" && m.ready === true));
          if (hit) return true;
          await sleep(25);
        }
        return false;
      };
      resolve({ ws, msgs, send, waitFor, waitReady });
    });
    ws.once("error", reject);
  });
}

function connectExpectRejected(url, options = {}) {
  return new Promise((resolve) => {
    const ws = new WebSocket(url, options);
    let settled = false;
    const done = (result) => {
      if (settled) return;
      settled = true;
      resolve(result);
      try { ws.terminate(); } catch { /* 已断开 */ }
    };
    ws.once("open", () => done({ opened: true }));
    ws.once("unexpected-response", (_req, res) => done({ opened: false, status: res.statusCode }));
    ws.once("error", (err) => done({ opened: false, error: err.message }));
    setTimeout(() => done({ opened: false, timeout: true }), 4000);
  });
}

test("局域网入口默认关闭，危险配置 fail-closed", () => {
  const saved = {
    LAN_MANAGEMENT: process.env.LAN_MANAGEMENT,
    LAN_BIND: process.env.LAN_BIND,
    LAN_CERT: process.env.LAN_CERT,
    LAN_KEY: process.env.LAN_KEY,
    LAN_ORIGINS: process.env.LAN_ORIGINS,
  };
  try {
    delete process.env.LAN_MANAGEMENT;
    delete process.env.LAN_BIND;
    delete process.env.LAN_CERT;
    delete process.env.LAN_KEY;
    delete process.env.LAN_ORIGINS;
    assert.equal(loadConfig([]).lan.enabled, false, "默认必须关闭局域网入口");
    assert.throws(() => loadConfig(["--lan-enable", "--lan-bind", "0.0.0.0"]), /LAN_BIND/);
    assert.throws(() => loadConfig(["--lan-enable", "--lan-bind", "127.0.0.1", "--lan-port", "18443"]), /LAN_CERT/);
    assert.throws(() => loadConfig([
      "--lan-enable", "--lan-bind", "127.0.0.1", "--lan-port", "18443",
      "--lan-cert", "nope.crt", "--lan-key", "nope.key",
    ]), /不可读/);
  } finally {
    for (const [k, v] of Object.entries(saved)) {
      if (v === undefined) delete process.env[k]; else process.env[k] = v;
    }
  }
});

test("局域网 HTTPS/WSS：白名单、精确来源、权限隔离、双端一致与改密撤权", async () => {
  await withLanServer(async ({ webPort, lanPort, cert }) => {
    // 1) HTTPS 静态白名单 + 安全头
    const home = await httpsRequest(lanPort, cert, "/");
    assert.equal(home.status, 200);
    assert.match(home.body, /门序 MONO/);
    assert.match(String(home.headers["content-security-policy"]), /default-src 'none'/);
    assert.equal(home.headers["x-content-type-options"], "nosniff");
    for (const module of ["/roster.mjs", "/roster-ui.mjs", "/xlsx.mjs"]) {
      assert.equal((await httpsRequest(lanPort, cert, module)).status, 200, module);
    }
    assert.equal((await httpsRequest(lanPort, cert, "/node_modules/@e965/xlsx/package.json")).status, 404);
    assert.equal((await httpsRequest(lanPort, cert, "/sim/index.html")).status, 404);
    assert.equal((await httpsRequest(lanPort, cert, "/server/package.json")).status, 404);
    assert.ok([403, 404].includes((await httpsRequest(lanPort, cert, "/%2e%2e/server/package.json")).status));
    assert.equal((await httpsRequest(lanPort, cert, "/", { method: "POST" })).status, 405);
    assert.equal((await httpsRequest(lanPort, cert, "/", {
      headers: { Host: `evil.example:${lanPort}` },
      insecure: true,
    })).status, 403, "局域网 HTTP Host 不匹配必须拒绝");
    assert.equal((await httpsRequest(lanPort, cert, "/", {
      headers: { "X-Forwarded-Host": "evil.example" },
    })).status, 403, "局域网 HTTP 不信任转发头");
    const health = JSON.parse((await httpsRequest(lanPort, cert, "/api/health")).body);
    assert.equal(health.ok, true);
    assert.equal(Object.hasOwn(health, "ready"), false, "/api/health 只表示进程状态");

    // 2) WSS 来源与 Host：错误来源、缺失、null、localhost 均拒绝；模拟器路径拒绝
    const lanUrl = `wss://127.0.0.1:${lanPort}/v6/ws`;
    assert.equal((await connectExpectRejected(lanUrl, { ca: cert, origin: "https://evil.example" })).opened, false);
    assert.equal((await connectExpectRejected(lanUrl, { ca: cert })).opened, false);
    assert.equal((await connectExpectRejected(lanUrl, { ca: cert, origin: "null" })).opened, false);
    assert.equal((await connectExpectRejected(
      `wss://localhost:${lanPort}/v6/ws`, { ca: cert, origin: `https://localhost:${lanPort}` },
    )).opened, false);
    assert.equal((await connectExpectRejected(
      `wss://127.0.0.1:${lanPort}/sim/ws`, { ca: cert, origin: `https://127.0.0.1:${lanPort}` },
    )).opened, false);

    // 3) 合法局域网连接：hello 标注入口与能力；匿名不得读敏感数据
    const lan = await openWs(lanUrl, { ca: cert, origin: `https://127.0.0.1:${lanPort}` });
    const hello = await lan.waitFor((m) => m.type === "hello");
    assert.equal(hello.entry, "lan");
    assert.deepEqual(hello.capabilities, { logs: false, maintenance: false });
    assert.equal(await lan.waitReady(), true);

    for (const type of ["users", "records", "alerts"]) {
      const from = lan.msgs.length;
      lan.send({ type });
      assert.equal((await lan.waitFor((m) => m.type === "error" && m.code === 8, 4000, from))?.code, 8);
    }

    // 4) 登录后：LAN 禁止原始日志与维护恢复，但会话保持
    lan.send({ type: "login", password: ADMIN_PW });
    const auth = await lan.waitFor((m) => m.type === "auth" && m.ok === true);
    assert.equal(auth.ok, true);
    const token = auth.token;
    const afterAuth = lan.msgs.length;
    lan.send({ type: "logs" });
    assert.equal((await lan.waitFor((m) => m.type === "error" && m.code === 7, 4000, afterAuth))?.code, 7);
    const afterLogs = lan.msgs.length;
    lan.send({ type: "resolveConflict", confirm: true });
    assert.equal((await lan.waitFor((m) => m.type === "conflictResult" && m.code === 8, 4000, afterLogs))?.code, 8);
    const statFrom = lan.msgs.length;
    lan.send({ type: "cmd", id: 11, cmd: "STAT", args: [] });
    assert.equal((await lan.waitFor((m) => m.type === "reply" && m.id === 11, 4000, statFrom))?.ok, true);

    // 5) 本机 + 手机同时在线：一次远程授权只产生一条事件与一条记录
    const local = await openWs(`ws://127.0.0.1:${webPort}/v6/ws`);
    await local.waitFor((m) => m.type === "hello");
    assert.equal(await local.waitReady(), true);
    const localAuthFrom = local.msgs.length;
    local.send({ type: "login", password: ADMIN_PW });
    assert.equal((await local.waitFor((m) => m.type === "auth" && m.ok === true, 4000, localAuthFrom))?.ok, true);

    const localEventFrom = local.msgs.length;
    const lanEventFrom = lan.msgs.length;
    lan.send({ type: "cmd", id: 21, cmd: "UNLOCK", args: [] });
    assert.equal((await lan.waitFor((m) => m.type === "reply" && m.id === 21))?.ok, true);
    assert.ok(await local.waitFor((m) => m.type === "event" && m.name === "UNLOCK", 6000, localEventFrom));
    assert.ok(await lan.waitFor((m) => m.type === "event" && m.name === "UNLOCK", 6000, lanEventFrom));

    const recFrom = lan.msgs.length;
    lan.send({ type: "records", limit: 50 });
    const lanRecords1 = await lan.waitFor((m) => m.type === "records" && Array.isArray(m.items), 5000, recFrom);
    assert.equal(lanRecords1.items.filter((r) => r.kind === "UNLOCK").length, 1);

    // 6) 重复点击：门锁已开锁态再发 UNLOCK → BUSY；不产生第二条事件
    const beforeDup = lan.msgs.filter((m) => m.type === "event" && m.name === "UNLOCK").length;
    lan.send({ type: "cmd", id: 22, cmd: "UNLOCK", args: [] });
    const dup = await lan.waitFor((m) => m.type === "reply" && m.id === 22);
    assert.equal(dup.ok, false);
    assert.equal(dup.code, 1);
    await sleep(400);
    assert.equal(lan.msgs.filter((m) => m.type === "event" && m.name === "UNLOCK").length, beforeDup);

    // 7) 改密：双端会话同时失效；旧令牌 resume 被拒
    const reauthFrom = local.msgs.length;
    local.send({ type: "reauthPassword", password: ADMIN_PW });
    assert.equal((await local.waitFor((m) => m.type === "auth" && m.reauth === true, 5000, reauthFrom))?.reauth, true);
    const setapwFrom = local.msgs.length;
    const lanRevokeFrom = lan.msgs.length;
    local.send({ type: "cmd", id: 31, cmd: "SETAPW", args: [NEW_PW] });
    assert.equal((await local.waitFor((m) => m.type === "reply" && m.id === 31, 6000, setapwFrom))?.ok, true);
    assert.equal((await lan.waitFor((m) => m.type === "error" && m.code === 8, 5000, lanRevokeFrom))?.code, 8);

    const resumeFrom = lan.msgs.length;
    lan.send({ type: "resume", token });
    assert.equal((await lan.waitFor((m) => m.type === "auth" && m.ok === false && m.code === 8, 4000, resumeFrom))?.code, 8);

    lan.ws.close();
    local.ws.close();
  });
});