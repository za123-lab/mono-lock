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

async function withServer(opts, fn) {
  const [tcpPort, webPort] = await Promise.all([freePort(), freePort()]);
  const dataDir = await fs.mkdtemp(path.join(os.tmpdir(), "lock-people-"));
  const child = spawn(process.execPath, [
    "index.js", "--mock", "--tcp", String(tcpPort), "--web", String(webPort), "--data", dataDir,
  ], {
    cwd: serverDir,
    env: { ...process.env, MOCK_ADMIN_PASSWORD: "test-admin-passphrase", LOG_LEVEL: "warn", ...(opts.env ?? {}) },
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
    return await fn({ wsUrl: `ws://127.0.0.1:${webPort}/v6/ws`, dataDir });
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

async function loggedInPeopleSession(wsUrl) {
  const c = await openWs(wsUrl);
  await c.waitFor((m) => m.type === "hello");
  assert.equal(await c.waitReady(), true);
  c.send({ type: "login", password: "test-admin-passphrase" });
  assert.equal((await c.waitFor((m) => m.type === "auth" && m.ok === true)).ok, true);
  const people = await c.waitFor(
    (m) => (m.type === "people" && m.status === "ready") ||
      (m.type === "users" && m.people?.status === "ready"),
  );
  assert.ok(people, "人员名册应完成核对");
  let nextId = 1;
  const cmd = async (name, args = []) => {
    const id = nextId++;
    c.send({ type: "cmd", id, cmd: name, args });
    return c.waitFor((m) => m.type === "reply" && m.id === id);
  };
  return { c, cmd };
}

test("人员全生命周期：同名发号、改名、停用保护、解绑、删除不复用编号", async () => {
  await withServer({}, async ({ wsUrl, dataDir }) => {
    const { c, cmd } = await loggedInPeopleSession(wsUrl);

    let r = await cmd("USER", ["ADD", "张 三"]);
    assert.equal(r.ok, true);
    assert.equal(r.userId, 1);
    r = await cmd("USER", ["ADD", "张 三"]);
    assert.equal(r.ok, true);
    assert.equal(r.userId, 2, "同名必须允许并由系统分配不同编号");

    r = await cmd("USER", ["LIST"]);
    assert.deepEqual(r.payload, { value: "2" });

    r = await cmd("USER", ["NEXT"]);
    assert.deepEqual(r.payload, { userId: 1, name: "张 三", enabled: true });
    r = await cmd("USER", ["NEXT", "1"]);
    assert.deepEqual(r.payload, { userId: 2, name: "张 三", enabled: true });
    r = await cmd("USER", ["NEXT", "2"]);
    assert.deepEqual(r.payload, {});

    r = await cmd("USER", ["RENAME", "2", "张 乙"]);
    assert.equal(r.ok, true);
    r = await cmd("USER", ["2"]);
    assert.deepEqual(r.payload, { value: "张 乙" });

    for (const [name, args] of [
      ["CARDBIND", ["1A2B3C4D", "1"]],
      ["FPBIND", ["3", "1"]],
    ]) {
      r = await cmd(name, args);
      assert.equal(r.ok, true, `${name} 应成功`);
    }
    r = await cmd("CARDLIST", ["0"]);
    assert.deepEqual(r.payload.items[0], { uid: "1A2B3C4D", userId: 1 });
    r = await cmd("FPLIST");
    assert.deepEqual(r.payload.items[0], { page: 3, userId: 1 });
    r = await cmd("PWINFO");
    assert.deepEqual(r.payload, { userId: null });
    assert.equal((await cmd("PINBIND", ["1"])).code, 7);

    // 停用：设备拒绝其全部关联凭据的删除/解绑/改绑；网关透传 10。
    r = await cmd("USER", ["SET_ENABLED", "1", "0"]);
    assert.equal(r.ok, true);
    const disabled = await c.waitFor((m) => m.type === "users" && m.items.some((u) => u.id === 1 && u.enabled === false));
    assert.ok(disabled, "停用后广播应带 enabled=false");
    for (const [name, args] of [
      ["USER", ["DEL", "1"]],
      ["CARDBIND", ["1A2B3C4D", "--"]],
      ["FPBIND", ["3", "--"]],
      ["CARDBIND", ["1A2B3C4D", "2"]],
    ]) {
      r = await cmd(name, args);
      assert.equal(r.ok, false, `${name} ${JSON.stringify(args)} 应被拒绝`);
      assert.equal(r.code, 10, `${name} 应返回 10`);
    }
    // 停用人员不允许被绑定新凭据
    r = await cmd("CARDBIND", ["5E6F7A8B", "1"]);
    assert.equal(r.code, 10);

    // 启用后按“先解绑、再删除”的顺序恢复
    r = await cmd("USER", ["SET_ENABLED", "1", "1"]);
    assert.equal(r.ok, true);
    r = await cmd("CARDBIND", ["1A2B3C4D", "--"]);
    assert.equal(r.ok, true);
    r = await cmd("FPLIST");
    assert.deepEqual(r.payload.items[0], { page: 3, userId: 1 });
    r = await cmd("FPBIND", ["3", "--"]);
    assert.equal(r.ok, true);
    r = await cmd("PINBIND", ["--"]);
    assert.equal(r.code, 7);
    r = await cmd("USER", ["DEL", "1"]);
    assert.equal(r.ok, true);

    // 删除后编号不复用：下一号是 3，不是 1。
    r = await cmd("USER", ["ADD", "张 甲"]);
    assert.equal(r.ok, true);
    assert.equal(r.userId, 3);

    // 只读回查：卡片和指纹均已解绑，共享密码无归属，删除的历史仍按编号保留在操作日志中。
    r = await cmd("CARDLIST", ["0"]);
    assert.deepEqual(r.payload.items[0], { uid: "1A2B3C4D", userId: null });
    r = await cmd("PWINFO");
    assert.deepEqual(r.payload, { userId: null });

    await sleep(150);
    const ops = JSON.parse(await fs.readFile(path.join(dataDir, "operations.json"), "utf8"));
    assert.ok(ops.some((o) => o.kind === "USER_ADD" && o.target === "1" && o.state === "confirmed"));
    assert.ok(ops.some((o) => o.kind === "USER_SET_ENABLED" && o.target === "1"));
    assert.ok(ops.every((o) => !JSON.stringify(o).includes("test-admin-passphrase")));
    c.ws.close();
  });
});

test("旧固件 USER 15：人员能力显示未支持且写操作返回 15，不本地新增", async () => {
  await withServer({ env: { MOCK_USER_UNSUPPORTED: "1" } }, async ({ wsUrl }) => {
    const c = await openWs(wsUrl);
    await c.waitFor((m) => m.type === "hello");
    assert.equal(await c.waitReady(), true);
    c.send({ type: "login", password: "test-admin-passphrase" });
    assert.equal((await c.waitFor((m) => m.type === "auth" && m.ok === true)).ok, true);
    const cap = await c.waitFor(
      (m) => (m.type === "people" && m.status === "unsupported") ||
        (m.type === "users" && m.people?.status === "unsupported"),
    );
    assert.ok(cap, "应显示固件未支持人员管理");
    c.send({ type: "cmd", id: 1, cmd: "USER", args: ["ADD", "张 三"] });
    const r = await c.waitFor((m) => m.type === "reply" && m.id === 1);
    assert.equal(r.ok, false);
    assert.equal(r.code, 15);
    c.send({ type: "users" });
    const users = await c.waitFor((m) => m.type === "users");
    assert.equal(users.items.length, 0, "不得退化成网页本地新增");
    c.ws.close();
  });
});

test("人员写操作未登录被拒绝，解绑只接受显式 null", async () => {
  await withServer({}, async ({ wsUrl }) => {
    const c = await openWs(wsUrl);
    await c.waitFor((m) => m.type === "hello");
    assert.equal(await c.waitReady(), true);
    c.send({ type: "cmd", id: 1, cmd: "USER", args: ["ADD", "张 三"] });
    assert.equal((await c.waitFor((m) => m.type === "error" && m.code === 8)).code, 8);

    c.send({ type: "login", password: "test-admin-passphrase" });
    await c.waitFor((m) => m.type === "auth" && m.ok === true);
    // 绑定请求缺 userId 字段必须在解码层拒绝，不能当成解绑。
    c.send({ type: "cmd", id: 2, cmd: "CARDBIND", payload: { uid: "1A2B3C4D" } });
    assert.equal((await c.waitFor((m) => m.type === "reply" && m.id === 2)).code, 7);
    c.send({ type: "cmd", id: 3, cmd: "PINBIND", payload: { userId: "0" } });
    assert.equal((await c.waitFor((m) => m.type === "reply" && m.id === 3)).code, 7);
    c.ws.close();
  });
});

test("名单导入：网关串行去重、拒绝错误字段，设备只收到姓名与编号", async () => {
  await withServer({}, async ({ wsUrl, dataDir }) => {
    const { c, cmd } = await loggedInPeopleSession(wsUrl);
    const profile = { number: "001", department: "一班" };
    const add = (id, extra) => c.send({ type: "cmd", id, cmd: "USER", args: ["ADD", "李四"], profile: extra });
    const reply = id => c.waitFor(m => m.type === "reply" && m.id === id);
    add(101, { ...profile, number: 1 });
    add(102, { ...profile, userId: 9 });
    assert.equal((await reply(101)).code, 7);
    assert.equal((await reply(102)).code, 7);
    add(103, profile);
    add(104, profile);
    assert.equal((await reply(103)).userId, 1);
    assert.equal((await reply(104)).code, 10);
    add(105, { ...profile, number: "002" });
    assert.equal((await reply(105)).userId, 2);
    assert.deepEqual((await cmd("USER", ["NEXT"])).payload, { userId: 1, name: "李四", enabled: true });
    const saved = JSON.parse(await fs.readFile(path.join(dataDir, "users.json"), "utf8"));
    assert.deepEqual(saved[0].profile, profile);
    assert.equal(saved.length, 2);
    for (let i = 3; i <= 32; i++) {
      add(200 + i, { ...profile, number: String(i) });
      assert.equal((await reply(200 + i)).userId, i);
    }
    add(233, { ...profile, number: "33" });
    assert.equal((await reply(233)).code, 13);
    assert.deepEqual((await cmd("USER", ["LIST"])).payload, { value: "32" });
    c.ws.close();
  });
});
