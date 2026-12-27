import test from "node:test";
import assert from "node:assert/strict";
import { encode, decode, ERR_NAMES } from "../src/frame.js";

test("v6 storage and unsupported errors, including enrollment terminal failures", () => {
  for (const [code, name] of [[14, "STORE"], [15, "UNSUPPORTED"]]) {
    assert.equal(ERR_NAMES[code], name);
    const wire = encode(1, "error", "CARDADD", [String(code)]);
    assert.equal(decode(wire.slice(1, -1)).code, code);
  }
  for (const op of ["CARDADD", "FPADD"]) {
    const wire = encode(2, "event", op, ["FAIL", "14"], 0);
    assert.deepEqual(decode(wire.slice(1, -1)).payload, {status:"FAIL", code:14});
  }
  assert.throws(() => encode(3, "error", "MODE", ["16"]));
});

test("full CARDLIST with 10-byte UIDs and uint32 users fits a v6 record", () => {
  const args = Array.from({length:32}, (_, i) => i.toString(16).toUpperCase().padStart(20,"0") + ",4294967295");
  const wire = encode(Number.MAX_SAFE_INTEGER, "reply", "CARDLIST", args);
  assert.ok(Buffer.byteLength(wire) < 1856);
  assert.deepEqual(decode(wire.slice(1, -1)).args, args);
});
