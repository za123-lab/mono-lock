import { mountRoster } from "./roster-ui.mjs";
import { adminPassword, lockPinValid, LOCK_PIN_DEFAULT_LEN } from "./contract.mjs";
// 上位机前端（06A · v0.5 视觉升级）：状态 → 重渲染章节（02 §3.3），网络层只有 ws.js 一个出口。
// 数据只来自网关/设备的真实回报；缺失显示“待获取 / 暂不可用”，禁止伪造结果。
import { Link, bindReplies } from "./ws.js";
import { CHAPTERS, els, $, $$, icon, escapeHtml } from "./ui.js";
import { enhanceControls, refreshControls, closeControlLayer } from "./controls.js";
import { mountDoorAlerts, timeText } from "./door-alert.mjs";

/* ── 全局状态 ──────────────────────────────────────────────────────────── */
const state = {
  /** 浏览器 ↔ 网关（服务端）的 WebSocket 连接：connecting / open / closed */
  conn: "connecting",
  /** 设备状态（服务端推送的 state 消息） */
  device: {
    online: false, ready: false, synced: false, syncError: null,
    fw: null, proto: null, lastSeen: null, state: 0, cards: null, fps: null,
  },
  serverInfo: { version: null, lineBytes: null },
  /** 当前入口：local（本机回环）/ lan（受控局域网 HTTPS，04 §7.1）。 */
  entry: "local",
  /** 服务端入口能力：局域网不提供原始日志与维护恢复。 */
  caps: { logs: true, maintenance: true },
  /** 当前连接上的会话已由服务端确认 */
  authed: false,
  /** 本地仍有未过期令牌，断开后等待重连重新确认会话 */
  reauth: false,
  loggingIn: false,
  chapter: "overview",
  records: [],
  recordsLoaded: false,
  recordsLoading: false,
  recordFilter: { method: "", result: "", user: "" },
  attendanceDate: "",
  attendanceQuery: "", // 留空时跟随网关的本地自然日
  attendance: [],
  attendanceLoaded: false,
  currentRule: null,
  dayRule: null,
  ruleDirty: false,
  ruleSaving: false,
  users: [],
  usersLoaded: false,
  /** 人员管理能力与设备名册核对状态：unknown/scanning/ready/unsupported/error。 */
  people: { status: "unknown", error: "", scannedAt: 0, allocationBlocked: false, lastUserId: 0, pendingOperations: [] },
  userSearch: "",
  cards: null,
  cardsErr: "",
  fps: null,
  fpsErr: "",
  temps: [],
  tempsLoaded: false,
  labels: { cards: {}, fps: {}, users: {} },
  logs: [],
  logLevel: "info",
  /** 防窥密码开关：null = 未知/读取中，true/false = 门锁回报的真实值 */
  peek: null,
  peekErr: "",
  /** 单一用户密码当前关联的用户（来自 PWINFO） */
  passwordUser: null,
  passwordErr: "",
  passwordLoaded: false,
  /** 正在用会话令牌恢复登录态 */
  resuming: false,
  /** 登录页提示文案（空则使用默认在线提示） */
  gateMsg: "",
  /** 登录页标题下方的会话失效 / 网关恢复提示（与设备在线状态分开呈现） */
  gateNotice: "",
  /** 远程开锁已受理、等待门锁 UNLOCK 事件或状态 4 确认 */
  unlockPending: false,
  /** 录入等待（WAIT 已受理后 30 秒窗口）：{ kind: "card" | "fp", until } */
  enroll: null,
  /** 本次生成的临时密码（只在内存显示一次） */
  tempResult: null,
  /** 人员章当前选中的人员编号（桌面右栏 / 手机弹窗共用） */
  selectedUser: null,
  /** 总览区就地操作反馈：{ text, tone }，成功类只留这一处确认，不弹浮层 */
  opFeedback: null,
};

/** 会话代次：退出、断线或身份失效时递增，用于丢弃过期的异步回调。 */
let sessionEpoch = 0;
/** 提示条定时器，退出/失效时统一清除。 */
const toastTimers = new Set();
let unlockTimer = null;
let unmountDoorAlerts;
let doors = { loaded: false, active: null };
let unlockAttempt = 0;
let visitorView = 0;
let modalLastFocus = null;
let labelsWaiters = [];

/** 网关连接是否在线。 */
const gatewayOpen = () => state.conn === "open";
/** 是否处于管理台界面（当前会话有效，或断线后等待重新确认）。 */
const inApp = () => state.authed || state.reauth;
/** 只有网关连通、会话已确认、设备在线且就绪时才允许任何管理/写操作。 */
const canOperate = () => gatewayOpen() && state.authed && state.device.online && state.device.ready;

/* ── 小工具 ────────────────────────────────────────────────────────────── */
const STATE_TEXT = {
  0: "待机",
  1: "密码输入中",
  2: "等待刷卡",
  3: "指纹认证中",
  4: "已开锁",
  5: "验证失败",
  6: "录卡模式",
  7: "录指纹模式",
  8: "失败锁定",
};

const STATE_CODES = ["S_IDLE", "S_PWD_INPUT", "S_RFID_WAIT", "S_FP_AUTH", "S_UNLOCKED", "S_DENIED", "S_CARD_ADD", "S_FP_ADD", "S_LOCKOUT"];

const METHOD_TEXT = { P: "密码", R: "刷卡", F: "指纹", U: "远程", T: "临时密码" };
const METHOD_ICON = { P: "key", R: "card", F: "fingerprint", U: "phone", T: "ticket" };
const METHOD_TONE = { P: "tone-brand", R: "tone-teal", F: "tone-violet", U: "tone-slate", T: "tone-amber" };

const ERR_TEXT = {
  1: "设备忙",
  2: "卡片操作失败",
  3: "卡片已满",
  4: "卡片 / 目标不存在",
  5: "指纹操作失败",
  6: "网络错误",
  7: "参数错误",
  8: "未认证",
  9: "超时",
  10: "冲突 / 游标不可恢复",
  11: "管理员锁定中",
  12: "临时密码已满",
  13: "用户操作失败",
  14: "设备存储未启用或保存失败，请核对设备记录",
  15: "当前固件不支持此操作",
};

function todayKey(d = new Date()) {
  const y = d.getFullYear();
  const m = String(d.getMonth() + 1).padStart(2, "0");
  const day = String(d.getDate()).padStart(2, "0");
  return `${y}-${m}-${day}`;
}

function pad2(n) {
  return String(n).padStart(2, "0");
}

function fmtTime(ts) {
  const d = new Date(ts);
  return `${pad2(d.getHours())}:${pad2(d.getMinutes())}:${pad2(d.getSeconds())}`;
}

function fmtDate(ts) {
  const d = new Date(ts);
  return `${pad2(d.getMonth() + 1)}-${pad2(d.getDate())}`;
}

function fmtDateTime(ts) {
  return `${fmtDate(ts)} ${fmtTime(ts)}`;
}

function relTime(ts) {
  const diff = Math.max(0, Date.now() - ts);
  if (diff < 60_000) return "刚刚";
  if (diff < 3_600_000) return `${Math.floor(diff / 60_000)} 分钟前`;
  if (diff < 86_400_000) return `${Math.floor(diff / 3_600_000)} 小时前`;
  return `${Math.floor(diff / 86_400_000)} 天前`;
}

function errText(res) {
  if ((res?.code === 14 && res.msg === "STORE") ||
      (res?.code === 15 && res.msg === "UNSUPPORTED")) {
    return ERR_TEXT[res.code] + "（" + res.code + "）";
  }
  if (res?.msg) return res.msg;
  return ERR_TEXT[res?.code] ?? `错误 ${res?.code ?? "?"}`;
}

/** 6～12 位 PIN 校验（docs/04 §3）：旧固件（未声明 -p12）仅支持 6 位。 */
function pinRuleError(pin, what) {
  if (!lockPinValid(pin)) return `${what}需为 6～12 位数字（保留前导零，仅 ASCII 数字）`;
  if (pin.length > LOCK_PIN_DEFAULT_LEN && state.device?.pinLong === false) {
    return `当前设备为旧固件，${what}仅支持 6 位数字；7～12 位会被拒绝`;
  }
  return "";
}

function toast(text, kind = "info", duration = 3600) {
  const node = document.createElement("div");
  node.className = "toast";
  node.dataset.kind = kind === "ok" ? "ok" : kind === "err" ? "err" : "info";
  node.innerHTML = icon(kind === "ok" ? "check" : kind === "err" ? "alert" : "info");
  const span = document.createElement("span");
  span.textContent = text;
  node.append(span);
  els.toastArea.append(node);
  const timer = setTimeout(() => {
    toastTimers.delete(timer);
    node.remove();
  }, duration);
  toastTimers.add(timer);
}

function clearToasts() {
  for (const timer of toastTimers) clearTimeout(timer);
  toastTimers.clear();
  els.toastArea.replaceChildren();
}

let opFeedbackTimer = null;

/**
 * 总览区就地反馈：登录成功、开锁成功这类「已在当前页面发生」的结果用它，
 * 不弹浮层遮挡最近动态。异常与连接中断仍走 toast。
 */
function setOpFeedback(text, tone = "ok", duration = 4000) {
  clearTimeout(opFeedbackTimer);
  state.opFeedback = text ? { text, tone } : null;
  if (text && duration > 0) {
    opFeedbackTimer = setTimeout(() => {
      state.opFeedback = null;
      renderCover();
    }, duration);
  }
  renderCover();
}

function clearOpFeedback() {
  clearTimeout(opFeedbackTimer);
  state.opFeedback = null;
}

/** 按钮忙碌态：保留原始内容，恢复时还原。 */
function setBusy(btn, busy, busyText = "处理中…") {
  if (!btn) return;
  if (busy) {
    if (btn.dataset.idleLabel === undefined) btn.dataset.idleLabel = btn.innerHTML;
    btn.classList.add("is-busy");
    btn.disabled = true;
    btn.innerHTML = `<span class="spinner" aria-hidden="true"></span><span>${escapeHtml(busyText)}</span>`;
  } else {
    btn.classList.remove("is-busy");
    if (btn.dataset.idleLabel !== undefined) {
      btn.innerHTML = btn.dataset.idleLabel;
      delete btn.dataset.idleLabel;
    }
  }
}

function setFieldError(input, msg) {
  const field = input?.closest(".field");
  if (!field) return;
  let node = field.querySelector(".field__error");
  if (!msg) {
    node?.remove();
    input.removeAttribute("aria-invalid");
    return;
  }
  if (!node) {
    node = document.createElement("p");
    node.className = "field__error";
    field.appendChild(node);
  }
  node.textContent = msg;
  input.setAttribute("aria-invalid", "true");
}

function clearFormErrors(form) {
  if (!form) return;
  for (const node of $$(".field__error", form)) node.remove();
  for (const input of $$("[aria-invalid]", form)) input.removeAttribute("aria-invalid");
}

function setFormMsg(el, text = "", kind = "") {
  if (!el) return;
  el.textContent = text;
  el.dataset.kind = kind;
}

/* ── 通用弹窗（确认 / 详情） ───────────────────────────────────── */
function openModal({ title, body, foot = "", wide = false, onOpen = null, onClose = null }) {
  if (!modalLastFocus && document.activeElement instanceof HTMLElement) modalLastFocus = document.activeElement;
  els.modalRoot.hidden = false;
  els.modalBox.classList.toggle("modal--wide", Boolean(wide));
  els.modalTitle.textContent = title;
  els.modalBody.innerHTML = body;
  els.modalFoot.innerHTML = foot;
  els.modalFoot.hidden = !foot;
  modalCloseHandler = onClose;
  document.body.classList.add("modal-open");
  els.modalBox.focus({ preventScroll: true });
  // 弹窗里若带原生下拉，同样套上自制外观
  refreshControls(els.modalBox);
  onOpen?.(els.modalBox);
}

let modalCloseHandler = null;

function closeModal({ silent = false } = {}) {
  if (els.modalRoot.hidden) return;
  closeControlLayer();
  els.modalRoot.hidden = true;
  els.modalBody.innerHTML = "";
  els.modalFoot.innerHTML = "";
  document.body.classList.remove("modal-open");
  const handler = modalCloseHandler;
  modalCloseHandler = null;
  if (!silent) handler?.();
  const focus = modalLastFocus;
  modalLastFocus = null;
  focus?.focus?.({ preventScroll: true });
}

/** 二次确认弹窗：返回 Promise<boolean>，取消 / Esc / 点遮罩视为 false。 */
function confirmModal({ title, message, confirmText = "确认", cancelText = "取消", tone = "primary" }) {
  return new Promise((resolve) => {
    let settled = false;
    const done = (v) => {
      if (settled) return;
      settled = true;
      resolve(v);
      closeModal({ silent: v });
    };
    openModal({
      title,
      body: `<div class="confirm">
        <p class="confirm__text">${message}</p>
      </div>`,
      foot: `<button class="btn btn--ghost" type="button" data-confirm-cancel>${escapeHtml(cancelText)}</button>
        <button class="btn ${tone === "danger" ? "btn--danger" : "btn--primary"}" type="button" data-confirm-ok>${escapeHtml(confirmText)}</button>`,
      onOpen(box) {
        const okBtn = box.querySelector("[data-confirm-ok]");
        const cancelBtn = box.querySelector("[data-confirm-cancel]");
        cancelBtn?.focus();
        okBtn?.addEventListener("click", () => done(true));
        cancelBtn?.addEventListener("click", () => done(false));
        box.querySelectorAll("[data-modal-close]").forEach((el) => el.addEventListener("click", () => done(false)));
      },
      onClose() {
        if (!settled) {
          settled = true;
          resolve(false);
        }
      },
    });
  });
}

/* ── 会话与登录 ────────────────────────────────────────────────────────── */
function clearSensitiveState() {
  roster.reset();
  unmountDoorAlerts?.();
  unmountDoorAlerts = null;
  doors = { loaded: false, active: null };
  state.records = [];
  state.recordsLoaded = false;
  state.recordsLoading = false;
  state.recordFilter = { method: "", result: "", user: "" };
  state.attendance = [];
  state.attendanceDate = state.attendanceQuery = "";
  state.currentRule = state.dayRule = null;
  state.ruleDirty = state.ruleSaving = false;
  document.getElementById("att-rules").open = false;
  document.getElementById("att-rule-form").reset();
  setFormMsg(document.getElementById("att-rule-msg"), "");
  state.attendanceLoaded = false;
  state.users = [];
  state.usersLoaded = false;
  state.people = { status: "unknown", error: "", scannedAt: 0, allocationBlocked: false, lastUserId: 0, pendingOperations: [] };
  state.userSearch = "";
  state.cards = null;
  state.cardsErr = "";
  state.fps = null;
  state.fpsErr = "";
  state.temps = [];
  state.tempsLoaded = false;
  state.labels = { cards: {}, fps: {}, users: {} };
  state.logs = [];
  state.peek = null;
  state.peekErr = "";
  state.passwordUser = null;
  state.passwordErr = "";
  state.passwordLoaded = false;
  state.unlockPending = false;
  state.enroll = null;
  state.tempResult = null;
  state.selectedUser = null;
  clearOpFeedback();
  clearTimeout(unlockTimer);
  entered = false;
}

function resetReveal(input, btn, on = false) {
  if (input) input.type = on ? "text" : "password";
  if (btn) {
    btn.setAttribute("aria-pressed", String(on));
    btn.setAttribute("aria-label", on ? "隐藏口令" : "显示口令");
    btn.innerHTML = icon(on ? "eyeOff" : "eye");
  }
}

/** 清理所有口令类输入，并把登录口令恢复为默认遮挡。 */
function clearVisitorPin() {
  visitorView += 1;
  state.tempResult = null;
  els.inpTempPw.value = "";
  els.tempResult.hidden = true;
  els.tempResult.replaceChildren();
}

function clearPasswordFields() {
  for (const input of $$("input", els.formSetapw)) input.value = "";
  els.inpSetpw.value = "";
  resetReveal(els.inpSetapw, els.setapwReveal);
  setFormMsg(els.setapwMsg, "");
}

function clearSensitiveInputs() {
  clearPasswordFields();
  clearVisitorPin();
  for (const button of $$("button.is-busy", els.shell)) setBusy(button, false);
  resetReveal(els.loginPwd, els.loginReveal, false);
  if (els.loginPwd) els.loginPwd.value = "";
  for (const form of [els.formSetpw, els.formSetapw, els.formTemp, els.formUser, els.formRecords]) clearFormErrors(form);
  setFormMsg(els.setapwMsg, "");
  setFormMsg($("#temp-form-msg"), "");
}

function dropAuth(reason = "会话已失效，请重新登录") {
  sessionEpoch += 1;
  link.clearSession();
  state.authed = false;
  state.reauth = false;
  state.resuming = false;
  state.loggingIn = false;
  state.gateMsg = reason;
  resumingPromise = null;
  clearTimeout(unlockTimer);
  closeModal({ silent: true });
  clearSensitiveState();
  clearSensitiveInputs();
  clearToasts();
  setBusy(els.loginBtn, false);
  updateSessionDisplay();
  renderAuth();
  render();
  showGateHint();
  window.scrollTo({ top: 0 });
}

const link = new Link((s) => onStatus(s));
bindReplies(link);

function onStatus(s) {
  if (s === "open") {
    state.conn = "open";
    if (!state.authed) state.gateMsg = "";
    if (link.hasSession()) tryResume();
    render();
    if (!inApp()) showGateHint();
  } else if (s === "closed") {
    const wasInApp = inApp();
    const lostUnlock = state.unlockPending;
    state.conn = "closed";
    sessionEpoch += 1;
    link._emit("auth", { ok: false, code: 6, msg: "连接已断开" });
    state.resuming = false;
    resumingPromise = null;
    state.loggingIn = false;
    state.device = { ...state.device, online: false, ready: false, synced: false, syncError: null, cards: null, fps: null };
    clearTimeout(unlockTimer);
    closeModal({ silent: true });
    if (wasInApp) {
      state.authed = false;
      state.reauth = true;
      state.gateMsg = "";
      clearSensitiveState();
      clearSensitiveInputs();
      clearToasts();
      if (lostUnlock) setOpFeedback("连接中断，开锁结果未知。恢复后请核对通行记录。", "err", 0);
    } else {
      state.authed = false;
      state.reauth = false;
      state.gateMsg = "";
      setBusy(els.loginBtn, false);
      clearSensitiveInputs();
    }
    render();
    if (!inApp()) showGateHint("网关连接已断开，正在重连……");
  } else {
    state.conn = "connecting";
    render();
    if (!inApp()) showGateHint();
  }
}

/** 三种独立状态：网关连接、设备在线与就绪、会话认证。 */
function gatewayLabel() {
  if (state.conn === "open") return { dot: "1", text: "网关已连接" };
  if (state.conn === "closed") return { dot: "0", text: "网关已断开" };
  return { dot: "pending", text: "网关连接中" };
}

