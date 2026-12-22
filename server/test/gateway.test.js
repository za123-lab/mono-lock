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

async function withServer(opts, fn) {
  const [tcpPort, webPort] = await Promise.all([freePort(), freePort()]);
  const dataDir = await fs.mkdtemp(path.join(os.tmpdir(), "lock-gw-"));
  const child = spawn(process.execPath, [
    "index.js", "--mock", "--tcp", String(tcpPort), "--web", String(webPort), "--data", dataDir,
  ], {
    cwd: serverDir,
    env: { ...process.env, LOG_LEVEL: "warn", SESSION_MS: String(opts.sessionMs ?? 300000), ...(opts.env ?? {}) },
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
    return await fn({ base, wsUrl: `ws://127.0.0.1:${webPort}/ws`, dataDir, output: () => output });
  } finally {
    child.kill();
    await sleep(150);
    if (child.exitCode === null) child.kill("SIGKILL");
    await fs.rm(dataDir, { recursive: true, force: true });
  }
}

function openWs(url, options) {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(url, options);
    const msgs = [];
    ws.on("message", (raw) => {
      try { msgs.push(JSON.parse(raw.toString("utf8"))); } catch { /* ignore */ }
    });
    ws.once("open", () => {
      const send = (msg) => ws.send(JSON.stringify(msg));
      const waitFor = async (pred, ms = 4000, from = 0) => {
        const start = Date.now();
        while (Date.now() - start < ms) {
          const hit = msgs.slice(from).find(pred);
          if (hit) return hit;
          await sleep(25);
        }
        return null;
      };
      resolve({ ws, msgs, send, waitFor });
    });
    ws.once("error", reject);
  });
}

test("WS 未登录隔离、授权会话、用户与临时密码 v5 流程", async () => {
  await withServer({}, async ({ base, wsUrl }) => {
    const bad = await new Promise((resolve) => {
      const ws = new WebSocket(wsUrl, { headers: { Origin: "http://evil.example" } });
      ws.once("open", () => resolve("open"));
      ws.once("error", () => resolve("rejected"));
    });
    assert.equal(bad, "rejected");

    const c1 = await openWs(wsUrl);
    const c2 = await openWs(wsUrl);
    const hello = await c1.waitFor((m) => m.type === "hello");
    assert.equal(hello.protocol.version, "5.0");
    assert.equal(hello.protocol.lineBytes, 2048);

    c1.send({ type: "cmd", id: 1, cmd: "STAT", args: [] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 1)).ok, true);

    c1.send({ type: "records" });
    assert.equal((await c1.waitFor((m) => m.type === "error" && m.code === 8)).code, 8);

    const nBeforeHello = c1.msgs.length;
    c1.send({ type: "cmd", id: 2, cmd: "HELLO", args: ["x", "1.0.0"] });
    assert.equal((await c1.waitFor((m) => m.type === "error" && m.code === 8, 4000, nBeforeHello)).code, 8);

    c1.send({ type: "login", password: "888888" });
    assert.equal((await c1.waitFor((m) => m.type === "auth")).ok, true);

    c1.send({ type: "cmd", id: 3, cmd: "USER", args: ["ADD", "7", "张 三"] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 3)).ok, true);
    const users = await c1.waitFor((m) => m.type === "users" && m.items.some((u) => u.id === 7));
    assert.equal(users.items.find((u) => u.id === 7).name, "张 三");

    c1.send({ type: "labels", kind: "user", key: "7", value: "张 三", set: true });
    const labels = await c1.waitFor((m) => m.type === "labels" && m.users?.["7"] === "张 三");
    assert.equal(labels.users["7"], "张 三");

    const expire = String(Math.floor(Date.now() / 1000) + 600);
    c1.send({ type: "cmd", id: 4, cmd: "TEMPPW", args: ["ADD", "123456", expire, "1"] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 4)).ok, true);
    c1.send({ type: "cmd", id: 5, cmd: "TEMPPW", args: ["LIST"] });
    const list = await c1.waitFor((m) => m.type === "reply" && m.id === 5);
    assert.equal(list.data, "TEMPPW 1");
    c1.send({ type: "cmd", id: 6, cmd: "TEMPPW", args: ["0"] });
    const item = await c1.waitFor((m) => m.type === "reply" && m.id === 6);
    assert.match(item.data, /^TEMPPW t[0-9a-f]{16} \d+ 1 1$/);
    assert.equal(item.data.includes("123456"), false);
    const ref = item.data.split(/\s+/)[1];
    c1.send({ type: "cmd", id: 7, cmd: "TEMPPW", args: ["DEL", ref] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 7)).ok, true);

    c1.send({ type: "cmd", id: 8, cmd: "UNLOCK", args: [] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 8)).ok, true);
    assert.ok(await c1.waitFor((m) => m.type === "event" && m.name === "UNLOCK", 3000));
    await sleep(250);
    assert.equal(c2.msgs.some((m) => ["event", "records", "users", "logs", "labels"].includes(m.type)), false);
    assert.equal(c2.msgs.some((m) => m.type === "state" && Object.hasOwn(m, "cards")), false);

    const nBeforeSetapw = c1.msgs.length;
    c1.send({ type: "cmd", id: 9, cmd: "SETAPW", args: ["654321"] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 9, 4000, nBeforeSetapw)).ok, true);
    assert.ok(await c1.waitFor((m) => m.type === "error" && m.code === 8, 4000, nBeforeSetapw));
    const nBeforeUnlock2 = c1.msgs.length;
    c1.send({ type: "cmd", id: 10, cmd: "UNLOCK", args: [] });
    assert.equal((await c1.waitFor((m) => m.type === "error" && m.code === 8, 4000, nBeforeUnlock2)).code, 8);

    const nBeforeLogin2 = c1.msgs.length;
    c1.send({ type: "login", password: "654321" });
    assert.equal((await c1.waitFor((m) => m.type === "auth" && m.ok === true && m.expiresIn, 4000, nBeforeLogin2)).ok, true);

    c1.ws.close();
    c2.ws.close();
  });
});

test("会话超时后拒绝敏感请求，但保留基础 PING/STAT", async () => {
  await withServer({ sessionMs: 350 }, async ({ wsUrl }) => {
    const c = await openWs(wsUrl);
    await c.waitFor((m) => m.type === "hello");
    c.send({ type: "login", password: "888888" });
    assert.equal((await c.waitFor((m) => m.type === "auth")).ok, true);
    await sleep(450);
    c.send({ type: "records" });
    assert.equal((await c.waitFor((m) => m.type === "error" && m.code === 8)).code, 8);
    c.send({ type: "cmd", id: 11, cmd: "STAT", args: [] });
    assert.equal((await c.waitFor((m) => m.type === "reply" && m.id === 11)).ok, true);
    const nBeforeUnlock = c.msgs.length;
    c.send({ type: "cmd", id: 12, cmd: "UNLOCK", args: [] });
    assert.equal((await c.waitFor((m) => m.type === "error" && m.code === 8, 4000, nBeforeUnlock)).code, 8);
    c.ws.close();
  });
});
