import { readFileSync } from "node:fs";
import test from "node:test";
import assert from "node:assert/strict";
import {
  LOCK_PIN_MIN_LEN, LOCK_PIN_MAX_LEN, LOCK_PIN_DEFAULT_LEN,
  LOCK_PIN_INPUT_MAX, LOCK_PIN_TEXT_CAP, lockPinValid,
  pack, unpack,
} from "../../web/contract.mjs";
import { encode, decode } from "../src/frame.js";

// 纯规则测试与帧编解码：验证公共常量/字符串规则、旧六位与 6～12 位帧保真。
// 网关长码下发仍按设备 HELLO 固件标识能力清单判定（见 device.js LONG_PIN_FW_SUFFIX 与 gateway 测试）。

test("R1：6～12 位均可，保留前导零，默认仍六位", () => {
  assert.equal(LOCK_PIN_MIN_LEN, 6);
  assert.equal(LOCK_PIN_MAX_LEN, 12);
  assert.equal(LOCK_PIN_DEFAULT_LEN, 6);
  assert.equal(LOCK_PIN_INPUT_MAX, 16);
  assert.equal(LOCK_PIN_TEXT_CAP, 13);
  for (let len = LOCK_PIN_MIN_LEN; len <= LOCK_PIN_MAX_LEN; len++) {
    const plain = "123456789012".slice(0, len);
    assert.equal(lockPinValid(plain), true, plain);
    // 单位/多位前导零、全零：长度合法且逐字符保留
    const oneZero = "0" + "9".repeat(len - 1);
    const manyZeros = "0".repeat(len - 2) + "42";
    const allZero = "0".repeat(len);
    for (const s of [oneZero, manyZeros, allZero]) {
      assert.equal(lockPinValid(s), true, s);
      assert.equal(s.length, len);
      assert.ok(s.startsWith("0"));
    }
  }
  // 相同主体不同长度应逐位区分（不做数值化或补零）
  const samples = ["000042", "0000042", "00000042", "0042"];
  assert.deepEqual(samples.map(lockPinValid), [true, true, true, false]);
  assert.notEqual("000042", "0000042");
  assert.equal(Number("000042"), Number("0000042")); // 数值化会丢失区分，规则层禁止
});

test("R2：非法字符串、非字符串与不可见/全角/Unicode 数字全部拒绝", () => {
  const illegal = [
    "", "0", "12345",                         // 空与 1～5 位
    "1234567890123", "1234567890123456",       // 13、16 位
    "12345678901234567", "1".repeat(100),      // 17 与超长
    " 012345", "012345 ", "012 345", "012345\t", // 空格/制表符
    "012345\n", "012345\r", "012345\r\n",       // 换行
    "01234a", "12345#", "+12345", "-12345", "12.345", "12345.", "1e2345", // 符号/小数
    "０１２３４５", "٠١٢٣٤٥", "१२३४५६",          // 全角与其他 Unicode 数字
    "012345\u200b", "\ufeff012345", "012345\u0000", "012345\u0007", // 不可见/NUL
    123456, 0, NaN, Infinity,                  // 数值
    true, false, null, undefined,              // 布尔/null/未定义
    [1, 2, 3], ["012345"], { pin: "012345" },  // 数组/对象
  ];
  for (const value of illegal) {
    assert.equal(lockPinValid(value), false, `应拒绝: ${String(value)}`);
  }
});

test("重复字段与旧六位帧形状：畸形 JSON 被拒绝", () => {
  const dup = '{"v":6,"id":1,"kind":"request","op":"SETPW","payload":{"pin":"012345","pin":"123456","userId":7}}';
  assert.equal(decode(dup), null);
  const dupNoUser = '{"v":6,"id":1,"kind":"request","op":"SETPW","payload":{"pin":"012345","pin":"123456"}}';
  assert.equal(decode(dupNoUser), null);
});