function syncLabel() {
  if (!gatewayOpen()) return "网关未连接";
  const d = state.device;
  if (!d.online) return "设备离线";
  if (d.syncError === "CONFLICT") return "补传缺口（CONFLICT）";
  if (d.syncError === "STORE" || d.syncError === "STORE_CURSOR") return "记录保存失败";
  if (d.syncError) return "同步失败";
  if (d.ready && d.synced) return "已同步";
  return "正在同步记录";
}

function deviceLabel() {
  if (!gatewayOpen()) return { dot: state.conn === "connecting" ? "pending" : "0", text: "设备状态未知" };
  if (!state.device.online) return { dot: "0", text: "设备离线" };
  if (!state.device.ready) return { dot: "pending", text: syncLabel() };
  return { dot: "1", text: "设备在线" };
}

function authLabel() {
  if (state.authed && gatewayOpen()) return { dot: "1", text: "认证已确认" };
  if (state.reauth || link.hasSession()) {
    return { dot: "pending", text: state.resuming && gatewayOpen() ? "认证确认中" : "认证待确认" };
  }
  return { dot: "0", text: "未认证" };
}

function sessionLeftSeconds() {
  const exp = link.sessionExpiresAt;
  if (!exp) return null;
  return Math.max(0, Math.ceil((exp - Date.now()) / 1000));
}

/** 每秒刷新会话剩余时间；到期立即退出并清空敏感视图。 */
function updateSessionDisplay() {
  const targets = [els.sessionLeft, els.ovSessionLeft, document.getElementById("more-time")].filter(Boolean);
  if (!targets.length) return;
  if (!state.authed) {
    for (const t of targets) t.textContent = "";
    return;
  }
  const left = sessionLeftSeconds();
  if (left == null) {
    for (const t of targets) t.textContent = "";
    return;
  }
  if (left <= 0) {
    if (!state.resuming) dropAuth("会话已超时，请重新登录");
    return;
  }
  const text = `${Math.floor(left / 60)}:${pad2(left % 60)}`;
  for (const t of targets) t.textContent = text;
}

/** CONFLICT 缺口诊断后缀（docs/42 §3.C）：失败起点/时间/下一动作，未知显示「未知」。 */
function conflictSuffix() {
  const c = state.device.conflict;
  const after = c && Number.isInteger(c.afterId) ? c.afterId : "未知";
  let when = "未知";
  if (c && c.at) {
    try { when = new Date(c.at).toLocaleString("zh-CN", { hour12: false }); } catch { when = "未知"; }
  }
  return `（缺口起点 afterId=${after}，时间 ${when}；下一动作：核对来源后从 0 重拉保留窗口）`;
}

function gateStatus() {
  if (state.conn === "closed") return { dot: "0", tone: "danger", text: "网关连接已断开，正在重连…" };
  if (state.conn !== "open") return { dot: "pending", tone: "pending", text: "正在连接网关…" };
  if (!state.device.online) return { dot: "0", tone: "danger", text: "门锁离线，无法登录" };
  if (!state.device.ready && state.device.syncError === "CONFLICT") {
    return { dot: "0", tone: "danger", text: "事件补传缺口（CONFLICT），暂不可登录" };
  }
  if (!state.device.ready) return { dot: "pending", tone: "warn", text: syncLabel() + "，暂不可登录" };
  return { dot: "1", tone: "ok", text: "设备在线，可登录" };
}

function showGateHint(message = "") {
  const gs = gateStatus();
  els.loginStatus.dataset.tone = gs.tone;
  els.loginStatusDot.dataset.on = gs.dot;
  els.loginStatusText.textContent = gs.text;
  if (els.loginNotice) {
    els.loginNotice.hidden = !state.gateNotice;
    els.loginNotice.textContent = state.gateNotice;
  }
  if (state.loggingIn) {
    els.loginBtn.disabled = true;
    return;
  }
  if (els.loginBtn.dataset.idleLabel !== undefined) setBusy(els.loginBtn, false);
  const text = message || state.gateMsg;
  els.loginMsg.dataset.kind = "";
  let hint = text;
  if (!hint) {
    if (state.conn !== "open") hint = "";
    else if (!state.device.online) hint = "门锁当前不在线：登录需要门锁校验口令，请确认设备已上电并连上服务端。";
    else if (!state.device.ready && state.device.syncError === "CONFLICT") hint = "事件补传缺口（CONFLICT）" + conflictSuffix() + "，当前不可登录。";
    else if (!state.device.ready) hint = "";
    else hint = "";
  }
  els.loginMsg.textContent = hint;
  els.loginBtn.disabled = !(gatewayOpen() && state.device.online && state.device.ready) || state.resuming;
}

async function doLogin(ev) {
  ev?.preventDefault();
  if (state.resuming || state.loggingIn) return;
  if (!(gatewayOpen() && state.device.online && state.device.ready)) {
    showGateHint();
    return;
  }
  const pwd = els.loginPwd.value;
  if (!adminPassword(pwd)) {
    state.gateMsg = "管理员口令需为 15～64 个字符。";
    els.loginMsg.textContent = state.gateMsg;
    els.loginMsg.dataset.kind = "err";
    els.loginPwd.focus();
    return;
  }
  const epoch = sessionEpoch;
  state.gateMsg = "";
  state.loggingIn = true;
  setBusy(els.loginBtn, true, "正在认证…");
  els.loginMsg.textContent = "正在向门锁校验管理员口令……";
  els.loginMsg.dataset.kind = "";

  const res = await link.login(pwd);
  if (epoch !== sessionEpoch) return;
  state.loggingIn = false;
  els.loginPwd.value = "";
  resetReveal(els.loginPwd, els.loginReveal, false);
  setBusy(els.loginBtn, false);
  if (res.ok) {
    sessionEpoch += 1;
    state.authed = true;
    state.reauth = false;
    state.gateMsg = "";
    state.gateNotice = "";
    els.gate.hidden = true;
    els.shell.hidden = false;
    els.loginMsg.textContent = "";
    els.loginMsg.dataset.kind = "";
    state.gateMsg = "";
    setOpFeedback("登录成功，已确认管理员会话", "ok");
    entered = false;
    enterApp();
  } else if (state.conn !== "open") {
    showGateHint();
  } else {
    state.gateMsg = `认证失败：${errText(res)}`;
    els.loginMsg.textContent = state.gateMsg;
    els.loginMsg.dataset.kind = "err";
    els.loginBtn.disabled = !(gatewayOpen() && state.device.online && state.device.ready);
    els.loginPwd.focus();
  }
  updateSessionDisplay();
}

let resumingPromise = null;
async function tryResume() {
  if (state.resuming || resumingPromise) return resumingPromise;
  if (!link.hasSession()) {
    if (!inApp()) showGateHint();
    return;
  }
  const epoch = sessionEpoch;
  state.resuming = true;
  if (!inApp()) {
    state.gateMsg = "正在恢复会话……";
    els.loginMsg.textContent = state.gateMsg;
    els.loginMsg.dataset.kind = "";
    els.loginBtn.disabled = true;
  }
  render();
  resumingPromise = link.resume();
  const res = await resumingPromise;
  if (epoch !== sessionEpoch) return;
  resumingPromise = null;
  state.resuming = false;
  if (res.ok) {
    const wasReauth = state.reauth;
    sessionEpoch += 1;
    state.authed = true;
    state.reauth = false;
    state.gateMsg = "";
    els.gate.hidden = true;
    els.shell.hidden = false;
    els.loginMsg.textContent = "";
    els.loginMsg.dataset.kind = "";
    if (state.opFeedback?.tone !== "err") setOpFeedback(wasReauth ? "会话已重新确认，正在刷新状态" : "已恢复会话", "ok");
    entered = false;
    enterApp();
  } else if (res.code === 8) {
    // 网关已恢复但旧会话被拒：明确写出「网关已恢复」，不让人误以为设备在线就等于已登录
    state.gateNotice = gatewayOpen() ? "网关已恢复，请重新登录" : "会话已失效，请重新登录";
    dropAuth(res.msg || "会话已失效，请重新登录");
  } else {
    state.gateMsg = res.msg || "设备未就绪，稍后自动恢复会话";
    if (!inApp()) showGateHint(state.gateMsg);
    render();
  }
  updateSessionDisplay();
}

function logout() {
  if (gatewayOpen()) link.send({ type: "logout" });
  history.replaceState(null, "", location.pathname + location.search);
  state.chapter = "overview";
  state.gateNotice = "";
  dropAuth("");
  showGateHint();
}

function renderAuth() {
  if (inApp()) {
    els.gate.hidden = true;
    els.shell.hidden = false;
  } else {
    els.gate.hidden = false;
    els.shell.hidden = true;
    closeModal({ silent: true });
    showGateHint();
  }
}

/* ── 进入应用：一次性拉取初始数据 ──────────────────────────────────────── */
let entered = false;
async function enterApp() {
  renderAuth();
  render();
  if (entered) return;
  entered = true;
  unmountDoorAlerts?.();
  unmountDoorAlerts = mountDoorAlerts(link, document.getElementById("door-alert-panel"), {
    onChange(snapshot) {
      doors = snapshot;
      renderOverviewAlerts();
      renderAlerts();
    },
  });
  const epoch = sessionEpoch;
  const alive = () => epoch === sessionEpoch && state.authed && gatewayOpen();

  state.recordsLoaded = false;
  state.usersLoaded = false;
  state.passwordLoaded = false;
  state.tempsLoaded = false;
  state.attendanceLoaded = false;
  state.cardsErr = "";
  state.fpsErr = "";
  render();

  await refreshStatus();
  if (!alive()) return;
  await refreshCards();
  if (!alive()) return;
  await refreshFps();
  if (!alive()) return;
  refreshUsers();
  await refreshPassword();
  if (!alive()) return;
  await refreshPeek();
  if (!alive()) return;
  await refreshTemps();
  if (!alive()) return;
  loadAttendance();
  if (!alive()) return;
  requestRecords();
  if (state.caps.logs !== false) link.send({ type: "logs" });
  link.send({ type: "labels" });
  render();
}

/* ── 数据刷新 ──────────────────────────────────────────────────────────── */
// 所有刷新函数都捕获会话代次：退出、断线或重新登录后的过期应答不得回写状态/提示。
async function refreshStatus() {
  const epoch = sessionEpoch;
  const res = await link.cmd("STAT");
  if (epoch !== sessionEpoch || !state.authed) return { ok: false, code: 6, msg: "会话已变化" };
  if (res.ok) applyStat(res.args);
  return res;
}

function applyStat(data) {
  const [st, cards, fps] = data.map(Number);
  state.device.state = st;
  state.device.cards = cards;
  state.device.fps = fps;
}

/* 状态自动跟随（固件不发 STATE 事件时的前端补偿）：
 * 门锁事件只带结果、不带状态码，网关要收到 STAT 应答才会更新状态快照并广播。
 * 收到 DENY / UNLOCK 后静默补拉一次 STAT；若处于失败锁定(8)或已开锁(4)，
 * 再各安排一次定时补拉（锁定 60 s 后回到待机、开锁约 5 s 后自动回锁），
 * 页面无需手动点“刷新”即可看到状态变化。 */
let statFollowTimer = null;
let statFollowDue = 0;
function followStat(delayMs) {
  const due = Date.now() + delayMs;
  if (statFollowTimer && statFollowDue <= due) return; /* 已有更早的待执行任务 */
  clearTimeout(statFollowTimer);
  statFollowDue = due;
  const epoch = sessionEpoch;
  statFollowTimer = setTimeout(async () => {
    statFollowTimer = null;
    if (epoch !== sessionEpoch || !state.authed || !gatewayOpen()) return;
    const res = await refreshStatus();
    if (epoch !== sessionEpoch || !state.authed || !gatewayOpen()) return;
    if (!res.ok) return;
    render();
    const st = state.device.state;
    if (st === 8) followStat(62000);      /* 失败锁定 60 s 后自动恢复待机 */
    else if (st === 4) followStat(6500);  /* 开锁 5 s 后自动回锁 */
  }, delayMs);
}

async function refreshCards() {
  const epoch = sessionEpoch;
  const cards = [];
  const seen = new Set();
  state.cardsErr = "";
  while (cards.length < 256) {
    const res = await link.cmd("CARDLIST", [String(cards.length)]);
    if (epoch !== sessionEpoch || !state.authed) return;
    if (!res.ok) {
      state.cards = null;
      state.cardsErr = errText(res);
      return;
    }
    for (const item of res.args) {
      const [uid, user] = item.split(",");
      if (seen.has(uid)) {
        state.cards = null;
        state.cardsErr = "卡片列表已变化，请刷新";
        toast("卡片列表已变化，请刷新", "err");
        return;
      }
      seen.add(uid);
      cards.push({ idx: cards.length, uid, user: user === "--" ? null : user });
    }
    if (res.args.length < 32) break;
  }
  if (epoch !== sessionEpoch || !state.authed) return;
  state.cards = cards;
  state.device.cards = cards.length;
}

/** 读取单一用户密码当前关联的用户（协议 v6：PWINFO → user 或 --）。 */
async function refreshPassword() {
  const epoch = sessionEpoch;
  const res = await link.cmd("PWINFO");
  if (epoch !== sessionEpoch || !state.authed) return;
  state.passwordLoaded = true;
  if (!res.ok) {
    state.passwordUser = null;
    state.passwordErr = errText(res);
    return;
  }
  const [body] = res.args;
  state.passwordUser = body && body !== "--" && body !== "-" ? body : null;
  state.passwordErr = "";
}

async function refreshFps() {
  const epoch = sessionEpoch;
  const fps = [];
  let cursor = [];
  state.fpsErr = "";
  for (;;) {
    const list = await link.cmd("FPLIST", cursor);
    if (epoch !== sessionEpoch || !state.authed) return;
    if (!list.ok) {
      state.fps = null;
      state.fpsErr = errText(list);
      return;
    }
    for (const item of list.args) {
      const [page, user] = item.split(",");
      fps.push({ page, user: user === "--" ? null : user });
    }
    if (list.args.length < 20 || fps.at(-1).page === "999") break;
    cursor = [fps.at(-1).page];
  }
  if (epoch !== sessionEpoch || !state.authed) return;
  state.fps = fps;
  state.fpsErr = "";
  state.device.fps = fps.length;
}

function refreshUsers() {
  // 服务端缓存了姓名；门锁侧的 USER LIST 只给数量
  if (canOperate()) link.send({ type: "users" });
}

/**
 * 读取防窥密码开关状态（协议 v6 §3：`MODE PEEK` 无参 → `OK MODE [flag]`）。
 * 读到之前 state.peek 为 null，页面显示「未知/读取中」，绝不假装是关闭。
 */
async function refreshPeek() {
  const epoch = sessionEpoch;
  const res = await link.cmd("MODE", ["PEEK"]);
  if (epoch !== sessionEpoch || !state.authed) return;
  if (!res.ok) {
    state.peek = null;
    state.peekErr = res.code === 7 ? "设备未实现 MODE PEEK 查询" : errText(res);
    return;
  }
  state.peek = res.args.length ? res.args[0] === "1" : null;
  state.peekErr = state.peek === null ? "应答无法解析" : "";
}

async function refreshTemps() {
  const epoch = sessionEpoch;
  // 04 §3：TEMPPW LIST 返回有效项数量，index 为 0..31，按 ref 删除，绝不回读 PIN
  const cnt = await link.cmd("TEMPPW", ["LIST"]);
  if (epoch !== sessionEpoch || !state.authed) return;
  state.tempsLoaded = true;
  if (!cnt.ok) {
    state.temps = [];
    return;
  }
  const n = Number(cnt.args[0]);
  const list = [];
  for (let i = 0; i < n; i++) {
    const res = await link.cmd("TEMPPW", [String(i)]);
    if (epoch !== sessionEpoch || !state.authed) return;
    if (!res.ok) continue;
    const [ref, exp, max, left] = res.args;
    if (!ref) continue;
    list.push({ idx: i, ref, expire: Number(exp) * 1000, maxUses: Number(max), left: Number(left) });
  }
  if (epoch !== sessionEpoch || !state.authed) return;
  state.temps = list;
}

function loadAttendance() {
  if (!canOperate()) return;
  state.attendanceLoaded = false;
  state.attendance = [];
  state.dayRule = null;
  render();
  link.send({ type: "attendance", date: state.attendanceQuery });
}

function requestRecords(extra = {}) {
  state.recordsLoading = true;
  render();
  link.send({ type: "records", ...extra, limit: 200 });
}

/* ── 渲染入口 ──────────────────────────────────────────────────────────── */
function render() {
  renderCover();
  renderToc();
  renderOverview();
  renderPassword();
  renderPeek();
  renderCards();
  renderFps();
  renderRecords();
  renderAlerts();
  renderLogs();
  renderUsers();
  renderAttendance();
  renderTemps();
  renderSettings();
  renderAuth();
  syncActionControls();
  // 动态列表里重建出的下拉要补上自制外观，已有控件同步显示
  refreshControls();
}

/* ── 导航（桌面侧栏 + 手机底部导航） ──────────────────────────────────── */
const pages = [...CHAPTERS, { id: "more", label: "更多" }];
let navBuilt = false;
function buildNav() {
  if (navBuilt && els.toc.children.length) return;
  // 桌面侧栏只排文字：当前章用左侧 2px 标线标识，不设图标底座
  els.toc.innerHTML = CHAPTERS.map(
    (c) => `<button class="nav-item" data-goto="${c.id}" aria-current="false" type="button">
      <span class="nav-item__label">${escapeHtml(c.label)}</span>
    </button>`,
  ).join("");
  els.bottomNav.innerHTML =
    CHAPTERS.filter((c) => c.primary)
      .map(
        (c) => `<button class="bottom-nav__item" data-goto="${c.id}" aria-current="false" type="button">
          ${icon(c.icon)}<span>${escapeHtml(c.short)}</span>
        </button>`,
      )
      .join("") +
    `<button class="bottom-nav__item" id="more-btn" data-goto="more" type="button" aria-current="false">
      ${icon("more")}<span>更多</span>
    </button>`;
  const groups = [
    ["通行与告警", ["alerts", "temp", "attendance", "records"]],
    ["人员与凭证", ["users", "cards", "finger", "password"]],
    ["设备与管理", ["settings", "overview"]],
  ];
  document.getElementById("more-links").innerHTML = groups.map(([title, ids]) => {
    const items = ids.map((id) => CHAPTERS.find((c) => c.id === id)).filter(Boolean);
    return `<section class="block"><h3 class="block__title">${title}</h3>
      <div class="more-grid">${items.map((c) =>
        `<a class="more-item" href="#${c.id}">${icon(c.icon)}<span>${escapeHtml(c.label)}</span></a>`
      ).join("")}</div></section>`;
  }).join("");
  navBuilt = true;
}

