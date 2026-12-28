// 门久开 ALERT 网关业务层单测（Agent C，docs/43C C01/C02/C04/C05 网关侧）。
// 复用 AlertManager 与 Store；覆盖 active/recovered、回放去重、晚到旧恢复不关新告警、仅恢复标待核。
import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";

import { Store } from "../src/store.js";
import { AlertManager, ALERT_STATUS, ALERT_KIND } from "../src/alert.js";

async function tempStore() {
  const dir = await fs.mkdtemp(path.join(os.tmpdir(), "door-alert-"));
  const store = await new Store(dir, { maxRecords: 2000 }).init();
  return { dir, store };
}

test("ALERT door_long：active 建档、recovered 就地恢复、回放不重复推送", async () => {
  const { dir, store } = await tempStore();
  try {
    const out = [];
    const mgr = new AlertManager(store, { deviceId: "lock-01", broadcast: (m) => out.push(m) });

    mgr.handleEvent({ kind: "event", cmd: "ALERT", args: ["door_long", "active"], ts: 1000, seq: 5 });
    assert.equal(store.alerts.length, 1);
    const a = store.alerts[0];
    assert.equal(a.deviceId, "lock-01");
    assert.equal(a.kind, ALERT_KIND.DOOR_LONG);
    assert.equal(a.status, ALERT_STATUS.ACTIVE);
    assert.equal(a.alertId, "door_long:lock-01:5");
    assert.equal(a.triggerEventId, 5);
    assert.ok(out.some((m) => m.type === "alert" && m.alert.alertId === a.alertId));

    // active 重复回放：不新增、不重复推送
    const before = out.filter((m) => m.type === "alert").length;
    mgr.handleEvent({ kind: "event", cmd: "ALERT", args: ["door_long", "active"], ts: 1100, seq: 5 });
    assert.equal(store.alerts.length, 1);
    assert.equal(out.filter((m) => m.type === "alert").length, before);

    // recovered（refId=5，事件号 9）：就地更新同一条，不新增
    mgr.handleEvent({ kind: "event", cmd: "ALERT", args: ["door_long", "recovered", "5"], ts: 60000, seq: 9 });
    assert.equal(store.alerts.length, 1);
    assert.equal(store.alerts[0].status, ALERT_STATUS.RECOVERED);
    assert.equal(store.alerts[0].recoveredEventId, 9);
    assert.equal(store.alerts[0].recoveredAt, 60000);

    // recovered 重复回放：不重复推送
    const recBefore = out.filter((m) => m.type === "alert" && m.recovered).length;
    mgr.handleEvent({ kind: "event", cmd: "ALERT", args: ["door_long", "recovered", "5"], ts: 61000, seq: 9 });
    assert.equal(out.filter((m) => m.type === "alert" && m.recovered).length, recBefore);
  } finally {
    await store.flush().catch(() => {});
    await fs.rm(dir, { recursive: true, force: true });
  }
});

test("ALERT door_long：晚到旧恢复不关闭新告警；仅恢复帧标待核", async () => {
  const { dir, store } = await tempStore();
  try {
    const mgr = new AlertManager(store, { deviceId: "d1" });

    // 第一个 episode：active 5 → recovered 9
    mgr.handleEvent({ kind: "event", cmd: "ALERT", args: ["door_long", "active"], ts: 1000, seq: 5 });
    mgr.handleEvent({ kind: "event", cmd: "ALERT", args: ["door_long", "recovered", "5"], ts: 2000, seq: 9 });
    // 新 episode：active 12
    mgr.handleEvent({ kind: "event", cmd: "ALERT", args: ["door_long", "active"], ts: 70000, seq: 12 });
    // 晚到的旧恢复（refId=5）不得关闭新告警（alertId 不同）
    mgr.handleEvent({ kind: "event", cmd: "ALERT", args: ["door_long", "recovered", "5"], ts: 71000, seq: 13 });

    const oldAlert = store.alerts.find((x) => x.alertId === "door_long:d1:5");
    const newAlert = store.alerts.find((x) => x.alertId === "door_long:d1:12");
    assert.equal(oldAlert.status, ALERT_STATUS.RECOVERED);
    assert.equal(newAlert.status, ALERT_STATUS.ACTIVE);
    assert.equal(store.alerts.filter((x) => x.kind === ALERT_KIND.DOOR_LONG).length, 2);

    // 仅有恢复帧（无对应 active）：标待核，occurredAt=0，不虚构开始时间
    mgr.handleEvent({ kind: "event", cmd: "ALERT", args: ["door_long", "recovered", "99"], ts: 0, seq: 20 });
    const pend = store.alerts.find((x) => x.alertId === "door_long:d1:99");
    assert.ok(pend);
    assert.equal(pend.status, ALERT_STATUS.RECOVERED);
    assert.equal(pend.occurredAt, 0);
    assert.equal(pend.pending, true);
  } finally {
    await store.flush().catch(() => {});
    await fs.rm(dir, { recursive: true, force: true });
  }
});

test("ALERT 告警不写入认证记录、不计考勤", async () => {
  const { dir, store } = await tempStore();
  try {
    const mgr = new AlertManager(store, { deviceId: "d1" });
    mgr.handleEvent({ kind: "event", cmd: "ALERT", args: ["door_long", "active"], ts: 1000, seq: 5 });
    assert.equal(store.records.length, 0);
    assert.equal(store.alerts.length, 1);
  } finally {
    await store.flush().catch(() => {});
    await fs.rm(dir, { recursive: true, force: true });
  }
});