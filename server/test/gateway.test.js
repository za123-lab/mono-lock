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
  const dataDir = await fs.mkdtemp(path.join(os.tmpdir(), "lock-gw-"));
  const child = spawn(process.execPath, [
    "index.js", "--mock", "--tcp", String(tcpPort), "--web", String(webPort), "--data", dataDir,
  ], {
    cwd: serverDir,
    env: { ...process.env, MOCK_ADMIN_PASSWORD: "test-admin-passphrase", LOG_LEVEL: "warn", SESSION_MS: String(opts.sessionMs ?? 300000), ...(opts.env ?? {}) },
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
    return await fn({ base, wsUrl: `ws://127.0.0.1:${webPort}/v6/ws`, dataDir, output: () => output });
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
      const send = ({args, ...msg}) => {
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

test("WS 未登录隔离、授权会话、用户与临时密码 v6 流程", async () => {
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
    assert.equal(hello.protocol.version, "6.0");
    assert.equal(hello.protocol.lineBytes, 2048);
    assert.equal(await c1.waitReady(), true);

    c1.send({ type: "cmd", id: 1, cmd: "STAT", args: [] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 1)).ok, true);

    c1.send({ type: "records" });
    assert.equal((await c1.waitFor((m) => m.type === "error" && m.code === 8)).code, 8);

    const nBeforeHello = c1.msgs.length;
    c1.send({ type: "cmd", id: 2, cmd: "HELLO", args: ["x", "1.0.0"] });
    assert.equal((await c1.waitFor((m) => m.type === "error" && m.code === 8, 4000, nBeforeHello)).code, 8);

    c1.send({ type: "login", password: "test-admin-passphrase" });
    const login1 = await c1.waitFor((m) => m.type === "auth" && m.ok === true);
    assert.match(login1.token, /^[A-Za-z0-9_-]{43}$/);
    assert.ok(login1.expiresAt > Date.now());

    c1.send({ type: "cmd", id: 3, cmd: "USER", args: ["ADD", "张 三"] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 3)).ok, true);
    const users = await c1.waitFor((m) => m.type === "users" && m.items.some((u) => u.id === 1));
    assert.equal(users.items.find((u) => u.id === 1).name, "张 三");

    c1.send({ type: "labels", kind: "user", key: "1", value: "张 三", set: true });
    const labels = await c1.waitFor((m) => m.type === "labels" && m.users?.["1"] === "张 三");
    assert.equal(labels.users["1"], "张 三");

    const expire = String(Math.floor(Date.now() / 1000) + 600);
    c1.send({ type: "cmd", id: 4, cmd: "TEMPPW", args: ["ADD", "123456", expire, "1"] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 4)).ok, true);
    c1.send({ type: "cmd", id: 5, cmd: "TEMPPW", args: ["LIST"] });
    const list = await c1.waitFor((m) => m.type === "reply" && m.id === 5);
    assert.deepEqual(list.payload, {count: 1});
    c1.send({ type: "cmd", id: 6, cmd: "TEMPPW", args: ["0"] });
    const item = await c1.waitFor(m => m.type === "reply" && m.id === 6);
    const {ref} = item.payload;
    assert.match(ref, /^t[0-9a-f]{16}$/);
    assert.deepEqual(item.payload, {ref, expireSec:Number(expire), maxUses:1, left:1});
    c1.send({ type: "cmd", id: 7, cmd: "TEMPPW", args: ["DEL", ref] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 7)).ok, true);

    c1.send({ type: "cmd", id: 8, cmd: "UNLOCK", args: [] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 8)).ok, true);
    assert.ok(await c1.waitFor((m) => m.type === "event" && m.name === "UNLOCK", 3000));
    await sleep(250);
    assert.equal(c2.msgs.some((m) => ["event", "records", "users", "logs", "labels"].includes(m.type)), false);
    assert.equal(c2.msgs.some((m) => m.type === "state" && Object.hasOwn(m, "cards")), false);

    // 管理员改密（04 §7）：必须先在当前连接复核旧口令取得一次性授权，禁止直发绕过。
    c1.send({ type: "reauthPassword", password: "test-admin-passphrase" });
    assert.equal((await c1.waitFor((m) => m.type === "auth" && m.reauth === true && m.ok === true)).ok, true);

    const nBeforeSetapw = c1.msgs.length;
    c1.send({ type: "cmd", id: 9, cmd: "SETAPW", args: ["changed-test-passphrase"] });
    assert.equal((await c1.waitFor((m) => m.type === "reply" && m.id === 9, 4000, nBeforeSetapw)).ok, true);
    assert.ok(await c1.waitFor((m) => m.type === "error" && m.code === 8, 4000, nBeforeSetapw));
    const nBeforeUnlock2 = c1.msgs.length;
    c1.send({ type: "cmd", id: 10, cmd: "UNLOCK", args: [] });
    assert.equal((await c1.waitFor((m) => m.type === "error" && m.code === 8, 4000, nBeforeUnlock2)).code, 8);

    // 管理员改密后，旧会话令牌也不能再恢复
    const c3 = await openWs(wsUrl);
    await c3.waitFor((m) => m.type === "hello");
    assert.equal(await c3.waitReady(), true);
    c3.send({ type: "resume", token: login1.token });
    assert.equal((await c3.waitFor((m) => m.type === "auth" && m.ok === false)).code, 8);
    c3.ws.close();

    const nBeforeLogin2 = c1.msgs.length;
    c1.send({ type: "login", password: "changed-test-passphrase" });
    assert.equal((await c1.waitFor((m) => m.type === "auth" && m.ok === true && m.expiresIn, 4000, nBeforeLogin2)).ok, true);

    c1.ws.close();
    c2.ws.close();
  });
});