function renderToc() {
  // 导航节点只建一次并原位更新 aria-current，避免重绘夺走键盘焦点
  if (!navBuilt || !els.toc.querySelector(".nav-item")) buildNav();
  const cur = pages.find((c) => c.id === state.chapter) ?? CHAPTERS[0];
  for (const btn of $$(".nav-item", els.toc)) {
    btn.setAttribute("aria-current", String(btn.dataset.goto === state.chapter));
  }
  const isPrimary = cur.primary;
  for (const btn of $$(".bottom-nav__item[data-goto]", els.bottomNav)) {
    btn.setAttribute("aria-current", String(btn.dataset.goto === state.chapter));
  }
  const moreBtn = document.getElementById("more-btn");
  if (moreBtn) moreBtn.setAttribute("aria-current", String(!isPrimary));

  // 页面名 · 门序 MONO
  if (els.pageName) els.pageName.textContent = cur.label;
  document.getElementById("mobile-refresh").hidden = !["overview", "settings", "more"].includes(state.chapter);
  const title = `${cur.label} · 门序 MONO`;
  if (document.title !== title) document.title = title;

  for (const sec of $$(".chapter")) {
    sec.dataset.active = sec.dataset.chapter === state.chapter ? "1" : "0";
  }
}

function focusChapterHeading(id) {
  const head = matchMedia("(max-width: 960px)").matches ? els.pageName
    : document.getElementById(`ch-${id}`)?.querySelector("h2");
  if (!head) return;
  if (!head.hasAttribute("tabindex")) head.setAttribute("tabindex", "-1");
  head.focus({ preventScroll: true });
}

function goChapter(id, { source = "content" } = {}) {
  if (!pages.some((c) => c.id === id)) return;
  const changed = state.chapter !== id;
  if (changed) {
    closeControlLayer();
    if (!els.modalRoot.hidden) closeModal();
    if (state.chapter === "temp") clearVisitorPin();
    if (state.chapter === "password") clearPasswordFields();
  }
  state.chapter = id;
  if ((location.hash.slice(1) || "overview") !== id) history.pushState(null, "", `#${id}`);
  if (changed) {
    els.main.scrollTop = 0;
    window.scrollTo({ top: 0 });
  }
  render();
  if (changed && (source === "content" || id === "more")) focusChapterHeading(id);
}

/* ── 总览：状态、指标、最近记录、告警摘要 ─────────────────────────────── */
function currentWord() {
  if (state.conn === "closed") return { word: "连接断开", sub: "网关连接已断开，正在自动重连；设备状态暂时无法获取。", state: "offline", tone: "danger", dot: "0" };
  if (state.conn !== "open") return { word: "连接中", sub: "正在连接网关……", state: "busy", tone: "warn", dot: "pending" };
  if (!state.device.online) return { word: "离线", sub: "门锁当前不在线，远程操作暂不可用。", state: "offline", tone: "danger", dot: "0" };
  if (!state.device.ready && state.device.syncError === "CONFLICT") {
    return { word: "待核对", sub: "事件补传缺口（CONFLICT）" + conflictSuffix() + "。", state: "denied", tone: "danger", dot: "0" };
  }
  if (!state.device.ready) return { word: syncLabel(), sub: "记录同步、设备校准完成后可操作", state: "busy", tone: "warn", dot: "pending" };
  switch (state.device.state) {
    case 1: return { word: "输入密码", sub: "门锁正在等待用户输入密码。", state: "busy", tone: "warn", dot: "pending" };
    case 2: return { word: "等待刷卡", sub: "门锁正在等待用户刷卡 / 录卡。", state: "busy", tone: "warn", dot: "pending" };
    case 3: return { word: "验证指纹", sub: "门锁正在读取指纹……", state: "busy", tone: "warn", dot: "pending" };
    case 4: return { word: "已开锁", sub: "门锁已开启，约 5 秒后自动回锁。", state: "unlocked", tone: "ok", dot: "1" };
    case 5: return { word: "已拒绝", sub: "本次验证失败，门锁约 2 秒后返回待机。", state: "denied", tone: "danger", dot: "0" };
    case 6: return { word: "录卡中", sub: "门锁已进入录卡模式，请在 30 秒内刷卡。", state: "busy", tone: "warn", dot: "pending" };
    case 7: return { word: "录指纹中", sub: "门锁已进入指纹录入模式，请按提示完成两次按压。", state: "busy", tone: "warn", dot: "pending" };
    case 8: return { word: "暂时锁定", sub: "连续验证失败后进入 60 秒锁定，期间正确凭证也会被拒绝。", state: "denied", tone: "danger", dot: "0" };
    default: return { word: "待机", sub: "等待身份验证。", state: "idle", tone: "idle", dot: "1" };
  }
}

function renderCover() {
  const gw = gatewayLabel();
  const dv = deviceLabel();
  const au = authLabel();
  const dev = currentWord();

  document.getElementById("more-dot").dataset.on = dv.dot;
  document.getElementById("more-device").textContent = dv.text;
  document.getElementById("more-last").textContent = gw.text +
    (state.device.lastSeen ? " · 最后上报 " + fmtDateTime(state.device.lastSeen) : "");
  document.getElementById("more-auth").textContent = au.text;
  els.hero.dataset.state = dev.state;
  els.coverWord.dataset.state = dev.state;
  els.coverWord.textContent = dev.word;
  els.coverSub.textContent = dev.sub;
  // 门名旁只标「门锁是否在线」；状态词由上方大字承担，不重复成胶囊
  els.statePillDot.dataset.on = dv.dot;
  els.statePillText.textContent =
    state.conn === "closed" ? "连接断开" : state.conn !== "open" ? "连接中" : !state.device.online ? "离线" : !state.device.ready ? syncLabel() : "在线";
  els.statePill.dataset.tone = dv.dot === "1" ? "ok" : dv.dot === "0" ? "danger" : "pending";

  els.factGateway.textContent = gw.text;
  els.ovGatewayDot.dataset.on = gw.dot;
  els.factOnline.textContent = dv.text;
  els.ovOnlineDot.dataset.on = dv.dot;
  els.factAuth.textContent = au.text;
  els.ovAuthDot.dataset.on = au.dot;

  // 侧栏：设备状态 / 网关 / 会话
  const side = gatewayOpen() && state.authed
    ? state.device.online && state.device.ready
      ? { dot: dev.dot === "pending" ? "pending" : "1", text: STATE_TEXT[state.device.state] ?? "状态未知" }
      : state.device.online
        ? { dot: "pending", text: syncLabel() }
        : { dot: "0", text: "设备离线" }
    : state.conn === "closed"
      ? { dot: "0", text: "网关已断开" }
      : state.authed
        ? { dot: "pending", text: syncLabel() }
        : { dot: "pending", text: "会话未确认" };
  els.tocDot.dataset.on = side.dot;
  els.tocState.textContent = side.text;
  els.connText.textContent = gw.text;
  els.sideGwDot.dataset.on = gw.dot;
  els.authState.textContent = au.text;
  els.authDot.dataset.on = au.dot;

  const fw = state.device.fw;
  els.fwLabel.textContent = fw ? `GEC-M4 · firmware ${fw}` : "GEC-M4 · firmware —";
  els.ovFw.textContent = fw || "待获取";

  // 顶部横幅：仅管理台内且确实处于异常时显示
  let show = false;
  let text = "";
  let kind = "device";
  if (inApp()) {
    if (state.conn === "closed") { show = true; text = "网关连接已断开，正在自动重连……"; }
    else if (state.conn === "connecting") { show = true; text = "正在连接网关……"; }
    else if (!state.device.online) { show = true; text = "设备离线"; }
    else if (!state.device.ready && state.device.syncError === "CONFLICT") { show = true; text = "事件补传缺口（CONFLICT）" + conflictSuffix(); }
    else if (!state.device.ready) { show = true; text = syncLabel(); }
    else if (state.reauth || !state.authed) {
      show = true;
      kind = "auth";
      text = state.resuming ? "会话待确认：正在重新确认登录状态……" : "会话待确认：请重新登录或等待恢复";
    }
  }
  els.banner.dataset.show = show ? "1" : "0";
  document.body.classList.toggle("banner-on", show);
  if (show) {
    els.banner.dataset.kind = kind;
    els.bannerText.textContent = text;
    els.bannerIcon.innerHTML = icon(kind === "auth" ? "shield" : "wifiOff");
  }

  // 远程开锁说明：可用时不写说明（按钮本身即结论），不可用时只写当前原因。
  // 已开锁的回锁说明由状态副标题承担，这里不重复。
  let hint = "";
  if (state.unlockPending) hint = state.opFeedback ? "" : "开锁指令只发送一次，请勿重复操作。";
  else if (canOperate() && state.enroll) hint = "正在录入凭证，请等待录入结束。";
  else if (canOperate()) {
    const st = state.device.state;
    if (st === 1) hint = "门锁正在输入密码，暂不能远程开锁。";
    else if (st === 2) hint = "门锁正在等待刷卡，暂不能远程开锁。";
    else if (st === 3) hint = "门锁正在验证指纹，暂不能远程开锁。";
    else if (st === 4) hint = "";
    else if (st === 5) hint = "门锁刚拒绝了一次验证，约 2 秒后回到待机。";
    else if (st === 6) hint = "门锁处于录卡模式，暂不能远程开锁。";
    else if (st === 7) hint = "门锁处于指纹录入模式，暂不能远程开锁。";
    else if (st === 8) hint = "门锁处于失败锁定状态（60 秒），期间远程开锁会被拒绝。";
  } else if (state.conn === "closed") {
    hint = "网关连接已断开，暂不能远程开锁。";
  } else if (state.conn !== "open") {
    hint = "正在连接网关，暂不能远程开锁。";
  } else if (state.reauth || !state.authed) {
    hint = "会话待确认，暂不能远程开锁。";
  } else if (!state.device.online) {
    hint = "门锁离线，暂不能远程开锁。";
  } else if (!state.device.ready) {
    hint = syncLabel() + "，暂不能远程开锁。";
  }
  els.unlockHint.textContent = hint;
  els.unlockHint.hidden = !hint;

  // 就地操作反馈：成功类只留这一处确认
  const fb = state.opFeedback;
  document.getElementById("unlock-review").hidden = fb?.tone !== "err";
  if (els.opFeedback) {
    els.opFeedback.hidden = !fb;
    if (fb) {
      els.opFeedback.textContent = fb.text;
      els.opFeedback.dataset.tone = fb.tone;
    }
  }

  updateSessionDisplay();
}

function renderUnlockButton() {
  const btn = els.unlockBtn;
  if (state.unlockPending) {
    if (!btn.querySelector(".spinner")) {
      btn.innerHTML = `<span class="spinner" aria-hidden="true"></span><span class="btn__label">等待门锁确认…</span>`;
    }
    return;
  }
  if (btn.querySelector(".spinner")) {
    btn.innerHTML = `<span class="btn__label">远程开锁</span>`;
    delete btn.dataset.idleLabel;
  }
}

function userName(id) {
  if (id == null) return "";
  return state.users.find((x) => String(x.id) === String(id))?.name ?? "";
}

/** 姓名边界与网关/板端一致：1～24 码点、无首尾空格、UTF-8 ≤96 字节。 */
function validPersonName(name) {
  return typeof name === "string" && name.trim() === name &&
    /^[\p{L}\p{N} _.-]{1,24}$/u.test(name) && new TextEncoder().encode(name).length <= 96;
}

function userStatusText(u) {
  if (!u) return "已删除/未登记";
  if (u.syncState === "missing") return "待同步（设备无此人）";
  if (u.syncState === "device-only") return "仅设备有记录";
  if (u.enabled === true) return "启用";
  if (u.enabled === false) return "停用";
  return "状态待同步";
}

function userLabel(id) {
  const u = state.users.find((x) => String(x.id) === String(id));
  if (!u) return `${id}（已删除/未登记）`;
  const suffix = u.enabled === true ? "" : u.enabled === false ? "（停用）" : "（待同步）";
  return `${id} · ${u.name}${suffix}`;
}

/**
 * 人员下拉选项。默认只列启用且已核对的人员；绑定查询可包含当前已绑定的停用人员，
 * 但对应控件会被禁用，避免把停用凭据改绑成可用。
 */
function userOptions(selected, includeDisabled = false) {
  const sel = String(selected ?? "");
  let html = `<option value="">选择用户</option>`;
  let found = !sel;
  for (const u of state.users) {
    const usable = u.enabled === true && !u.syncState;
    if (!usable && !includeDisabled) continue;
    const suffix = u.enabled === true ? "" : `（${u.enabled === false ? "停用" : "待同步"}）`;
    if (String(u.id) === sel) found = true;
    html += `<option value="${escapeHtml(u.id)}" ${String(u.id) === sel ? "selected" : ""}>${escapeHtml(u.id + " · " + u.name + suffix)}</option>`;
  }
  if (!found) html += `<option value="${escapeHtml(sel)}" selected>${escapeHtml(userLabel(sel))}</option>`;
  return html;
}

/** 重建表单用户下拉框；用户表未变化时不打断当前选择。只提供已启用人员。 */
function syncUserSelect(sel, placeholder) {
  if (!sel) return;
  const usable = state.users.filter((u) => u.enabled === true && !u.syncState);
  const sig = `${placeholder}|` + usable.map((u) => `${u.id}:${u.name}`).join("|");
  if (sel.dataset.userSig === sig) return;
  const prev = sel.value;
  sel.dataset.userSig = sig;
  sel.innerHTML =
    `<option value="">${escapeHtml(placeholder)}</option>` +
    usable.map((u) => `<option value="${escapeHtml(u.id)}">${escapeHtml(u.id + " · " + u.name)}</option>`).join("");
  if (Array.from(sel.options).some((o) => o.value === prev)) sel.value = prev;
}

/** 一条记录的可信度：ok / suspect（有值但不可信）/ unknown（未完成对时）。 */
function recordTrust(r) {
  if (!r.ts || !Number.isFinite(new Date(r.ts).getTime()) || r.timeStatus === "unknown" || r.timeTrusted === false) return "unknown";
  if (r.timeStatus === "suspect") return "suspect";
  return "ok";
}

function recordKey(r) {
  return `${r.deviceId ?? ""}\u0000${r.eventId ?? ""}`;
}

function matchesRecordFilter(r) {
  const f = state.recordFilter;
  if (f.method && r.method !== f.method) return false;
  if (f.result && r.result !== f.result) return false;
  if (f.user && String(r.user ?? "--") !== f.user) return false;
  return true;
}

function loadingState(text) {
  return `<div class="loading"><span class="spinner" aria-hidden="true"></span><span>${escapeHtml(text)}</span></div>`;
}

/** 空状态：只给标题与一句原因，不配插图底座。首参保留兼容旧调用点。 */
function emptyState(_ico, title, text = "", action = "") {
  return `<div class="empty">
    <span class="empty__title">${escapeHtml(title)}</span>
    ${text ? `<span class="empty__text">${escapeHtml(text)}</span>` : ""}
    ${action}
  </div>`;
}

function renderOverview() {
  renderUnlockButton();
  const today = todayKey();
  const okRecs = state.records.filter((r) => r.kind === "UNLOCK" && r.result === "ok" && recordTrust(r) === "ok");
  const todayUnlocks = okRecs.filter((r) => todayKey(new Date(r.ts)) === today).length;

  els.factToday.textContent = state.recordsLoaded ? String(todayUnlocks) : "—";
  const hasUntrusted = state.records.some((r) => recordTrust(r) !== "ok");
  els.statTodayHint.textContent = state.recordsLoaded
    ? `按已加载的 ${state.records.length} 条记录统计${hasUntrusted ? "，时间待核/异常不计入" : ""}`
    : state.recordsLoading
      ? "正在读取记录…"
      : "待获取";

  const cards = state.device.cards;
  els.factCards.textContent = cards == null ? "—" : String(cards);
  els.statCardsHint.textContent = cards != null ? "" : canOperate() ? "待获取" : "暂不可用";
  const fps = state.device.fps;
  els.factFps.textContent = fps == null ? "—" : String(fps);
  els.statFpsHint.textContent = fps != null ? "" : canOperate() ? "待获取" : "暂不可用";
  els.factUsers.textContent = state.usersLoaded ? String(state.users.length) : "—";
  els.statUsersHint.textContent = state.usersLoaded ? "" : canOperate() ? "待获取" : "暂不可用";

  // 最近一次开锁
  const lastOk = state.records.find((r) => r.kind === "UNLOCK" && r.result === "ok");
  if (!state.recordsLoaded) els.factLast.textContent = "待获取";
  else if (!lastOk) els.factLast.textContent = "暂无记录";
  else {
    const who = lastOk.user && lastOk.user !== "--" ? ` · ${userName(lastOk.user) || `用户 ${lastOk.user}`}` : lastOk.id ? ` · ${lastOk.id}` : "";
    const time = recordTrust(lastOk) === "ok" ? fmtDateTime(lastOk.ts) : "时间待核";
    els.factLast.textContent = `${METHOD_TEXT[lastOk.method] ?? "未知方式"}${who} · ${time}`;
  }

  if (!state.recordsLoaded) els.recentTimeline.innerHTML = loadingState("正在读取开锁记录…");
  else if (!state.records.length) els.recentTimeline.innerHTML = emptyState("history", "暂无开锁记录", "门锁上报通行事件后会实时出现在这里。");
  else els.recentTimeline.innerHTML = state.records.slice(0, 5).map(feedItemHtml).join("");

  renderOverviewAlerts();
}

function attendanceRowHtml(a) {
  const name = a.name ? escapeHtml(a.name) : a.deleted ? "已删除人员" : `用户 ${escapeHtml(a.userId)}`;
  const punch = (label, time, status) => {
    const tone = status === "正常" ? "ok" : ["迟到", "早退", "缺下班卡"].includes(status) ? "err" : "plain";
    return `<span class="att-punch"><small>${label}</small><span class="mono">${escapeHtml(time || "—")}</span>
      <span data-tone="${tone}">${escapeHtml(status || "待核")}</span></span>`;
  };
  return `<div class="att-row">
    <div><strong>${name}</strong> <span class="mono">#${escapeHtml(a.userId)}</span>${a.deleted ? " · 历史编号" : ""}</div>
    ${punch("上班", a.inText, a.inStatus)}${punch("下班", a.outText, a.outStatus)}
    <span class="att-span">${a.minutes == null ? "仅一次打卡" : "间隔 " + Math.floor(a.minutes / 60) + " 小时 " + a.minutes % 60 + " 分"}</span>
  </div>`;
}

/** 总览「最近动态」紧凑行：首行给时间 / 方式 / 结果，人员或卡号放次行。 */
function feedItemHtml(r) {
  const ok = r.result === "ok";
  const trust = recordTrust(r);
  const who = recordWho(r);
  const time = trust === "ok" || trust === "suspect" ? fmtTime(r.ts).slice(0, 5) : "待核";
  return `<div class="feed__i" data-result="${ok ? "ok" : "deny"}">
    <span class="feed__t">${time}</span>
    <span class="feed__m">${escapeHtml(METHOD_TEXT[r.method] ?? "未知方式")}</span>
    <span class="feed__who${who.muted ? " feed__who--muted" : ""}">${escapeHtml(who.text)}</span>
    <span class="feed__r">${ok ? "成功" : "拒绝"}${trust !== "ok" ? " · 时间待核" : ""}</span>
  </div>`;
}

