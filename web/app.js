import { adminPassword } from "./contract.mjs";
// 上位机前端（06A · v0.5 视觉升级）：状态 → 重渲染章节（02 §3.3），网络层只有 ws.js 一个出口。
// 数据只来自网关/设备的真实回报；缺失显示“待获取 / 暂不可用”，禁止伪造结果。
import { Link, bindReplies } from "./ws.js";
import { CHAPTERS, els, $, $$, icon } from "./ui.js";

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
  attendanceDate: todayKey(),
  attendance: [],
  attendanceLoaded: false,
  users: [],
  usersLoaded: false,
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
  /** 远程开锁已受理、等待门锁 UNLOCK 事件或状态 4 确认 */
  unlockPending: false,
  /** 录入等待（WAIT 已受理后 30 秒窗口）：{ kind: "card" | "fp", until } */
  enroll: null,
  /** 本次生成的临时密码（只在内存显示一次） */
  tempResult: null,
};

let pwSelectUsersKey = null;
let pwSelectSyncedTo = undefined;
/** 会话代次：退出、断线或身份失效时递增，用于丢弃过期的异步回调。 */
let sessionEpoch = 0;
/** 提示条定时器，退出/失效时统一清除。 */
const toastTimers = new Set();
let unlockTimer = null;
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

function escapeHtml(s) {
  return String(s ?? "").replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" })[c]);
}

function errText(res) {
  if (res?.msg) return res.msg;
  return ERR_TEXT[res?.code] ?? `错误 ${res?.code ?? "?"}`;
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

/* ── 通用弹窗（确认 / 详情 / 更多） ───────────────────────────────────── */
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
  onOpen?.(els.modalBox);
}

let modalCloseHandler = null;

function closeModal({ silent = false } = {}) {
  if (els.modalRoot.hidden) return;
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
        <span class="confirm__icon ${tone === "danger" ? "tone-danger" : "tone-brand"}">${icon(tone === "danger" ? "alert" : "info")}</span>
        <p class="confirm__text">${message}</p>
      </div>`,
      foot: `<button class="btn btn--ghost" type="button" data-confirm-cancel>${escapeHtml(cancelText)}</button>
        <button class="btn ${tone === "danger" ? "btn--danger" : "btn--primary"}" type="button" data-confirm-ok>${escapeHtml(confirmText)}</button>`,
      onOpen(box) {
        const okBtn = box.querySelector("[data-confirm-ok]");
        const cancelBtn = box.querySelector("[data-confirm-cancel]");
        okBtn?.focus();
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
  state.records = [];
  state.recordsLoaded = false;
  state.recordsLoading = false;
  state.recordFilter = { method: "", result: "", user: "" };
  state.attendance = [];
  state.attendanceLoaded = false;
  state.users = [];
  state.usersLoaded = false;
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
  clearTimeout(unlockTimer);
  pwSelectUsersKey = null;
  pwSelectSyncedTo = undefined;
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
function clearSensitiveInputs() {
  resetReveal(els.loginPwd, els.loginReveal, false);
  resetReveal(els.inpSetapw, els.setapwReveal, false);
  if (els.loginPwd) els.loginPwd.value = "";
  if (els.inpSetpw) els.inpSetpw.value = "";
  if (els.inpSetapw) els.inpSetapw.value = "";
  if (els.inpTempPw) els.inpTempPw.value = "";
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

function deviceLabel() {
  if (!gatewayOpen()) return { dot: "0", text: "设备状态未知" };
  if (!state.device.online) return { dot: "0", text: "设备离线" };
  if (!state.device.ready) return { dot: "pending", text: "设备握手中" };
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
  if (!els.sessionLeft) return;
  if (!state.authed) {
    els.sessionLeft.textContent = "";
    return;
  }
  const left = sessionLeftSeconds();
  if (left == null) {
    els.sessionLeft.textContent = "";
    return;
  }
  if (left <= 0) {
    if (!state.resuming) dropAuth("会话已超时，请重新登录");
    return;
  }
  els.sessionLeft.textContent = `会话 ${Math.floor(left / 60)}:${pad2(left % 60)}`;
}

function gateStatus() {
  if (state.conn === "closed") return { dot: "0", tone: "danger", text: "网关连接已断开，正在重连…" };
  if (state.conn !== "open") return { dot: "pending", tone: "pending", text: "正在连接网关…" };
  if (!state.device.online) return { dot: "0", tone: "danger", text: "门锁离线，无法登录" };
  if (!state.device.ready && state.device.syncError === "CONFLICT") {
    return { dot: "0", tone: "danger", text: "事件补传缺口（CONFLICT），暂不可登录" };
  }
  if (!state.device.ready) return { dot: "pending", tone: "warn", text: "门锁握手中，稍候可登录…" };
  return { dot: "1", tone: "ok", text: "设备在线，可登录" };
}

function showGateHint(message = "") {
  const gs = gateStatus();
  els.loginStatus.dataset.tone = gs.tone;
  els.loginStatusDot.dataset.on = gs.dot;
  els.loginStatusText.textContent = gs.text;
  if (state.loggingIn) {
    els.loginBtn.disabled = true;
    return;
  }
  if (els.loginBtn.dataset.idleLabel !== undefined) setBusy(els.loginBtn, false);
  const text = message || state.gateMsg;
  els.loginMsg.dataset.kind = "";
  let hint = text;
  if (!hint) {
    if (state.conn === "closed") hint = "网关连接已断开，正在重连……";
    else if (state.conn !== "open") hint = "正在连接网关……";
    else if (!state.device.online) hint = "门锁当前不在线：登录需要门锁校验口令，请确认设备已上电并连上服务端。";
    else if (!state.device.ready && state.device.syncError === "CONFLICT") hint = "事件补传缺口（CONFLICT）：需人工核对后从 0 重新拉取事件，当前不可登录。";
    else if (!state.device.ready) hint = "门锁正在握手，稍候可登录……";
    else hint = "请输入管理员口令。";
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
    els.gate.hidden = true;
    els.shell.hidden = false;
    els.loginMsg.textContent = "";
    els.loginMsg.dataset.kind = "";
    state.gateMsg = "";
    toast("登录成功，已确认管理员会话", "ok");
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
    toast(wasReauth ? "会话已重新确认，正在刷新状态" : "已恢复会话", "ok");
    entered = false;
    enterApp();
  } else if (res.code === 8) {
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
  location.hash = "";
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
  loadAttendance(state.attendanceDate);
  if (!alive()) return;
  requestRecords();
  link.send({ type: "logs" });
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

async function loadAttendance(date) {
  if (!canOperate()) return;
  state.attendanceLoaded = false;
  render();
  link.send({ type: "attendance", date });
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
}

/* ── 导航（桌面侧栏 + 手机底部导航） ──────────────────────────────────── */
let navBuilt = false;
function buildNav() {
  if (navBuilt && els.toc.children.length) return;
  const groups = [];
  for (const c of CHAPTERS) {
    let g = groups.find((x) => x.name === c.group);
    if (!g) {
      g = { name: c.group, items: [] };
      groups.push(g);
    }
    g.items.push(c);
  }
  els.toc.innerHTML = groups
    .map(
      (g) => `<div class="nav-group">
        <span class="nav-group__label">${escapeHtml(g.name)}</span>
        ${g.items
          .map(
            (c) => `<button class="nav-item" data-goto="${c.id}" aria-current="false" type="button">
              <span class="nav-item__icon">${icon(c.icon)}</span>
              <span class="nav-item__label">${escapeHtml(c.label)}</span>
            </button>`,
          )
          .join("")}
      </div>`,
    )
    .join("");
  els.bottomNav.innerHTML =
    CHAPTERS.filter((c) => c.primary)
      .map(
        (c) => `<button class="bottom-nav__item" data-goto="${c.id}" aria-current="false" type="button">
          ${icon(c.icon)}<span>${escapeHtml(c.short)}</span>
        </button>`,
      )
      .join("") +
    `<button class="bottom-nav__item" id="more-btn" type="button" aria-current="false" aria-haspopup="dialog">
      ${icon("more")}<span>更多</span>
    </button>`;
  navBuilt = true;
}

function renderToc() {
  // 导航节点只建一次并原位更新 aria-current，避免重绘夺走键盘焦点
  if (!navBuilt || !els.toc.querySelector(".nav-item")) buildNav();
  const idx = CHAPTERS.findIndex((c) => c.id === state.chapter);
  for (const btn of $$(".nav-item", els.toc)) {
    btn.setAttribute("aria-current", String(btn.dataset.goto === state.chapter));
  }
  const isPrimary = CHAPTERS.some((c) => c.primary && c.id === state.chapter);
  for (const btn of $$(".bottom-nav__item[data-goto]", els.bottomNav)) {
    btn.setAttribute("aria-current", String(btn.dataset.goto === state.chapter));
  }
  const moreBtn = document.getElementById("more-btn");
  if (moreBtn) moreBtn.setAttribute("aria-current", String(!isPrimary));

  const cur = CHAPTERS[Math.max(0, idx)];
  els.topbarNow.textContent = cur?.label ?? "";
  if (els.topbarDate) {
    els.topbarDate.textContent = new Date().toLocaleDateString("zh-CN", { year: "numeric", month: "2-digit", day: "2-digit", weekday: "short" });
  }

  for (const sec of $$(".chapter")) {
    sec.dataset.active = sec.dataset.chapter === state.chapter ? "1" : "0";
  }
}

function focusChapterHeading(id) {
  const head = document.getElementById(`ch-${id}`)?.querySelector("h2");
  if (!head) return;
  if (!head.hasAttribute("tabindex")) head.setAttribute("tabindex", "-1");
  head.focus({ preventScroll: true });
}

function goChapter(id, { source = "content" } = {}) {
  if (!CHAPTERS.some((c) => c.id === id)) return;
  const changed = state.chapter !== id;
  state.chapter = id;
  if (location.hash !== `#${id}`) history.replaceState(null, "", `#${id}`);
  if (changed) {
    els.main.scrollTop = 0;
    window.scrollTo({ top: 0 });
  }
  render();
  if (changed && source === "content") focusChapterHeading(id);
}

