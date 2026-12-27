import test from "node:test";
import assert from "node:assert/strict";
import { DeviceLink, LONG_PIN_FW_SUFFIX } from "../src/device.js";
import { encode, decode } from "../src/frame.js";

// 网关长码能力门控（docs/42 §4 B4、docs/04 §2）：
// 仅凭已认证 HELLO 的 firmware 标识（-p12 后缀）放开 7～12 位 PIN；旧固件按 code 7 拒绝。
function readyLink(fw) {
  const dev = new DeviceLink({
    deviceId: "lock-test-01", cmdTimeoutMs: 500, cmdRetries: 0, pingMs: 60_000,
    deviceSilenceMs: 120_000, timeSyncMs: 3_600_000,
  });
  dev.online = true;
  dev.handshaken = true;
  dev.syncDone = true;
  dev.calibrated = true;
  dev.info = { fw, proto: "6.0", helloAt: Date.now() };
  const written = [];
  dev.socket = { destroyed: false, write: (wire) => { written.push(wire); } };
  dev.pending = [];
  return { dev, written };
}

test("旧固件（无 -p12）拒绝 7～12 位 PIN：code 7、不下发、不截断", async () => {
  const { dev, written } = readyLink("0.4.0-mcu");
  assert.equal(dev.supportsLongPin, false);
  assert.equal(LONG_PIN_FW_SUFFIX, "-p12");

  for (const [cmd, args] of [
    ["SETPW", ["001234567890"]],
    ["SETPW", ["0123456", "7"]],
    ["TEMPPW", ["ADD", "0123456789", "1900000000", "1"]],
  ]) {
    const res = await dev.send(cmd, args);
    assert.equal(res.ok, false);
    assert.equal(res.code, 7, `${cmd} long pin should be PARAM`);
  }
  assert.equal(written.length, 0, "未声明支持时不得向设备写入长码帧");

  // 六位仍正常通过并可在设备应答后完成。
  const p = dev.send("SETPW", ["012345"]);
  assert.equal(written.length, 1);
  const req = decode(written[0].slice(1, -1));
  assert.deepEqual(req.args, ["012345"]);
  dev._onData(Buffer.from(encode(req.seq, "reply", "SETPW", [])));
  const res = await p;
  assert.equal(res.ok, true);
});

test("已认证 HELLO 声明 -p12 后长码完整下发（12 位含前导零，无截断）", async () => {
  const { dev, written } = readyLink("0.4.0-mcu-p12");
  assert.equal(dev.supportsLongPin, true);

  const p = dev.send("SETPW", ["001234567890", "9"]);
  assert.equal(written.length, 1);
  const req = decode(written[0].slice(1, -1));
  assert.equal(req.cmd, "SETPW");
  assert.deepEqual(req.args, ["001234567890", "9"]);
  assert.equal(req.payload.pin, "001234567890");
  dev._onData(Buffer.from(encode(req.seq, "reply", "SETPW", [])));
  assert.equal((await p).ok, true);

  const p2 = dev.send("TEMPPW", ["ADD", "000000000001", "1900000000", "2"]);
  assert.equal(written.length, 2);
  const req2 = decode(written[1].slice(1, -1));
  assert.deepEqual(req2.args, ["ADD", "000000000001", "1900000000", "2"]);
  dev._onData(Buffer.from(encode(req2.seq, "reply", "TEMPPW", [])));
  assert.equal((await p2).ok, true);

  // 断线/换机清除能力：无已认证设备时不再声明支持。
  dev.handshaken = false;
  assert.equal(dev.supportsLongPin, false);
  dev.handshaken = true;
  dev.info = null;
  assert.equal(dev.supportsLongPin, false);
});