function liveIssues() {
  if (!inApp()) return [];
  const list = [];
  if (doors.active) {
    list.push({
      tone: "danger", title: "门久开",
      desc: `${timeText(doors.active.occurredAt)} · ${canOperate() ? "请检查门口并关门" : "上次告警，等待恢复连接后核对"}`,
      icon: "bell",
    });
  } else if (canOperate() && !doors.loaded) {
    list.push({ tone: "warn", title: "正在核对门久开记录", desc: "等待网关返回告警状态", icon: "loader" });
  }
  if (state.conn === "closed") {
    list.push({ tone: "danger", title: "网关连接已断开", desc: "正在自动重连；重连前无法读取状态或下发指令。", icon: "wifiOff" });
  } else if (state.conn !== "open") {
    list.push({ tone: "warn", title: "正在连接网关", desc: "连接完成前无法读取状态或下发指令。", icon: "wifi" });
  } else {
    if (!state.device.online) list.push({ tone: "danger", title: "设备离线", desc: "门锁未连接服务端，远程操作不可用。", icon: "wifiOff" });
    else {
      if (!state.device.ready && state.device.syncError === "CONFLICT") {
        list.push({ tone: "danger", title: "事件补传缺口（CONFLICT）", desc: "核对来源后从 0 重拉保留窗口（不清历史），当前不就绪" + conflictSuffix() + "。", icon: "alert" });
      } else if (!state.device.ready) {
        list.push({ tone: "warn", title: "设备尚未就绪", desc: syncLabel(), icon: "loader" });
      }
      if (state.device.state === 8) {
        list.push({ tone: "danger", title: "门锁处于失败锁定", desc: "连续验证失败 5 次后进入 60 秒锁定，期间正确凭证也会被拒绝。", icon: "lock" });
      }
    }
    if (state.device.online && state.device.ready && (state.reauth || !state.authed)) {
      list.push({ tone: "warn", title: "会话待确认", desc: "等待服务端恢复登录态；期间不会重发写操作。", icon: "shield" });
    }
  }
  return list;
}

function denyRecords() {
  return state.records.filter((r) => r.result === "deny");
}

function todayDenyRecords() {
  const today = todayKey();
  return denyRecords().filter((r) => recordTrust(r) === "ok" && todayKey(new Date(r.ts)) === today);
}

function renderOverviewAlerts() {
  const issues = liveIssues();
  const denies = denyRecords();
  const lines = [];

  // 真正的活动告警才置顶并配红色文字
  for (const i of issues.slice(0, 3)) {
    lines.push(`<p class="issue-line issue-line--${i.tone === "warn" ? "warn" : "danger"}">
      <span class="dot issue-line__dot" data-on="${i.tone === "warn" ? "pending" : "0"}"></span>
      <span class="issue-line__t">${escapeHtml(i.title)}</span>
      <span class="issue-line__d">${escapeHtml(i.desc)}</span>
    </p>`);
  }

  // 正常时只用一行；历史失败次数与明细进告警中心，不在总览占位
  if (!issues.length && inApp() && state.authed && gatewayOpen()) {
    lines.push(`<p class="issue-line issue-line--ok">
      <span class="dot issue-line__dot" data-on="1"></span>
      <span class="issue-line__t">当前无活动告警</span>
    </p>`);
  }

  // 有历史失败或活动告警时才留入口，避免无内容时多出一行
  const hasDetail = issues.length > 0 || (state.recordsLoaded && denies.length > 0);
  els.overviewAlerts.innerHTML =
    lines.join("") + (hasDetail ? `<button class="link" data-goto="alerts" type="button">查看告警中心</button>` : "");
}

/* ── 记录列表（按日分组的时间轴） ─────────────────────────────────────── */
/** 一条记录的主体：优先人员姓名与编号，其次凭据标识。 */
function recordWho(r) {
  if (r.user && r.user !== "--") {
    const name = userName(r.user);
    return { text: name ? `${name}（编号 ${r.user}）` : `已删除/未登记人员（编号 ${r.user}）`, muted: !name };
  }
  if (r.id) {
    if (r.method === "R") return { text: `卡片 ${r.id}`, muted: false };
    if (r.method === "F") return { text: `指纹页 #${r.id}`, muted: false };
    return { text: `凭据 ${r.id}`, muted: false };
  }
  return { text: "未关联人员", muted: true };
}

function recordHtml(r) {
  const ok = r.result === "ok";
  const trust = recordTrust(r);
  const who = recordWho(r);
  const timeMain = trust === "unknown" ? "待核" : fmtTime(r.ts);
  const trustText = trust === "ok" ? "时间可信" : trust === "suspect" ? "时间异常，不可信" : "未完成对时";
  return `<article class="ev" data-result="${ok ? "ok" : "deny"}">
    <span class="ev__t${trust === "ok" ? "" : " ev__t--unknown"}">${timeMain}</span>
    <div class="ev__body">
      <div class="ev__line">
        <span class="ev__method">${escapeHtml(METHOD_TEXT[r.method] ?? "未知方式")}</span>
        <span class="ev__who${who.muted ? " ev__who--muted" : ""}">${escapeHtml(who.text)}</span>
      </div>
    </div>
    <div class="ev__side">
      <span class="ev__result">${ok ? "通行成功" : "验证拒绝"}</span>
      <details class="ev__more">
        <summary>详情</summary>
        <div class="ev__more-body">
          <span>设备 ${escapeHtml(r.deviceId || "—")}</span>
          <span>事件 #${escapeHtml(r.eventId ?? "—")}</span>
          <span>${trustText}</span>
        </div>
      </details>
    </div>
  </article>`;
}

/** 分组标题：可信记录按自然日，时间未核的单独归一组。 */
function dayLabel(r) {
  if (recordTrust(r) === "unknown") return "时间待核";
  const key = todayKey(new Date(r.ts));
  if (key === todayKey()) return `${key} · 今天`;
  if (key === todayKey(new Date(Date.now() - 86_400_000))) return `${key} · 昨天`;
  return key;
}

function renderRecords() {
  // 回填筛选控件（不覆盖用户正在输入或正在展开的值，仅当状态变化时同步）
  const typing = (el) => document.activeElement === el || el?._pickerOpen;
  if (!typing(els.fMethod)) els.fMethod.value = state.recordFilter.method;
  if (!typing(els.fResult)) els.fResult.value = state.recordFilter.result;
  if (!typing(els.fUser)) els.fUser.value = state.recordFilter.user;

  els.recordsCount.textContent = state.recordsLoaded ? `${state.records.length} 条` : "—";
  if (!state.recordsLoaded) {
    els.recordsTimeline.innerHTML = loadingState(canOperate() ? "正在读取开锁记录…" : "等待连接恢复后读取记录…");
    return;
  }
  if (!state.records.length) {
    const filtered = Boolean(state.recordFilter.method || state.recordFilter.result || state.recordFilter.user);
    els.recordsTimeline.innerHTML = emptyState(
      "history",
      filtered ? "没有符合条件的记录" : "暂无开锁记录",
      filtered ? "调整或清除筛选条件后再试。" : "门锁上报通行事件后会实时出现在这里。",
      filtered ? `<button class="btn btn--quiet btn--sm" type="button" id="records-empty-reset">清除筛选</button>` : "",
    );
    return;
  }

  // 记录本身按新到旧排列；相邻同日的合并成一组，保持原有顺序不重排
  const groups = [];
  for (const r of state.records) {
    const label = dayLabel(r);
    let g = groups[groups.length - 1];
    if (!g || g.label !== label) {
      g = { label, items: [] };
      groups.push(g);
    }
    g.items.push(r);
  }

  els.recordsTimeline.innerHTML =
    (state.recordsLoading ? loadingState("正在刷新记录…") : "") +
    groups
      .map(
        (g) => `<section class="day"><h3 class="day__label">${escapeHtml(g.label)}</h3>${g.items.map(recordHtml).join("")}</section>`,
      )
      .join("");
}

/* ── 告警中心 ──────────────────────────────────────────────────────────── */
function renderAlerts() {
  const issues = liveIssues();
  const denies = denyRecords();
  const todayDenies = todayDenyRecords();

  // 当前告警只认真实实时问题；历史失败不算当前告警，不点亮这一栏
  els.alertsLive.innerHTML = !inApp() ? "" : issues.length
    ? issues
        .map(
          (i) => `<div class="alert alert--${i.tone === "warn" ? "warn" : "danger"}">
            <span class="dot alert__dot" data-on="${i.tone === "warn" ? "pending" : "0"}"></span>
            <div>
              <div class="alert__t">${escapeHtml(i.title)}</div>
              <div class="alert__d">${escapeHtml(i.desc)}</div>
            </div>
          </div>`,
        )
        .join("")
    : `<div class="alert alert--ok">
        <span class="dot alert__dot" data-on="1"></span>
        <div>
          <div class="alert__t">当前无活动告警</div>
          <div class="alert__d">网关、设备、会话与锁定状态均正常。</div>
        </div>
      </div>`;

  // 历史失败：先给今日次数，再说明统计范围与时间可信口径
  els.alertsSummary.textContent = !state.recordsLoaded
    ? ""
    : `今日验证失败 ${todayDenies.length} 次。统计范围：最近加载的 ${state.records.length} 条记录，其中拒绝 ${denies.length} 条；仅时间可信的事件计入今日。`;

  if (!state.recordsLoaded) els.alertsDenyList.innerHTML = loadingState("正在读取开锁记录…");
  else if (!denies.length) els.alertsDenyList.innerHTML = emptyState("shield", "没有验证失败事件", "最近加载的开锁记录中没有拒绝事件。");
  else els.alertsDenyList.innerHTML = denies.map(recordHtml).join("");
}

/* ── 状态对照（设置页折叠区） ─────────────────────────────────────────── */
function renderStateReference() {
  els.stateList.innerHTML = Object.entries(STATE_TEXT)
    .map(([n, text]) => {
      const active = Number(n) === state.device.state && canOperate();
      return `<div class="row">
        <span class="row__index">${n}</span>
        <div class="row__main">
          <span class="row__title row__title--mono">${STATE_CODES[n]}</span>
          <span class="row__meta">${escapeHtml(text)}</span>
        </div>
        ${active ? '<span class="row__state">当前</span>' : "<span></span>"}
      </div>`;
    })
    .join("");
}

/* ── 统一同步操作按钮可用性 ───────────────────────────────────────────── */
function denyIfOffline() {
  if (canOperate()) return false;
  const reason =
    state.conn !== "open"
      ? "网关未连接，操作已禁用"
      : state.reauth || !state.authed
        ? "会话待确认，操作已禁用"
        : !state.device.online
          ? "设备离线，操作已禁用"
          : "设备未就绪，操作已禁用";
  toast(reason, "err");
  syncActionControls();
  return true;
}

function syncActionControls() {
  const w = canOperate();
  const set = (el, disabled) => {
    if (el) el.disabled = disabled || el.classList.contains("is-busy");
  };
  const cardWaiting = state.device.state === 6 || state.enroll?.kind === "card";
  const fpWaiting = state.device.state === 7 || state.enroll?.kind === "fp";

  set(els.unlockBtn, !(w && state.device.state === 0) || state.unlockPending || cardWaiting || fpWaiting);
  set(els.statBtn, !gatewayOpen());
  set(els.statBtn2, !gatewayOpen());
  set(document.getElementById("mobile-refresh"), !canOperate());

  // 卡片 / 指纹
  set(els.cardAdd, !w || cardWaiting);
  set(els.cardClear, !w);
  set(els.inpCardUser, !w || cardWaiting);
  set(els.fpAdd, !w || fpWaiting);
  set(els.fpClear, !w);

  // 密码 / 防窥
  set(els.formSetpw.querySelector('button[type="submit"]'), !w);
  set(els.inpSetpw, !w);
  set(els.formSetapw.querySelector('button[type="submit"]'), !w);
  for (const input of $$("input", els.formSetapw)) set(input, !w);
  set(els.peekOn, !w || state.peek === null);
  set(els.peekOff, !w || state.peek === null);

  // 用户与考勤：人员写操作必须名册已核对，读操作只需设备就绪。
  const pw = peopleReady() && !state.people.allocationBlocked;
  set(els.formUser.querySelector('button[type="submit"]'), !pw);
  set(els.inpUserName, !pw);
  set(els.userListBtn, !w);
  set(els.attLoad, !w);
  set(els.inpAttDate, !w);
  set(els.attExport, !state.attendanceLoaded || !state.attendance.length);
  for (const el of document.getElementById("att-rule-form").elements) {
    set(el, !w || !state.currentRule || state.ruleSaving);
  }

  // 临时密码
  set(els.formTemp.querySelector('button[type="submit"]'), !w);
  set(els.inpTempPw, !w);
  set(els.inpTempExp, !w);
  set(els.inpTempUses, !w);
  set(els.tempRandomBtn, !w);
  for (const opt of $$("#temp-exp-quick .quick__opt")) set(opt, !w);
  set(els.tempListBtn, !w);
  set(els.tempClear, !w);

  // 记录筛选（只读查询，同样依赖有效会话与设备）
  set(els.formRecords.querySelector('button[type="submit"]'), !w);
  set(els.fReset, !w);
  set(els.fMethod, !w);
  set(els.fResult, !w);
  set(els.fUser, !w);

  // 动态列表里的按钮（人员行本身是只读选择，不随写权限禁用）
  for (const sel of $$("[data-card-bind-sel], [data-fp-bind-sel]", document)) set(sel, !w);
  for (const btn of $$("[data-card-bind], [data-card-del], [data-card-unbind], [data-fp-bind], [data-fp-del], [data-fp-unbind], [data-user-read], [data-temp-del]", document)) {
    set(btn, !w);
  }
  for (const btn of $$("[data-user-rename], [data-user-toggle], [data-user-delete], [data-detail-toggle], [data-unbind-cred], [data-remove-cred]", document)) {
    set(btn, !pw);
  }
  // 录入等待期间禁用确认类操作（避免重复下发）
  if (cardWaiting || fpWaiting || els.cardAdd.classList.contains("is-busy") || els.fpAdd.classList.contains("is-busy")) {
    set(els.cardAdd, true);
    set(els.cardClear, true);
    set(els.fpAdd, true);
    set(els.fpClear, true);
  }

  els.shell.dataset.writable = w ? "1" : "0";
  els.shell.dataset.conn = state.conn;
  els.shell.dataset.auth = state.authed && gatewayOpen() ? "active" : state.reauth ? "pending" : "none";
}

/* ── 密码管理 ─────────────────────────────────────────────────────────── */
function renderPassword() {
  els.pwBindingDot.dataset.on = !state.passwordLoaded ? "pending" : state.passwordErr || state.passwordUser ? "0" : "1";
  els.pwBindNote.textContent = state.passwordErr ? "无法读取密码状态，请刷新后再试" :
    state.passwordUser ? "存在旧版个人密码。请设置不同的新密码，完成共享密码切换。" :
    "全锁共用一个用户密码。修改后旧码失效，密码通行不计考勤。";
}

function renderPeek() {
  const on = state.peek;
  els.peekDot.dataset.on = on === true ? "1" : on === false ? "off" : state.peekErr ? "0" : "pending";
  els.peekState.textContent = on === true ? "已启用" : on === false ? "已停用" : "状态未知";
  els.peekHint.textContent = on === null ? "MODE PEEK" : `MODE PEEK ${on ? 1 : 0}`;
  for (const btn of [els.peekOn, els.peekOff]) {
    const want = btn.dataset.value === "1";
    btn.setAttribute("aria-pressed", String(on !== null && on === want));
    btn.disabled = !canOperate() || on === null;
  }
  els.peekNote.textContent = state.peekErr
    ? `无法读取当前状态：${state.peekErr}`
    : on === null
      ? "正在向门锁查询开关状态……"
      : on
        ? "防窥密码已启用：输入最长 16 位数字，其中连续 6 位命中用户密码即可开锁。"
        : "防窥密码已停用：本地仅接受 6 位用户密码。";
}

/* ── RFID 卡片 ─────────────────────────────────────────────────────────── */
function enrollSeconds(kind) {
  if (state.enroll?.kind !== kind) return "—";
  return String(Math.max(0, Math.ceil((state.enroll.until - Date.now()) / 1000)));
}

function updateEnrollUi() {
  const cardWaiting = state.device.state === 6 || state.enroll?.kind === "card";
  const fpWaiting = state.device.state === 7 || state.enroll?.kind === "fp";
  els.cardEnroll.hidden = !cardWaiting;
  els.fpEnroll.hidden = !fpWaiting;
  for (const [kind, count] of [["card", els.cardEnrollCount], ["fp", els.fpEnrollCount]]) {
    count.parentElement.hidden = state.enroll?.kind !== kind;
    if (!count.parentElement.hidden) count.textContent = enrollSeconds(kind);
  }
}

function renderCards() {
  updateEnrollUi();
  syncUserSelect(els.inpCardUser, "暂不关联人员");
  const count = state.cards ? state.cards.length : state.device.cards;
  els.cardsCount.textContent = count == null ? "—" : `${count} 张`;
  if (state.cards == null) {
    if (state.cardsErr) {
      els.cardsList.innerHTML = emptyState("card", "无法读取卡片列表", state.cardsErr, `<button class="btn btn--quiet btn--sm" type="button" data-retry="cards">重试</button>`);
    } else {
      els.cardsList.innerHTML = loadingState(canOperate() ? "正在读取卡片列表…" : "等待设备就绪后读取卡片…");
    }
    return;
  }
  if (!state.cards.length) {
    els.cardsList.innerHTML = emptyState("card", "还没有登记卡片", "点击上方“开始录入”，把卡片贴近门锁读卡区即可登记。");
    return;
  }
  els.cardsList.innerHTML = state.cards
    .map((c) => {
      const label = state.labels.cards?.[c.uid];
      const bound = Boolean(c.user);
      const bu = c.user ? state.users.find((u) => String(u.id) === String(c.user)) : null;
      const locked = Boolean(bound && (!bu || bu.enabled !== true || bu.syncState));
      return `<div class="row">
        <span class="row__index">${String(c.idx + 1).padStart(2, "0")}</span>
        <div class="row__main">
          <span class="row__title row__title--mono">${escapeHtml(c.uid)}</span>
          <span class="row__meta">
            <span class="row__bound${bound ? "" : " row__bound--none"}">${bound ? `归属 ${escapeHtml(bu ? userLabel(c.user) : `${c.user}（已删除/未登记）`)}` : "未绑定人员"}</span>
            ${locked ? '<span class="row__state row__state--warn">人员已停用/待同步，禁止改绑</span>' : ""}
            ${label ? `<span>备注 ${escapeHtml(label)}</span>` : ""}
          </span>
        </div>
        <div class="row__actions">
          <select class="input input--sm" data-card-bind-sel="${c.idx}" aria-label="第 ${c.idx + 1} 张卡绑定人员" ${locked ? "disabled" : ""}>${userOptions(c.user, Boolean(c.user))}</select>
          <button class="btn btn--sm btn--quiet" data-card-bind="${c.idx}" data-uid="${escapeHtml(c.uid)}" type="button" ${locked ? "disabled" : ""}>绑定</button>
          ${bound && !locked ? `<button class="btn btn--sm btn--quiet" data-card-unbind="${c.idx}" data-uid="${escapeHtml(c.uid)}" type="button">解绑</button>` : ""}
          <button class="btn btn--sm btn--danger-ghost" data-card-del="${c.idx}" data-uid="${escapeHtml(c.uid)}" type="button">撤销</button>
        </div>
      </div>`;
    })
    .join("");
}

