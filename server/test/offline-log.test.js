import { test } from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { DeviceLink } from "../src/device.js";
import { Store } from "../src/store.js";

test("hello 和状态推送共用同步标志，校准前不报已同步", () => {
  const link = new DeviceLink({});
  link.handshaken = true;
  link.syncDone = true;
  assert.equal(link.synced, false);
  assert.equal(link.state().synced, false);
  link.calibrated = true;
  assert.equal(link.synced, true);
  assert.equal(link.state().synced, true);
  link.syncDone = false;
  assert.equal(link.state().synced, false);
});

test("记录先于游标提交，失败和乱序不能越过落盘位置", async t => {
  const dir = await fs.mkdtemp(path.join(os.tmpdir(), "offline-fp-"));
  t.after(() => fs.rm(dir, { recursive: true, force: true }));
  const store = await new Store(dir, {maxRecords: 200}).init();
  const link = new DeviceLink({deviceId:"lock"}, store);
  assert.equal(await link._saveThrough(249), null);
  const file = store.files.records;
  store.files.records = path.join(dir, "missing", "records.json");
  assert.equal(await link._saveThrough(250), "STORE");
  assert.equal(store.getCursor("lock"), 249);
  store.files.records = file;
  const cursor = store.cursorFile;
  store.cursorFile = path.join(dir, "missing", "cursor.json");
  assert.equal(await link._saveThrough(250), "STORE_CURSOR");
  assert.equal(store.getCursor("lock"), 249);
  store.cursorFile = cursor;
  const writes = [250,251,252,253,251].map(n => link._saveThrough(n));
  assert.deepEqual(await Promise.all(writes), Array(5).fill(null));
  const copy = await new Store(dir, {maxRecords: 200}).init();
  assert.equal(copy.getCursor("lock"), 253);
});