function openMoreMenu() {
  const items = CHAPTERS.map(
    (c) => `<button class="more-item" data-goto="${c.id}" aria-current="${state.chapter === c.id}" type="button">
      ${icon(c.icon)}<span>${escapeHtml(c.label)}</span>
    </button>`,
  ).join("");
  openModal({
    title: "全部功能",
    body: `<div class="more-grid">${items}</div>`,
    foot: `<button class="btn btn--ghost" type="button" id="more-logout">${icon("logout")} 退出登录</button>
      <button class="btn btn--primary" type="button" data-modal-close>关闭</button>`,
    onOpen(box) {
      box.querySelectorAll(".more-item").forEach((btn) => {
        btn.addEventListener("click", () => {
          const id = btn.dataset.goto;
          closeModal();
          goChapter(id, { source: "toc" });
        });
      });
      box.querySelector("#more-logout")?.addEventListener("click", () => {
        closeModal();
        logout();
      });
    },
  });
}

/* ── 总览：状态、指标、最近记录、告警摘要 ─────────────────────────────── */
function currentWord() {
  if (state.conn === "closed") return { word: "连接断开", sub: "网关连接已断开，正在自动重连；设备状态暂时无法获取。", state: "offline", tone: "danger", dot: "0" };
  if (state.conn !== "open") return { word: "连接中", sub: "正在连接网关……", state: "busy", tone: "warn", dot: "pending" };
  if (!state.device.online) return { word: "离线", sub: "门锁当前不在线，远程操作暂不可用。", state: "offline", tone: "danger", dot: "0" };
  if (!state.device.ready && state.device.syncError === "CONFLICT") {
    return { word: "待核对", sub: "事件补传缺口（CONFLICT）：需人工核对后从 0 重新拉取事件，目前不就绪。", state: "denied", tone: "danger", dot: "0" };
  }
  if (!state.device.ready) return { word: "握手中", sub: "设备正在握手 / 同步事件 / 校准状态……", state: "busy", tone: "warn", dot: "pending" };
  switch (state.device.state) {
    case 1: return { word: "输入密码", sub: "门锁正在等待用户输入密码。", state: "busy", tone: "warn", dot: "pending" };
    case 2: return { word: "等待刷卡", sub: "门锁正在等待用户刷卡 / 录卡。", state: "busy", tone: "warn", dot: "pending" };
    case 3: return { word: "验证指纹", sub: "门锁正在读取指纹……", state: "busy", tone: "warn", dot: "pending" };
    case 4: return { word: "已开锁", sub: "门锁已开启，约 5 秒后自动回锁。", state: "unlocked", tone: "ok", dot: "1" };
    case 5: return { word: "已拒绝", sub: "本次验证失败，门锁约 2 秒后返回待机。", state: "denied", tone: "danger", dot: "0" };
    case 6: return { word: "录卡中", sub: "门锁已进入录卡模式，请在 30 秒内刷卡。", state: "busy", tone: "warn", dot: "pending" };
    case 7: return { word: "录指纹中", sub: "门锁已进入指纹录入模式，请按提示完成两次按压。", state: "busy", tone: "warn", dot: "pending" };
    case 8: return { word: "暂时锁定", sub: "连续验证失败后进入 60 秒锁定，期间正确凭证也会被拒绝。", state: "denied", tone: "danger", dot: "0" };
    default: return { word: "待机", sub: "等待认证（密码 / 刷卡 / 指纹）。", state: "idle", tone: "idle", dot: "1" };
  }
}

function renderCover() {
  const gw = gatewayLabel();
  const dv = deviceLabel();
  const au = authLabel();
  const dev = currentWord();

  els.hero.dataset.state = dev.state;
  els.coverWord.dataset.state = dev.state;
  els.coverWord.textContent = dev.word;
  els.coverSub.textContent = dev.sub;
  els.statePillText.textContent = dev.word;
  els.statePill.dataset.tone = dev.tone;
  els.statePillDot.dataset.on = dev.dot;

  els.factGateway.textContent = gw.text;
  els.ovGatewayDot.dataset.on = gw.dot;
  els.factOnline.textContent = dv.text;
  els.ovOnlineDot.dataset.on = dv.dot;
  els.factAuth.textContent = au.text;
  els.ovAuthDot.dataset.on = au.dot;

  els.topbarDot.dataset.on = dv.dot;
  els.topbarDeviceText.textContent =
    state.device.online && state.device.ready ? `${dv.text} · ${STATE_TEXT[state.device.state] ?? "状态未知"}` : dv.text;
  els.topbarGwDot.dataset.on = gw.dot;
  els.topbarGwText.textContent = gw.text;

  // 侧栏：设备状态 / 网关 / 会话
  const side = gatewayOpen() && state.authed
    ? state.device.online && state.device.ready
      ? { dot: dev.dot === "pending" ? "pending" : "1", text: STATE_TEXT[state.device.state] ?? "状态未知" }
      : state.device.online
        ? { dot: "pending", text: "设备握手中" }
        : { dot: "0", text: "设备离线" }
    : state.conn === "closed"
      ? { dot: "0", text: "网关已断开" }
      : state.authed
        ? { dot: "pending", text: "设备握手中" }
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
    else if (!state.device.ready && state.device.syncError === "CONFLICT") { show = true; text = "事件补传缺口（CONFLICT）：需人工核对后重新拉取事件"; }
    else if (!state.device.ready) { show = true; text = "设备握手中……"; }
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

  // 远程开锁说明（最终禁用状态由 syncActionControls 统一同步）
  let hint = "仅当设备在线、就绪且门锁处于待机状态时可远程开锁。";
  if (state.unlockPending) hint = "已发送开锁指令，正在等待门锁确认（不会自动重发）。";
  else if (state.authed && gatewayOpen() && state.device.online && state.device.ready) {
    const st = state.device.state;
    if (st === 1) hint = "门锁正在输入密码，暂不能远程开锁。";
    else if (st === 2) hint = "门锁正在等待刷卡，暂不能远程开锁。";
    else if (st === 3) hint = "门锁正在验证指纹，暂不能远程开锁。";
    else if (st === 4) hint = "门锁已是开锁状态，约 5 秒后自动回锁。";
    else if (st === 5) hint = "门锁刚拒绝了一次验证，约 2 秒后回到待机。";
    else if (st === 6) hint = "门锁处于录卡模式，暂不能远程开锁。";
    else if (st === 7) hint = "门锁处于指纹录入模式，暂不能远程开锁。";
    else if (st === 8) hint = "门锁处于失败锁定状态（60 秒），期间远程开锁会被拒绝。";
  } else if (state.reauth && gatewayOpen()) {
    hint = "会话待确认，暂不能远程开锁。";
  }
  els.unlockHint.textContent = hint;
  updateSessionDisplay();
}

