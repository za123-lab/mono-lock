import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";
import { Store } from "../src/store.js";
import { BrowserHub } from "../src/ws.js";

async function tempDir() {
  return fs.mkdtemp(path.join(os.tmpdir(), "lock-people-store-"));
}

test("旧 users.json 无 enabled：加载为待同步，绝不默认启用", async () => {
  const dir = await tempDir();
  try {
    await fs.writeFile(path.join(dir, "users.json"), JSON.stringify([
      { id: 7, name: "张 三", createdAt: 1 },
    ]));
    await fs.writeFile(path.join(dir, "last-user-id.json"), "7");
    const store = await new Store(dir, { maxRecords: 100 }).init();
    assert.equal(store.users[0].enabled, null);
    assert.equal(store.users[0].syncState, "pending");
  } finally {
    await fs.rm(dir, { recursive: true, force: true });
  }
});

test("设备名册核对：更新已知、登记 device-only、本地缺失保留并标 missing", async () => {
  const dir = await tempDir();
  try {
    const store = await new Store(dir, { maxRecords: 100 }).init();
    await store.reserveUserId();
    await store.reserveUserId();
    store.upsertUser("1", "旧 名", true);
    store.upsertUser("2", "本地 二", true);
    store.applyDeviceRoster([
      { id: 1, name: "新 名", enabled: false },
      { id: 3, name: "设备 人", enabled: true },
    ]);
    assert.equal(store.findUser(1).name, "新 名");
    assert.equal(store.findUser(1).enabled, false);
    assert.equal(store.findUser(2).syncState, "missing", "本地有设备无的人员保留并标待同步");
    assert.equal(store.findUser(3).syncState, "device-only");
    assert.equal(store.rosterConflict, true, "设备编号 3 高于网关高水位 2，必须禁止发号");
    await assert.rejects(store.reserveUserId(), /未登记编号/);
    await store.flush();
  } finally {
    await fs.rm(dir, { recursive: true, force: true });
  }
});

test("写入意图重启后 pending 变 unknown，不自动重放", async () => {
  const dir = await tempDir();
  try {
    const store = await new Store(dir, { maxRecords: 100 }).init();
    const op = store.beginOperation({ kind: "USER_RENAME", target: "5", desired: { name: "张 甲" } });
    await store.flush();
    const reloaded = await new Store(dir, { maxRecords: 100 }).init();
    const found = reloaded.pendingOperations().find(o => o.id === op.id);
    assert.ok(found);
    assert.equal(found.state, "unknown");
    assert.equal(found.kind, "USER_RENAME");
  } finally {
    await fs.rm(dir, { recursive: true, force: true });
  }
});

test("改名/启停/删除只影响当前人员，历史考勤按编号保留", async () => {
  const dir = await tempDir();
  try {
    const store = await new Store(dir, { maxRecords: 100 }).init();
    const id = await store.reserveUserId();
    store.upsertUser(id, "张 三", true);
    store.renameUser(id, "张 乙");
    store.setUserEnabled(id, false);
    assert.equal(store.findUser(id).name, "张 乙");
    assert.equal(store.findUser(id).enabled, false);
    store.recordPunch(fingerprint(id, 1, 9));
    store.removeUser(id);
    assert.equal(store.findUser(id), null);
    assert.equal(store.attendance["2020-12-28"][id].out, null);
    assert.equal(await store.reserveUserId(), id + 1, "删除后编号不复用");
    await store.flush();
  } finally {
    await fs.rm(dir, { recursive: true, force: true });
  }
});
test("考勤按人员编号关联：改名后显示新名，删除后仍保留编号并标注已删除", async () => {
  const dir = await tempDir();
  try {
    const store = await new Store(dir, { maxRecords: 100 }).init();
    const id = await store.reserveUserId();
    store.upsertUser(id, "张 三", true);
    store.recordPunch(fingerprint(id, 1, 9));
    store.recordPunch(fingerprint(id, 2, 17));
    const hub = new BrowserHub(
      { webPort: 1, host: "127.0.0.1", sessionMs: 1000 },
      { device: { on() {} }, protocol: {}, store },
    );
    let rows = hub.attendanceFor("2020-12-28");
    assert.equal(rows.length, 1);
    assert.equal(rows[0].userId, id);
    assert.equal(rows[0].name, "张 三");
    assert.equal(rows[0].deleted, false);

    store.renameUser(id, "张 乙");
    rows = hub.attendanceFor("2020-12-28");
    assert.equal(rows[0].name, "张 乙", "改名后按编号显示新名");

    store.removeUser(id);
    rows = hub.attendanceFor("2020-12-28");
    assert.equal(rows[0].userId, id, "删除后历史仍按编号保留");
    assert.equal(rows[0].name, null);
    assert.equal(rows[0].deleted, true);
    await store.flush();
  } finally {
    await fs.rm(dir, { recursive: true, force: true });
  }
});
function fingerprint(user, eventId, hour) {
  return { kind: "UNLOCK", method: "F", result: "ok", timeStatus: "ok", deviceId: "test",
    ts: new Date(2020, 11, 28, hour).getTime(), user, eventId };
}
