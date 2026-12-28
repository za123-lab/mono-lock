// 门久开告警前端展示模块纯渲染/去重单测（Agent C，web/door-alert.mjs）。
// 覆盖渲染、去重与会话订阅清理。
import test from "node:test";
import assert from "node:assert/strict";

import {
  mountDoorAlerts, alertView, renderAlertRows, ingestAlert, timeText, statusText, alertKey, DOOR_LONG,
} from "../../web/door-alert.mjs";

test("时间/状态文案：未知时间显示待核，不补造", () => {
  assert.equal(timeText(0), "时间待核");
  assert.equal(timeText(NaN), "时间待核");
  assert.equal(statusText("active"), "进行中");
  assert.equal(statusText("recovered"), "已恢复");
});

test("alertView 归一：active 显示进行中与发生时间；pending 标记", () => {
  const v = alertView({
    alertId: "door_long:d:5", deviceId: "d", kind: DOOR_LONG, status: "active",
    occurredAt: 1798761600123, triggerEventId: 5,
  });
  assert.equal(v.kindText, "门久开");
  assert.equal(v.statusText, "进行中");
  assert.notEqual(v.occurredText, "时间待核");
  assert.equal(v.pending, false);

  const p = alertView({ alertId: "door_long:d:99", deviceId: "d", status: "recovered", occurredAt: 0, pending: true });
  assert.equal(p.occurredText, "时间待核");
  assert.equal(p.pending, true);
  assert.equal(p.statusText, "已恢复");
});

test("renderAlertRows：含文案、active/recovered 类名与 data-alert-id", () => {
  const html = renderAlertRows([
    { alertId: "door_long:d:5", deviceId: "d", kind: DOOR_LONG, status: "recovered", occurredAt: 1798761600123, recoveredAt: 1798761660000 },
    { alertId: "door_long:d:6", deviceId: "d", kind: DOOR_LONG, status: "active", occurredAt: 1798761700123 },
  ]);
  assert.ok(html.includes("门久开"));
  assert.ok(html.includes("进行中"));
  assert.ok(html.includes("已恢复"));
  assert.ok(html.includes("door-alert-row--active"));
  assert.ok(html.includes("door-alert-row--recovered"));
  assert.ok(html.includes('data-alert-id="door_long:d:5"'));
  assert.ok(html.includes("恢复："));
});

test("renderAlertRows：空列表给出占位", () => {
  assert.ok(renderAlertRows([]).includes("暂无门久开告警"));
});

test("ingestAlert：同 alertId 去重、recovered 覆盖 active、旧 active 不覆盖已恢复", () => {
  const map = new Map();
  const id = "door_long:d:5";
  assert.equal(ingestAlert(map, { alertId: id, deviceId: "d", status: "active", occurredAt: 1000 }), true);
  assert.equal(map.size, 1);
  assert.equal(ingestAlert(map, { alertId: id, deviceId: "d", status: "recovered", recoveredAt: 2000 }), true);
  assert.equal(map.get(alertKey({ deviceId: "d", alertId: id })).status, "recovered");
  // 重复回放的旧 active 不应覆盖已恢复
  assert.equal(ingestAlert(map, { alertId: id, deviceId: "d", status: "active", occurredAt: 1500 }), false);
  assert.equal(map.get(alertKey({ deviceId: "d", alertId: id })).status, "recovered");
  assert.equal(map.size, 1);
});
test("总览与门久开列表同步，恢复后旧事件不复活，退出清理", () => {
  const listeners = new Map();
  const panel = { innerHTML: "" };
  let summary;
  const unmount = mountDoorAlerts({
    on(type, fn) {
      listeners.set(type, fn);
      return () => listeners.delete(type);
    },
  }, panel, { loadHistory: false, onChange: (view) => { summary = view; } });
  const a = { kind: DOOR_LONG, deviceId: "test", alertId: "test:1", status: "active", occurredAt: 10 };
  assert.equal(summary.loaded, false);
  listeners.get("alert")({ alert: a });
  listeners.get("alerts")({ items: [a] });
  assert.equal(summary.loaded, true);
  assert.equal(summary.active.alertId, a.alertId);
  assert.equal(panel.innerHTML.match(/role="listitem"/g).length, 1);
  listeners.get("alert")({ alert: { ...a, status: "recovered", recoveredAt: 20 } });
  listeners.get("alert")({ alert: a });
  assert.equal(summary.active, null);
  assert.match(panel.innerHTML, /已恢复/);
  unmount();
  assert.equal(panel.innerHTML, "");
  assert.equal(listeners.size, 0);
});