/* ── 指纹 ──────────────────────────────────────────────────────────────── */
function renderFps() {
  updateEnrollUi();
  els.fpsCount.textContent = state.fps ? `${state.fps.length} 枚` : "—";
  if (state.fps == null) {
    if (state.fpsErr) {
      els.fpsList.innerHTML = emptyState("fingerprint", "无法读取指纹列表", state.fpsErr, `<button class="btn btn--quiet btn--sm" type="button" data-retry="fps">重试</button>`);
    } else {
      els.fpsList.innerHTML = loadingState(canOperate() ? "正在读取指纹列表…" : "等待设备就绪后读取指纹…");
    }
    return;
  }
  if (!state.fps.length) {
    els.fpsList.innerHTML = emptyState("fingerprint", "还没有录入指纹", "点击上方“开始录入”，在门锁传感器上按压同一枚手指两次。");
    return;
  }
  els.fpsList.innerHTML = state.fps
    .map((f) => {
      const label = state.labels.fps?.[String(f.page)];
      const bound = Boolean(f.user);
      const bu = f.user ? state.users.find((u) => String(u.id) === String(f.user)) : null;
      const locked = Boolean(bound && (!bu || bu.enabled !== true || bu.syncState));
      return `<div class="row">
        <span class="row__index">${escapeHtml(String(f.page).padStart(2, "0"))}</span>
        <div class="row__main">
          <span class="row__title">指纹页 #${escapeHtml(f.page)}</span>
          <span class="row__meta">
            <span class="row__bound${bound ? "" : " row__bound--none"}">${bound ? `归属 ${escapeHtml(bu ? userLabel(f.user) : `${f.user}（已删除/未登记）`)}` : "未绑定人员"}</span>
            ${locked ? '<span class="row__state row__state--warn">人员已停用/待同步，禁止改绑</span>' : ""}
            ${label ? `<span>备注 ${escapeHtml(label)}</span>` : ""}
          </span>
        </div>
        <div class="row__actions">
          <select class="input input--sm" data-fp-bind-sel="${escapeHtml(f.page)}" aria-label="pageID ${escapeHtml(f.page)} 绑定人员" ${locked ? "disabled" : ""}>${userOptions(f.user, Boolean(f.user))}</select>
          <button class="btn btn--sm btn--quiet" data-fp-bind="${escapeHtml(f.page)}" type="button" ${locked ? "disabled" : ""}>绑定</button>
          ${bound && !locked ? `<button class="btn btn--sm btn--quiet" data-fp-unbind="${escapeHtml(f.page)}" type="button">解绑</button>` : ""}
          <button class="btn btn--sm btn--danger-ghost" data-fp-del="${escapeHtml(f.page)}" type="button">撤销</button>
        </div>
      </div>`;
    })
    .join("");
}

/* ── 人员管理 ──────────────────────────────────────────────────────────── */
function boundCredentials(uid) {
  const list = [];
  for (const c of state.cards ?? []) {
    if (String(c.user) === String(uid)) {
      list.push({ kind: "card", key: c.uid, icon: "card", title: `RFID 卡片 ${c.uid}`, meta: state.labels.cards?.[c.uid] || "已绑定" });
    }
  }
  for (const f of state.fps ?? []) {
    if (String(f.user) === String(uid)) {
      list.push({ kind: "fp", key: f.page, icon: "fingerprint", title: `指纹 pageID ${f.page}`, meta: state.labels.fps?.[String(f.page)] || "已绑定" });
    }
  }
  return list;
}

/** 人员写操作是否可用：必须设备就绪、会话有效且名册已核对。 */
const peopleReady = () => canOperate() && state.people.status === "ready";

function renderPeopleStatus() {
  if (!els.peopleStatus) return;
  let text;
  if (state.people.status === "unsupported") {
    text = "固件未支持人员管理（USER 15）：本页只读，不能新增或修改人员。";
  } else if (state.people.status === "error") {
    text = `人员名册核对失败：${state.people.error || "未知错误"}。当前禁止人员变更。`;
  } else if (!state.usersLoaded || state.people.status === "unknown" || state.people.status === "scanning") {
    text = "正在核对设备人员名册…";
  } else {
    text = `名册已核对${state.people.scannedAt ? ` · ${fmtDateTime(state.people.scannedAt)}` : ""}`;
    if (state.people.allocationBlocked) text += " · 设备存在网关未登记编号，已停止发号，请恢复备份核对";
    const pending = state.people.pendingOperations?.length ?? 0;
    if (pending) text += ` · 待同步操作 ${pending} 条`;
  }
  els.peopleStatus.textContent = text;
  els.peopleStatus.dataset.tone =
    state.people.status === "unsupported" || state.people.status === "error" || state.people.allocationBlocked ? "warn" : "";
}

function renderUsers() {
  roster.update();
  renderPeopleStatus();
  const q = state.userSearch.trim().toLowerCase();
  const all = state.users;
  const filtered = q
    ? all.filter((u) => {
        const label = state.labels.users?.[String(u.id)] || "";
        return `${u.id} ${u.name} ${label} ${u.profile?.number ?? ""} ${u.profile?.department ?? ""}`.toLowerCase().includes(q);
      })
    : all;
  els.usersCount.textContent = state.usersLoaded && state.people.status === "ready" ? `${all.length} 人` : "—";
  // 人员为零时收起右栏，只留添加入口；有人员后再恢复双栏
  if (els.usersSplit) els.usersSplit.dataset.single = state.usersLoaded && !all.length ? "1" : "0";

  if (state.people.status === "unsupported") {
    els.usersList.innerHTML = emptyState("users", "固件未支持人员管理",
      "旧固件返回 USER 15。本页不会退化成网页本地新增；请升级固件后再管理人员。");
    renderUserPane();
    return;
  }
  if (state.people.status === "error") {
    els.usersList.innerHTML = emptyState("users", "人员名册核对失败",
      `${state.people.error || "未知错误"}。为避免误改设备名册，当前禁止人员变更。`);
    renderUserPane();
    return;
  }
  if (!state.usersLoaded || state.people.status === "unknown" || state.people.status === "scanning") {
    els.usersList.innerHTML = loadingState(canOperate() ? "正在核对设备人员名册…" : "等待设备就绪后读取人员…");
    renderUserPane();
    return;
  }
  if (!all.length) {
    els.usersList.innerHTML = emptyState("users", "还没有人员", "添加姓名后可关联门禁卡和指纹。只有已关联的指纹通行才计入个人考勤。");
    renderUserPane();
    return;
  }
  if (!filtered.length) {
    els.usersList.innerHTML = emptyState("search", "没有匹配的人员", "试试其他姓名、编号或备注关键词。");
    renderUserPane();
    return;
  }
  // 编号始终显示，用于区分重名；状态区分启用/停用/待同步。
  els.usersList.innerHTML = filtered
    .map((u) => {
      const creds = boundCredentials(u.id);
      const label = state.labels.users?.[String(u.id)];
      const initial = escapeHtml(Array.from(String(u.name ?? ""))[0] ?? "?");
      const status = userStatusText(u);
      const tone = u.syncState ? "pending" : u.enabled === false ? "disabled" : "enabled";
      return `<div class="person" data-user-detail="${escapeHtml(u.id)}" role="button" tabindex="0"
          aria-current="${String(state.selectedUser) === String(u.id)}">
        <span class="person__initial" aria-hidden="true">${initial}</span>
        <span class="person__id">
          <span class="person__name">${escapeHtml(u.name)}</span>
          ${u.profile ? `<span class="person__meta">${escapeHtml([u.profile.number, u.profile.department].filter(Boolean).join(" · "))}</span>` : ""}
          <span class="person__meta">#${escapeHtml(u.id)} · <span class="person__state" data-state="${tone}">${escapeHtml(status)}</span>${label ? ` · ${escapeHtml(label)}` : ""}</span>
        </span>
        <span class="person__count">${creds.length ? `${creds.length} 项` : "—"}</span>
        <span class="person__ops">
          <button class="btn btn--sm btn--quiet" type="button" data-user-rename="${escapeHtml(u.id)}">改名</button>
          <button class="btn btn--sm btn--quiet" type="button" data-user-toggle="${escapeHtml(u.id)}" data-enable="${u.enabled === true ? "0" : "1"}">${u.enabled === true ? "停用" : "启用"}</button>
          <button class="btn btn--sm btn--danger-ghost" type="button" data-user-delete="${escapeHtml(u.id)}">删除</button>
        </span>
      </div>`;
    })
    .join("");
  renderUserPane();
}

const isNarrow = () => window.matchMedia("(max-width: 960px)").matches;

/** 人员详情内容：桌面右栏与手机弹窗共用同一份结构。 */
function userDetailHtml(u) {
  const id = u.id;
  const creds = boundCredentials(id);
  const label = state.labels.users?.[String(id)] || "";
  const recs = state.records.filter((r) => String(r.user) === String(id)).slice(0, 5);
  const status = userStatusText(u);
  const locked = u.enabled !== true || Boolean(u.syncState);
  const credHtml = creds.length
    ? creds
        .map((c) => {
          const canUnbind = !locked;
          const key = escapeHtml(String(c.key));
          const unbind = canUnbind
            ? `<button class="btn btn--quiet btn--sm" type="button" data-unbind-cred="${c.kind}" data-cred-key="${key}">解绑</button>`
            : "";
          const remove = `<button class="btn btn--danger-ghost btn--sm" type="button" data-remove-cred="${c.kind}" data-cred-key="${key}">撤销</button>`;
          return `<div class="cred">
            <span class="cred__t">${escapeHtml(c.title)}</span>
            <span class="cred__m">${escapeHtml(c.meta)}</span>
            <span class="cred__ops">${unbind}${remove}</span>
          </div>`;
        })
        .join("")
    : `<p class="field__hint">尚未绑定任何凭据。</p>`;
  const lockHint = creds.length && locked
    ? `<p class="field__hint field__hint--warn">该人员已停用且仍有绑定：禁止解绑、改绑和删除人员。可撤销卡片/指纹，或先启用后再操作。</p>`
    : "";
  const recHtml = recs.length
    ? recs
        .map((r) => {
          const trust = recordTrust(r);
          const timeText = trust === "ok" ? fmtDateTime(r.ts) : trust === "suspect" ? `${fmtDateTime(r.ts)} · 不可信` : "时间待核";
          return `<div class="mini-rec"><span>${escapeHtml(METHOD_TEXT[r.method] ?? "未知方式")} · ${r.result === "ok" ? "通行成功" : "验证拒绝"}</span><time>${timeText}</time></div>`;
        })
        .join("")
    : `<p class="field__hint">暂无该人员的通行记录（仅基于已加载的最近记录）。</p>`;

  return `<div class="pane">
    <div class="pane__head">
      <div class="pane__name">${escapeHtml(u.name)} <span class="person__state" data-state="${u.syncState ? "pending" : u.enabled === false ? "disabled" : "enabled"}">${escapeHtml(status)}</span></div>
      <div class="pane__sub">编号 ${escapeHtml(id)} · 添加于 ${escapeHtml(u.createdAt ? fmtDateTime(u.createdAt) : "—")}</div>
    </div>

    <section class="pane__sec">
      <h4 class="pane__sec-title">姓名</h4>
      <form class="inline-form" data-detail-rename-form novalidate>
        <label class="field field--grow"><span class="sr-only">姓名</span>
          <input class="input input--sm" data-detail-name-input maxlength="24" value="${escapeHtml(u.name)}" autocomplete="off" />
        </label>
        <button class="btn btn--quiet btn--sm" type="submit">改名</button>
      </form>
      <p class="field__hint">姓名由门锁登记；改名只改设备与名册，历史记录仍按编号关联。</p>
    </section>

    <section class="pane__sec">
      <h4 class="pane__sec-title">人员状态</h4>
      <p class="field__hint">停用会立即禁止该人员所有已绑定凭据（卡片和指纹），离线或断电后仍拒绝；不会删除凭据或重置密码。</p>
      <div class="pane__actions">
        <button class="btn btn--sm ${u.enabled === true ? "btn--danger-ghost" : "btn--quiet"}" type="button"
          data-detail-toggle data-enable="${u.enabled === true ? "0" : "1"}">${u.enabled === true ? "停用该人员" : "启用该人员"}</button>
      </div>
    </section>

    <section class="pane__sec">
      <h4 class="pane__sec-title">备注</h4>
      <form class="inline-form" data-detail-label-form novalidate>
        <label class="field field--grow"><span class="sr-only">备注</span><input class="input input--sm" data-detail-label-input maxlength="24" placeholder="用于列表识别（最多 24 字）" value="${escapeHtml(label)}" autocomplete="off" /></label>
        <button class="btn btn--quiet btn--sm" type="submit">保存</button>
      </form>
      <p class="field__hint">备注只保存在网关，不写入门锁。</p>
    </section>

    <section class="pane__sec">
      <h4 class="pane__sec-title">设备侧核对</h4>
      <div class="pane__actions">
        <span class="note" data-detail-verify>尚未核对</span>
        <button class="btn btn--quiet btn--sm" type="button" data-detail-verify-btn data-user-read>读取门锁登记的姓名</button>
      </div>
    </section>

    <section class="pane__sec">
      <h4 class="pane__sec-title">凭据绑定 · ${creds.length}</h4>
      ${credHtml}
      ${lockHint}
      <p class="field__hint">解绑后凭据本体仍保留；未绑定的合法卡片/指纹仍可能开锁。撤销才会使卡片或指纹立即失效。</p>
      <div class="pane__actions">
        <button class="btn btn--quiet btn--sm" type="button" data-goto-close="cards">去绑定卡片</button>
        <button class="btn btn--quiet btn--sm" type="button" data-goto-close="finger">去绑定指纹</button>
      </div>
    </section>

    <section class="pane__sec">
      <h4 class="pane__sec-title">最近通行</h4>
      ${recHtml}
    </section>

    <div class="pane__actions">
      <button class="btn btn--danger-ghost btn--sm" type="button" data-detail-del data-user-del
        ${creds.length && locked ? "disabled title=\"停用且仍有绑定，禁止删除\"" : ""}>删除人员</button>
    </div>
  </div>`;
}

/** 绑定详情面板内的交互；root 可以是右栏也可以是弹窗。 */
function bindUserDetail(root, id) {
  const renameForm = root.querySelector("[data-detail-rename-form]");
  const nameInput = root.querySelector("[data-detail-name-input]");
  renameForm?.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    if (!peopleReady()) return toast("人员名册尚未核对完成，暂不能改名", "err");
    const value = nameInput.value;
    if (!validPersonName(value)) {
      setFieldError(nameInput, "姓名需 1～24 个码点，不能有首尾空格");
      return;
    }
    setFieldError(nameInput, "");
    const btn = renameForm.querySelector('button[type="submit"]');
    const epoch = sessionEpoch;
    setBusy(btn, true, "保存中…");
    const res = await link.cmd("USER", ["RENAME", String(id), value]);
    if (epoch !== sessionEpoch) return;
    setBusy(btn, false);
    if (!res.ok) {
      setFieldError(nameInput, errText(res));
      toast(errText(res), "err");
      return;
    }
    toast(`已改名为「${value}」`, "ok");
    refreshUsers();
    render();
  });

  const labelForm = root.querySelector("[data-detail-label-form]");
  const input = root.querySelector("[data-detail-label-input]");
  labelForm?.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    const value = input.value.trim();
    if (value.length > 24) {
      setFieldError(input, "备注最多 24 个字符");
      return;
    }
    setFieldError(input, "");
    const btn = labelForm.querySelector('button[type="submit"]');
    const epoch = sessionEpoch;
    setBusy(btn, true, "保存中…");
    const wait = waitLabels();
    link.send({ type: "labels", set: true, kind: "users", key: String(id), value });
    const ok = await wait;
    if (epoch !== sessionEpoch) return;
    setBusy(btn, false);
    if (ok) {
      toast("备注已保存", "ok");
      render();
    } else {
      setFieldError(input, "保存超时，请重试");
    }
  });

  root.querySelector("[data-detail-verify-btn]")?.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    const btn = root.querySelector("[data-detail-verify-btn]");
    setBusy(btn, true, "读取中…");
    const res = await link.cmd("USER", [String(id)]);
    if (epoch !== sessionEpoch) return;
    setBusy(btn, false);
    const out = root.querySelector("[data-detail-verify]");
    if (out) out.textContent = res.ok ? `门锁回报：${res.args[0]}` : errText(res);
  });

  root.querySelectorAll("[data-goto-close]").forEach((b) => {
    b.addEventListener("click", () => {
      const go = b.dataset.gotoClose;
      closeModal();
      goChapter(go, { source: "toc" });
    });
  });

  root.querySelector("[data-detail-toggle]")?.addEventListener("click", () => {
    toggleUserEnabled(id);
  });

  root.querySelectorAll("[data-unbind-cred]").forEach((b) => {
    b.addEventListener("click", () => unbindCredential(id, b.dataset.unbindCred, b.dataset.credKey));
  });

  root.querySelectorAll("[data-remove-cred]").forEach((b) => {
    b.addEventListener("click", () => removeCredential(id, b.dataset.removeCred, b.dataset.credKey));
  });

  root.querySelector("[data-detail-del]")?.addEventListener("click", () => {
    closeModal();
    deleteUser(id);
  });
}

/** 桌面右栏：跟随当前选中人员重绘；未选中时只给一句指引。 */
function renderUserPane() {
  if (!els.userPane) return;
  if (!state.usersLoaded || state.people.status === "unknown" || state.people.status === "scanning") {
    els.userPane.innerHTML = `<p class="pane--empty">正在核对人员名册…</p>`;
    return;
  }
  if (state.people.status === "unsupported" || state.people.status === "error") {
    els.userPane.innerHTML = `<p class="pane--empty">人员名册当前不可用。</p>`;
    return;
  }
  const u = state.selectedUser == null ? null : state.users.find((x) => String(x.id) === String(state.selectedUser));
  if (!u) {
    els.userPane.innerHTML = `<p class="pane--empty">选择左侧人员，查看凭据绑定、姓名、状态与最近通行。</p>`;
    return;
  }
  els.userPane.innerHTML = userDetailHtml(u);
  bindUserDetail(els.userPane, u.id);
}

function waitLabels(timeout = 3000) {
  return new Promise((resolve) => {
    const waiter = { resolve };
    labelsWaiters.push(waiter);
    setTimeout(() => {
      labelsWaiters = labelsWaiters.filter((w) => w !== waiter);
      resolve(false);
    }, timeout);
  });
}

/** 手机：列表点选后进弹窗看详情（窄屏下右栏不显示）。 */
function openUserDetail(id, focusName = false) {
  const u = state.users.find((x) => String(x.id) === String(id));
  if (!u) {
    toast("该人员已不存在，请刷新列表", "err");
    return;
  }
  openModal({
    title: "人员详情",
    body: userDetailHtml(u),
    foot: `<button class="btn btn--quiet" type="button" data-modal-close>关闭</button>`,
    onOpen(box) {
      bindUserDetail(box, id);
      if (focusName) box.querySelector("[data-detail-name-input]")?.focus();
    },
  });
}