function renderUnlockButton() {
  const btn = els.unlockBtn;
  if (state.unlockPending) {
    if (btn.dataset.idleLabel === undefined) {
      btn.innerHTML = `<span class="spinner" aria-hidden="true"></span><span class="btn__label">等待门锁确认…</span>`;
    }
    return;
  }
  if (btn.querySelector(".spinner")) {
    btn.innerHTML = `${icon("unlock")}<span class="btn__label">远程开锁</span>`;
  }
}

function userName(id) {
  if (id == null) return "";
  return state.users.find((x) => String(x.id) === String(id))?.name ?? "";
}

function userLabel(id) {
  const name = userName(id);
  return name ? `${id} · ${name}` : String(id);
}

function userOptions(selected) {
  const sel = String(selected ?? "");
  let html = `<option value="">选择用户</option>`;
  let found = !sel;
  for (const u of state.users) {
    if (String(u.id) === sel) found = true;
    html += `<option value="${escapeHtml(u.id)}" ${String(u.id) === sel ? "selected" : ""}>${escapeHtml(u.id + " · " + u.name)}</option>`;
  }
  if (!found) html += `<option value="${escapeHtml(sel)}" selected>用户 ${escapeHtml(sel)}</option>`;
  return html;
}

/** 重建表单用户下拉框；用户表未变化时不打断当前选择。 */
function syncUserSelect(sel, placeholder) {
  if (!sel) return;
  const sig = `${placeholder}|` + state.users.map((u) => `${u.id}:${u.name}`).join("|");
  if (sel.dataset.userSig === sig) return;
  const prev = sel.value;
  sel.dataset.userSig = sig;
  sel.innerHTML =
    `<option value="">${escapeHtml(placeholder)}</option>` +
    state.users.map((u) => `<option value="${escapeHtml(u.id)}">${escapeHtml(u.id + " · " + u.name)}</option>`).join("");
  if (Array.from(sel.options).some((o) => o.value === prev)) sel.value = prev;
}

/** 一条记录的可信度：ok / suspect（有值但不可信）/ unknown（未完成对时）。 */
function recordTrust(r) {
  if (!r.ts || r.timeStatus === "unknown" || r.timeTrusted === false) return "unknown";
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
  return `<div class="loading-state"><span class="spinner" aria-hidden="true"></span><span>${escapeHtml(text)}</span></div>`;
}

function emptyState(ico, title, text = "", action = "") {
  return `<div class="empty-state">
    <span class="empty-state__icon">${icon(ico)}</span>
    <span class="empty-state__title">${escapeHtml(title)}</span>
    ${text ? `<span class="empty-state__text">${escapeHtml(text)}</span>` : ""}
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
  els.statCardsHint.textContent = cards != null ? "来自设备 STAT 回报" : canOperate() ? "待获取" : "暂不可用";
  const fps = state.device.fps;
  els.factFps.textContent = fps == null ? "—" : String(fps);
  els.statFpsHint.textContent = fps != null ? "来自设备 STAT 回报" : canOperate() ? "待获取" : "暂不可用";
  els.factUsers.textContent = state.usersLoaded ? String(state.users.length) : "—";
  els.statUsersHint.textContent = state.usersLoaded ? "来自网关人员表" : canOperate() ? "待获取" : "暂不可用";

  // 最近一次开锁
  const lastOk = okRecs[0];
  if (!state.recordsLoaded) els.factLast.textContent = "待获取";
  else if (!lastOk) els.factLast.textContent = "暂无记录";
  else {
    const who = lastOk.user && lastOk.user !== "--" ? ` · ${userName(lastOk.user) || `用户 ${lastOk.user}`}` : lastOk.id ? ` · ${lastOk.id}` : "";
    els.factLast.textContent = `${METHOD_TEXT[lastOk.method] ?? "未知方式"}${who} · ${fmtDate(lastOk.ts)} ${fmtTime(lastOk.ts)}`;
  }

  if (!state.recordsLoaded) els.recentTimeline.innerHTML = loadingState("正在读取开锁记录…");
  else if (!state.records.length) els.recentTimeline.innerHTML = emptyState("history", "暂无开锁记录", "门锁上报通行事件后会实时出现在这里。");
  else els.recentTimeline.innerHTML = state.records.slice(0, 5).map(recordHtml).join("");

  renderTodayAttendance();
  renderOverviewAlerts();
}

function attendanceRowHtml(a) {
  const name = a.name ? escapeHtml(a.name) : `用户 ${escapeHtml(a.userId)}`;
  const inT = a.in ? fmtTime(a.in) : "—";
  const outT = a.out ? fmtTime(a.out) : "—";
  const dur = !a.in ? "缺勤" : !a.out ? "未签退" : `${a.minutes} 分钟`;
  return `<div class="row row--simple">
    <span class="row__index mono">#${escapeHtml(a.userId)}</span>
    <div class="row__main">
      <span class="row__title">${name}</span>
      <span class="row__meta">上班 ${inT} · 下班 ${outT}</span>
    </div>
    <span class="row__duration">${dur}</span>
  </div>`;
}

function renderTodayAttendance() {
  const date = state.attendanceDate || todayKey();
  els.todayAttDate.textContent = `${date}${date === todayKey() ? " · 今天" : ""}`;
  if (!state.attendanceLoaded) {
    els.todayAttendance.innerHTML = canOperate() ? loadingState("正在读取考勤…") : emptyState("calendar", "暂不可用", "设备在线并就绪后自动读取考勤。");
    return;
  }
  if (!state.attendance.length) {
    els.todayAttendance.innerHTML = emptyState("calendar", "当日暂无出勤记录", "已关联人员的成功开锁（时间可信）会计入考勤。");
    return;
  }
  els.todayAttendance.innerHTML = state.attendance.slice(0, 4).map(attendanceRowHtml).join("");
}

function liveIssues() {
  if (!inApp()) return [];
  const list = [];
  if (state.conn === "closed") {
    list.push({ tone: "danger", title: "网关连接已断开", desc: "正在自动重连；重连前无法读取状态或下发指令。", icon: "wifiOff" });
  } else if (state.conn !== "open") {
    list.push({ tone: "warn", title: "正在连接网关", desc: "连接完成前无法读取状态或下发指令。", icon: "wifi" });
  } else {
    if (!state.device.online) list.push({ tone: "danger", title: "设备离线", desc: "门锁未连接服务端，远程操作不可用。", icon: "wifiOff" });
    else {
      if (!state.device.ready && state.device.syncError === "CONFLICT") {
        list.push({ tone: "danger", title: "事件补传缺口（CONFLICT）", desc: "需人工核对后从 0 重新拉取事件，当前不就绪。", icon: "alert" });
      } else if (!state.device.ready) {
        list.push({ tone: "warn", title: "设备尚未就绪", desc: "正在握手 / 同步事件 / 校准状态。", icon: "loader" });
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
  const todayDenies = todayDenyRecords();
  const tone = issues.some((i) => i.tone === "danger") || todayDenies.length > 0 ? "danger" : issues.length ? "warn" : "ok";
  let html = `<div class="alert-summary__head">
      <span class="alert-summary__title">${icon(tone === "ok" ? "shield" : "bell")}异常告警摘要</span>
      <span class="tag tag--${tone === "danger" ? "danger" : tone === "warn" ? "warn" : "ok"}">${tone === "danger" ? "需关注" : tone === "warn" ? "提示" : "正常"}</span>
    </div>`;

  if (issues.length) {
    html += issues
      .slice(0, 3)
      .map((i) => `<div class="alert-row alert-row--${i.tone === "warn" ? "warn" : "danger"}">${icon(i.icon)}<div><span class="alert-row__title">${escapeHtml(i.title)}</span><br>${escapeHtml(i.desc)}</div></div>`)
      .join("");
  } else if (inApp() && state.authed && gatewayOpen()) {
    html += `<div class="alert-summary__ok">${icon("check")}当前无连接、设备或锁定告警</div>`;
  }

  if (!state.recordsLoaded) {
    html += `<p class="alert-summary__deny">验证失败记录：<strong>待获取</strong></p>`;
  } else {
    const lastDeny = denies[0];
    const lastLine = lastDeny
      ? `<br>最近一次：${escapeHtml(METHOD_TEXT[lastDeny.method] ?? "未知方式")} · ${recordTrust(lastDeny) === "ok" ? fmtDateTime(lastDeny.ts) : "时间待核"}`
      : "";
    html += `<p class="alert-summary__deny">今日验证失败 <strong>${todayDenies.length}</strong> 次 · 已加载记录中累计 <strong>${denies.length}</strong> 条${lastLine}</p>`;
  }
  html += `<button class="link-btn" data-goto="alerts" type="button">查看告警中心 ${icon("arrowRight")}</button>`;
  els.overviewAlerts.innerHTML = html;
}

/* ── 记录列表（时间线样式） ───────────────────────────────────────────── */
function recordHtml(r) {
  const method = METHOD_TEXT[r.method] ?? "未知方式";
  const tone = METHOD_TONE[r.method] ?? "tone-slate";
  const ico = METHOD_ICON[r.method] ?? "info";
  const ok = r.result === "ok";
  const trust = recordTrust(r);

  let who = "未关联人员";
  let muted = true;
  if (r.id) {
    if (r.method === "R") who = `卡片 ${r.id}`;
    else if (r.method === "F") who = `指纹页 #${r.id}`;
    else who = `凭据 ${r.id}`;
    muted = false;
  }
  if (r.user && r.user !== "--") {
    who = `${userName(r.user) || "用户"}（编号 ${r.user}）`;
    muted = false;
  }

  let flags = `<span class="tag tag--${ok ? "ok" : "danger"}">${ok ? "通行成功" : "验证拒绝"}</span>`;
  if (trust !== "ok") flags += `<span class="tag tag--warn">${trust === "suspect" ? "时间异常" : "时间待核"}</span>`;

  const timeMain = trust === "ok" ? fmtTime(r.ts) : trust === "suspect" ? fmtTime(r.ts) : "待核";
  const timeSub = trust === "ok" ? fmtDate(r.ts) : trust === "suspect" ? `${fmtDate(r.ts)} · 不可信` : "未完成对时";

  return `<article class="rec" data-result="${ok ? "ok" : "deny"}">
    <span class="rec__icon ${tone}">${icon(ico)}</span>
    <div class="rec__body">
      <div class="rec__top"><span class="rec__method">${escapeHtml(method)}</span>${flags}</div>
      <div class="rec__who${muted ? " rec__who--muted" : ""}">${escapeHtml(who)}</div>
      <div class="rec__meta">
        <span class="rec__chip">设备 ${escapeHtml(r.deviceId || "—")}</span>
        <span class="rec__chip">事件 #${escapeHtml(r.eventId ?? "—")}</span>
      </div>
    </div>
    <div class="rec__time${trust === "ok" ? "" : " rec__time--unknown"}">
      <span class="rec__time-main">${timeMain}</span>
      <span class="rec__date">${timeSub}</span>
    </div>
  </article>`;
}

