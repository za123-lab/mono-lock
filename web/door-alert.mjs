// door-alert.mjs —— 门久开告警展示模块（零依赖原生 JS）。
//
// 边界：只做「把已由网关去重的告警对象渲染成细线行」与「订阅 alert/alerts 消息并就地更新」，
// 不做任何推算（不根据开锁/状态/计时器猜门态），不读写协议、不构造设备事件。
// 告警对象字段见 docs/04 §4.2 ALERT 与 docs/34（alertId/kind/status/occurredAt/recoveredAt/
// triggerEventId/pending）。同一 alertId 只保留一条；active→recovered 就地更新不新增行。
//
// 视觉：门序 MONO「细线行、非卡片」（docs/40 §3），样式见 web/door-alert.css。

export const DOOR_LONG = "door_long";
const ACTIVE = "active";
const RECOVERED = "recovered";

export function kindText(kind) {
  return kind === DOOR_LONG ? "门久开" : String(kind ?? "");
}

export function statusText(status) {
  if (status === ACTIVE) return "进行中";
  if (status === RECOVERED) return "已恢复";
  return String(status ?? "");
}

/** 时间：>0 显示本地时间；0/未知/非法显示「时间待核」，不拿接收时间补造。 */
export function timeText(ts) {
  if (!Number.isFinite(ts) || ts <= 0) return "时间待核";
  const d = new Date(ts);
  if (Number.isNaN(d.getTime())) return "时间待核";
  const p = (n) => String(n).padStart(2, "0");
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}`;
}

/** 归一为展示行对象（纯函数，便于单测）。 */
export function alertView(a) {
  const alert = a ?? {};
  const status = alert.status === RECOVERED ? RECOVERED : ACTIVE;
  return {
    alertId: alert.alertId ?? "",
    deviceId: alert.deviceId ?? "",
    kind: alert.kind ?? DOOR_LONG,
    kindText: kindText(alert.kind ?? DOOR_LONG),
    status,
    statusText: statusText(status),
    pending: Boolean(alert.pending),
    occurredText: timeText(alert.occurredAt),
    recoveredText: status === RECOVERED ? timeText(alert.recoveredAt) : "",
    triggerEventId: Number.isSafeInteger(alert.triggerEventId) ? alert.triggerEventId : null,
  };
}

export function escapeHtml(s) {
  return String(s ?? "").replace(/[&<>"']/g, (c) => (
    { "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]
  ));
}

function rowHtml(v) {
  const cls = ["door-alert-row", `door-alert-row--${v.status}`];
  if (v.pending) cls.push("door-alert-row--pending");
  const time = v.status === RECOVERED
    ? `发生：${escapeHtml(v.occurredText)} · 恢复：${escapeHtml(v.recoveredText)}`
    : `发生：${escapeHtml(v.occurredText)}`;
  const pending = v.pending ? '<span class="door-alert-pending">时间/关联待核</span>' : "";
  const main = `<span class="door-alert-main">`
    + `<span class="door-alert-kind">${escapeHtml(v.kindText)}</span>`
    + `<span class="door-alert-status">${escapeHtml(v.statusText)}</span>`
    + pending
    + `</span>`;
  return `<div class="${cls.join(" ")}" role="listitem" data-alert-id="${escapeHtml(v.alertId)}">`
    + `<span class="door-alert-dot" aria-hidden="true"></span>`
    + main
    + `<span class="door-alert-time">${time}</span>`
    + `</div>`;
}

/** 渲染门久开告警列表；按发生时间倒序（未知时间排后）。 */
export function renderAlertRows(alerts) {
  const rows = (Array.isArray(alerts) ? alerts : [])
    .filter((a) => (a?.kind ?? DOOR_LONG) === DOOR_LONG)
    .sort((a, b) => (Number(b.occurredAt) || 0) - (Number(a.occurredAt) || 0))
    .map(alertView);
  if (!rows.length) {
    return '<div class="door-alert-empty">暂无门久开告警</div>';
  }
  return rows.map(rowHtml).join("");
}

/** 去重键：deviceId + alertId（与网关 store 去重口径一致）。 */
export function alertKey(a) {
  return `${a?.deviceId ?? ""}|${a?.alertId ?? ""}`;
}

/**
 * 合并一条告警到 Map（就地更新，不新增重复行）：
 *  - 重复回放的 active 不覆盖已 recovered 的历史状态；
 *  - recovered 覆盖同 alertId 的 active（就地原地更新）。
 * 返回是否发生变化。
 */
export function ingestAlert(map, a) {
  if (!(map instanceof Map) || !a || !a.alertId) return false;
  const key = alertKey(a);
  const prev = map.get(key);
  if (prev && prev.status === RECOVERED && a.status === ACTIVE) return false; // 旧 active 不覆盖已恢复
  map.set(key, { ...prev, ...a });
  return true;
}

/** 绑定到 link（web/ws.js 的 Link）并把告警渲染进容器；返回解绑函数。 */
export function mountDoorAlerts(link, container, opts = {}) {
  if (!link || !container || typeof container !== "object") return () => {};
  const map = new Map();
  let loaded = false;
  const render = () => {
    const items = [...map.values()];
    const html = loaded || items.length ? renderAlertRows(items) : '<div class="door-alert-empty">正在核对门久开记录…</div>';
    if (container.innerHTML !== html) container.innerHTML = html;
    opts.onChange?.({ loaded, active: items.find((a) => a.status === ACTIVE) ?? null });
  };
  const accept = (a) => a?.kind === DOOR_LONG && ingestAlert(map, a);
  const offAlert = link.on?.("alert", (m) => {
    if (accept(m?.alert)) render();
  });
  const offAlerts = link.on?.("alerts", (m) => {
    if (!Array.isArray(m?.items)) return;
    for (const a of m.items) accept(a);
    loaded = true;
    render();
  });
  if (opts.loadHistory !== false && typeof link.send === "function") {
    // 服务端若支持 alerts 查询会回 history；不支持时忽略，不影响实时推送渲染。
    try { link.send({ type: "alerts", kind: DOOR_LONG, limit: 200 }); } catch { /* ignore */ }
  }
  render();
  return () => {
    offAlert?.();
    offAlerts?.();
    map.clear();
    container.innerHTML = "";
  };
}