/** 停用/启用都等设备确认后才更新页面；失败显示设备错误码，不乐观改写。 */
async function toggleUserEnabled(id) {
  if (denyIfOffline()) return;
  if (!peopleReady()) return toast("人员名册尚未核对完成，暂不能修改状态", "err");
  const u = state.users.find((x) => String(x.id) === String(id));
  if (!u) return toast("该人员已不存在，请刷新", "err");
  const disabling = u.enabled === true;
  if (disabling) {
    const creds = boundCredentials(id);
    const ok = await confirmModal({
      title: "确认停用该人员？",
      tone: "danger",
      confirmText: "停用",
      message: `停用 <strong>${escapeHtml(u.name)}（编号 ${escapeHtml(id)}）</strong> 后，其名下 ${creds.length} 项绑定凭据将立即被拒绝，离线或断电后仍生效。不会删除凭据或重置密码。`,
    });
    if (!ok) return;
  }
  const epoch = sessionEpoch;
  const res = await link.cmd("USER", ["SET_ENABLED", String(id), disabling ? "0" : "1"]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? (disabling ? `已停用人员 ${id}` : `已启用人员 ${id}`) : errText(res), res.ok ? "ok" : "err");
  if (!res.ok) return;
  refreshUsers();
  render();
}

/** 解绑只改归属，不改凭据本体；解绑后未绑定凭据仍可能开锁。 */
async function unbindCredential(id, kind, key) {
  if (denyIfOffline()) return;
  if (!peopleReady()) return toast("人员名册尚未核对完成，暂不能解绑", "err");
  const u = state.users.find((x) => String(x.id) === String(id));
  if (u && (u.enabled !== true || u.syncState)) {
    return toast("该人员已停用且仍有绑定，禁止解绑；请先启用或直接撤销凭据", "err");
  }
  if (!["card", "fp"].includes(kind)) return;
  const label = kind === "card" ? `卡片 ${key}` : `指纹页 #${key}`;
  const ok = await confirmModal({
    title: "确认解绑凭据？",
    confirmText: "解绑",
    message: `将把 <strong>${escapeHtml(label)}</strong> 从 <strong>${escapeHtml(u?.name ?? id)}（编号 ${escapeHtml(id)}）</strong> 解绑。<br><br>解绑不会删除凭据：未绑定的合法卡片/指纹仍可能开锁。指纹解绑后的通行不计考勤。`,
  });
  if (!ok) return;
  const epoch = sessionEpoch;
  const res = kind === "card" ? await link.cmd("CARDBIND", [key, null])
    : await link.cmd("FPBIND", [key, null]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? `已解绑${label}` : errText(res), res.ok ? "ok" : "err");
  if (!res.ok) return;
  await Promise.all([refreshCards(), refreshFps(), refreshPassword()]);
  if (epoch !== sessionEpoch) return;
  render();
}

/** 撤销凭据（真正删除卡/指纹，立即失效）；停用人员也可撤销。 */
async function removeCredential(id, kind, key) {
  if (denyIfOffline()) return;
  const u = state.users.find((x) => String(x.id) === String(id));
  const label = kind === "card" ? `卡片 ${key}` : `指纹页 #${key}`;
  const ok = await confirmModal({
    title: "确认撤销凭据？",
    tone: "danger",
    confirmText: "撤销",
    message: `将删除 <strong>${escapeHtml(label)}</strong>（归属 ${escapeHtml(u?.name ?? id)} · 编号 ${escapeHtml(id)}）。撤销后该凭据立即失效，不可恢复；该人员其他凭据不受影响。`,
  });
  if (!ok) return;
  const epoch = sessionEpoch;
  const res = kind === "card" ? await link.cmd("CARDDEL", [key]) : await link.cmd("FPDEL", [key]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? `已撤销${label}` : errText(res), res.ok ? "ok" : "err");
  if (!res.ok) return;
  await Promise.all([refreshCards(), refreshFps(), refreshPassword()]);
  if (epoch !== sessionEpoch) return;
  render();
}

async function deleteUser(id) {
  if (state.passwordUser && String(state.passwordUser) === String(id)) {
    return toast("请先在密码页替换旧版个人密码，再删除该人员", "err");
  }
  if (denyIfOffline()) return;
  if (!peopleReady()) return toast("人员名册尚未核对完成，暂不能删除", "err");
  const u = state.users.find((x) => String(x.id) === String(id));
  const creds = boundCredentials(id);
  if (u && u.enabled !== true && creds.length) {
    toast("停用人员仍有绑定，禁止删除。请先启用该人员或撤销其凭据。", "err");
    return;
  }
  const credList = creds.length
    ? creds.map((c) => `${c.title}`).join("、")
    : "无绑定凭据";
  const ok = await confirmModal({
    title: "确认删除人员？",
    tone: "danger",
    confirmText: "删除人员",
    message: `将删除 <strong>${escapeHtml(u?.name ?? "")}（编号 ${escapeHtml(id)}）</strong>。名下凭据：${escapeHtml(credList)}。<br><br>删除会解绑全部凭据，但<strong>不会使卡片或指纹失效</strong>，未撤销的凭据仍可能开锁；历史记录与考勤按编号保留，编号不复用。若只想暂时禁止通行，请使用“停用”。`,
  });
  if (!ok) return;
  const epoch = sessionEpoch;
  const res = await link.cmd("USER", ["DEL", String(id)]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? `已删除人员 ${id}` : errText(res), res.ok ? "ok" : "err");
  if (!res.ok) return;
  refreshUsers();
  await Promise.all([refreshCards(), refreshFps(), refreshPassword()]);
  if (epoch !== sessionEpoch) return;
  render();
}

/* ── 考勤 ──────────────────────────────────────────────────────────────── */
function renderAttendance() {
  const date = state.attendanceDate;
  if (els.inpAttDate.value !== date) els.inpAttDate.value = date;
  const items = state.attendance;
  const present = items.filter((a) => a.in);
  const done = items.filter((a) => a.in && a.out);
  const displayRule = (rule) => rule ? `${rule.inStart}–${rule.inEnd} / ${rule.outStart}–${rule.outEnd}` : "待读取";
  document.getElementById("att-current").textContent = displayRule(state.currentRule);
  document.getElementById("att-day-rule").textContent = state.dayRule ? "当日时段　" + displayRule(state.dayRule) : "";
  els.attCaption.textContent = state.attendanceLoaded ? `${date} · 共 ${items.length} 人` : `${date || "今天"} · 读取中…`;

  const cell = (k, v, n) =>
    `<li class="tally__i"><span class="tally__k">${k}</span><span class="tally__v mono">${escapeHtml(v)}</span><span class="tally__n">${escapeHtml(n)}</span></li>`;
  els.attSummary.innerHTML = state.attendanceLoaded
    ? [
        cell("出勤人数", String(present.length), present.length ? "当日有上班通行" : "当日无出勤"),
        cell("已签退", String(done.length), "至少两次指纹打卡"),
        cell("单次打卡", String(present.length - done.length), "尚无下班时间"),
      ].join("")
    : [cell("出勤人数", "—", "待获取"), cell("已完成签退", "—", "待获取"), cell("单次打卡", "—", "待获取")].join("");

  if (!state.attendanceLoaded) {
    els.attendanceList.innerHTML = canOperate() ? loadingState("正在读取考勤数据…") : emptyState("calendar", "暂不可用", "设备在线并就绪后自动读取考勤。");
  } else if (!items.length) {
    els.attendanceList.innerHTML = emptyState("calendar", "该日暂无出勤记录", "仅计入时间可信且已关联人员的成功指纹通行。");
  } else {
    els.attendanceList.innerHTML = items.map(attendanceRowHtml).join("");
  }
}

/* ── 访客 / 临时密码 ──────────────────────────────────────────────────── */
function randomPin() {
  const limit = Math.floor(0x1_0000_0000 / 900000) * 900000;
  const buf = new Uint32Array(1);
  let n = 0;
  do {
    crypto.getRandomValues(buf);
    n = buf[0];
  } while (n >= limit);
  return String(100000 + (n % 900000));
}

function renderTemps() {
  els.tempCount.textContent = state.tempsLoaded ? String(state.temps.length) : "—";

  if (state.tempResult && state.tempResult.expireAt <= Date.now()) clearVisitorPin();
  if (state.tempResult) {
    const t = state.tempResult;
    const left = Math.max(0, Math.ceil((t.expireAt - Date.now()) / 60000));
    els.tempResult.hidden = false;
    els.tempResult.innerHTML = `<div class="issued__head">
        <span>临时密码已生成 · 仅本次显示</span>
        <button class="btn btn--quiet btn--sm" type="button" data-temp-result-close>我已记录</button>
      </div>
      <div class="issued__pin">${escapeHtml(t.pin)}</div>
      <button class="btn btn--quiet" type="button" data-copy-pin>复制访客密码</button>
      <p class="issued__meta">有效期至 ${escapeHtml(fmtDateTime(t.expireAt))}（约 ${left} 分钟）· 可用次数 ${t.maxUses === 0 ? "不限" : `${t.maxUses} 次`}。离开、刷新或关闭后无法再次查看，请立即交给访客。</p>`;
  } else {
    els.tempResult.hidden = true;
    els.tempResult.innerHTML = "";
  }

  if (!state.tempsLoaded) {
    els.tempList.innerHTML = loadingState(canOperate() ? "正在读取临时密码列表…" : "等待设备就绪后读取列表…");
    return;
  }
  if (!state.temps.length) {
    els.tempList.innerHTML = emptyState("ticket", "没有有效临时密码", "在上方生成后会出现在这里；列表只显示引用与余量，不回显密码。");
    return;
  }
  // 突出有效期、余量与撤销入口；密码本体永不回显
  els.tempList.innerHTML = state.temps
    .map((t) => {
      const left = Math.max(0, t.expire - Date.now());
      const expired = left <= 0;
      const usedUp = t.maxUses > 0 && t.left <= 0;
      const stateText = expired ? "已过期" : usedUp ? "次数用尽" : "有效";
      return `<div class="row">
        <span class="row__index">${t.idx}</span>
        <div class="row__main">
          <span class="row__title row__title--mono">${escapeHtml(t.ref)}</span>
          <span class="row__meta">
            <span class="row__state${expired || usedUp ? " row__state--warn" : ""}">${stateText}</span>
            <span>${expired ? "已过期" : `剩余约 ${Math.ceil(left / 60000)} 分钟`}</span>
            <span>至 ${escapeHtml(fmtDateTime(t.expire))}</span>
            <span>次数 ${t.maxUses === 0 ? "不限" : `${t.left}/${t.maxUses}`}</span>
          </span>
        </div>
        <div class="row__actions"><button class="btn btn--sm btn--danger-ghost" data-temp-del="${escapeHtml(t.ref)}" type="button">撤销</button></div>
      </div>`;
    })
    .join("");
}

/* ── 系统设置与日志 ───────────────────────────────────────────────────── */
function renderSettings() {
  const sync = syncLabel();
  const left = sessionLeftSeconds();
  const info = [
    ["设备型号", "GEC-M4（联网电子锁）", false],
    ["固件版本", state.device.fw || "待获取", true],
    ["通信协议", state.serverInfo.version ? `v${state.serverInfo.version}` : "v6.0（待握手确认）", true],
    ["当前设备状态", deviceLabel().text + (state.device.online && state.device.ready ? ` · ${STATE_TEXT[state.device.state] ?? "未知"}` : ""), false],
    ["事件同步", sync, false],
    ["最后上报", state.device.lastSeen ? `${fmtDateTime(state.device.lastSeen)}（${relTime(state.device.lastSeen)}）` : "待获取", true],
    ["管理台地址", location.host || "—", true],
    ["管理入口", state.entry === "lan" ? "局域网受控入口（HTTPS）" : "本机回环入口", false],
    ["会话状态", state.authed && gatewayOpen() ? `认证已确认${left != null ? ` · 剩余 ${left} 秒` : ""}` : state.reauth ? "等待重连确认" : "未认证", false],
  ];
  if (els.logBlock) els.logBlock.hidden = state.caps.logs === false;
  els.settingsInfo.innerHTML = info
    .map(([k, v, mono]) => `<div class="kv-row"><dt>${k}</dt><dd${mono ? ' class="kv-mono"' : ""}>${escapeHtml(v)}</dd></div>`)
    .join("");
  els.settingsSessionNote.textContent =
    state.authed && gatewayOpen()
      ? `当前会话已确认，管理员会话 300 秒无操作自动失效${left != null ? `（剩余约 ${left} 秒）` : ""}；退出登录或修改管理员口令后立即失效。`
      : state.conn === "open"
        ? "会话未确认，请重新登录。"
        : "网关连接已断开，重连后会自动确认会话。";
  renderStateReference();
}

function levelPass(level) {
  const rank = { debug: 10, info: 20, warn: 30, error: 40 };
  const min = state.logLevel === "debug" ? 0 : rank[state.logLevel] ?? 20;
  return (rank[level] ?? 20) >= min;
}

function renderLogs() {
  const items = state.logs.filter((l) => levelPass(l.level));
  els.logView.innerHTML = items.length
    ? items
        .map(
          (l) => `<div class="log-line" data-level="${escapeHtml(l.level)}">
            <span class="log-line__t">${fmtTime(l.t)}</span>
            <span class="log-line__lv">${l.level === "info" ? "I" : l.level === "warn" ? "W" : l.level === "error" ? "E" : "D"}</span>
            <span class="log-line__tag">${escapeHtml(l.tag)}</span>
            <span class="log-line__msg">${escapeHtml(l.msg)}</span>
          </div>`,
        )
        .join("")
    : `<div class="log-empty">当前筛选下暂无日志。</div>`;
  els.logView.scrollTop = els.logView.scrollHeight;
}

/* ── 指令型操作 ────────────────────────────────────────────────────────── */
async function simpleCmd(cmd, args, okText) {
  if (denyIfOffline()) return { ok: false, code: 6, msg: "当前不可操作" };
  const epoch = sessionEpoch;
  const res = await link.cmd(cmd, args);
  if (epoch === sessionEpoch) toast(res.ok ? okText : errText(res), res.ok ? "ok" : "err");
  return res;
}

/** 防窥开关：写入成功后重新读取门锁权威状态再渲染，不做乐观更新。 */
async function togglePeek(flag) {
  if (denyIfOffline()) return;
  const epoch = sessionEpoch;
  els.peekOn.disabled = true;
  els.peekOff.disabled = true;
  const res = await simpleCmd("MODE", ["PEEK", flag], flag === "1" ? "防窥密码已开启" : "防窥密码已关闭");
  if (epoch !== sessionEpoch) return;
  if (res.ok) await refreshPeek();
  if (epoch !== sessionEpoch) return;
  render();
}

async function doUnlock() {
  if (state.unlockPending) return;
  const confirmedEpoch = sessionEpoch;
  if (!canOperate() || state.device.state !== 0 || state.enroll) {
    syncActionControls();
    return;
  }
  const ok = await confirmModal({
    title: "确认远程开锁？",
    confirmText: "确认开锁",
    message: "将向当前门锁发送远程开锁指令，门锁开启后约 5 秒自动回锁。请确认现场安全并避免误触。",
  });
  if (!ok || confirmedEpoch !== sessionEpoch) return;
  if (!canOperate() || state.device.state !== 0 || state.unlockPending || state.enroll) {
    if (canOperate() && state.device.state !== 0) toast("门锁状态已变化，远程开锁已取消", "err");
    syncActionControls();
    return;
  }
  const epoch = sessionEpoch;
  const attempt = ++unlockAttempt;
  state.unlockPending = true;
  clearOpFeedback();
  render();
  const res = await link.cmd("UNLOCK");
  // 终态事件可早于网关应答。迟到的应答不能覆盖终态或下一次操作。
  if (epoch !== sessionEpoch || attempt !== unlockAttempt || !state.unlockPending) return;
  if (!res.ok) {
    state.unlockPending = false;
    setOpFeedback(res.unknown ? "开锁结果未知，请核对通行记录。系统不会自动重发。" : errText(res), "err", res.unknown ? 0 : 6000);
    render();
    return;
  }
  // 应答只表示“已受理”；实际开锁以 UNLOCK 事件（U 方式）为准，绝不伪造成功
  setOpFeedback("远程开锁请求已受理，等待门锁确认…", "pending", 0);
  clearTimeout(unlockTimer);
  unlockTimer = setTimeout(() => {
    if (epoch !== sessionEpoch || !state.unlockPending) return;
    state.unlockPending = false;
    setOpFeedback("未收到开锁确认，请核对通行记录。系统不会自动重发。", "err", 0);
    render();
  }, 4000);
  render();
}

async function bindCard(btn) {
  if (denyIfOffline()) return;
  const epoch = sessionEpoch;
  const idx = btn.dataset.cardBind;
  const uid = btn.dataset.uid;
  const sel = $(`[data-card-bind-sel="${idx}"]`, els.cardsList);
  const user = sel?.value ?? "";
  if (!user) {
    toast("请选择要绑定的人员", "err");
    sel?.focus();
    return;
  }
  setBusy(btn, true, "绑定中…");
  const res = await link.cmd("CARDBIND", [uid, user]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? `卡片 ${uid} 已绑定 ${userLabel(user)}` : errText(res), res.ok ? "ok" : "err");
  await refreshCards();
  if (epoch !== sessionEpoch) return;
  render();
}

async function delCard(btn) {
  if (denyIfOffline()) return;
  const idx = Number(btn.dataset.cardDel);
  const uid = btn.dataset.uid;
  const ok = await confirmModal({
    title: "确认撤销卡片？",
    tone: "danger",
    confirmText: "撤销",
    message: `将删除第 ${idx + 1} 张卡片 <strong class="mono">${escapeHtml(uid)}</strong>。撤销后该卡立即无法开锁，并解除人员绑定，不可恢复。`,
  });
  if (!ok) return;
  if (denyIfOffline()) return;
  const epoch = sessionEpoch;
  setBusy(btn, true, "撤销中…");
  const res = await link.cmd("CARDDEL", [uid]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? `已撤销卡片 ${uid}` : errText(res), res.ok ? "ok" : "err");
  await refreshCards();
  if (epoch !== sessionEpoch) return;
  render();
}

/** 卡片解绑：只清归属，不删除卡片本体；未绑定卡仍可能开锁。 */
async function unbindCard(btn) {
  if (denyIfOffline()) return;
  const uid = btn.dataset.uid;
  const ok = await confirmModal({
    title: "确认解绑卡片？",
    confirmText: "解绑",
    message: `将把卡片 <strong class="mono">${escapeHtml(uid)}</strong> 解绑。解绑不会删除卡片：未绑定的合法卡仍可能开锁；如要使其失效请使用“撤销”。`,
  });
  if (!ok) return;
  const epoch = sessionEpoch;
  setBusy(btn, true, "解绑中…");
  const res = await link.cmd("CARDBIND", [uid, null]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? `卡片 ${uid} 已解绑` : errText(res), res.ok ? "ok" : "err");
  await refreshCards();
  if (epoch !== sessionEpoch) return;
  render();
}