function renderRecords() {
  // 回填筛选控件（不覆盖用户正在输入的值，仅当状态变化时同步）
  if (document.activeElement !== els.fMethod) els.fMethod.value = state.recordFilter.method;
  if (document.activeElement !== els.fResult) els.fResult.value = state.recordFilter.result;
  if (document.activeElement !== els.fUser) els.fUser.value = state.recordFilter.user;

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
      filtered ? `<button class="btn btn--soft btn--sm" type="button" id="records-empty-reset">清除筛选</button>` : "",
    );
    return;
  }
  els.recordsTimeline.innerHTML =
    (state.recordsLoading ? `<div class="loading-state"><span class="spinner" aria-hidden="true"></span><span>正在刷新记录…</span></div>` : "") +
    state.records.map(recordHtml).join("");
}

/* ── 告警中心 ──────────────────────────────────────────────────────────── */
function renderAlerts() {
  const issues = liveIssues();
  const denies = denyRecords();
  const todayDenies = todayDenyRecords();
  const lastDeny = denies[0];

  const card = (ico, tone, k, v, hint) => `<article class="card stat">
      <span class="stat__icon ${tone}">${icon(ico)}</span>
      <div class="stat__body">
        <span class="stat__k">${k}</span>
        <span class="stat__v${String(v).length > 3 ? " stat__v--text" : ""}">${escapeHtml(v)}</span>
        <span class="stat__hint">${escapeHtml(hint)}</span>
      </div>
    </article>`;

  els.alertsSummary.innerHTML = [
    card("alert", "tone-danger", "今日验证失败", state.recordsLoaded ? `${todayDenies.length} 次` : "—", state.recordsLoaded ? "时间可信的拒绝事件" : "待获取"),
    card("history", "tone-amber", "已加载拒绝事件", state.recordsLoaded ? `${denies.length} 条` : "—", state.recordsLoaded ? `来自最近 ${state.records.length} 条记录` : "待获取"),
    card(
      "clock",
      "tone-brand",
      "最近一次拒绝",
      !state.recordsLoaded ? "—" : lastDeny ? (recordTrust(lastDeny) === "ok" ? fmtTime(lastDeny.ts) : "时间待核") : "暂无",
      !state.recordsLoaded ? "待获取" : lastDeny ? METHOD_TEXT[lastDeny.method] ?? "未知方式" : "记录中没有拒绝事件",
    ),
  ].join("");

  els.alertsLive.innerHTML = issues.length
    ? issues
        .map(
          (i) => `<div class="live-alert live-alert--${i.tone}">
            <span class="live-alert__icon">${icon(i.icon)}</span>
            <div class="live-alert__body">
              <span class="live-alert__title">${escapeHtml(i.title)}</span>
              <span class="live-alert__desc">${escapeHtml(i.desc)}</span>
            </div>
          </div>`,
        )
        .join("")
    : `<div class="alert-ok">${icon("shield")}当前系统运行正常，无实时告警</div>`;

  els.alertsDenyCount.textContent = state.recordsLoaded ? `${denies.length} 条` : "—";
  if (!state.recordsLoaded) els.alertsDenyList.innerHTML = loadingState("正在读取开锁记录…");
  else if (!denies.length) els.alertsDenyList.innerHTML = emptyState("shield", "没有验证失败事件", "最近加载的开锁记录中没有拒绝事件。");
  else els.alertsDenyList.innerHTML = denies.map(recordHtml).join("");
}

