// 告警业务层单测（Agent 05，本轮新增）：复用 STATE=8 派生锁定告警/恢复、
// 告警入库持久化与按 deviceId+alertId 去重、历史查询。
import test from "node:test";
import assert from "node:assert/strict";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";

import { Store } from "../src/store.js";
import { AlertManager, ALERT_STATUS } from "../src/alert.js";

async function tempStore() {
  const dir = await fs.mkdtemp(path.join(os.tmpdir(), "lock-alert-"));
  const store = await new Store(dir, { maxRecords: 2000 }).init();
  return { dir, store };
}

test("STATE=8 产生锁定告警、离开恢复、边沿去重", async () => {
  const { dir, store } = await tempStore();
  try {
    const out = [];
    const mgr = new AlertManager(store, { deviceId: "mock-01", broadcast: (m) => out.push(m) });

    // 待机 → 无告警
    mgr.handleEvent({ kind: "event", cmd: "STATE", args: ["0"], ts: 1000, seq: 4 });
    assert.equal(store.alerts.length, 0);

    // 进入锁定 → 1 条 active
    mgr.handleEvent({ kind: "event", cmd: "STATE", args: ["8"], ts: 2000, seq: 5 });
    assert.equal(store.alerts.length, 1);
    const a = store.alerts[0];
    assert.equal(a.deviceId, "mock-01");
    assert.equal(a.kind, "lockout");
    assert.equal(a.status, ALERT_STATUS.ACTIVE);
    assert.equal(a.alertId, "lockout:mock-01:5");
    assert.equal(a.triggerEventId, 5);
    assert.ok(out.some((m) => m.type === "alert" && m.alert.alertId === a.alertId));

    // 锁定持续期间重复 STATE=8：非边沿，不新增
    mgr.handleEvent({ kind: "event", cmd: "STATE", args: ["8"], ts: 2500, seq: 6 });
    assert.equal(store.alerts.length, 1);

    // 恢复：更新同一记录为 recovered，不新增
    mgr.handleEvent({ kind: "event", cmd: "STATE", args: ["0"], ts: 60000, seq: 7 });
    assert.equal(store.alerts.length, 1);
    assert.equal(store.alerts[0].status, ALERT_STATUS.RECOVERED);
    assert.equal(store.alerts[0].recoveredEventId, 7);
    assert.ok(out.some((m) => m.type === "alert" && m.recovered === true));

    // 再次进入锁定 → 新 episode，新增一条
    mgr.handleEvent({ kind: "event", cmd: "STATE", args: ["8"], ts: 70000, seq: 8 });
    assert.equal(store.alerts.length, 2);
    assert.equal(store.alerts[1].alertId, "lockout:mock-01:8");
    assert.equal(store.alerts[1].status, ALERT_STATUS.ACTIVE);
  } finally {
    await store.flush().catch(() => {});
    await fs.rm(dir, { recursive: true, force: true });
  }
});

test("告警入库持久化、store 去重与查询、通用 ingest 去重", async () => {
  const { dir, store } = await tempStore();
  try {
    assert.equal(store.addAlert({ deviceId: "d1", alertId: "a1", kind: "lockout", status: "active", occurredAt: 100 }), true);
    // 同 deviceId+alertId 重复 → 丢弃
    assert.equal(store.addAlert({ deviceId: "d1", alertId: "a1", kind: "lockout", status: "active", occurredAt: 200 }), false);
    // 不同设备同 alertId → 独立保留
    assert.equal(store.addAlert({ deviceId: "d2", alertId: "a1", kind: "lockout", status: "active", occurredAt: 300 }), true);
    assert.equal(store.queryAlerts({ deviceId: "d1" }).length, 1);
    assert.equal(store.queryAlerts({ kind: "lockout" }).length, 2);

    await store.flush();
    const reloaded = await new Store(dir, { maxRecords: 2000 }).init();
    assert.equal(reloaded.alerts.length, 2);

    // 通用接入口（门久开等协议确认后接入）同样按 deviceId+alertId 去重
    const mgr = new AlertManager(reloaded, { deviceId: "d1" });
    assert.equal(mgr.ingestAlert({ alertId: "door:d1:1", kind: "door_long", occurredAt: 400 }), true);
    assert.equal(mgr.ingestAlert({ alertId: "door:d1:1", kind: "door_long", occurredAt: 500 }), false);
    assert.equal(mgr.listAlerts({ kind: "door_long" }).length, 1);
    await reloaded.flush();
  } finally {
    await store.flush().catch(() => {});
    await fs.rm(dir, { recursive: true, force: true });
  }
});