async function bindFp(btn) {
  if (denyIfOffline()) return;
  const epoch = sessionEpoch;
  const page = btn.dataset.fpBind;
  const sel = $(`[data-fp-bind-sel="${CSS.escape(page)}"]`, els.fpsList);
  const user = sel?.value ?? "";
  if (!user) {
    toast("请选择要绑定的人员", "err");
    sel?.focus();
    return;
  }
  setBusy(btn, true, "绑定中…");
  const res = await link.cmd("FPBIND", [page, user]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? `pageID ${page} 已绑定 ${userLabel(user)}` : errText(res), res.ok ? "ok" : "err");
  await refreshFps();
  if (epoch !== sessionEpoch) return;
  render();
}

async function delFp(btn) {
  if (denyIfOffline()) return;
  const page = btn.dataset.fpDel;
  const ok = await confirmModal({
    title: "确认撤销指纹？",
    tone: "danger",
    confirmText: "撤销",
    message: `将删除指纹页 <strong class="mono">#${escapeHtml(page)}</strong>。撤销后该指纹立即失效，并解除人员绑定，不可恢复。`,
  });
  if (!ok) return;
  if (denyIfOffline()) return;
  const epoch = sessionEpoch;
  setBusy(btn, true, "撤销中…");
  const res = await link.cmd("FPDEL", [page]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? `已撤销指纹页 #${page}` : errText(res), res.ok ? "ok" : "err");
  await refreshFps();
  if (epoch !== sessionEpoch) return;
  render();
}

/** 指纹解绑：只清归属，不删除模板；未绑定指纹仍可能开锁。 */
async function unbindFp(btn) {
  if (denyIfOffline()) return;
  const page = btn.dataset.fpUnbind;
  const ok = await confirmModal({
    title: "确认解绑指纹？",
    confirmText: "解绑",
    message: `将把指纹页 <strong class="mono">#${escapeHtml(page)}</strong> 解绑。解绑不会删除指纹模板：未绑定的合法指纹仍可能开锁；如要使其失效请使用“撤销”。`,
  });
  if (!ok) return;
  const epoch = sessionEpoch;
  setBusy(btn, true, "解绑中…");
  const res = await link.cmd("FPBIND", [page, null]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? `指纹页 #${page} 已解绑` : errText(res), res.ok ? "ok" : "err");
  await refreshFps();
  if (epoch !== sessionEpoch) return;
  render();
}

/* ── 事件绑定 ──────────────────────────────────────────────────────────── */
function bindEvents() {
  els.loginForm.addEventListener("submit", doLogin);
  els.logoutBtn.addEventListener("click", logout);
  els.logoutBtn2?.addEventListener("click", logout);

  // 口令显示 / 隐藏（按钮式切换，aria-pressed 同步）
  els.loginReveal.addEventListener("click", () => {
    const on = els.loginReveal.getAttribute("aria-pressed") !== "true";
    resetReveal(els.loginPwd, els.loginReveal, on);
    els.loginPwd.focus({ preventScroll: true });
  });
  els.setapwReveal.addEventListener("click", () => {
    const on = els.setapwReveal.getAttribute("aria-pressed") !== "true";
    resetReveal(els.inpSetapw, els.setapwReveal, on);
  });

  // 导航
  els.toc.addEventListener("click", (ev) => {
    const btn = ev.target.closest(".nav-item");
    if (btn) goChapter(btn.dataset.goto, { source: "toc" });
  });
  window.addEventListener("pagehide", () => {
    clearPasswordFields();
    clearVisitorPin();
    els.loginPwd.value = "";
    resetReveal(els.loginPwd, els.loginReveal);
  });
  document.getElementById("more-logout").addEventListener("click", logout);
  els.bottomNav.addEventListener("click", (ev) => {
    const btn = ev.target.closest(".bottom-nav__item[data-goto]");
    if (btn) goChapter(btn.dataset.goto, { source: "bottom" });
  });
  document.addEventListener("click", (ev) => {
    const target = ev.target.closest("[data-goto]");
    if (!target) return;
    if (target.closest("#toc, #bottom-nav, .modal")) return;
    goChapter(target.dataset.goto, { source: "content" });
  });

  // 弹窗：遮罩 / 关闭按钮 / Esc / Tab 焦点环路
  els.modalRoot.addEventListener("click", (ev) => {
    if (ev.target.closest("[data-modal-close]")) closeModal();
  });
  window.addEventListener("keydown", (ev) => {
    if (!els.modalRoot.hidden) {
      if (ev.key === "Escape") {
        ev.preventDefault();
        closeModal();
        return;
      }
      if (ev.key === "Tab") {
        const focusables = $$(
          'button:not(:disabled), [href], input:not(:disabled), select:not(:disabled), textarea:not(:disabled), [tabindex]:not([tabindex="-1"])',
          els.modalBox,
        ).filter((el) => el.offsetParent !== null);
        if (!focusables.length) return;
        const first = focusables[0];
        const last = focusables[focusables.length - 1];
        if (ev.shiftKey && (document.activeElement === first || document.activeElement === els.modalBox)) {
          ev.preventDefault();
          last.focus();
        } else if (!ev.shiftKey && document.activeElement === last) {
          ev.preventDefault();
          first.focus();
        }
      }
      return;
    }
    if (!ev.altKey || ev.ctrlKey || ev.metaKey) return;
    const n = ev.key === "0" ? 10 : Number(ev.key);
    if (n >= 1 && n <= CHAPTERS.length) {
      ev.preventDefault();
      goChapter(CHAPTERS[n - 1].id, { source: "content" });
    }
  });

  window.addEventListener("hashchange", () => {
    const id = location.hash.slice(1) || "overview";
    if (!pages.some((c) => c.id === id) || id === state.chapter) return;
    goChapter(id, { source: "content" });
  });

  // 总览
  els.unlockBtn.addEventListener("click", doUnlock);
  const refreshStat = async () => {
    if (!gatewayOpen()) return syncActionControls();
    const epoch = sessionEpoch;
    const res = await refreshStatus();
    if (epoch !== sessionEpoch || !state.authed) return;
    if (res.ok) toast("设备状态已刷新", "ok");
    else if (res.code !== 6) toast(errText(res), "err");
    render();
  };
  els.statBtn.addEventListener("click", refreshStat);
  els.statBtn2.addEventListener("click", refreshStat);
  document.getElementById("mobile-refresh").addEventListener("click", refreshStat);

  // 密码
  els.formSetpw.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    clearFormErrors(els.formSetpw);
    const epoch = sessionEpoch;
    const pin = els.inpSetpw.value;
    const pinErr = pinRuleError(pin, "用户密码");
    if (pinErr) {
      setFieldError(els.inpSetpw, pinErr);
      els.inpSetpw.focus();
      return;
    }
    const ok = await confirmModal({ title: "更换共享用户密码？", confirmText: "确认更换",
      message: "所有使用普通密码的人都需改用新密码。管理员口令、访客码、门禁卡和指纹不受影响。" });
    if (!ok || epoch !== sessionEpoch || denyIfOffline()) return;
    const btn = els.formSetpw.querySelector('button[type="submit"]');
    setBusy(btn, true, "保存中…");
    const res = await link.cmd("SETPW", [pin]);
    if (epoch !== sessionEpoch) return;
    setBusy(btn, false);
    toast(res.ok ? "共享用户密码已更新" : errText(res), res.ok ? "ok" : "err");
    if (res.ok) {
      els.inpSetpw.value = "";
      await refreshPassword();
      if (epoch !== sessionEpoch) return;
    }
    render();
  });

  els.formSetapw.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    clearFormErrors(els.formSetapw);
    setFormMsg(els.setapwMsg, "");
    const curEl = document.getElementById("inp-setapw-cur");
    const confEl = document.getElementById("inp-setapw-confirm");
    const pwd = els.inpSetapw.value;
    const cur = curEl ? curEl.value : "";
    const conf = confEl ? confEl.value : "";
    if (!cur) {
      setFieldError(curEl, "请输入当前管理员口令");
      if (curEl) curEl.focus();
      return;
    }
    if (!adminPassword(pwd)) {
      setFieldError(els.inpSetapw, "管理员口令需为 15～64 个字符");
      els.inpSetapw.focus();
      return;
    }
    if (conf !== pwd) {
      setFieldError(confEl, "两次输入的新口令不一致");
      if (confEl) confEl.focus();
      return;
    }
    const btn = els.formSetapw.querySelector('button[type="submit"]');
    setBusy(btn, true, "更新中…");
    // 旧口令复核：以当前口令向门锁重新 AUTH 取得一次性改密授权；失败即拒绝，避免未复核直发改密。
    const rv = await link.reauthPassword(cur);
    if (!rv.ok) {
      setBusy(btn, false);
      setFieldError(curEl, "当前口令不正确");
      toast("当前口令不正确", "err");
      return;
    }
    const res = await link.cmd("SETAPW", [pwd]);
    setBusy(btn, false);
    els.inpSetapw.value = "";
    if (curEl) curEl.value = "";
    if (confEl) confEl.value = "";
    resetReveal(els.inpSetapw, els.setapwReveal, false);
    if (res.ok) {
      dropAuth("管理员口令已更新，请用新口令重新登录");
      showGateHint();
      toast("管理员口令已更新，请用新口令重新登录", "ok");
    } else if (res.unknown) {
      dropAuth("改密结果未知，请用新口令尝试重新登录核对");
      showGateHint();
    } else {
      setFieldError(els.inpSetapw, errText(res));
      toast(errText(res), "err");
    }
  });

  els.peekOn.addEventListener("click", () => togglePeek("1"));
  els.peekOff.addEventListener("click", () => togglePeek("0"));

  // 卡片
  els.cardAdd.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    const user = els.inpCardUser.value;
    if (user && !state.users.some((u) => String(u.id) === user)) {
      toast("请选择已存在的人员", "err");
      return;
    }
    setBusy(els.cardAdd, true, "正在下发…");
    const res = await link.cmd("CARDADD", user ? [user] : []);
    if (epoch !== sessionEpoch) return;
    setBusy(els.cardAdd, false);
    const accepted = res.ok && res.payload?.status === "WAIT";
    if (accepted) {
      state.enroll = { kind: "card", startedAt: Date.now(), until: Date.now() + 30_000 };
      els.inpCardUser.value = "";
      toast(`门锁已受理${user ? `，将绑定 ${userLabel(user)}` : ""}；请在门锁上刷卡（30 秒内有效）`, "ok");
    } else {
      toast(res.ok ? "设备应答异常：未返回 WAIT，请核对设备状态" : errText(res), "err");
    }
    render();
  });

  els.cardsList.addEventListener("click", async (ev) => {
    const retry = ev.target.closest("[data-retry]");
    if (retry) {
      retry.disabled = true;
      await refreshCards();
      render();
      return;
    }
    const bindBtn = ev.target.closest("[data-card-bind]");
    if (bindBtn) {
      await bindCard(bindBtn);
      return;
    }
    const unbindBtn = ev.target.closest("[data-card-unbind]");
    if (unbindBtn) {
      await unbindCard(unbindBtn);
      return;
    }
    const delBtn = ev.target.closest("[data-card-del]");
    if (delBtn) await delCard(delBtn);
  });

  els.cardClear.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const count = state.cards?.length ?? state.device.cards;
    const ok = await confirmModal({
      title: "确认清空全部卡片？",
      tone: "danger",
      confirmText: "清空全部卡片",
      message: `将删除门锁内全部已登记卡片${count != null ? `（当前 <strong>${count}</strong> 张）` : ""}。清空后所有卡片立即失效，不可恢复。`,
    });
    if (!ok) return;
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    setBusy(els.cardClear, true, "清空中…");
    const res = await link.cmd("CARDCLR");
    if (epoch !== sessionEpoch) return;
    setBusy(els.cardClear, false);
    toast(res.ok ? "全部卡片已清空" : errText(res), res.ok ? "ok" : "err");
    await refreshCards();
    if (epoch !== sessionEpoch) return;
    render();
  });

  // 指纹
  els.fpAdd.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    setBusy(els.fpAdd, true, "正在下发…");
    const res = await link.cmd("FPADD");
    if (epoch !== sessionEpoch) return;
    setBusy(els.fpAdd, false);
    const accepted = res.ok && res.payload?.status === "WAIT";
    if (accepted) {
      state.enroll = { kind: "fp", startedAt: Date.now(), until: Date.now() + 30_000 };
      toast("门锁已受理；请按下手指，抬起后再按同一手指（30 秒内有效）", "ok");
    } else {
      toast(res.ok ? "设备应答异常：未返回 WAIT，请核对设备状态" : errText(res), "err");
    }
    render();
  });

  els.fpsList.addEventListener("click", async (ev) => {
    const retry = ev.target.closest("[data-retry]");
    if (retry) {
      retry.disabled = true;
      await refreshFps();
      render();
      return;
    }
    const bindBtn = ev.target.closest("[data-fp-bind]");
    if (bindBtn) {
      await bindFp(bindBtn);
      return;
    }
    const unbindBtn = ev.target.closest("[data-fp-unbind]");
    if (unbindBtn) {
      await unbindFp(unbindBtn);
      return;
    }
    const delBtn = ev.target.closest("[data-fp-del]");
    if (delBtn) await delFp(delBtn);
  });

  els.fpClear.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const count = state.fps?.length ?? state.device.fps;
    const ok = await confirmModal({
      title: "确认清空全部指纹？",
      tone: "danger",
      confirmText: "清空全部指纹",
      message: `将删除门锁内全部已录指纹${count != null ? `（当前 <strong>${count}</strong> 枚）` : ""}。清空后所有指纹立即失效，不可恢复。`,
    });
    if (!ok) return;
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    setBusy(els.fpClear, true, "清空中…");
    const res = await link.cmd("FPCLR");
    if (epoch !== sessionEpoch) return;
    setBusy(els.fpClear, false);
    toast(res.ok ? "全部指纹已清空" : errText(res), res.ok ? "ok" : "err");
    await refreshFps();
    if (epoch !== sessionEpoch) return;
    render();
  });

  // 记录筛选
  els.formRecords.addEventListener("submit", (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    clearFormErrors(els.formRecords);
    const user = els.fUser.value.trim();
    if (user && !/^\d{1,3}$/.test(user)) {
      setFieldError(els.fUser, "用户编号为数字（留空表示全部）");
      els.fUser.focus();
      return;
    }
    state.recordFilter = {
      method: els.fMethod.value || "",
      result: els.fResult.value || "",
      user,
    };
    requestRecords({
      method: state.recordFilter.method || undefined,
      result: state.recordFilter.result || undefined,
      user: state.recordFilter.user || undefined,
    });
  });
  els.fReset.addEventListener("click", () => {
    if (denyIfOffline()) return;
    els.fMethod.value = "";
    els.fResult.value = "";
    els.fUser.value = "";
    clearFormErrors(els.formRecords);
    state.recordFilter = { method: "", result: "", user: "" };
    requestRecords();
  });
  els.recordsTimeline.addEventListener("click", (ev) => {
    if (ev.target.closest("#records-empty-reset")) {
      els.fReset.click();
      return;
    }
  });

  // 日志
  els.logLevel.addEventListener("change", () => {
    state.logLevel = els.logLevel.value;
    renderLogs();
  });
  els.logClear.addEventListener("click", () => {
    state.logs = [];
    renderLogs();
  });

  // 人员
  els.formUser.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    if (!peopleReady()) {
      toast("人员名册尚未核对完成，暂不能新增人员", "err");
      return;
    }
    if (state.people.allocationBlocked) {
      toast("设备存在网关未登记编号，已停止发号，请恢复备份核对", "err");
      return;
    }
    clearFormErrors(els.formUser);
    const name = els.inpUserName.value;
    if (!validPersonName(name)) {
      setFieldError(els.inpUserName, "请输入 1～24 个码点，可用文字、数字、空格、下划线、点和连字符，且不能有首尾空格");
      els.inpUserName.focus();
      return;
    }
    const epoch = sessionEpoch;
    const button = els.formUser.querySelector('button[type="submit"]');
    if (button.disabled || button.dataset.idleLabel !== undefined) return;
    setBusy(button, true, "添加中…");
    try {
      const res = await link.cmd("USER", ["ADD", name]);
      if (epoch !== sessionEpoch) return;
      if (res.ok) {
        toast(`已添加人员「${name}」，编号 ${res.userId}`, "ok");
        els.inpUserName.value = "";
      } else {
        setFieldError(els.inpUserName, errText(res));
        toast(errText(res), "err");
      }
      refreshUsers();
    } finally {
      if (epoch === sessionEpoch) {
        setBusy(button, false);
        render();
      }
    }
  });

  els.usersList.addEventListener("click", (ev) => {
    const rename = ev.target.closest("[data-user-rename]");
    if (rename) {
      ev.stopPropagation();
      const id = String(rename.dataset.userRename);
      state.selectedUser = id;
      renderUsers();
      syncActionControls();
      if (isNarrow()) openUserDetail(id, true);
      else requestAnimationFrame(() => els.userPane?.querySelector("[data-detail-name-input]")?.focus());
      return;
    }
    const toggle = ev.target.closest("[data-user-toggle]");
    if (toggle) {
      ev.stopPropagation();
      toggleUserEnabled(String(toggle.dataset.userToggle));
      return;
    }
    const del = ev.target.closest("[data-user-delete]");
    if (del) {
      ev.stopPropagation();
      deleteUser(String(del.dataset.userDelete));
      return;
    }
    const row = ev.target.closest("[data-user-detail]");
    if (!row) return;
    const id = row.dataset.userDetail;
    state.selectedUser = String(id);
    renderUsers();
    syncActionControls();
    // 窄屏下右栏不显示，改为弹窗看详情
    if (isNarrow()) openUserDetail(id);
  });

  els.usersList.addEventListener("keydown", (ev) => {
    if (ev.key !== "Enter" && ev.key !== " ") return;
    const row = ev.target.closest("[data-user-detail]");
    if (!row || ev.target !== row) return;
    ev.preventDefault();
    state.selectedUser = String(row.dataset.userDetail);
    renderUsers();
    syncActionControls();
    if (isNarrow()) openUserDetail(row.dataset.userDetail);
  });

  els.userSearch.addEventListener("input", () => {
    state.userSearch = els.userSearch.value;
    renderUsers();
    syncActionControls();
  });

  // 考勤
  const ruleForm = document.getElementById("att-rule-form");
  const ruleMsg = document.getElementById("att-rule-msg");
  ruleForm.addEventListener("input", () => {
    state.ruleDirty = true;
    setFormMsg(ruleMsg, "");
  });
  ruleForm.addEventListener("reset", () => {
    state.ruleDirty = false;
    setFormMsg(ruleMsg, "");
  });
  ruleForm.addEventListener("submit", (ev) => {
    ev.preventDefault();
    if (state.ruleSaving || !state.currentRule || denyIfOffline()) return;
    const rule = Object.fromEntries(new FormData(ruleForm));
    if (!(rule.inStart <= rule.inEnd && rule.inEnd < rule.outStart && rule.outStart <= rule.outEnd)) {
      setFormMsg(ruleMsg, "请检查起止顺序，上班时段须早于下班时段。", "err");
      return;
    }
    state.ruleSaving = true;
    syncActionControls();
    setFormMsg(ruleMsg, "保存中…");
    link.send({ type: "attendanceRule", rule });
  });
  function selectAttendanceDay(date) {
    state.attendanceQuery = state.attendanceDate = date;
    loadAttendance();
  }
  els.inpAttDate.addEventListener("change", () => selectAttendanceDay(els.inpAttDate.value));
  els.attLoad.addEventListener("click", () => selectAttendanceDay(""));
  els.attExport.addEventListener("click", exportCsv);

  els.userListBtn.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    setBusy(els.userListBtn, true, "读取中…");
    const res = await link.cmd("USER", ["LIST"]);
    if (epoch !== sessionEpoch) return;
    setBusy(els.userListBtn, false);
    els.userListOut.textContent = res.ok ? `门锁侧用户数 ${res.args[0]}` : errText(res);
  });

  // 临时密码
  els.tempRandomBtn.addEventListener("click", () => {
    els.inpTempPw.value = randomPin();
    setFieldError(els.inpTempPw, "");
    els.inpTempPw.focus();
  });
  els.tempExpQuick.addEventListener("click", (ev) => {
    const opt = ev.target.closest(".quick__opt[data-hours]");
    if (!opt) return;
    const hours = Number(opt.dataset.hours);
    els.inpTempExp.value = toLocalInput(new Date(Date.now() + hours * 3600_000));
    for (const c of $$(".quick__opt", els.tempExpQuick)) c.setAttribute("aria-pressed", String(c === opt));
    setFieldError(els.inpTempExp, "");
  });
  els.inpTempExp.addEventListener("input", () => {
    for (const c of $$(".quick__opt", els.tempExpQuick)) c.setAttribute("aria-pressed", "false");
  });
  els.inpTempPw.addEventListener("input", () => setFieldError(els.inpTempPw, ""));
  els.inpTempUses.addEventListener("input", () => setFieldError(els.inpTempUses, ""));

  els.formTemp.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    clearFormErrors(els.formTemp);
    setFormMsg($("#temp-form-msg"), "");
    const epoch = sessionEpoch;
    if (state.tempResult) {
      toast("请先记录上次签发的密码，再点击「我已记录」", "info");
      els.tempResult.querySelector("[data-temp-result-close]")?.focus();
      return;
    }
    const usedRandom = !els.inpTempPw.value;
    let pw = els.inpTempPw.value;
    if (!pw) pw = randomPin();
    const pwErr = pinRuleError(pw, "临时密码");
    if (pwErr) {
      setFieldError(els.inpTempPw, pwErr);
      els.inpTempPw.focus();
      return;
    }
    const expLocal = els.inpTempExp.value;
    const expDate = expLocal ? new Date(expLocal) : new Date(Date.now() + 3600_000);
    if (Number.isNaN(expDate.getTime()) || expDate.getTime() <= Date.now() + 5_000) {
      setFieldError(els.inpTempExp, "有效期必须晚于当前时间");
      els.inpTempExp.focus();
      return;
    }
    const expire = Math.floor(expDate.getTime() / 1000);
    const usesText = els.inpTempUses.value.trim() || "1";
    if (!/^\d{1,3}$/.test(usesText) || Number(usesText) > 255) {
      setFieldError(els.inpTempUses, "可用次数需为 0～255 的整数（0 表示不限次）");
      els.inpTempUses.focus();
      return;
    }
    const view = visitorView;
    const uses = Number(usesText);
    const confirmed = await confirmModal({
      title: "确认签发访客密码？",
      message: `有效期至 <strong>${fmtDateTime(expire * 1000)}</strong>，${uses === 0 ? "有效期内不限次数" : "最多使用 " + uses + " 次"}。<br>签发后仅在本页显示一次，离开后无法找回。`,
      confirmText: "确认签发",
    });
    if (!confirmed || epoch !== sessionEpoch || view !== visitorView || denyIfOffline()) return;
    if (expire * 1000 <= Date.now() + 5000) {
      setFieldError(els.inpTempExp, "有效期即将结束，请重新选择");
      els.inpTempExp.focus();
      return;
    }
    const btn = els.formTemp.querySelector('button[type="submit"]');
    setBusy(btn, true, "生成中…");
    const res = await link.cmd("TEMPPW", ["ADD", pw, String(expire), usesText]);
    if (epoch !== sessionEpoch) return;
    setBusy(btn, false);
    if (view !== visitorView || state.chapter !== "temp") {
      toast(res.ok ? "访客密码已签发，已隐藏明码，请核对访客列表" : errText(res), res.ok ? "ok" : "err");
      await refreshTemps();
      if (epoch === sessionEpoch) render();
      return;
    }
    if (res.ok) {
      // 只在创建成功时回显一次 PIN，列表与后续读取只显示 ref
      state.tempResult = { pin: pw, expireAt: expire * 1000, maxUses: Number(usesText) };
      els.inpTempPw.value = "";
      for (const c of $$(".quick__opt", els.tempExpQuick)) c.setAttribute("aria-pressed", "false");
      toast(usedRandom ? "随机临时密码已生成（仅本次显示）" : "临时密码已生成（仅本次显示）", "ok");
    } else {
      setFieldError(els.inpTempPw, errText(res));
      toast(errText(res), "err");
    }
    await refreshTemps();
    if (epoch !== sessionEpoch) return;
    render();
  });

  els.tempList.addEventListener("click", async (ev) => {
    const btn = ev.target.closest("[data-temp-del]");
    if (!btn) return;
    if (denyIfOffline()) return;
    const ref = btn.dataset.tempDel;
    const ok = await confirmModal({
      title: "删除临时密码？",
      tone: "danger",
      confirmText: "删除",
      message: `将按引用删除临时密码 <strong class="mono">${escapeHtml(ref)}</strong>。该访客密码立即失效，不可恢复。`,
    });
    if (!ok) return;
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    setBusy(btn, true, "删除中…");
    const res = await link.cmd("TEMPPW", ["DEL", ref]);
    if (epoch !== sessionEpoch) return;
    // ADD 不返回 ref，删除后清除一次性明码，避免继续展示已撤销的密码。
    if (res.ok && state.tempResult) clearVisitorPin();
    toast(res.ok ? "临时密码已删除" : errText(res), res.ok ? "ok" : "err");
    await refreshTemps();
    if (epoch !== sessionEpoch) return;
    render();
  });

  els.tempResult.addEventListener("click", async (ev) => {
    if (ev.target.closest("[data-copy-pin]") && state.tempResult) {
      const view = visitorView;
      try {
        await navigator.clipboard.writeText(state.tempResult.pin);
        if (view === visitorView) toast("已复制，请仅发送给访客", "ok");
      } catch {
        if (view === visitorView) toast("无法访问剪贴板，请手动复制", "err");
      }
      return;
    }
    if (ev.target.closest("[data-temp-result-close]")) {
      clearVisitorPin();
      renderTemps();
    }
  });

  els.tempListBtn.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    setBusy(els.tempListBtn, true, "读取中…");
    const res = await link.cmd("TEMPPW", ["LIST"]);
    if (epoch !== sessionEpoch) return;
    setBusy(els.tempListBtn, false);
    toast(res.ok ? `门锁回报：${res.args[0]} 条有效临时密码` : errText(res), res.ok ? "ok" : "err");
    await refreshTemps();
    if (epoch !== sessionEpoch) return;
    render();
  });

  els.tempClear.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const ok = await confirmModal({
      title: "确认清空全部临时密码？",
      tone: "danger",
      confirmText: "清空全部",
      message: "将删除全部访客临时密码。清空后所有临时密码立即失效，不可恢复。",
    });
    if (!ok) return;
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    setBusy(els.tempClear, true, "清空中…");
    const res = await link.cmd("TEMPPW", ["CLR"]);
    if (epoch !== sessionEpoch) return;
    setBusy(els.tempClear, false);
    if (res.ok) clearVisitorPin();
    toast(res.ok ? "全部临时密码已清空" : errText(res), res.ok ? "ok" : "err");
    await refreshTemps();
    if (epoch !== sessionEpoch) return;
    render();
  });
}