/* ── 状态对照（设置页折叠区） ─────────────────────────────────────────── */
function renderStateReference() {
  els.stateList.innerHTML = Object.entries(STATE_TEXT)
    .map(([n, text]) => {
      const active = Number(n) === state.device.state && canOperate();
      return `<div class="row row--simple">
        <span class="row__index mono">${n}</span>
        <div class="row__main">
          <span class="row__title mono">${STATE_CODES[n]}</span>
          <span class="row__meta">${text}</span>
        </div>
        ${active ? '<span class="tag tag--info">当前</span>' : '<span></span>'}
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
    if (el) el.disabled = disabled;
  };
  const cardWaiting = state.device.state === 6 || state.enroll?.kind === "card";
  const fpWaiting = state.device.state === 7 || state.enroll?.kind === "fp";

  set(els.unlockBtn, !(w && state.device.state === 0) || state.unlockPending);
  set(els.statBtn, !gatewayOpen());
  set(els.statBtn2, !gatewayOpen());

  // 卡片 / 指纹
  set(els.cardAdd, !w || cardWaiting);
  set(els.cardClear, !w);
  set(els.inpCardUser, !w || cardWaiting);
  set(els.fpAdd, !w || fpWaiting);
  set(els.fpClear, !w);

  // 密码 / 防窥
  set(els.formSetpw.querySelector('button[type="submit"]'), !w);
  set(els.inpSetpw, !w);
  set(els.inpSetpwUser, !w);
  set(els.formSetapw.querySelector('button[type="submit"]'), !w);
  set(els.inpSetapw, !w);
  set(els.peekOn, !w || state.peek === null);
  set(els.peekOff, !w || state.peek === null);

  // 用户与考勤
  set(els.formUser.querySelector('button[type="submit"]'), !w);
  set(els.inpUserName, !w);
  set(els.userListBtn, !w);
  set(els.attLoad, !w);
  set(els.inpAttDate, !w);
  set(els.attExport, !state.attendance.length);

  // 临时密码
  set(els.formTemp.querySelector('button[type="submit"]'), !w);
  set(els.inpTempPw, !w);
  set(els.inpTempExp, !w);
  set(els.inpTempUses, !w);
  set(els.tempRandomBtn, !w);
  for (const chip of $$("#temp-exp-quick .chip")) set(chip, !w);
  set(els.tempListBtn, !w);
  set(els.tempClear, !w);

  // 记录筛选（只读查询，同样依赖有效会话与设备）
  set(els.formRecords.querySelector('button[type="submit"]'), !w);
  set(els.fReset, !w);
  set(els.fMethod, !w);
  set(els.fResult, !w);
  set(els.fUser, !w);

  // 动态列表里的按钮
  for (const sel of $$("[data-card-bind-sel], [data-fp-bind-sel]", document)) set(sel, !w);
  for (const btn of $$("[data-card-bind], [data-card-del], [data-fp-bind], [data-fp-del], [data-user-read], [data-user-detail], [data-temp-del]", document)) {
    set(btn, !w);
  }
  // 录入等待期间禁用确认类操作（避免重复下发）
  if (state.enroll) {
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
  const sel = els.inpSetpwUser;
  syncUserSelect(sel, "不关联用户");
  const usersKey = state.users.map((u) => u.id).join("|");
  if (pwSelectUsersKey !== usersKey) {
    pwSelectUsersKey = usersKey;
    pwSelectSyncedTo = undefined;
  }
  if (pwSelectSyncedTo !== state.passwordUser) {
    sel.value = state.passwordUser ?? "";
    pwSelectSyncedTo = state.passwordUser;
  }
  els.pwBindingDot.dataset.on = !state.passwordLoaded ? "pending" : state.passwordErr ? "0" : state.passwordUser ? "1" : "off";
  els.pwBindNote.textContent = !state.passwordLoaded
    ? "正在读取密码绑定…"
    : state.passwordErr
      ? `无法读取密码绑定：${state.passwordErr}`
      : state.passwordUser
        ? `当前关联用户：${userLabel(state.passwordUser)}（密码开锁计入该用户考勤）`
        : "当前未关联用户（密码开锁不计入个人考勤）";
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
  if (state.enroll?.kind !== kind) return "30";
  return String(Math.max(0, Math.ceil((state.enroll.until - Date.now()) / 1000)));
}

function updateEnrollUi() {
  const cardWaiting = state.device.state === 6 || state.enroll?.kind === "card";
  const fpWaiting = state.device.state === 7 || state.enroll?.kind === "fp";
  els.cardEnroll.hidden = !cardWaiting;
  els.fpEnroll.hidden = !fpWaiting;
  if (cardWaiting) els.cardEnrollCount.textContent = enrollSeconds("card");
  if (fpWaiting) els.fpEnrollCount.textContent = enrollSeconds("fp");
}

function renderCards() {
  updateEnrollUi();
  syncUserSelect(els.inpCardUser, "不关联人员（可稍后绑定）");
  const count = state.cards ? state.cards.length : state.device.cards;
  els.cardsCount.textContent = count == null ? "—" : `${count} 张`;
  if (state.cards == null) {
    if (state.cardsErr) {
      els.cardsList.innerHTML = emptyState("card", "无法读取卡片列表", state.cardsErr, `<button class="btn btn--soft btn--sm" type="button" data-retry="cards">重试</button>`);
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
      return `<div class="row">
        <span class="row__index mono">${String(c.idx + 1).padStart(2, "0")}</span>
        <span class="row__icon tone-brand">${icon("card")}</span>
        <div class="row__main">
          <span class="row__title row__title--mono">${escapeHtml(c.uid)}${label ? `<span class="tag tag--neutral">${escapeHtml(label)}</span>` : ""}</span>
          <span class="row__meta"><span class="tag tag--${bound ? "ok" : "neutral"}">${bound ? `已绑定 ${escapeHtml(userLabel(c.user))}` : "未绑定人员"}</span></span>
        </div>
        <div class="row__actions">
          <select class="input input--sm" data-card-bind-sel="${c.idx}" aria-label="第 ${c.idx + 1} 张卡绑定人员">${userOptions(c.user)}</select>
          <button class="btn btn--sm btn--soft" data-card-bind="${c.idx}" data-uid="${escapeHtml(c.uid)}" type="button">绑定</button>
          <button class="btn btn--sm btn--danger-ghost" data-card-del="${c.idx}" data-uid="${escapeHtml(c.uid)}" type="button">删除</button>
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
      els.fpsList.innerHTML = emptyState("fingerprint", "无法读取指纹列表", state.fpsErr, `<button class="btn btn--soft btn--sm" type="button" data-retry="fps">重试</button>`);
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
      return `<div class="row">
        <span class="row__index mono">${escapeHtml(String(f.page).padStart(2, "0"))}</span>
        <span class="row__icon tone-violet">${icon("fingerprint")}</span>
        <div class="row__main">
          <span class="row__title">指纹页 #${escapeHtml(f.page)}${label ? `<span class="tag tag--neutral">${escapeHtml(label)}</span>` : ""}</span>
          <span class="row__meta"><span class="tag tag--${bound ? "ok" : "neutral"}">${bound ? `已绑定 ${escapeHtml(userLabel(f.user))}` : "未绑定人员"}</span></span>
        </div>
        <div class="row__actions">
          <select class="input input--sm" data-fp-bind-sel="${escapeHtml(f.page)}" aria-label="pageID ${escapeHtml(f.page)} 绑定人员">${userOptions(f.user)}</select>
          <button class="btn btn--sm btn--soft" data-fp-bind="${escapeHtml(f.page)}" type="button">绑定</button>
          <button class="btn btn--sm btn--danger-ghost" data-fp-del="${escapeHtml(f.page)}" type="button">删除</button>
        </div>
      </div>`;
    })
    .join("");
}

/* ── 人员管理 ──────────────────────────────────────────────────────────── */
function boundCredentials(uid) {
  const list = [];
  if (String(state.passwordUser) === String(uid)) list.push({ icon: "key", title: "用户密码", meta: "PWINFO 关联中，密码开锁计入本人考勤" });
  for (const c of state.cards ?? []) {
    if (String(c.user) === String(uid)) list.push({ icon: "card", title: `RFID 卡片 ${c.uid}`, meta: state.labels.cards?.[c.uid] || "已绑定" });
  }
  for (const f of state.fps ?? []) {
    if (String(f.user) === String(uid)) list.push({ icon: "fingerprint", title: `指纹 pageID ${f.page}`, meta: state.labels.fps?.[String(f.page)] || "已绑定" });
  }
  return list;
}

