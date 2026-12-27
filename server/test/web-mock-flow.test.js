import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { spawn } from "node:child_process";
import { fileURLToPath } from "node:url";
import { WebSocket } from "ws";
import { Link, bindReplies } from "../../web/ws.js";

// 浏览器级功能测试：用网页实际使用的 Link 模块（web/ws.js）连完整 server(--mock)，
// 走与页面完全相同的 v6 管理链路，验证本次收尾的业务路径：
//   普通密码 6/9/12 位、临时密码增查详情删除清空、防窥读写、错误码、未授权、旧固件仅 6 位。
// 不依赖真实板卡与浏览器；脚本本身不带 Origin，服务端按回环 Host 放行。

const serverDir = fileURLToPath(new URL("..", import.meta.url));
const ADMIN_PW = "test-admin-passphrase";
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

async function bootServer(env = {}) {
  const [tcpPort, webPort] = await Promise.all([freePort(), freePort()]);
  const dataDir = await fs.mkdtemp(path.join(os.tmpdir(), "lock-web-"));
  const child = spawn(process.execPath, [
    "index.js", "--mock", "--tcp", String(tcpPort), "--web", String(webPort), "--data", dataDir,
  ], {
    cwd: serverDir,
    env: { ...process.env, MOCK_ADMIN_PASSWORD: ADMIN_PW, LOG_LEVEL: "warn", ...env },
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
    await fs.rm(dataDir, { recursive: true, force: true });
    throw new Error(`server 启动失败:\n${output}`);
  }
  return {
    base,
    output: () => output,
    stop: async () => {
      child.kill();
      await sleep(150);
      if (child.exitCode === null) child.kill("SIGKILL");
      await fs.rm(dataDir, { recursive: true, force: true });
    },
  };
}

/** 用真实网页 Link 模块连接，等待设备就绪，并记录最近的 state 快照（含 pinLong）。 */
async function connectLink(base) {
  const oldWs = globalThis.WebSocket;
  const oldLoc = globalThis.location;
  globalThis.WebSocket = WebSocket;
  globalThis.location = new URL(base);
  const link = new Link();
  bindReplies(link);
  let lastState = null;
  link.on("state", (m) => { lastState = m; });
  const ready = new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error("设备就绪超时")), 6000);
    const check = (device) => { if (device?.ready) { clearTimeout(timer); resolve(); } };
    link.on("hello", (m) => check(m.device));
    link.on("state", (m) => check(m));
  });
  link.connect();
  await ready;
  return {
    link,
    state: () => lastState,
    restore: () => {
      link.close();
      globalThis.WebSocket = oldWs;
      globalThis.location = oldLoc;
    },
  };
}

