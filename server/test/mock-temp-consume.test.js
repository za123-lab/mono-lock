import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import { MockDevice } from "../src/mock.js";
import { encode, decode, LineSplitter } from "../src/frame.js";

// 设备级 Mock 测试：临时码按次核销（剩余次数）、耗尽拒绝、防窥只对普通码生效。
// 直接驱动 MockDevice 的本地认证入口 submitLocalPin，验证页面「剩余次数」依赖的数据语义。

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function withMock(fn) {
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
      await sleep(15);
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
    await fn({ mock, req });
  } finally {
    mock.stop();
    sock?.destroy();
    await new Promise((resolve) => server.close(resolve));
  }
}

/** 清掉本地认证排定的定时器，避免 5 秒回锁 / 2 秒回待机干扰下一步断言。 */
function drain(mock) {
  for (const t of mock.timers) clearTimeout(t);
  mock.timers.clear();
  mock.st.state = 0;
}

test("mock 临时码按次核销、耗尽拒绝、防窥仅普通码", async () => {
  await withMock(async ({ mock, req }) => {
    assert.equal((await req(10, "AUTH", ["test-admin-passphrase"])).kind, "reply");
    // 普通码 001122（前导零）+ 防窥开
    assert.equal((await req(11, "SETPW", ["001122"])).kind, "reply");
    assert.equal((await req(12, "MODE", ["PEEK", "1"])).kind, "reply");

    const expire = String(Math.floor(Date.now() / 1000) + 600);
    // 临时码 654321 限 2 次
    assert.equal((await req(13, "TEMPPW", ["ADD", "654321", expire, "2"])).kind, "reply");
    assert.deepEqual((await req(14, "TEMPPW", ["LIST"])).args, ["1"]);
    const item = await req(15, "TEMPPW", ["0"]);
    const [ref, , max, left] = item.args;
    assert.equal(Number(max), 2);
    assert.equal(Number(left), 2);

    // 使用两次：每次核销一次，余量递减
    for (const expect of [1, 0]) {
      drain(mock);
      mock.submitLocalPin("654321");
      assert.equal(mock.st.temps.get(ref).left, expect, `第 ${2 - expect} 次使用后余量应为 ${expect}`);
    }

    // 余量耗尽后，下一次访问即清理该临时项
    assert.deepEqual((await req(16, "TEMPPW", ["LIST"])).args, ["0"]);

    // 再尝试已耗尽/已删除的临时码 → 本地拒绝（S_DENIED=5），不因防窥回退到普通码
    drain(mock);
    mock.submitLocalPin("654321");
    assert.equal(mock.st.state, 5, "耗尽的临时码应拒绝");
    drain(mock);

    // 防窥只对普通码：防窥开启时，混串 9900112299 命中普通码 001122 → 开锁
    drain(mock);
    mock.submitLocalPin("9900112299");
    assert.equal(mock.st.state, 4, "防窥开启时普通码混串应开锁");
  });
});