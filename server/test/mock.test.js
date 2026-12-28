import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import { MockDevice } from "../src/mock.js";
import { encode, decode, LineSplitter } from "../src/frame.js";

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

test("mock 同号去重、CONFLICT、旧号拒绝与 SYNC 回放", async () => {
  const server = net.createServer();
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const port = server.address().port;
  let sock;
  const accepted = new Promise((resolve) => server.once("connection", (s) => { sock = s; resolve(s); }));
  const frames = [];
  const splitter = new LineSplitter();
  const waitFor = async (pred, ms = 2000) => {
    const start = Date.now();
    while (Date.now() - start < ms) {
      const hit = frames.find(pred);
      if (hit) return hit;
      await sleep(20);
    }
    return null;
  };

  const mock = new MockDevice({ tcpPort: port, mockPassword: "test-admin-passphrase" });
  try {
    await mock.start();
    clearInterval(mock.scriptTimer);
    mock.scriptTimer = null;
    await accepted;
    sock.on("data", (chunk) => {
      for (const line of splitter.push(chunk).lines) {
        const f = decode(line);
        if (f) frames.push(f);
      }
    });

    const hello = await waitFor((f) => f.kind === "request" && f.cmd === "HELLO");
    assert.ok(hello);
    sock.write(encode(hello.seq, "reply", "HELLO", [String(Math.floor(Date.now() / 1000))]));
    sock.write(encode(2, "request", "SYNC", ["0"]));
    await sleep(50);

    sock.write(encode(10, "request", "AUTH", ["test-admin-passphrase"]));
    const auth = await waitFor((f) => f.cmd === "AUTH" && f.seq === 10);
    assert.equal(auth.kind, "reply");

    // 同号同内容回放
    sock.write(encode(11, "request", "MODE", ["PEEK"]));
    const mode1 = await waitFor((f) => f.cmd === "MODE" && f.seq === 11);
    assert.equal(mode1.kind, "reply");
    const before = frames.length;
    sock.write(encode(11, "request", "MODE", ["PEEK"]));
    const modeReplay = await waitFor((f) => f.cmd === "MODE" && f.seq === 11 && frames.indexOf(f) >= before);
    assert.deepEqual(modeReplay.args, mode1.args);

    // 同号不同内容必须 CONFLICT
    sock.write(encode(11, "request", "MODE", ["PEEK", "1"]));
    const conflict = await waitFor((f) => f.kind === "error" && f.cmd === "MODE" && f.seq === 11);
    assert.equal(conflict.code, 10);

    // 小于已接受最大号的旧请求不得重新执行
    sock.write(encode(5, "request", "STAT", []));
    const stale = await waitFor((f) => f.kind === "error" && f.cmd === "STAT" && f.seq === 5);
    assert.equal(stale.code, 10);

    // 产生事件后 SYNC 回放并报告 count
    sock.write(encode(12, "request", "UNLOCK", []));
    const unlockReply = await waitFor((f) => f.kind === "reply" && f.cmd === "UNLOCK" && f.seq === 12);
    assert.equal(unlockReply.kind, "reply");
    const evt = await waitFor((f) => f.kind === "event" && f.cmd === "UNLOCK", 3000);
    assert.ok(evt);
    const mark = frames.length;
    sock.write(encode(13, "request", "SYNC", ["0"]));
    const syncReply = await waitFor((f) => f.kind === "reply" && f.cmd === "SYNC" && f.seq === 13);
    assert.equal(syncReply.args.length, 1);
    assert.ok(Number(syncReply.args[0]) >= 1);
    const replay = await waitFor((f) => f.kind === "event" && f.cmd === "UNLOCK" && frames.indexOf(f) >= mark);
    assert.equal(replay.seq, evt.seq);
    assert.equal(replay.ts, evt.ts);
  } finally {
    mock.stop();
    sock?.destroy();
    await new Promise((resolve) => server.close(resolve));
  }
});

