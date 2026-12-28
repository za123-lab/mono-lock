import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { Store } from "../src/store.js";
import { Protocol } from "../src/protocol.js";

async function tempStore() {
  const dir = await fs.mkdtemp(path.join(os.tmpdir(), "lock-store-"));
  const store = await new Store(dir, { maxRecords: 2000 }).init();
  return { dir, store };
}

test("记录按设备与事件号去重并持久化", async () => {
  const { dir, store } = await tempStore();
  try {
    const rec = { ts: Date.now(), deviceId: "mock-01", eventId: 1, kind: "UNLOCK", method: "R", id: "1A2B3C4D", user: "1", result: "ok", source: "event" };
    assert.equal(store.addRecord(rec), true);
    assert.equal(store.addRecord({ ...rec }), false);
    assert.equal(store.recordPunch({ ...rec, timeStatus: "ok" }), false);
    await store.flush();

    const loaded = await new Store(dir, { maxRecords: 2000 }).init();
    assert.equal(loaded.records.length, 1);
    assert.equal(loaded.records[0].eventId, 1);
    assert.deepEqual(loaded.attendance, {});
    assert.deepEqual(loaded.labels.users, {});
  } finally {
    await fs.rm(dir, { recursive: true, force: true });
  }
});

test("事件去重不重复广播，未知时间不计考勤并标记待核", async () => {
  const { dir, store } = await tempStore();
  try {
    const device = { cfg: { deviceId: "mock-01" }, stat: { state: 0, cards: null, fps: null, at: 0 }, state() { return {}; } };
    const out = [];
    const protocol = new Protocol(store, device, (msg) => out.push(msg));

    protocol.handleEvent({ name: "UNLOCK", args: ["R", "1A2B3C4D", "4294967295"], ts: 0, seq: 1 });
    assert.equal(store.records.length, 1);
    assert.equal(store.records[0].timeStatus, "unknown");
    assert.equal(Object.keys(store.attendance).length, 0);
    const firstBroadcastCount = out.length;
    assert.ok(firstBroadcastCount >= 2);

    protocol.handleEvent({ name: "UNLOCK", args: ["R", "1A2B3C4D", "4294967295"], ts: 0, seq: 1 });
    assert.equal(store.records.length, 1);
    assert.equal(out.length, firstBroadcastCount);

    const now = Date.now();
    protocol.handleEvent({ name: "UNLOCK", args: ["R", "1A2B3C4D", "4294967295"], ts: now, seq: 2 });
    assert.equal(store.records.length, 2);
    assert.equal(store.records[1].timeStatus, "ok");
    assert.deepEqual(store.attendance, {});
    protocol.handleEvent({ name: "UNLOCK", args: ["F", "5", "4294967295"], ts: now, seq: 3 });
    const day = Object.keys(store.attendance)[0];
    assert.ok(day);
    assert.ok(store.attendance[day]["4294967295"].in);
    await store.flush();
  } finally {
    await fs.rm(dir, { recursive: true, force: true });
  }
});

test("并发分配超过 99，不复用删除或预留的编号，重启延续且耗尽不回绕", async () => {
  const {dir,store} = await tempStore();
  try {
    const ids = await Promise.all(Array.from({length: 105}, () => store.reserveUserId()));
    assert.deepEqual(ids, Array.from({length:105}, (_,i) => i+1));
    store.upsertUser("104", "测试用户");
    store.removeUser(104);
    await store.flush();
    const next = await new Store(dir, {}).init();
    assert.equal(await next.reserveUserId(), 106);
    await fs.writeFile(next.counterFile, "4294967295");
    const full = await new Store(dir, {}).init();
    await assert.rejects(full.reserveUserId(), RangeError);
    await fs.writeFile(next.counterFile, "bad");
    await assert.rejects(new Store(dir, {}).init(), /序列/);
  } finally {
    await fs.rm(dir, {recursive:true,force:true});
  }
});