function renderUsers() {
  const q = state.userSearch.trim().toLowerCase();
  const all = state.users;
  const filtered = q
    ? all.filter((u) => {
        const label = state.labels.users?.[String(u.id)] || "";
        return `${u.id} ${u.name} ${label}`.toLowerCase().includes(q);
      })
    : all;
  els.usersCount.textContent = state.usersLoaded ? `${all.length} 人` : "—";

  if (!state.usersLoaded) {
    els.usersList.innerHTML = loadingState(canOperate() ? "正在读取人员列表…" : "等待设备就绪后读取人员…");
    return;
  }
  if (!all.length) {
    els.usersList.innerHTML = emptyState("users", "还没有人员", "在上方输入姓名并点击“添加人员”，即可把卡片、指纹与用户密码绑定到人，考勤才会按人统计。");
    return;
  }
  if (!filtered.length) {
    els.usersList.innerHTML = emptyState("search", "没有匹配的人员", "试试其他姓名、编号或备注关键词。");
    return;
  }
  els.usersList.innerHTML = filtered
    .map((u) => {
      const creds = boundCredentials(u.id);
      const label = state.labels.users?.[String(u.id)];
      const initial = escapeHtml(Array.from(String(u.name ?? ""))[0] ?? "?");
      const created = u.createdAt ? fmtDate(u.createdAt) : "—";
      const chips = creds.length
        ? creds.map((c) => `<span class="cred-chip">${icon(c.icon)}${escapeHtml(c.title)}</span>`).join("")
        : `<span class="cred-chip cred-chip--empty">暂无绑定凭据</span>`;
      return `<article class="person-card" data-user-card="${escapeHtml(u.id)}">
        <div class="person-card__head">
          <span class="avatar" aria-hidden="true">${initial}</span>
          <div class="person-card__id">
            <span class="person-card__name">${escapeHtml(u.name)}</span>
            <span class="person-card__meta">编号 ${escapeHtml(u.id)} · 添加于 ${escapeHtml(created)}${label ? ` · 备注 ${escapeHtml(label)}` : ""}</span>
          </div>
          <span class="tag tag--${creds.length ? "ok" : "neutral"}">${creds.length ? `已绑定 ${creds.length} 项` : "未绑定凭据"}</span>
        </div>
        <div class="person-card__creds">${chips}</div>
        <div class="person-card__actions">
          <button class="btn btn--sm btn--soft" data-user-detail="${escapeHtml(u.id)}" type="button">详情</button>
          <button class="btn btn--sm btn--ghost" data-user-read="${escapeHtml(u.id)}" type="button">核对姓名</button>
          <button class="btn btn--sm btn--danger-ghost" data-user-del="${escapeHtml(u.id)}" type="button">删除</button>
        </div>
      </article>`;
    })
    .join("");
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

function openUserDetail(id) {
  const u = state.users.find((x) => String(x.id) === String(id));
  if (!u) {
    toast("该人员已不存在，请刷新列表", "err");
    return;
  }
  const creds = boundCredentials(id);
  const label = state.labels.users?.[String(id)] || "";
  const recs = state.records.filter((r) => String(r.user) === String(id)).slice(0, 5);
  const credHtml = creds.length
    ? creds
        .map(
          (c) => `<div class="detail-cred">${icon(c.icon)}<div><div class="detail-cred__main">${escapeHtml(c.title)}</div><div class="row__meta">${escapeHtml(c.meta)}</div></div></div>`,
        )
        .join("")
    : emptyState("shield", "尚未绑定任何凭据", "可在卡片、指纹或密码管理中关联该人员。");
  const recHtml = recs.length
    ? recs
        .map((r) => {
          const trust = recordTrust(r);
          const timeText = trust === "ok" ? fmtDateTime(r.ts) : trust === "suspect" ? `${fmtDateTime(r.ts)} · 不可信` : "时间待核";
          return `<div class="detail-record"><span class="detail-record__main">${escapeHtml(METHOD_TEXT[r.method] ?? "未知方式")} · ${r.result === "ok" ? "通行成功" : "验证拒绝"}</span><time>${timeText}</time></div>`;
        })
        .join("")
    : `<p class="field__hint">暂无该人员的通行记录（仅基于已加载的最近记录）。</p>`;
  const initial = escapeHtml(Array.from(String(u.name ?? ""))[0] ?? "?");

  openModal({
    title: "人员详情",
    wide: true,
    body: `<div class="detail-head">
        <span class="avatar avatar--lg" aria-hidden="true">${initial}</span>
        <div class="detail-head__id">
          <div class="detail-name">${escapeHtml(u.name)}</div>
          <div class="detail-sub">编号 ${escapeHtml(u.id)} · 添加于 ${escapeHtml(u.createdAt ? fmtDateTime(u.createdAt) : "—")}</div>
        </div>
        <span class="tag tag--${creds.length ? "ok" : "neutral"}">${creds.length ? `已绑定 ${creds.length} 项凭据` : "未绑定凭据"}</span>
      </div>
      <section class="detail-section">
        <h4 class="detail-section__title">基本信息</h4>
        <dl class="kv-list">
          <div class="kv-row"><dt>姓名</dt><dd>${escapeHtml(u.name)}</dd></div>
          <div class="kv-row"><dt>姓名来源</dt><dd>由门锁登记，协议不支持改名</dd></div>
          <div class="kv-row"><dt>设备侧核对</dt><dd class="kv-mono"><span id="detail-verify">尚未核对</span> <button class="btn btn--sm btn--ghost" type="button" id="detail-verify-btn">读取</button></dd></div>
        </dl>
      </section>
      <section class="detail-section">
        <h4 class="detail-section__title">备注 <span class="field__hint">仅保存在网关，用于列表识别</span></h4>
        <form class="inline-form" id="detail-label-form" novalidate>
          <label class="field field--grow"><span class="sr-only">备注</span><input class="input input--sm" id="detail-label-input" maxlength="24" placeholder="添加备注（最多 24 字）" value="${escapeHtml(label)}" autocomplete="off" /></label>
          <button class="btn btn--sm btn--soft" type="submit">保存备注</button>
        </form>
      </section>
      <section class="detail-section">
        <h4 class="detail-section__title">凭据绑定 <span class="count-badge">${creds.length}</span></h4>
        ${credHtml}
        <div class="detail-links">
          <button class="btn btn--ghost" type="button" data-goto-close="cards">去卡片管理绑定</button>
          <button class="btn btn--ghost" type="button" data-goto-close="finger">去指纹管理绑定</button>
          <button class="btn btn--ghost" type="button" data-goto-close="password">去密码管理关联</button>
        </div>
      </section>
      <section class="detail-section">
        <h4 class="detail-section__title">最近通行记录</h4>
        <div class="detail-records">${recHtml}</div>
      </section>`,
    foot: `<button class="btn btn--danger-ghost" type="button" id="detail-del">删除人员</button><button class="btn btn--ghost" type="button" data-modal-close>关闭</button>`,
    onOpen(box) {
      const form = box.querySelector("#detail-label-form");
      const input = box.querySelector("#detail-label-input");
      form?.addEventListener("submit", async (ev) => {
        ev.preventDefault();
        if (denyIfOffline()) return;
        const value = input.value.trim();
        if (value.length > 24) {
          setFieldError(input, "备注最多 24 个字符");
          return;
        }
        setFieldError(input, "");
        const btn = form.querySelector('button[type="submit"]');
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
      box.querySelector("#detail-verify-btn")?.addEventListener("click", async () => {
        if (denyIfOffline()) return;
        const epoch = sessionEpoch;
        const btn = box.querySelector("#detail-verify-btn");
        setBusy(btn, true, "读取中…");
        const res = await link.cmd("USER", [String(id)]);
        if (epoch !== sessionEpoch) return;
        setBusy(btn, false);
        const out = box.querySelector("#detail-verify");
        if (out) out.textContent = res.ok ? res.args[0] : errText(res);
      });
      box.querySelectorAll("[data-goto-close]").forEach((b) => {
        b.addEventListener("click", () => {
          const go = b.dataset.gotoClose;
          closeModal();
          goChapter(go, { source: "toc" });
        });
      });
      box.querySelector("#detail-del")?.addEventListener("click", () => {
        closeModal();
        deleteUser(id);
      });
    },
  });
}

async function deleteUser(id) {
  if (denyIfOffline()) return;
  const u = state.users.find((x) => String(x.id) === String(id));
  const ok = await confirmModal({
    title: "确认删除人员？",
    tone: "danger",
    confirmText: "删除人员",
    message: `将删除 <strong>${escapeHtml(u?.name ?? "")}（编号 ${escapeHtml(id)}）</strong>。其名下卡片、指纹与用户密码会自动解绑，凭据本体保留。`,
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
  const earliest = present.reduce((min, a) => (a.in && a.in < min ? a.in : min), Infinity);
  els.attCaption.textContent = state.attendanceLoaded ? `${date} · 共 ${items.length} 人` : `${date} · 读取中…`;

  els.attSummary.innerHTML = state.attendanceLoaded
    ? [
        ["calendar", "tone-brand", "出勤人数", `${present.length} 人`, date],
        ["check", "tone-teal", "已完成签退", `${done.length} 人`, "同时有上班与下班通行"],
        ["clock", "tone-amber", "最早到岗", present.length ? fmtTime(earliest) : "—", "当日首次成功通行"],
      ]
        .map(
          ([ico, tone, k, v, hint]) => `<article class="card stat">
            <span class="stat__icon ${tone}">${icon(ico)}</span>
            <div class="stat__body"><span class="stat__k">${k}</span><span class="stat__v stat__v--text">${escapeHtml(v)}</span><span class="stat__hint">${escapeHtml(hint)}</span></div>
          </article>`,
        )
        .join("")
    : ["出勤人数", "已完成签退", "最早到岗"]
        .map(
          (k) => `<article class="card stat">
            <div class="stat__body"><span class="stat__k">${k}</span><span class="stat__v">—</span><span class="stat__hint">待获取</span></div>
          </article>`,
        )
        .join("");

  if (!state.attendanceLoaded) {
    els.attendanceList.innerHTML = canOperate() ? loadingState("正在读取考勤数据…") : emptyState("calendar", "暂不可用", "设备在线并就绪后自动读取考勤。");
  } else if (!items.length) {
    els.attendanceList.innerHTML = emptyState("calendar", "该日暂无出勤记录", "只有时间可信、且关联了人员的成功开锁才会计入考勤。");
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

  if (state.tempResult) {
    const t = state.tempResult;
    const left = Math.max(0, Math.ceil((t.expireAt - Date.now()) / 60000));
    els.tempResult.hidden = false;
    els.tempResult.innerHTML = `<div class="temp-result__head">
        <span class="temp-result__label">临时密码已生成 · 仅本次显示</span>
        <button class="btn btn--sm btn--ghost" type="button" data-temp-result-close>我已记录</button>
      </div>
      <div class="temp-result__pin">${escapeHtml(t.pin)}</div>
      <div class="temp-result__meta">有效期至 ${escapeHtml(fmtDateTime(t.expireAt))}（约 ${left} 分钟）· 可用次数 ${t.maxUses === 0 ? "不限" : `${t.maxUses} 次`}。离开、刷新或关闭后无法再次查看，请立即交给访客。</div>`;
  } else {
    els.tempResult.hidden = true;
    els.tempResult.innerHTML = "";
  }

  if (!state.tempsLoaded) {
    els.tempList.innerHTML = loadingState(canOperate() ? "正在读取临时密码列表…" : "等待设备就绪后读取列表…");
    return;
  }
  if (!state.temps.length) {
    els.tempList.innerHTML = emptyState("ticket", "没有有效临时密码", "在左侧生成后会出现在这里；列表只显示引用与余量，不回显密码。");
    return;
  }
  els.tempList.innerHTML = state.temps
    .map((t) => {
      const left = Math.max(0, t.expire - Date.now());
      const expired = left <= 0;
      const usedUp = t.maxUses > 0 && t.left <= 0;
      const stateTag = expired
        ? `<span class="tag tag--warn">已过期</span>`
        : usedUp
          ? `<span class="tag tag--warn">次数用尽</span>`
          : `<span class="tag tag--ok">有效</span>`;
      return `<div class="row row--simple">
        <span class="row__index mono">${t.idx}</span>
        <div class="row__main">
          <span class="row__title mono">${escapeHtml(t.ref)} ${stateTag}</span>
          <span class="row__meta">${expired ? "已过期" : `剩余约 ${Math.ceil(left / 60000)} 分钟`} · 至 ${escapeHtml(fmtDateTime(t.expire))} · 次数 ${t.maxUses === 0 ? "不限" : `${t.left}/${t.maxUses}`}</span>
        </div>
        <div class="row__actions"><button class="btn btn--sm btn--danger-ghost" data-temp-del="${escapeHtml(t.ref)}" type="button">删除</button></div>
      </div>`;
    })
    .join("");
}

/* ── 系统设置与日志 ───────────────────────────────────────────────────── */
function renderSettings() {
  const sync = state.conn !== "open" ? "网关未连接" : !state.device.online ? "设备离线" : state.device.ready ? "已同步" : state.device.syncError === "CONFLICT" ? "补传缺口（CONFLICT）" : "同步中";
  const left = sessionLeftSeconds();
  const info = [
    ["设备型号", "GEC-M4（联网电子锁）", false],
    ["固件版本", state.device.fw || "待获取", true],
    ["通信协议", state.serverInfo.version ? `v${state.serverInfo.version}` : "v6.0（待握手确认）", true],
    ["当前设备状态", deviceLabel().text + (state.device.online && state.device.ready ? ` · ${STATE_TEXT[state.device.state] ?? "未知"}` : ""), false],
    ["事件同步", sync, false],
    ["最后上报", state.device.lastSeen ? `${fmtDateTime(state.device.lastSeen)}（${relTime(state.device.lastSeen)}）` : "待获取", true],
    ["管理台地址", location.host || "—", true],
    ["会话状态", state.authed && gatewayOpen() ? `认证已确认${left != null ? ` · 剩余 ${left} 秒` : ""}` : state.reauth ? "等待重连确认" : "未认证", false],
  ];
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
  if (!canOperate() || state.device.state !== 0) {
    syncActionControls();
    return;
  }
  const ok = await confirmModal({
    title: "确认远程开锁？",
    confirmText: "确认开锁",
    message: "将向当前门锁发送远程开锁指令，门锁开启后约 5 秒自动回锁。请确认现场安全并避免误触。",
  });
  if (!ok) return;
  if (!canOperate() || state.device.state !== 0 || state.unlockPending) {
    if (canOperate() && state.device.state !== 0) toast("门锁状态已变化，远程开锁已取消", "err");
    syncActionControls();
    return;
  }
  const epoch = sessionEpoch;
  state.unlockPending = true;
  render();
  const res = await link.cmd("UNLOCK");
  if (epoch !== sessionEpoch) return;
  if (!res.ok) {
    state.unlockPending = false;
    toast(res.unknown ? "开锁结果未知，请刷新状态（不会自动重发）" : errText(res), "err");
    render();
    return;
  }
  // 应答只表示“已受理”；实际开锁以 UNLOCK 事件 / 设备状态 4 为准，绝不伪造成功
  toast("远程开锁请求已受理，等待门锁确认…", "info");
  clearTimeout(unlockTimer);
  unlockTimer = setTimeout(() => {
    if (epoch !== sessionEpoch || !state.unlockPending) return;
    state.unlockPending = false;
    toast("未收到门锁开锁确认，请刷新状态或核对记录（不会自动重发）", "err");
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
    title: "确认删除卡片？",
    tone: "danger",
    confirmText: "删除卡片",
    message: `将删除第 ${idx + 1} 张卡片 <strong class="mono">${escapeHtml(uid)}</strong>。删除后该卡立即无法开锁，并解除人员绑定，不可恢复。`,
  });
  if (!ok) return;
  if (denyIfOffline()) return;
  const epoch = sessionEpoch;
  setBusy(btn, true, "删除中…");
  const res = await link.cmd("CARDDEL", [uid]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? `已删除卡片 ${uid}` : errText(res), res.ok ? "ok" : "err");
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
    title: "确认删除指纹？",
    tone: "danger",
    confirmText: "删除指纹",
    message: `将删除指纹页 <strong class="mono">#${escapeHtml(page)}</strong>。删除后该指纹立即失效，并解除人员绑定，不可恢复。`,
  });
  if (!ok) return;
  if (denyIfOffline()) return;
  const epoch = sessionEpoch;
  setBusy(btn, true, "删除中…");
  const res = await link.cmd("FPDEL", [page]);
  if (epoch !== sessionEpoch) return;
  toast(res.ok ? `已删除指纹页 #${page}` : errText(res), res.ok ? "ok" : "err");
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
  els.bottomNav.addEventListener("click", (ev) => {
    if (ev.target.closest("#more-btn")) {
      openMoreMenu();
      return;
    }
    const btn = ev.target.closest(".bottom-nav__item[data-goto]");
    if (btn) goChapter(btn.dataset.goto, { source: "bottom" });
  });
  document.addEventListener("click", (ev) => {
    const target = ev.target.closest("[data-goto]");
    if (!target) return;
    if (target.closest("#toc, #bottom-nav, .modal, .more-item")) return;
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
    const id = location.hash.replace("#", "");
    if (!CHAPTERS.some((c) => c.id === id) || id === state.chapter) return;
    state.chapter = id;
    window.scrollTo({ top: 0 });
    render();
    focusChapterHeading(id);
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

  // 密码
  els.formSetpw.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    clearFormErrors(els.formSetpw);
    const epoch = sessionEpoch;
    const pin = els.inpSetpw.value.trim();
    const user = els.inpSetpwUser.value;
    if (!/^\d{6}$/.test(pin)) {
      setFieldError(els.inpSetpw, "用户密码需为 6 位数字");
      els.inpSetpw.focus();
      return;
    }
    const btn = els.formSetpw.querySelector('button[type="submit"]');
    setBusy(btn, true, "保存中…");
    const res = await link.cmd("SETPW", user ? [pin, user] : [pin]);
    if (epoch !== sessionEpoch) return;
    setBusy(btn, false);
    toast(res.ok ? (user ? `用户密码已更新并关联 ${userLabel(user)}` : "用户密码已更新（未关联人员）") : errText(res), res.ok ? "ok" : "err");
    if (res.ok) {
      els.inpSetpw.value = "";
      await refreshPassword();
      if (epoch !== sessionEpoch) return;
      pwSelectSyncedTo = undefined;
    }
    render();
  });

  els.formSetapw.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    clearFormErrors(els.formSetapw);
    setFormMsg(els.setapwMsg, "");
    const pwd = els.inpSetapw.value;
    if (!adminPassword(pwd)) {
      setFieldError(els.inpSetapw, "管理员口令需为 15～64 个字符");
      els.inpSetapw.focus();
      return;
    }
    const epoch = sessionEpoch;
    const btn = els.formSetapw.querySelector('button[type="submit"]');
    setBusy(btn, true, "更新中…");
    const res = await link.cmd("SETAPW", [pwd]);
    if (epoch !== sessionEpoch) return;
    setBusy(btn, false);
    els.inpSetapw.value = "";
    resetReveal(els.inpSetapw, els.setapwReveal, false);
    if (res.ok) {
      dropAuth("管理员口令已更新，请用新口令重新登录");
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
      toast("门锁已受理；请在传感器上连续按压同一枚手指两次（30 秒内有效）", "ok");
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
    clearFormErrors(els.formUser);
    const name = els.inpUserName.value.trim();
    if (!/^[\p{L}\p{N} _.-]{1,24}$/u.test(name)) {
      setFieldError(els.inpUserName, "请输入 1～24 个字符，可用文字、数字、空格、下划线、点和连字符");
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

  els.usersList.addEventListener("click", async (ev) => {
    const detail = ev.target.closest("[data-user-detail]");
    if (detail) {
      openUserDetail(detail.dataset.userDetail);
      return;
    }
    const read = ev.target.closest("[data-user-read]");
    if (read) {
      if (denyIfOffline()) return;
      const epoch = sessionEpoch;
      const id = read.dataset.userRead;
      setBusy(read, true, "核对…");
      const res = await link.cmd("USER", [id]);
      if (epoch !== sessionEpoch) return;
      setBusy(read, false);
      toast(res.ok ? `门锁回报 ${id} → ${res.args[0]}` : errText(res), res.ok ? "ok" : "err");
      return;
    }
    const del = ev.target.closest("[data-user-del]");
    if (del) await deleteUser(del.dataset.userDel);
  });

  els.userSearch.addEventListener("input", () => {
    state.userSearch = els.userSearch.value;
    renderUsers();
    syncActionControls();
  });

  // 考勤
  els.inpAttDate.addEventListener("change", () => {
    state.attendanceDate = els.inpAttDate.value || todayKey();
    loadAttendance(state.attendanceDate);
  });
  els.attLoad.addEventListener("click", () => {
    if (els.inpAttDate.value) state.attendanceDate = els.inpAttDate.value;
    loadAttendance(state.attendanceDate);
  });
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
    const chip = ev.target.closest(".chip[data-hours]");
    if (!chip) return;
    const hours = Number(chip.dataset.hours);
    els.inpTempExp.value = toLocalInput(new Date(Date.now() + hours * 3600_000));
    for (const c of $$(".chip", els.tempExpQuick)) c.setAttribute("aria-pressed", String(c === chip));
    setFieldError(els.inpTempExp, "");
  });
  els.inpTempExp.addEventListener("input", () => {
    for (const c of $$(".chip", els.tempExpQuick)) c.setAttribute("aria-pressed", "false");
  });
  els.inpTempPw.addEventListener("input", () => setFieldError(els.inpTempPw, ""));
  els.inpTempUses.addEventListener("input", () => setFieldError(els.inpTempUses, ""));

  els.formTemp.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    clearFormErrors(els.formTemp);
    setFormMsg($("#temp-form-msg"), "");
    const epoch = sessionEpoch;
    const usedRandom = !els.inpTempPw.value.trim();
    let pw = els.inpTempPw.value.trim();
    if (!pw) pw = randomPin();
    if (!/^\d{6}$/.test(pw)) {
      setFieldError(els.inpTempPw, "临时密码需为 6 位数字（留空将随机生成）");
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
    const btn = els.formTemp.querySelector('button[type="submit"]');
    setBusy(btn, true, "生成中…");
    const res = await link.cmd("TEMPPW", ["ADD", pw, String(expire), usesText]);
    if (epoch !== sessionEpoch) return;
    setBusy(btn, false);
    if (res.ok) {
      // 只在创建成功时回显一次 PIN，列表与后续读取只显示 ref
      state.tempResult = { pin: pw, expireAt: expire * 1000, maxUses: Number(usesText) };
      els.inpTempPw.value = "";
      for (const c of $$(".chip", els.tempExpQuick)) c.setAttribute("aria-pressed", "false");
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
    toast(res.ok ? "临时密码已删除" : errText(res), res.ok ? "ok" : "err");
    await refreshTemps();
    if (epoch !== sessionEpoch) return;
    render();
  });

  els.tempResult.addEventListener("click", (ev) => {
    if (ev.target.closest("[data-temp-result-close]")) {
      state.tempResult = null;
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
    toast(res.ok ? "全部临时密码已清空" : errText(res), res.ok ? "ok" : "err");
    await refreshTemps();
    if (epoch !== sessionEpoch) return;
    render();
  });
}

/* ── CSV 导出（本地已加载的考勤数据） ──────────────────────────────────── */
function exportCsv() {
  if (!state.attendance.length) {
    toast("当前没有可导出的考勤数据", "err");
    return;
  }
  const head = ["日期", "用户ID", "姓名", "上班", "下班", "工时(分钟)"];
  const rows = state.attendance.map((a) => [
    state.attendanceDate,
    a.userId,
    a.name,
    a.in ? fmtTime(a.in) : "",
    a.out ? fmtTime(a.out) : "",
    a.minutes ?? "",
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
      // 远程开锁确认：门锁上报“已开锁（4）”即真实成功
      if (state.unlockPending && state.device.online && state.device.ready && state.device.state === 4) {
        state.unlockPending = false;
        clearTimeout(unlockTimer);
        toast("门锁已开锁（远程）", "ok");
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
        state.unlockPending = false;
        clearTimeout(unlockTimer);
        toast("门锁已开锁（远程）", "ok");
      }
      render();
      return;
    }
    if (m.name === "UNLOCK") {
      const [method, a, b] = m.args ?? [];
      const hasId = method === "R" || method === "F";
      const id = hasId ? a : null;
      const user = hasId ? b : a;
      const bound = user && user !== "--" ? `用户 ${user}${userName(user) ? `（${userName(user)}）` : ""}` : "";
      const who = [id, bound].filter(Boolean).join(" · ");
      if (method === "U" && state.unlockPending) {
        state.unlockPending = false;
        clearTimeout(unlockTimer);
        toast(`门锁已开锁（远程）${who ? " · " + who : ""}`, "ok");
      } else {
        toast(`门锁开锁：${METHOD_TEXT[method] ?? method}${who ? " · " + who : ""}`, "ok");
      }
      return;
    }
    if (m.name === "DENY") {
      toast("门锁验证失败（拒绝）", "err");
      return;
    }
    if (m.name === "CARDADD") {
      const ok = m.args?.[0] === "OK";
      state.enroll = null;
      toast(`录卡${ok ? "成功：" + (m.args?.[1] ?? "") : "失败：" + (m.args?.[1] ?? "")}`, ok ? "ok" : "err");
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
      toast(`指纹录入${ok ? "成功：pageID " + (m.args?.[1] ?? "") : "失败：" + (m.args?.[1] ?? "")}`, ok ? "ok" : "err");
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

  link.on("attendance", (m) => {
    if (!state.authed || !gatewayOpen()) return;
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
    render();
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
    const now = new Date();
    els.clock.textContent = now.toTimeString().slice(0, 8);
    els.coverTime.textContent = now.toLocaleDateString("zh-CN", { year: "numeric", month: "2-digit", day: "2-digit", weekday: "short" });
    updateSessionDisplay();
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
  bindEvents();
  bindServerEvents();
  startClock();

  const hash = location.hash.replace("#", "");
  if (CHAPTERS.some((c) => c.id === hash)) state.chapter = hash;

  render();
  showGateHint();
  link.connect();
}

boot();



