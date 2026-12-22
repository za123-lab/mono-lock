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

  const mock = new MockDevice({ tcpPort: port });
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
    await sleep(50);

    sock.write(encode(10, "request", "AUTH", ["888888"]));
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