test("会话超时后拒绝敏感请求，但保留基础 PING/STAT", async () => {
  await withServer({ sessionMs: 350 }, async ({ wsUrl }) => {
    const c = await openWs(wsUrl);
    await c.waitFor((m) => m.type === "hello");
    assert.equal(await c.waitReady(), true);
    c.send({ type: "login", password: "test-admin-passphrase" });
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

test("会话令牌刷新恢复、管理动作滑动续期与退出撤销", async () => {
  await withServer({ sessionMs: 1600 }, async ({ wsUrl }) => {
    const c1 = await openWs(wsUrl);
    await c1.waitFor((m) => m.type === "hello");
    assert.equal(await c1.waitReady(), true);
    c1.send({ type: "login", password: "test-admin-passphrase" });
    const a1 = await c1.waitFor((m) => m.type === "auth" && m.ok === true);
    assert.ok(a1.token);
    assert.ok(a1.expiresAt > Date.now());
    const token = a1.token;
    const exp0 = a1.expiresAt;
    c1.ws.close();

    // 刷新/重连：新连接凭令牌恢复，无需重新提交 PIN
    const c2 = await openWs(wsUrl);
    await c2.waitFor((m) => m.type === "hello");
    assert.equal(await c2.waitReady(), true);
    c2.send({ type: "resume", token });
    const resumed = await c2.waitFor((m) => m.type === "auth");
    assert.equal(resumed.ok, true);
    assert.equal(resumed.resumed, true);
    assert.equal(resumed.token, token);
    const nRecords = c2.msgs.length;
    c2.send({ type: "records" });
    assert.ok(await c2.waitFor((m) => m.type === "records", 1500, nRecords));

    // 成功管理动作滑动续期
    await sleep(500);
    c2.send({ type: "cmd", id: 1, cmd: "MODE", args: ["PEEK"] });
    const mode = await c2.waitFor((m) => m.type === "reply" && m.id === 1);
    assert.equal(mode.ok, true);
    assert.ok(mode.expiresAt > exp0 + 300, `续期应晚于原到期时间：${mode.expiresAt} vs ${exp0}`);

    // 只读 STAT 不续期
    await sleep(250);
    c2.send({ type: "cmd", id: 2, cmd: "STAT", args: [] });
    const stat = await c2.waitFor((m) => m.type === "reply" && m.id === 2);
    assert.equal(stat.ok, true);
    assert.equal(stat.expiresAt, mode.expiresAt);

    // 已超过原到期时间，但仍在续期后的有效期内
    await sleep(1100);
    const nRecords2 = c2.msgs.length;
    c2.send({ type: "records" });
    assert.ok(await c2.waitFor((m) => m.type === "records", 1500, nRecords2));

    // 退出登录撤销令牌
    c2.send({ type: "logout" });
    assert.equal((await c2.waitFor((m) => m.type === "auth" && m.ok === false)).ok, false);
    c2.ws.close();

    const c3 = await openWs(wsUrl);
    await c3.waitFor((m) => m.type === "hello");
    assert.equal(await c3.waitReady(), true);
    c3.send({ type: "resume", token });
    assert.equal((await c3.waitFor((m) => m.type === "auth" && m.ok === false)).code, 8);
    c3.ws.close();
  });
});

test("会话过期后 resume 被拒绝", async () => {
  await withServer({ sessionMs: 300 }, async ({ wsUrl }) => {
    const c1 = await openWs(wsUrl);
    await c1.waitFor((m) => m.type === "hello");
    assert.equal(await c1.waitReady(), true);
    c1.send({ type: "login", password: "test-admin-passphrase" });
    const a1 = await c1.waitFor((m) => m.type === "auth" && m.ok === true);
    c1.ws.close();
    await sleep(450);
    const c2 = await openWs(wsUrl);
    await c2.waitFor((m) => m.type === "hello");
    assert.equal(await c2.waitReady(), true);
    c2.send({ type: "resume", token: a1.token });
    assert.equal((await c2.waitFor((m) => m.type === "auth" && m.ok === false)).code, 8);
    c2.ws.close();
  });
});

test("伪造或格式错误的会话令牌被拒绝", async () => {
  await withServer({}, async ({ wsUrl }) => {
    const c = await openWs(wsUrl);
    await c.waitFor((m) => m.type === "hello");
    assert.equal(await c.waitReady(), true);
    for (const token of ["", "not-a-token", "A".repeat(43), { evil: true }]) {
      const n = c.msgs.length;
      c.send({ type: "resume", token });
      const res = await c.waitFor((m) => m.type === "auth" && m.ok === false, 2000, n);
      assert.equal(res.code, 8);
      const before = c.msgs.length;
      c.send({ type: "records" });
      assert.equal((await c.waitFor((m) => m.type === "error" && m.code === 8, 2000, before)).code, 8);
    }
    c.ws.close();
  });
});

test("卡片、指纹与用户密码可关联用户并回读", async () => {
  await withServer({}, async ({ wsUrl }) => {
    const c = await openWs(wsUrl);
    await c.waitFor((m) => m.type === "hello");
    assert.equal(await c.waitReady(), true);
    c.send({ type: "login", password: "test-admin-passphrase" });
    assert.equal((await c.waitFor((m) => m.type === "auth" && m.ok === true)).ok, true);
    const cmd = async (id, name, args = []) => {
      c.send({ type: "cmd", id, cmd: name, args });
      return c.waitFor((m) => m.type === "reply" && m.id === id);
    };

    c.send({ type: "cmd", id: 100, cmd: "USER", payload: {action:"ADD", userId:7, name:"张三"} });
    let r = await c.waitFor(m => m.type === "reply" && m.id === 100);
    assert.equal(r.code, 7);
    r = await cmd(1, "USER", ["ADD", "张三"]);
    assert.equal(r.userId, 1);
    assert.equal(r.ok, true);
    r = await cmd(2, "USER", ["ADD", "李四"]);
    assert.equal(r.ok, true);

    const batch = await cmd(101, "CARDLIST", ["0"]);
    assert.deepEqual(batch.payload.items, [{uid:"1A2B3C4D",userId:null},{uid:"5E6F7A8B",userId:null}]);
    r = await cmd(3, "CARD", ["0"]);
    assert.deepEqual(r.payload, {uid:"1A2B3C4D",userId:null});
    r = await cmd(4, "CARDBIND", ["1A2B3C4D", "2"]);
    assert.equal(r.ok, true);
    r = await cmd(5, "CARD", ["0"]);
    assert.deepEqual(r.payload, {uid:"1A2B3C4D",userId:2});

    r = await cmd(6, "PWINFO");
    assert.deepEqual(r.payload, {userId:null});
    r = await cmd(7, "SETPW", ["222222", "1"]);
    assert.equal(r.ok, true);
    r = await cmd(8, "PWINFO");
    assert.deepEqual(r.payload, {userId:1});

    r = await cmd(9, "FPBIND", ["3", "2"]);
    assert.equal(r.ok, true);
    r = await cmd(10, "FPLIST");
    assert.deepEqual(r.payload, {items:[{page:3,userId:2}]});

    // 删除用户 2：卡片与指纹原子解绑，用户密码绑定用户 1 不受影响
    r = await cmd(11, "USER", ["DEL", "2"]);
    assert.equal(r.ok, true);
    r = await cmd(12, "CARD", ["0"]);
    assert.deepEqual(r.payload, {uid:"1A2B3C4D",userId:null});
    r = await cmd(13, "FPLIST");
    assert.deepEqual(r.payload, {items:[{page:3,userId:null}]});
    r = await cmd(14, "PWINFO");
    assert.deepEqual(r.payload, {userId:1});

    r = await cmd(15, "USER", ["DEL", "1"]);
    assert.equal(r.ok, true);
    r = await cmd(16, "PWINFO");
    assert.deepEqual(r.payload, {userId:null});
    c.ws.close();
  });
});

test("网页实际 Link 模块通过 v6 管理接口创建、查询和删除用户", async (t) => {
  await withServer({}, async ({base, output}) => {
    const {Link, bindReplies} = await import("../../web/ws.js");
    const oldWs = globalThis.WebSocket;
    const oldLocation = globalThis.location;
    globalThis.WebSocket = WebSocket;
    globalThis.location = new URL(base);
    const link = new Link();
    bindReplies(link);
    try {
      const ready = new Promise((resolve, reject) => {
        const timer = setTimeout(() => reject(new Error("设备就绪超时")), 4000);
        function check(device) {
          if (device.ready) { clearTimeout(timer); resolve(); }
        }
        link.on("hello", m => check(m.device));
        link.on("state", check);
      });
      link.connect();
      await ready;
      assert.equal((await link.login("test-admin-passphrase")).ok, true);
      const created = await link.cmd("USER", ["ADD", "李 一"]);
      assert.equal(created.userId, 1);
      assert.deepEqual((await link.cmd("USER", ["1"])).args, ["李 一"]);
      assert.equal((await link.cmd("MODE", ["PEEK","1"])).ok,true);
      assert.deepEqual((await link.cmd("MODE", ["PEEK"])).args,["1"]);
      assert.equal((await link.cmd("USER", ["DEL","1"])).ok,true);
      assert.equal((await link.cmd("USER", ["ADD","李 二"])).userId,2);
      assert.ok(!output().includes("test-admin-passphrase"));
    } finally {
      link.close();
      globalThis.WebSocket = oldWs;
      globalThis.location = oldLocation;
    }
  });
});

test("长码 6～12 位经网关下发 Mock（声明 -p12），冲突拒绝与反向检查为 10", async () => {
  await withServer({}, async ({ wsUrl }) => {
    const c = await openWs(wsUrl);
    await c.waitFor((m) => m.type === "hello");
    assert.equal(await c.waitReady(), true);
    c.send({ type: "login", password: "test-admin-passphrase" });
    assert.equal((await c.waitFor((m) => m.type === "auth")).ok, true);
    const expire = String(Math.floor(Date.now() / 1000) + 600);

    // 12 位含前导零普通码完整下发
    c.send({ type: "cmd", id: 1, cmd: "SETPW", args: ["001234567890"] });
    assert.equal((await c.waitFor((m) => m.type === "reply" && m.id === 1)).ok, true);

    // 非法长度仍为 7，不截断
    c.send({ type: "cmd", id: 2, cmd: "SETPW", args: ["12345"] });
    let r = await c.waitFor((m) => m.type === "reply" && m.id === 2);
    assert.equal(r.ok, false);
    assert.equal(r.code, 7);

    // 临时码与普通码同值/包含 → 10
    c.send({ type: "cmd", id: 3, cmd: "TEMPPW", args: ["ADD", "001234567890", expire, "1"] });
    r = await c.waitFor((m) => m.type === "reply" && m.id === 3);
    assert.equal(r.ok, false);
    assert.equal(r.code, 10);

    // 更短临时码（不包含普通码）可签发
    c.send({ type: "cmd", id: 4, cmd: "TEMPPW", args: ["ADD", "0123456789", expire, "1"] });
    assert.equal((await c.waitFor((m) => m.type === "reply" && m.id === 4)).ok, true);

    // 改普通码：仍保存更长有效临时码 → 保守拒绝 10
    c.send({ type: "cmd", id: 5, cmd: "SETPW", args: ["123456"] });
    r = await c.waitFor((m) => m.type === "reply" && m.id === 5);
    assert.equal(r.ok, false);
    assert.equal(r.code, 10);

    // 删除该临时码后可改六位普通码；再签发包含普通码的临时码 → 10
    c.send({ type: "cmd", id: 6, cmd: "TEMPPW", args: ["0"] });
    const item = await c.waitFor((m) => m.type === "reply" && m.id === 6);
    c.send({ type: "cmd", id: 7, cmd: "TEMPPW", args: ["DEL", item.payload.ref] });
    assert.equal((await c.waitFor((m) => m.type === "reply" && m.id === 7)).ok, true);
    c.send({ type: "cmd", id: 8, cmd: "SETPW", args: ["123456"] });
    assert.equal((await c.waitFor((m) => m.type === "reply" && m.id === 8)).ok, true);
    c.send({ type: "cmd", id: 9, cmd: "TEMPPW", args: ["ADD", "9912345699", expire, "1"] });
    r = await c.waitFor((m) => m.type === "reply" && m.id === 9);
    assert.equal(r.ok, false);
    assert.equal(r.code, 10);
    c.ws.close();
  });
});
