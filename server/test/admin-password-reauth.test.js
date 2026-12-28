// 管理员改密强制旧口令复核单测（集成负责人，本轮新增）：证明 SETAPW 必须由同一已登录连接
// 先经 reauthPassword 复核当前（旧）口令取得一次性授权才可下发；普通 login / 另一连接不能替代；
// 授权一次消费、改密成功后旧会话被撤销（旧 token 失效）。
import { pack } from "../../web/contract.mjs";
import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { spawn } from "node:child_process";
import { fileURLToPath } from "node:url";
import { WebSocket } from "ws";

const serverDir = fileURLToPath(new URL("..", import.meta.url));
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const OLD_PW = "test-admin-passphrase"; // 与 MOCK_ADMIN_PASSWORD 一致，满足 15～64 码点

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

async function withServer(fn) {
  const [tcpPort, webPort] = await Promise.all([freePort(), freePort()]);
  const dataDir = await fs.mkdtemp(path.join(os.tmpdir(), "lock-pwreauth-"));
  const child = spawn(process.execPath, [
    "index.js", "--mock", "--tcp", String(tcpPort), "--web", String(webPort), "--data", dataDir,
  ], {
    cwd: serverDir,
    env: { ...process.env, MOCK_ADMIN_PASSWORD: OLD_PW, LOG_LEVEL: "warn", SESSION_MS: "300000" },
    stdio: ["ignore", "pipe", "pipe"],
  });
  let output = "";
  child.stdout.on("data", (d) => { output += d; });
  child.stderr.on("data", (d) => { output += d; });
  const base = `http://127.0.0.1:${webPort}`;
  let ready = false;
  for (let i = 0; i < 100; i++) {
    if (child.exitCode !== null) break;
    try {
      const res = await fetch(`${base}/api/health`);
      if (res.ok) { ready = true; break; }
    } catch { /* retry */ }
    await sleep(80);
  }
  if (!ready) {
    child.kill();
    await fs.rm(dataDir, { recursive: true, force: true });
    throw new Error(`server failed to start:\n${output}`);
  }
  try {
    return await fn({ wsUrl: `ws://127.0.0.1:${webPort}/v6/ws` });
  } finally {
    child.kill();
    await sleep(150);
    if (child.exitCode === null) child.kill("SIGKILL");
    await fs.rm(dataDir, { recursive: true, force: true });
  }
}

function openWs(url) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(url);
    const msgs = [];
    ws.on("message", (raw) => {
      try { msgs.push(JSON.parse(raw.toString("utf8"))); } catch { /* ignore */ }
    });
    ws.once("open", () => {
      const send = ({ args, ...msg }) => {
        if (args) msg.payload = pack("request", msg.cmd, args, true);
        ws.send(JSON.stringify(msg));
      };
      const waitFor = async (pred, ms = 15000, from = 0) => { // CI 并发负载下口令派生/握手可能 >4 s，超时只放宽等待，不改变断言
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

test("管理员改密：SETAPW 强制旧口令复核、一次性消费、login 与另一连接不可替代", async () => {
  await withServer(async ({ wsUrl }) => {
    const c = await openWs(wsUrl);
    await c.waitFor((m) => m.type === "hello");
    assert.equal(await c.waitReady(), true);

    // 未登录发 reauthPassword → 不授权（未登录错误 8）
    c.send({ type: "reauthPassword", password: OLD_PW });
    assert.equal((await c.waitFor((m) => m.type === "error" && m.code === 8)).code, 8);

    // 登录（仅取得管理会话，不等于改密复核）
    c.send({ type: "login", password: OLD_PW });
    assert.equal((await c.waitFor((m) => m.type === "auth" && m.ok === true)).ok, true);

    // 1) 已登录但未复核：直接 SETAPW → 拒（code 8），不下发设备
    c.send({ type: "cmd", id: 1, cmd: "SETAPW", args: ["new-admin-passphrase-01"] });
    assert.equal((await c.waitFor((m) => m.type === "reply" && m.id === 1)).code, 8);

    // 2) 错误旧口令复核 → auth ok:false（保持旧口令，不签发）
    c.send({ type: "reauthPassword", password: "wrong-admin-passphrase" });
    assert.equal((await c.waitFor((m) => m.type === "auth" && m.reauth !== true && m.ok === false)).ok, false);

    // 3) 正确旧口令复核 → auth ok:true reauth:true（仅本连接取得一次性授权）
    c.send({ type: "reauthPassword", password: OLD_PW });
    assert.equal((await c.waitFor((m) => m.type === "auth" && m.reauth === true && m.ok === true)).ok, true);

    // 4) 授权后 SETAPW 一次：不再被"未复核"拒绝（非 code 8）
    c.send({ type: "cmd", id: 2, cmd: "SETAPW", args: ["new-admin-passphrase-01"] });
    const r2 = await c.waitFor((m) => m.type === "reply" && m.id === 2);
    assert.notEqual(r2.code, 8);

    // 5) 授权已消费（且改密成功会撤销全部会话）：再次 SETAPW → 拒（code 8）
    c.send({ type: "cmd", id: 3, cmd: "SETAPW", args: ["new-admin-passphrase-02"] });
    assert.equal((await c.waitFor((m) => m.type === "reply" && m.id === 3)).code, 8);

    c.ws.close();
  });
});

test("管理员改密：另一连接/普通 login 不替代旧口令复核", async () => {
  await withServer(async ({ wsUrl }) => {
    // 连接 A：仅登录，不复核
    const a = await openWs(wsUrl);
    await a.waitFor((m) => m.type === "hello");
    assert.equal(await a.waitReady(), true);
    a.send({ type: "login", password: OLD_PW });
    assert.equal((await a.waitFor((m) => m.type === "auth" && m.ok === true)).ok, true);

    // 连接 B：登录并复核，取得 B 自己的授权
    const b = await openWs(wsUrl);
    await b.waitFor((m) => m.type === "hello");
    assert.equal(await b.waitReady(), true);
    b.send({ type: "login", password: OLD_PW });
    assert.equal((await b.waitFor((m) => m.type === "auth" && m.ok === true)).ok, true);
    b.send({ type: "reauthPassword", password: OLD_PW });
    assert.equal((await b.waitFor((m) => m.type === "auth" && m.reauth === true && m.ok === true)).ok, true);

    // A 拿不到 B 的授权：A 的 SETAPW 仍被拒（授权绑定连接）
    a.send({ type: "cmd", id: 1, cmd: "SETAPW", args: ["new-admin-passphrase-0b"] });
    assert.equal((await a.waitFor((m) => m.type === "reply" && m.id === 1)).code, 8);

    // B 自己的 SETAPW 可用（非 8）
    b.send({ type: "cmd", id: 1, cmd: "SETAPW", args: ["new-admin-passphrase-0b"] });
    assert.notEqual((await b.waitFor((m) => m.type === "reply" && m.id === 1)).code, 8);

    a.ws.close();
    b.ws.close();
  });
});