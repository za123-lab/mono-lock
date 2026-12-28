// WS 守卫单测（Agent 05，本轮新增）：证明浏览器不能绕过网关直接执行设备同步（SYNC），
// CONFLICT 恢复入口要求已登录 + 存在缺口 + confirm；告警历史查询要求登录。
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
  const dataDir = await fs.mkdtemp(path.join(os.tmpdir(), "lock-guard-"));
  const child = spawn(process.execPath, [
    "index.js", "--mock", "--tcp", String(tcpPort), "--web", String(webPort), "--data", dataDir,
  ], {
    cwd: serverDir,
    env: { ...process.env, MOCK_ADMIN_PASSWORD: "test-admin-passphrase", LOG_LEVEL: "warn", SESSION_MS: "300000" },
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

test("未授权网页不能直接触发设备 SYNC / CONFLICT 恢复；SYNC 经 cmd 一律内部拒绝", async () => {
  await withServer(async ({ wsUrl }) => {
    const c = await openWs(wsUrl);
    await c.waitFor((m) => m.type === "hello");
    assert.equal(await c.waitReady(), true);

    // 未登录：resolveConflict 返回 conflictResult 未授权(code8)；alerts 返回 error(code8)
    c.send({ type: "resolveConflict", confirm: true });
    assert.equal((await c.waitFor((m) => m.type === "conflictResult" && m.code === 8)).code, 8);
    c.send({ type: "alerts" });
    assert.equal((await c.waitFor((m) => m.type === "error" && m.code === 8)).code, 8);

    // 登录后：通用 cmd 发 SYNC 一律内部拒绝（FORBIDDEN_VIA_CMD）
    c.send({ type: "login", password: "test-admin-passphrase" });
    assert.equal((await c.waitFor((m) => m.type === "auth" && m.ok === true)).ok, true);
    c.send({ type: "cmd", id: 1, cmd: "SYNC", args: ["0"] });
    assert.equal((await c.waitFor((m) => m.type === "reply" && m.id === 1)).code, 8);

    // 登录后 resolveConflict：当前无缺口 → 拒绝（code 1），不触发同步
    const nBefore = c.msgs.length;
    c.send({ type: "resolveConflict", confirm: true });
    const cr = await c.waitFor((m) => m.type === "conflictResult", 4000, nBefore);
    assert.equal(cr.ok, false);
    assert.equal(cr.code, 1);

    // 登录后 alerts 历史查询可用
    c.send({ type: "alerts" });
    assert.ok(await c.waitFor((m) => m.type === "alerts" && Array.isArray(m.items)));

    c.ws.close();
  });
});