/* ── CSV 导出（本地已加载的考勤数据，脱敏：只有编号与姓名，不含凭据） ──── */
function exportCsv() {
  if (!state.attendanceLoaded || !state.attendance.length) {
    toast("当前没有可导出的考勤数据", "err");
    return;
  }
  const head = ["日期", "人员编号", "姓名", "在册状态", "首次指纹", "上班状态", "末次指纹", "下班状态", "首末间隔(分钟)", "上班时段", "下班时段"];
  const rows = state.attendance.map((a) => [
    state.attendanceDate,
    a.userId,
    a.name ?? (a.deleted ? "（已删除）" : ""),
    a.deleted ? "已删除" : "在册",
    a.inText, a.inStatus, a.outText, a.outStatus, a.minutes ?? "",
    state.dayRule.inStart + "-" + state.dayRule.inEnd,
    state.dayRule.outStart + "-" + state.dayRule.outEnd,
  ]);
  const csv = [head, ...rows].map((r) => r.map((v) => `"${String(v).replace(/"/g, '""')}"`).join(",")).join("\r\n");
  const blob = new Blob([`\ufeff${csv}`], { type: "text/csv;charset=utf-8" });
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = `attendance-${state.attendanceDate}.csv`;
  a.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
  toast("考勤 CSV 已导出", "ok");
}

/* ── 服务端推送 ────────────────────────────────────────────────────────── */
function bindServerEvents() {
  link.on("error", (m) => {
    if (m.code === 8) dropAuth(m.msg || "会话已失效，请重新登录");
  });

  link.on("hello", (m) => {
    if (m.protocol) state.serverInfo = { version: m.protocol.version ?? null, lineBytes: m.protocol.lineBytes ?? null };
    if (m.entry === "local" || m.entry === "lan") state.entry = m.entry;
    if (m.capabilities && typeof m.capabilities === "object") {
      state.caps = {
        logs: m.capabilities.logs !== false,
        maintenance: m.capabilities.maintenance !== false,
      };
      if (state.caps.logs === false) state.logs = [];
    }
    if (m.device) state.device = { ...state.device, ...m.device };
    render();
    if (!state.authed && state.device.online && state.device.ready && link.hasSession() && !state.resuming) tryResume();
  });

  link.on("state", (m) => {
    if (!gatewayOpen()) return;
    state.device = { ...state.device, ...m, state: m.state ?? state.device.state };
    if (state.authed) {
      // 门锁离开录卡 / 录指纹模式，等待窗口随之结束（终态仍以事件与列表刷新为准）
      if (state.device.state !== 6 && state.enroll?.kind === "card") state.enroll = null;
      if (state.device.state !== 7 && state.enroll?.kind === "fp") state.enroll = null;
      // 设备状态 4 只说明「门锁已开锁」，不能证明是本次远程请求所致
      // （自动演示刷卡也会让状态变成 4）。本次请求的确认只认 UNLOCK 事件的 U 方式。
      if (state.unlockPending && state.device.online && state.device.ready && state.device.state === 4) {
        setOpFeedback("门锁已开锁，正在确认是否来自本次请求…", "pending", 0);
      }
    }
    render();
    if (!state.authed && state.device.online && state.device.ready && link.hasSession() && !state.resuming) tryResume();
  });

  link.on("event", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    if (m.name === "STATE") {
      const st = Number(m.args?.[0]);
      state.device.state = st;
      if (st !== 6 && state.enroll?.kind === "card") state.enroll = null;
      if (st !== 7 && state.enroll?.kind === "fp") state.enroll = null;
      if (state.unlockPending && st === 4) {
        setOpFeedback("门锁已开锁，正在确认是否来自本次请求…", "pending", 0);
      }
      render();
      return;
    }
    if (m.name === "UNLOCK") {
      const [method, a, b] = m.args ?? [];
      const hasId = method === "R" || method === "F";
      const id = hasId ? a : null;
      const user = hasId ? b : a;
      const bound = user && user !== "--" ? userLabel(user) : "";
      const who = [id, bound].filter(Boolean).join(" · ");
      if (method === "U" && state.unlockPending) {
        // 本次请求的确认：就地反馈，不弹浮层
        state.unlockPending = false;
        clearTimeout(unlockTimer);
        setOpFeedback(`门锁已上报远程开锁事件${who ? " · " + who : ""}`, "ok");
      } else {
        // 设备侧事件（刷卡 / 密码 / 指纹 / 自动演示）：只说明来源，不暗示远程命令成功
        toast(`门锁开锁：${METHOD_TEXT[method] ?? method}${who ? " · " + who : ""}`, "info");
      }
      followStat(300);
      return;
    }
    if (m.name === "DENY") {
      toast("门锁验证失败（拒绝）", "err");
      followStat(300);
      return;
    }
    if (m.name === "CARDADD") {
      const ok = m.args?.[0] === "OK";
      state.enroll = null;
      toast(ok ? "录卡成功，请核对卡片列表" : "录卡失败，" + (ERR_TEXT[m.args?.[1]] ?? "请重新读取卡片列表"), ok ? "ok" : "err");
      refreshCards().then(() => {
        if (state.authed && gatewayOpen()) render();
      });
      refreshStatus().then(() => {
        if (state.authed && gatewayOpen()) render();
      });
      return;
    }
    if (m.name === "FPADD") {
      const ok = m.args?.[0] === "OK";
      state.enroll = null;
      toast(ok ? "指纹录入成功，请核对指纹列表" : "指纹录入失败，" + (ERR_TEXT[m.args?.[1]] ?? "请重新读取指纹列表"), ok ? "ok" : "err");
      // 真实 pageID 由随后的 FPLIST 重取，不在这里自行拼接，避免与设备状态不一致
      refreshFps().then(() => {
        if (state.authed && gatewayOpen()) render();
      });
      refreshStatus().then(() => {
        if (state.authed && gatewayOpen()) render();
      });
    }
  });

  link.on("records", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    const items = m.items ?? [];
    state.recordsLoading = false;
    if (!m.live) {
      state.records = items;
      state.recordsLoaded = true;
      render();
      return;
    }
    // 实时新事件只推最新一条：按 (deviceId,eventId) 合并去重，保留当前筛选结果，
    // 不把记录页整表替换成 1 条。
    state.recordsLoaded = true;
    const seen = new Set(state.records.map(recordKey));
    const fresh = items.filter((r) => {
      const key = recordKey(r);
      if (seen.has(key) || !matchesRecordFilter(r)) return false;
      seen.add(key);
      return true;
    });
    if (!fresh.length) return;
    state.records = [...fresh, ...state.records].slice(0, 200);
    render();
  });

  link.on("attendanceRuleResult", (m) => {
    if (!state.authed || !state.ruleSaving) return;
    state.ruleSaving = false;
    if (m.ok) state.ruleDirty = false;
    setFormMsg(document.getElementById("att-rule-msg"), m.msg, m.ok ? "ok" : "err");
    syncActionControls();
  });
  link.on("attendanceChanged", () => {
    if (state.authed && gatewayOpen()) link.send({ type: "attendance", date: state.attendanceQuery });
  });
  link.on("attendance", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    if (m.date !== (state.attendanceQuery || m.today)) return;
    state.dayRule = m.rule;
    state.currentRule = m.currentRule;
    const form = document.getElementById("att-rule-form");
    for (const [name, value] of Object.entries(m.currentRule ?? {})) {
      const input = form.elements.namedItem(name);
      if (!input) continue;
      input.defaultValue = value;
      if (!state.ruleDirty) input.value = value;
    }
    state.attendance = m.items ?? [];
    state.attendanceDate = m.date ?? state.attendanceDate;
    state.attendanceLoaded = true;
    if (els.inpAttDate.value !== state.attendanceDate) els.inpAttDate.value = state.attendanceDate;
    render();
  });

  link.on("users", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    state.users = (m.items ?? []).slice().sort((a, b) => a.id - b.id);
    state.usersLoaded = true;
    if (m.people) state.people = { ...state.people, ...m.people };
    // 改名/删除后，已加载的考勤名称也要按编号重新映射，不保留旧姓名快照。
    if (state.attendanceLoaded) link.send({ type: "attendance", date: state.attendanceQuery });
    render();
  });

  link.on("people", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    state.people = { ...state.people, ...m };
    render();
  });

  // 任一客户端修改凭据后广播刷新；页面不各自轮询、不乐观改写。
  let dataChangedTimer = null;
  link.on("dataChanged", (m) => {
    if (!state.authed || !gatewayOpen() || m.scope !== "credentials") return;
    clearTimeout(dataChangedTimer);
    dataChangedTimer = setTimeout(async () => {
      const epoch = sessionEpoch;
      await Promise.all([refreshCards(), refreshFps(), refreshPassword()]);
      if (epoch !== sessionEpoch || !state.authed) return;
      render();
    }, 120);
  });

  link.on("labels", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    state.labels = { cards: m.cards ?? {}, fps: m.fps ?? {}, users: m.users ?? {} };
    const waiters = labelsWaiters;
    labelsWaiters = [];
    for (const w of waiters) w.resolve(true);
    render();
  });

  link.on("logs", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    state.logs = m.items ?? [];
    renderLogs();
  });

  link.on("log", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    state.logs.push({ t: m.t, level: m.level, tag: m.tag, msg: m.msg });
    if (state.logs.length > 800) state.logs.splice(0, state.logs.length - 800);
    // 只在日志可见时重绘，避免别的页面被无谓刷新
    if (state.chapter === "settings") renderLogs();
  });
}

/* ── 启动 ──────────────────────────────────────────────────────────────── */
function toLocalInput(d) {
  const p = (n) => String(n).padStart(2, "0");
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())}T${p(d.getHours())}:${p(d.getMinutes())}`;
}

function startClock() {
  const tick = () => {
    updateSessionDisplay();
    if (state.tempResult && state.tempResult.expireAt <= Date.now()) clearVisitorPin();
    if (state.enroll) {
      if (Date.now() >= state.enroll.until) {
        state.enroll = null;
        render();
      } else {
        const kind = state.enroll.kind;
        const el = kind === "card" ? els.cardEnrollCount : els.fpEnrollCount;
        if (el) el.textContent = enrollSeconds(kind);
      }
    }
  };
  tick();
  setInterval(tick, 1000);
}

function boot() {
  els.inpAttDate.value = state.attendanceDate;
  els.inpTempExp.value = toLocalInput(new Date(Date.now() + 3600_000));
  enhanceControls();
  bindEvents();
  bindServerEvents();
  startClock();

  const hash = location.hash.replace("#", "");
  if (pages.some((c) => c.id === hash)) state.chapter = hash;

  render();
  showGateHint();
  link.connect();
}

const roster = mountRoster({
  state, link, peopleReady, validPersonName, userStatusText, toast, refreshUsers,
  epoch: () => sessionEpoch,
});
boot();