test("mock 卡片、指纹、密码关联用户与本地密码事件带 user", async () => {
  const server = net.createServer();
  await new Promise((resolve) => server.listen(0, "127.0.0.1", resolve));
  const port = server.address().port;
  let sock;
  const accepted = new Promise((resolve) => server.once("connection", (s) => { sock = s; resolve(s); }));
  const frames = [];
  const splitter = new LineSplitter();
  const waitFor = async (pred, ms = 2000) => {
    const start = Date.now();
    while (Date.now() - start < ms) {
      const hit = frames.find(pred);
      if (hit) return hit;
      await sleep(20);
    }
    return null;
  };

  const mock = new MockDevice({ tcpPort: port, mockPassword: "test-admin-passphrase" });
  try {
    await mock.start();
    clearInterval(mock.scriptTimer);
    mock.scriptTimer = null;
    for (const t of mock.timers) clearTimeout(t);
    mock.timers.clear();
    await accepted;
    sock.on("data", (chunk) => {
      for (const line of splitter.push(chunk).lines) {
        const f = decode(line);
        if (f) frames.push(f);
      }
    });

    const hello = await waitFor((f) => f.kind === "request" && f.cmd === "HELLO");
    assert.ok(hello);
    sock.write(encode(hello.seq, "reply", "HELLO", [String(Math.floor(Date.now() / 1000))]));
    sock.write(encode(2, "request", "SYNC", ["0"]));
    await sleep(50);

    const req = async (seq, cmd, args = []) => {
      const before = frames.length;
      sock.write(encode(seq, "request", cmd, args));
      return waitFor((f) => (f.kind === "reply" || f.kind === "error") && f.cmd === cmd && f.seq === seq && frames.indexOf(f) >= before);
    };

    let r = await req(10, "AUTH", ["test-admin-passphrase"]);
    assert.equal(r.kind, "reply");

    // 初始没有用户：卡片与指纹均未绑定
    r = await req(11, "CARD", ["0"]);
    assert.deepEqual(r.args, ["1A2B3C4D", "--"]);
    r = await req(12, "USER", ["ADD", "1", "张三"]);
    assert.equal(r.kind, "reply");
    r = await req(13, "USER", ["ADD", "2", "李四"]);
    assert.equal(r.kind, "reply");

    r = await req(14, "PWINFO");
    assert.deepEqual(r.args, ["--"]);
    r = await req(15, "SETPW", ["222222", "99"]);
    assert.equal(r.code, 13);
    r = await req(16, "SETPW", ["222222", "2"]);
    assert.equal(r.kind, "reply");
    r = await req(17, "PWINFO");
    assert.deepEqual(r.args, ["2"]);

    r = await req(18, "CARDBIND", ["1A2B3C4D", "2"]);
    assert.equal(r.kind, "reply");
    r = await req(19, "CARD", ["0"]);
    assert.deepEqual(r.args, ["1A2B3C4D", "2"]);

    r = await req(20, "FPBIND", ["3", "2"]);
    assert.equal(r.kind, "reply");
    r = await req(21, "FPLIST");
    assert.deepEqual(r.args, ["3,2"]);

    // 本地输入已关联用户的密码 → UNLOCK 事件带 user
    const mark = frames.length;
    mock.submitLocalPin("222222");
    const evt = await waitFor((f) => f.kind === "event" && f.cmd === "UNLOCK" && frames.indexOf(f) >= mark, 3000);
    assert.ok(evt);
    assert.deepEqual(evt.args, ["P", "2"]);

    // 删除用户 2 → 卡片、指纹、用户密码全部解绑
    r = await req(22, "USER", ["DEL", "2"]);
    assert.equal(r.kind, "reply");
    r = await req(23, "CARD", ["0"]);
    assert.deepEqual(r.args, ["1A2B3C4D", "--"]);
    r = await req(24, "FPLIST");
    assert.deepEqual(r.args, ["3,--"]);
    mock.st.fps = Array.from({length: 21}, (_, page) => ({page: String(page), user: null}));
    assert.equal((await req(25, "FPLIST")).args.length, 20);
    assert.deepEqual((await req(26, "FPLIST", ["19"])).args, ["20,--"]);
    mock.st.cards = Array.from({length: 256}, (_, i) => ({uid: String(i).padStart(8, "0"), user: null}));
    for (let i = 0; i < 8; i++) {
      const page = await req(27 + i, "CARDLIST", [String(i * 32)]);
      assert.equal(page.args.length, 32);
      assert.equal(page.args[0], String(i * 32).padStart(8, "0") + ",--");
    }
    assert.equal((await req(35, "CARDDEL", ["00000000"])).kind, "reply");
    assert.equal((await req(36, "CARDBIND", ["00000001", "1"])).kind, "reply");
    assert.deepEqual((await req(37, "CARD", ["0"])).args, ["00000001", "1"]);
    // v0.6：已删除编号永不复用（docs/04 §3.1），先验证 2 号不可重加，再使用 3..102。
    assert.equal((await req(38, "USER", ["ADD", "2", "不应复用"])).code, 10);
    for (let i = 3; i <= 102; i++) {
      const add = await req(36+i, "USER", ["ADD", String(i), "测试用户 " + i]);
      assert.equal(add.kind, "reply");
    }
    assert.deepEqual((await req(139,"USER",["LIST"])).args, ["101"]);
    r = await req(140, "PWINFO");
    assert.deepEqual(r.args, ["--"]);
    for (let i = 0; i < 5; i++) await req(141+i, "AUTH", ["invalid test password"]);
    assert.equal((await req(146, "AUTH", ["test-admin-passphrase"])).code, 11);
  } finally {
    mock.stop();
    sock?.destroy();
    await new Promise((resolve) => server.close(resolve));
  }
});