test("R1 旧六位 SETPW / TEMPPW ADD 经 pack/unpack 与帧编解码保留前导零", () => {
  const setpw = ["012345", "7"];
  const packedSet = pack("request", "SETPW", setpw);
  assert.deepEqual(packedSet, { pin: "012345", userId: 7 });
  assert.deepEqual(unpack("request", "SETPW", packedSet), setpw);
  const wireSet = encode(2, "request", "SETPW", setpw);
  assert.ok(wireSet.includes('"payload":{"pin":"012345","userId":7}'));
  const decodedSet = decode(wireSet.slice(1, -1));
  assert.deepEqual(decodedSet.args, setpw);
  assert.equal(decodedSet.payload.pin, "012345");

  const setpwZero = ["000042"];
  assert.deepEqual(unpack("request", "SETPW", pack("request", "SETPW", setpwZero)), setpwZero);
  assert.deepEqual(decode(encode(3, "request", "SETPW", setpwZero).slice(1, -1)).args, setpwZero);

  const temp = ["ADD", "000456", "1900000000", "2"];
  const packedTemp = pack("request", "TEMPPW", temp);
  assert.deepEqual(packedTemp, { action: "ADD", pin: "000456", expireSec: 1900000000, maxUses: 2 });
  assert.deepEqual(unpack("request", "TEMPPW", packedTemp), temp);
  const wireTemp = encode(4, "request", "TEMPPW", temp);
  assert.ok(wireTemp.includes('"payload":{"action":"ADD","pin":"000456"'));
  const decodedTemp = decode(wireTemp.slice(1, -1));
  assert.deepEqual(decodedTemp.args, temp);
  assert.equal(decodedTemp.payload.pin, "000456");

  const tempZero = ["ADD", "000000", "1900000000", "1"];
  assert.deepEqual(unpack("request", "TEMPPW", pack("request", "TEMPPW", tempZero)), tempZero);
  assert.deepEqual(decode(encode(5, "request", "TEMPPW", tempZero).slice(1, -1)).args, tempZero);
});

test("B4 帧编解码支持 6～12 位 SETPW / TEMPPW，非法长度与字符仍拒绝", () => {
  for (const len of [6, 7, 8, 9, 10, 11, 12]) {
    const pin = "0" + "1".repeat(len - 1);
    assert.ok(encode(6, "request", "SETPW", [pin]));
    assert.ok(encode(6, "request", "SETPW", [pin, "7"]));
    assert.ok(encode(6, "request", "TEMPPW", ["ADD", pin, "1900000000", "1"]));
    const set = decode(encode(7, "request", "SETPW", [pin]).slice(1, -1));
    assert.deepEqual(set.args, [pin]);
    assert.equal(set.payload.pin, pin);
    const tmp = decode(encode(8, "request", "TEMPPW", ["ADD", pin, "1900000000", "2"]).slice(1, -1));
    assert.equal(tmp.payload.pin, pin);
  }
  for (const bad of ["12345", "1234567890123", "1234567890123456", "12345a", " 12345", "012345 "]) {
    assert.throws(() => encode(1, "request", "SETPW", [bad]), bad);
    assert.throws(() => encode(1, "request", "TEMPPW", ["ADD", bad, "1900000000", "1"]), bad);
  }
});

test("C 与 JS 平台常量对照，避免漂移", () => {
  const header = readFileSync(
    new URL("../../firmware/include/lock_pin_limits.h", import.meta.url), "utf8");
  const macro = (name) => {
    const m = header.match(new RegExp(`^#define\\s+${name}\\s+\\(?([0-9]+)u?\\)?`, "m"));
    assert.ok(m, `缺少宏 ${name}`);
    return Number(m[1]);
  };
  assert.equal(macro("LOCK_PIN_MIN_LEN"), LOCK_PIN_MIN_LEN);
  assert.equal(macro("LOCK_PIN_MAX_LEN"), LOCK_PIN_MAX_LEN);
  assert.equal(macro("LOCK_PIN_DEFAULT_LEN"), LOCK_PIN_DEFAULT_LEN);
  assert.equal(macro("LOCK_PIN_INPUT_MAX"), LOCK_PIN_INPUT_MAX);
  assert.equal(macro("LOCK_PIN_MAX_LEN") + 1, LOCK_PIN_TEXT_CAP);
  assert.ok(header.includes("LOCK_PIN_TEXT_CAP"));
});
