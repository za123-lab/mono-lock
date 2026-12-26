// 第 39 轮新增验收：仅验证主机设备适配的两处 SYNC 修复（不重复管理功能用例）。
//   1) 首次 SYNC 前不得主动发送事件窗口中的事件；
//   2) 重复 SYNC(0) 时 reply 数量必须等于本次实际发送的事件条数（SYNC(0) 应重放全部保留事件）。
// 运行：bash tools/run-net-admin-fixture.sh && node --test server/test/v6-host-sync.test.js
import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs";
import path from "node:path";
import { EventEmitter } from "node:events";
import { fileURLToPath } from "node:url";
import { encode, decode } from "../src/frame.js";
import { NetAdminFixture, HostV6Device } from "../../tools/v6-host-device.mjs";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "../..");
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const FIXTURE_EXE = path.join(ROOT, "firmware", "build", "sim",
  process.platform === "win32" ? "net_admin_fixture.exe" : "net_admin_fixture");
/* 干净 CI（GitHub Actions server job）不构建 C fixture：缺失时明确跳过，不把缺夹具误报为失败。 */
const FIXTURE_SKIP = fs.existsSync(FIXTURE_EXE)
  ? false : "net_admin_fixture 未构建；先运行 bash tools/run-net-admin-fixture.sh";

class FakeSocket extends EventEmitter {
  constructor() {
    super();
    this.writable = true;
    this.written = "";
  }
  write(text) { this.written += text; }
  feed(wire) { this.emit("data", Buffer.from(wire)); }
  destroy() {
    if (!this.writable) return;
    this.writable = false;
    this.emit("close");
  }
}

function framesOf(written) {
  return written
    .split("\x1e")
    .map((s) => s.replace(/\n$/, ""))
    .filter(Boolean)
    .map((line) => decode(line));
}

async function waitFor(fn, ms = 3000, step = 20) {
  const start = Date.now();
  for (;;) {
    const v = await fn();
    if (v) return v;
    if (Date.now() - start > ms) throw new Error("waitFor timeout");
    await sleep(step);
  }
}

test("HostV6Device：首次 SYNC 前不发事件，重复 SYNC(0) 数量与实际发送一致", { skip: FIXTURE_SKIP }, async () => {
  const exe = FIXTURE_EXE;
  assert.ok(fs.existsSync(exe), `缺少主机 fixture：${exe}`);

  const fixture = new NetAdminFixture(exe, { LOCK_TEST_ADMIN_PASSWORD: "host-net-admin-2026" });
  const socket = new FakeSocket();
  let dev = null;
  try {
    // 用真实 C 演示 PIN 产生一条认证事件进入事件窗口。
    await fixture.type("123456");
    await fixture.advance(900);
    const seed = await fixture.events(0);
    assert.equal(seed.code, 0);
    assert.ok(seed.events.length >= 1, "真实 C 应已产生至少一条窗口事件");
    const seedCount = seed.events.length;
    const seedLastId = seed.events[seed.events.length - 1].id;

    dev = new HostV6Device({
      socket, fixture, deviceId: "lock-net-01", adminPassword: "host-net-admin-2026", pollMs: 15,
    });
    dev.start();
    assert.ok(socket.written.includes('"op":"HELLO"'), "启动后应先发 HELLO");
    socket.feed(encode(1, "reply", "HELLO", [String(Math.floor(Date.now() / 1000))]));
    await waitFor(() => dev.helloDone);

    // 1) 首次 SYNC 前等待多个轮询周期，不得主动推送任何事件。
    await sleep(180);
    const beforeSync = framesOf(socket.written);
    assert.equal(beforeSync.some((f) => f.kind === "event"), false, "首次 SYNC 前不得提前发送事件");

    // 2) 第一次 SYNC(0)：应答数量 = 实际发送数量 = 窗口保留条数。
    socket.written = "";
    socket.feed(encode(2, "request", "SYNC", ["0"]));
    await waitFor(() => framesOf(socket.written).some((f) => f.kind === "reply" && f.cmd === "SYNC"));
    const first = framesOf(socket.written);
    const firstReply = first.find((f) => f.kind === "reply" && f.cmd === "SYNC");
    const firstEvents = first.filter((f) => f.kind === "event");
    assert.equal(Number(firstReply.args[0]), seedCount);
    assert.equal(firstEvents.length, seedCount, "首次 SYNC(0) 应答数量必须等于实际发送条数");
    assert.equal(firstEvents[firstEvents.length - 1].seq, seedLastId);

    // 3) 重复 SYNC(0)：必须重发全部保留事件，应答数量仍与实际发送条数一致（不能被 cursor 吞掉）。
    socket.written = "";
    socket.feed(encode(3, "request", "SYNC", ["0"]));
    await waitFor(() => framesOf(socket.written).some((f) => f.kind === "reply" && f.cmd === "SYNC"));
    const second = framesOf(socket.written);
    const secondReply = second.find((f) => f.kind === "reply" && f.cmd === "SYNC");
    const secondEvents = second.filter((f) => f.kind === "event");
    assert.equal(Number(secondReply.args[0]), seedCount);
    assert.equal(secondEvents.length, seedCount, "重复 SYNC(0) 必须重发全部保留事件且数量一致");
    assert.deepEqual(secondEvents.map((f) => f.seq), seed.events.map((e) => e.id));
  } finally {
    dev?.close();
    fixture.stop();
  }
});