test("浏览器端(Mock·-p12) 长码/临时码/防窥/错误/未授权业务路径", async () => {
  const srv = await bootServer();
  const { link, state, restore } = await connectLink(srv.base);
  try {
    assert.equal((await link.login(ADMIN_PW)).ok, true);
    await sleep(60);
    assert.equal(state()?.pinLong, true, "声明 -p12 的 mock 应 pinLong=true");

    // 普通密码 6/9/12 位（含前导零）成功
    for (const pin of ["000123", "123456789", "001234567890"]) {
      assert.equal((await link.cmd("SETPW", [pin])).ok, true, `SETPW ${pin} 应成功`);
    }
    // 非法长度 5/13 位返回 7
    for (const pin of ["12345", "1234567890123"]) {
      const r = await link.cmd("SETPW", [pin]);
      assert.equal(r.ok, false, `SETPW ${pin} 应失败`);
      assert.equal(r.code, 7, `SETPW ${pin} 应为参数错误 7`);
    }
    // 固定普通码，供临时码冲突检查
    assert.equal((await link.cmd("SETPW", ["001234567890"])).ok, true);

    const expire = String(Math.floor(Date.now() / 1000) + 600);
    // 临时密码：创建（限 2 次）→ 列表 → 详情字段
    assert.equal((await link.cmd("TEMPPW", ["ADD", "123456", expire, "2"])).ok, true);
    assert.deepEqual((await link.cmd("TEMPPW", ["LIST"])).args, ["1"]);
    const detail = await link.cmd("TEMPPW", ["0"]);
    const [ref, expSec, maxUses, left] = detail.args;
    assert.match(ref, /^t[0-9a-f]{16}$/, "ref 应为 t + 16 位小写十六进制");
    assert.equal(Number(expSec), Number(expire), "详情应返回截止秒");
    assert.equal(Number(maxUses), 2, "详情应返回次数上限");
    assert.equal(Number(left), 2, "未使用时余量应等于上限");
    // 截断/回显边界：详情只含 ref/expire/maxUses/left，不含任何 PIN
    assert.equal(detail.args.length, 4, "详情不得携带 PIN 字段");
    assert.ok(!detail.args.includes("123456"), "详情不得回显 PIN");

    // 冲突：重复有效临时码 10；含完整普通码 10；非法长度 7；删除不存在 4
    assert.equal((await link.cmd("TEMPPW", ["ADD", "123456", expire, "2"])).code, 10);
    assert.equal((await link.cmd("TEMPPW", ["ADD", "001234567890", expire, "1"])).code, 10);
    assert.equal((await link.cmd("TEMPPW", ["ADD", "12345", expire, "1"])).code, 7);
    assert.equal((await link.cmd("TEMPPW", ["DEL", "t0000000000000000"])).code, 4);

    // 按 ref 删除 → 列表清零；再建一条（不限次）→ 清空
    assert.equal((await link.cmd("TEMPPW", ["DEL", ref])).ok, true);
    assert.deepEqual((await link.cmd("TEMPPW", ["LIST"])).args, ["0"]);
    assert.equal((await link.cmd("TEMPPW", ["ADD", "654321", expire, "0"])).ok, true);
    assert.deepEqual((await link.cmd("TEMPPW", ["LIST"])).args, ["1"]);
    assert.equal((await link.cmd("TEMPPW", ["CLR"])).ok, true);
    assert.deepEqual((await link.cmd("TEMPPW", ["LIST"])).args, ["0"]);

    // 防窥：查询默认 0 → 开启 → 查询 1 → 关闭 → 查询 0
    assert.deepEqual((await link.cmd("MODE", ["PEEK"])).args, ["0"]);
    assert.equal((await link.cmd("MODE", ["PEEK", "1"])).ok, true);
    assert.deepEqual((await link.cmd("MODE", ["PEEK"])).args, ["1"]);
    assert.equal((await link.cmd("MODE", ["PEEK", "0"])).ok, true);
    assert.deepEqual((await link.cmd("MODE", ["PEEK"])).args, ["0"]);

    // 未授权：退出后只读命令也被拒（reply code 8）
    link.send({ type: "logout" });
    await sleep(60);
    const afterLogout = await link.cmd("TEMPPW", ["LIST"]);
    assert.equal(afterLogout.ok, false);
    assert.equal(afterLogout.code, 8, "退出后 TEMPPW LIST 应返回 8");

    // 敏感信息不泄露：服务端日志不得出现管理员口令
    assert.ok(!srv.output().includes(ADMIN_PW), "服务端输出不得包含管理员口令");
  } finally {
    restore();
    await srv.stop();
  }
});

test("浏览器端(Mock·旧固件) state.pinLong=false 且长码被拒、6 位可用", async () => {
  const srv = await bootServer({ MOCK_FW: "1.0.0-mock" });
  const { link, state, restore } = await connectLink(srv.base);
  try {
    assert.equal((await link.login(ADMIN_PW)).ok, true);
    await sleep(60);
    assert.equal(state()?.pinLong, false, "未声明 -p12 的旧固件应 pinLong=false");

    // 6 位成功
    assert.equal((await link.cmd("SETPW", ["123456"])).ok, true);
    // 7 位被网关写帧前以 7 拒绝（不下发、不截断）
    let r = await link.cmd("SETPW", ["1234567"]);
    assert.equal(r.ok, false);
    assert.equal(r.code, 7);

    const expire = String(Math.floor(Date.now() / 1000) + 600);
    // 临时码长码同样 7 拒绝
    r = await link.cmd("TEMPPW", ["ADD", "1234567", expire, "1"]);
    assert.equal(r.ok, false);
    assert.equal(r.code, 7);
    // 6 位临时码可创建
    assert.equal((await link.cmd("TEMPPW", ["ADD", "654321", expire, "1"])).ok, true);
  } finally {
    restore();
    await srv.stop();
  }
});