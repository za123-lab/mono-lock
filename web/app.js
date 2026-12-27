import { adminPassword, lockPinValid, LOCK_PIN_DEFAULT_LEN } from "./contract.mjs";
// 上位机前端：状态 → 重渲染章节（02 §3.3），不逐节点手改 DOM。
// 数据来源只有 ws.js 一个出口；渲染函数按章节拆分，入口是 render()。

import { Link, bindReplies } from "./ws.js";
import { CHAPTERS, els, $, $$ } from "./ui.js";

/* ── 全局状态 ──────────────────────────────────────────────────────────── */
const state = {
  /** 浏览器 ↔ 网关（服务端）的 WebSocket 连接：connecting / open / closed */
  conn: "connecting",
  /** 设备状态（服务端推送的 state 消息） */
  device: { online: false, ready: false, synced: false, syncError: null, fw: null, state: 0, cards: null, fps: null },
  /** 当前连接上的会话已由服务端确认 */
  authed: false,
  /** 本地仍有未过期令牌，断开后等待重连重新确认会话 */
  reauth: false,
  loggingIn: false,
  chapter: "overview",
  records: [],
  recordFilter: { method: "", result: "", user: "" },
  attendanceDate: todayKey(),
  attendance: [],
  users: [],
  cards: null,
  f: null,
  fps: null,
  temps: [],
  labels: { cards: {}, fps: {}, users: {} },
  logs: [],
  logLevel: "info",
  stats: null,
  /** 防窥密码开关：null = 未知/读取中，true/false = 门锁回报的真实值 */
  peek: null,
  peekErr: "",
  fpsErr: "",
  /** 单一用户密码当前关联的用户（来自 PWINFO） */
  passwordUser: null,
  passwordErr: "",
  /** 正在用会话令牌恢复登录态 */
  resuming: false,
  /** 登录页提示文案（空则使用默认在线提示） */
  gateMsg: "",
};

let pwSelectUsersKey = null;
let pwSelectSyncedTo = undefined;
/** 会话代次：退出、断线或身份失效时递增，用于丢弃过期的异步回调。 */
let sessionEpoch = 0;
/** 提示条定时器，退出/失效时统一清除。 */
const toastTimers = new Set();

/** 网关连接是否在线。 */
const gatewayOpen = () => state.conn === "open";
/** 是否处于管理台界面（当前会话有效，或断线后等待重新确认）。 */
const inApp = () => state.authed || state.reauth;
/** 只有网关连通、会话已确认、设备在线且就绪时才允许任何管理/写操作。 */
const canOperate = () => gatewayOpen() && state.authed && state.device.online && state.device.ready;

/** 清空登录后才会拿到的敏感视图，避免会话失效后旧数据残留。 */
function clearSensitiveState() {
  state.records = [];
  state.recordFilter = { method: "", result: "", user: "" };
  state.attendance = [];
  state.users = [];
  state.cards = null;
  state.fps = null;
  state.temps = [];
  state.labels = { cards: {}, fps: {}, users: {} };
  state.logs = [];
  state.stats = null;
  state.peek = null;
  state.peekErr = "";
  state.fpsErr = "";
  state.passwordUser = null;
  state.passwordErr = "";
  pwSelectUsersKey = null;
  pwSelectSyncedTo = undefined;
  entered = false;
}

/** 清理所有口令类输入，并把登录口令恢复为默认遮挡。 */
function clearSensitiveInputs() {
  const reveal = document.getElementById("login-reveal");
  if (reveal) reveal.checked = false;
  if (els.loginPwd) {
    els.loginPwd.type = "password";
    els.loginPwd.value = "";
  }
  if (els.inpSetpw) els.inpSetpw.value = "";
  if (els.inpSetapw) els.inpSetapw.value = "";
  if (els.inpTempPw) els.inpTempPw.value = "";
}

function clearToasts() {
  for (const timer of toastTimers) clearTimeout(timer);
  toastTimers.clear();
  els.toastArea.replaceChildren();
}

function resetDrawer() {
  els.shell.classList.remove("toc-open");
  document.getElementById("menu-btn")?.setAttribute("aria-expanded", "false");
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
  clearSensitiveState();
  clearSensitiveInputs();
  clearToasts();
  resetDrawer();
  updateSessionDisplay();
  renderAuth();
  render();
  window.scrollTo({ top: 0 });
}

const link = new Link((s) => onStatus(s));
bindReplies(link);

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

const METHOD_TEXT = { P: "密码", R: "刷卡", F: "指纹", U: "远程", T: "临时密码" };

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

function relTime(ts) {
  const diff = Date.now() - ts;
  if (diff < 60_000) return "刚刚";
  if (diff < 3_600_000) return `${Math.floor(diff / 60_000)} 分钟前`;
  if (diff < 86_400_000) return `${Math.floor(diff / 3_600_000)} 小时前`;
  return `${Math.floor(diff / 86_400_000)} 天前`;
}

function toast(text, kind = "info") {
  const node = document.createElement("div");
  node.className = "toast";
  node.dataset.kind = kind === "ok" ? "ok" : kind === "err" ? "err" : "info";
  node.textContent = text;
  els.toastArea.append(node);
  const timer = setTimeout(() => {
    toastTimers.delete(timer);
    node.remove();
  }, 3400);
  toastTimers.add(timer);
}

function errText(res) {
  if (res?.msg) return res.msg;
  return ERR_TEXT[res?.code] ?? `错误 ${res?.code ?? "?"}`;
}

/** 写操作统一入口守卫：断线、会话待确认或设备未就绪时明确拒绝。 */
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

/* ── 连接状态 ──────────────────────────────────────────────────────────── */
function onStatus(s) {
  if (s === "open") {
    state.conn = "open";
    if (!state.authed) state.gateMsg = "";
    // 重连后重新确认会话：有未过期令牌则 resume，不自动重发断线前的操作
    if (link.hasSession()) tryResume();
    render();
    if (!inApp()) showGateHint();
  } else if (s === "closed") {
    const wasInApp = inApp();
    state.conn = "closed";
    sessionEpoch += 1;
    // 唤醒被断线挂起的登录/恢复等待，避免 10 秒超时窗口内无法重新确认会话
    link._emit("auth", { ok: false, code: 6, msg: "连接已断开" });
    state.resuming = false;
    resumingPromise = null;
    state.loggingIn = false;
    state.device = { ...state.device, online: false, ready: false, synced: false, syncError: null, cards: null, fps: null };
    if (wasInApp) {
      // 断线后先视为会话待确认：清空旧视图、敏感输入与旧提示，保留令牌供重连恢复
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

/** 更新底部/概览的三种独立状态：网关连接、设备在线与就绪、会话认证。 */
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

/** 每秒刷新会话剩余时间；到期立即退出并清空敏感视图。 */
function updateSessionDisplay() {
  if (!els.sessionLeft) return;
  if (!state.authed) {
    els.sessionLeft.textContent = "";
    return;
  }
  const exp = link.sessionExpiresAt;
  if (!exp) {
    els.sessionLeft.textContent = "";
    return;
  }
  const left = Math.max(0, Math.ceil((exp - Date.now()) / 1000));
  if (left <= 0) {
    if (!state.resuming) dropAuth("会话已超时，请重新登录");
    return;
  }
  els.sessionLeft.textContent = `会话 ${Math.floor(left / 60)}:${pad2(left % 60)}`;
}

/* ── 登录 ──────────────────────────────────────────────────────────────── */
function showGateHint(message = "") {
  if (state.loggingIn) {
    els.loginBtn.disabled = true;
    return;
  }
  const text = message || state.gateMsg;
  els.loginMsg.dataset.kind = "";
  let hint = text;
  if (!hint) {
    if (state.conn === "closed") hint = "网关连接已断开，正在重连……";
    else if (state.conn !== "open") hint = "正在连接网关……";
    else if (!state.device.online) hint = "门锁当前不在线：登录需要门锁校验密码，请确认设备已上电并连上服务端。";
    else if (!state.device.ready && state.device.syncError === "CONFLICT") hint = "事件补传缺口（CONFLICT）：需人工核对后从 0 重新拉取事件，当前不可登录。";
    else if (!state.device.ready) hint = "门锁正在握手，稍候可登录……";
    else hint = "设备在线，请输入管理员密码。";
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
    return;
  }
  const epoch = sessionEpoch;
  state.gateMsg = "";
  state.loggingIn = true;
  els.loginBtn.disabled = true;
  els.loginMsg.textContent = "正在认证……";
  els.loginMsg.dataset.kind = "";

  const res = await link.login(pwd);
  if (epoch !== sessionEpoch) return;
  state.loggingIn = false;
  els.loginPwd.value = "";
  if (res.ok) {
    sessionEpoch += 1;
    state.authed = true;
    state.reauth = false;
    state.gateMsg = "";
    els.gate.hidden = true;
    els.shell.hidden = false;
    els.loginMsg.textContent = "";
    els.loginMsg.dataset.kind = "";
    els.logoutBtn.hidden = false;
    // 登录成功后恢复默认遮挡，下次退出不会保留显示口令偏好
    const reveal = document.getElementById("login-reveal");
    if (reveal) reveal.checked = false;
    els.loginPwd.type = "password";
    toast("登录成功", "ok");
    entered = false;
    enterApp();
  } else if (state.conn !== "open") {
    showGateHint();
  } else {
    state.gateMsg = `认证失败：${errText(res)}`;
    els.loginMsg.textContent = state.gateMsg;
    els.loginMsg.dataset.kind = "err";
    // 认证失败已清空口令，同时恢复默认遮挡，避免下次输入沿用明文显示
    const reveal = document.getElementById("login-reveal");
    if (reveal) reveal.checked = false;
    els.loginPwd.type = "password";
    els.loginBtn.disabled = !(gatewayOpen() && state.device.online && state.device.ready);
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
    els.logoutBtn.hidden = false;
    toast(wasReauth ? "会话已重新确认，正在刷新状态" : "已恢复会话", "ok");
    entered = false;
    enterApp();
  } else if (res.code === 8) {
    dropAuth(res.msg || "会话已失效，请重新登录");
  } else {
    // 设备未就绪或网络异常：保留令牌，等设备/连接恢复后自动重试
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
  await refreshStatus();
  if (!alive()) return;
  await refreshCards();
  if (!alive()) return;
  await refreshFps();
  if (!alive()) return;
  await refreshUsers();
  if (!alive()) return;
  await refreshPassword();
  if (!alive()) return;
  await refreshPeek();
  if (!alive()) return;
  await refreshTemps();
  if (!alive()) return;
  await loadAttendance(state.attendanceDate);
  if (!alive()) return;
  link.send({ type: "records", limit: 200 });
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
  while (cards.length < 256) {
    const res = await link.cmd("CARDLIST", [String(cards.length)]);
    if (epoch !== sessionEpoch || !state.authed) return;
    if (!res.ok) {
      state.cards = null;
      return;
    }
    for (const item of res.args) {
      const [uid, user] = item.split(",");
      if (seen.has(uid)) {
        state.cards = null;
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

async function refreshUsers() {
  // 服务端缓存了姓名；门锁侧的 USER LIST 只给数量
  if (canOperate()) link.send({ type: "users" });
}

/**
 * 读取防窥密码开关状态（协议 v6 §3：`MODE PEEK` 无参 → `OK MODE [flag]`）。
 * 读到之前 state.peek 为 null，页面显示「未知」，绝不假装是关闭。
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
    // 应答形如 "TEMPPW <ref> <expireSec> <maxUses> <left>"
    const [ref, exp, max, left] = res.args;
    if (!ref) continue;
    list.push({
      idx: i,
      ref,
      expire: Number(exp) * 1000,
      maxUses: Number(max),
      left: Number(left),
    });
  }
  if (epoch !== sessionEpoch || !state.authed) return;
  state.temps = list;
}

async function loadAttendance(date) {
  if (!canOperate()) return;
  link.send({ type: "attendance", date });
}

/* ── 渲染入口 ──────────────────────────────────────────────────────────── */
function render() {
  renderCover();
  renderToc();
  renderOverview();
  renderUnlockChapter();
  renderPassword();
  renderPeek();
  renderPinCapability();
  renderCards();
  renderFps();
  renderRecords();
  renderLogs();
  renderUsers();
  renderTemps();
  renderAuth();
  syncActionControls();
}

/* ── 目录 ──────────────────────────────────────────────────────────────── */
let tocBuilt = false;
function renderToc() {
  // 目录节点只建一次并原位更新 aria-current，避免重绘夺走键盘焦点
  if (!tocBuilt || els.toc.children.length !== CHAPTERS.length) {
    els.toc.innerHTML = CHAPTERS.map(
      (c, i) => `
      <button class="toc__item" data-goto="${c.id}" aria-current="false" type="button">
        <span class="idx">${String(i + 1).padStart(2, "0")}</span>
        <span class="label">${c.label}</span>
      </button>`,
    ).join("");
    tocBuilt = true;
  }
  const idx = CHAPTERS.findIndex((c) => c.id === state.chapter);
  for (const btn of $$(".toc__item", els.toc)) {
    btn.setAttribute("aria-current", String(btn.dataset.goto === state.chapter));
  }
  els.progress.style.width = `${((idx + 1) / CHAPTERS.length) * 100}%`;

  const curLabel = CHAPTERS.find((c) => c.id === state.chapter)?.label;
  const now = document.getElementById("topbar-now");
  if (now && curLabel) now.textContent = curLabel;

  // 章节显示/隐藏
  for (const sec of $$(".chapter")) {
    sec.dataset.active = sec.dataset.chapter === state.chapter ? "1" : "0";
  }
}

function focusChapterHeading(id, { outline = false } = {}) {
  const head = document.getElementById(`ch-${id}`)?.querySelector("h2");
  if (!head) return;
  if (!head.hasAttribute("tabindex")) head.setAttribute("tabindex", "-1");
  head.focus({ preventScroll: true });
  if (outline) head.dataset.focused = "1";
}

function goChapter(id, { source = "content" } = {}) {
  if (!CHAPTERS.some((c) => c.id === id)) return;
  const changed = state.chapter !== id;
  state.chapter = id;
  if (location.hash !== `#${id}`) location.hash = id;
  const drawerWasOpen = els.shell.classList.contains("toc-open");
  if (drawerWasOpen) closeDrawer();
  renderToc();
  if (changed) {
    els.main.scrollTo?.({ top: 0 });
    window.scrollTo({ top: 0 });
  }
  if (source === "toc") {
    // 保留目录节点：桌面键盘/点击切换后焦点留在当前章节按钮；抽屉关闭时留给菜单按钮
    if (!drawerWasOpen) els.toc.querySelector(`.toc__item[data-goto="${id}"]`)?.focus({ preventScroll: true });
  } else if (changed) {
    focusChapterHeading(id);
  }
}

/** 窄屏抽屉目录：开/关，打开时把焦点放到当前章。 */
function setDrawer(open) {
  els.shell.classList.toggle("toc-open", open);
  const btn = document.getElementById("menu-btn");
  if (btn) btn.setAttribute("aria-expanded", String(open));
  if (open) {
    const cur = els.toc.querySelector('.toc__item[aria-current="true"]') || els.toc.querySelector(".toc__item");
    cur?.focus();
  }
}

function closeDrawer() {
  if (!els.shell.classList.contains("toc-open")) return;
  setDrawer(false);
  document.getElementById("menu-btn")?.focus();
}

/* ── 封面与概览 ────────────────────────────────────────────────────────── */
function deviceWord() {
  if (state.conn === "closed") return { word: "连接中断", sub: "网关已断开，等待自动重连", kind: "offline" };
  if (state.conn !== "open") return { word: "连接中", sub: "正在连接网关", kind: "idle" };
  if (!state.device.online) return { word: "离线", sub: "门锁未连接服务端", kind: "offline" };
  if (!state.device.ready) return { word: "握手中", sub: "设备尚未就绪", kind: "idle" };
  const st = state.device.state;
  if (st === 4) return { word: "已开锁", sub: "5 秒后自动回锁", kind: "unlocked" };
  if (st === 5) return { word: "已拒绝", sub: "验证失败，2 秒后回待机", kind: "denied" };
  if (st === 8) return { word: "暂时锁定", sub: "连续验证失败，60 秒后恢复", kind: "denied" };
  if (st === 6 || st === 7) return { word: "录入中", sub: "等待刷卡 / 指纹，30 秒超时", kind: "idle" };
  if (st !== 0) return { word: "待机", sub: STATE_TEXT[st] ?? "等待认证", kind: "idle" };
  return { word: "待机", sub: "等待认证", kind: "idle" };
}

function renderCover() {
  const { word, sub, kind } = deviceWord();
  els.coverWord.textContent = word;
  els.coverWord.dataset.state = kind;
  els.coverSub.textContent = sub;

  const gw = gatewayLabel();
  const dev = deviceLabel();
  const au = authLabel();

  // 概览顶部三态：网关连接 / 设备在线 / 会话认证，互不混用
  els.factGateway.textContent = gw.text;
  els.ovGatewayDot.dataset.on = gw.dot;
  els.factOnline.textContent = dev.text;
  els.ovOnlineDot.dataset.on = dev.dot;
  els.factAuth.textContent = au.text;
  els.ovAuthDot.dataset.on = au.dot;

  // 左栏：设备状态 + 认证状态 + 网关连接
  els.tocDot.dataset.on = dev.dot;
  els.tocState.textContent = dev.text;
  els.connText.textContent = gw.text;
  els.authDot.dataset.on = au.dot;
  els.authState.textContent = au.text;

  const topDot = document.getElementById("topbar-dot");
  if (topDot) {
    topDot.dataset.on = state.authed && gatewayOpen() && dev.dot === "1" ? "1" : state.reauth || gw.dot === "pending" ? "pending" : "0";
  }

  els.factCards.textContent = state.device.cards ?? "—";
  els.factFps.textContent = state.device.fps ?? "—";
  els.fwLabel.textContent = state.device.fw ? `GEC-M4 · firmware ${state.device.fw}` : "GEC-M4 · firmware —";

  const banner = $("#banner");
  let bannerShow = "0";
  let bannerKind = "";
  let bannerText = "";
  if (inApp()) {
    if (state.conn === "closed") {
      bannerShow = "1";
      bannerKind = "gateway";
      bannerText = "网关连接已断开，正在自动重连；远程操作已暂停";
    } else if (state.conn !== "open") {
      bannerShow = "1";
      bannerKind = "gateway";
      bannerText = "正在连接网关，远程操作暂不可用";
    } else if (!state.device.online) {
      bannerShow = "1";
      bannerKind = "device";
      bannerText = "设备离线：门锁未连接服务端，远程操作暂不可用";
    } else if (!state.device.ready && state.device.syncError === "CONFLICT") {
      bannerShow = "1";
      bannerKind = "device";
      bannerText = "事件补传缺口（CONFLICT）：远程操作不可用，需人工核对后重新拉取";
    } else if (!state.device.ready) {
      bannerShow = "1";
      bannerKind = "device";
      bannerText = "设备尚未就绪：握手中，远程操作暂不可用";
    } else if (!state.authed) {
      bannerShow = "1";
      bannerKind = "auth";
      bannerText = state.resuming ? "会话待确认：正在重新确认登录状态……" : "会话待确认：请重新登录或等待恢复";
    }
  }
  banner.dataset.show = bannerShow;
  banner.dataset.kind = bannerKind;
  document.body.classList.toggle("banner-on", bannerShow === "1");
  els.bannerText.textContent = bannerText;
}

function renderOverview() {
  // 最近一次开锁
  const last = state.records.find((r) => r.kind === "UNLOCK" && r.result === "ok");
  els.factLast.textContent = last
    ? `${METHOD_TEXT[last.method] ?? last.method} · ${last.timeStatus && last.timeStatus !== "ok" ? "时间待核" : relTime(last.ts)}`
    : "暂无记录";

  // 今日打卡人数
  const todays = state.records.filter(
    (r) => r.kind === "UNLOCK" && r.result === "ok" && todayKey(new Date(r.ts)) === todayKey(),
  );
  const uniq = new Set(todays.map((r) => r.user).filter((u) => u && u !== "--"));
  els.factToday.textContent = todays.length ? `${uniq.size} 人 / ${todays.length} 次` : "0";

  els.todayAttendance.innerHTML = state.attendance.length
    ? state.attendance
        .map(
          (a) => `
        <div class="row">
          <span class="row__idx">${String(a.userId)}</span>
          <div class="row__main">
            <span class="row__title">${a.name}</span>
            <span class="row__meta">上班 <time>${a.in ? fmtTime(a.in) : "--"}</time> · 下班 <time>${a.out ? fmtTime(a.out) : "--"}</time></span>
          </div>
          <div class="row__actions"><span class="mono">${a.minutes == null ? "—" : a.minutes + " min"}</span></div>
        </div>`,
        )
        .join("")
    : `<p class="empty">今天还没有打卡记录。</p>`;

  // 远程开锁：网关连通、会话确认、设备在线就绪且待机才可点（最终由 syncActionControls 统一同步）
  const canUnlock = canOperate() && state.device.state === 0;
  for (const btn of [els.unlockBtn, els.unlockBtn2]) btn.disabled = !canUnlock;
}

/** 集中同步所有依赖连接/会话/设备的控件可用性；断线或会话待确认时全部写操作禁用。 */
function syncActionControls() {
  const w = canOperate();
  const set = (el, disabled) => {
    if (el) el.disabled = disabled;
  };
  const unlockDisabled = !(w && state.device.state === 0);
  set(els.unlockBtn, unlockDisabled);
  set(els.unlockBtn2, unlockDisabled);
  set(els.statBtn, !gatewayOpen());
  set(els.statBtn2, !gatewayOpen());

  // 卡片 / 指纹 / 危险操作
  set(els.cardAdd, !w);
  set(els.cardClear, !w);
  set(els.inpCardUser, !w);
  set(els.fpAdd, !w);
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

  // 临时密码
  set(els.formTemp.querySelector('button[type="submit"]'), !w);
  set(els.inpTempPw, !w);
  set(els.inpTempExp, !w);
  set(els.inpTempUses, !w);
  set(els.tempListBtn, !w);
  set(els.tempClear, !w);

  // 记录筛选（只读查询，但同样依赖有效会话与设备）
  set(els.formRecords.querySelector('button[type="submit"]'), !w);
  set(els.fReset, !w);
  set(els.fMethod, !w);
  set(els.fResult, !w);
  set(els.fUser, !w);

  // 动态列表里的绑定/删除按钮
  for (const sel of $$("[data-card-bind-sel], [data-fp-bind-sel]", document)) set(sel, !w);
  for (const btn of $$("[data-card-bind], [data-card-del], [data-fp-bind], [data-fp-del], [data-user-read], [data-user-del], [data-temp-del]", document)) {
    set(btn, !w);
  }

  els.shell.dataset.writable = w ? "1" : "0";
  els.shell.dataset.conn = state.conn;
  els.shell.dataset.auth = state.authed && gatewayOpen() ? "active" : state.reauth ? "pending" : "none";
}

function renderUnlockChapter() {
  const rows = Object.entries(STATE_TEXT)
    .map(([n, text]) => {
      const active = Number(n) === state.device.state;
      return `
        <div class="row" style="${active ? "background:var(--color-signal-soft)" : ""}">
          <span class="row__idx">${n}</span>
          <div class="row__main"><span class="row__title">${["S_IDLE", "S_PWD_INPUT", "S_RFID_WAIT", "S_FP_AUTH", "S_UNLOCKED", "S_DENIED", "S_CARD_ADD", "S_FP_ADD", "S_LOCKOUT"][n]}</span>
          <span class="row__meta">${text}</span></div>
          <div class="row__actions">${active ? '<span class="eyebrow" style="color:var(--color-signal)">当前</span>' : ""}</div>
        </div>`;
    })
    .join("");
  els.stateList.innerHTML = rows;

  els.recentTimeline.innerHTML = state.records.length
    ? renderTimeline(state.records.slice(0, 5))
    : `<p class="empty">还没有记录。</p>`;
}

function renderTimeline(items) {
  return items
    .map((r) => {
      const method = METHOD_TEXT[r.method] ?? r.method ?? "状态";
      const result = r.result === "ok" ? "unlock" : "denied";
      const timeText = !r.ts || r.timeStatus === "unknown"
        ? "时间待核"
        : r.timeStatus === "suspect"
          ? `${fmtDate(r.ts)} ${fmtTime(r.ts)} · 时间异常`
          : `${fmtDate(r.ts)} ${fmtTime(r.ts)}`;
      const detail =
        [
          r.deviceId ? `设备 ${escapeHtml(String(r.deviceId))}` : "",
          r.eventId ? `事件 #${r.eventId}` : "",
          r.id ? `credential ${escapeHtml(String(r.id))}` : "",
          r.user && r.user !== "--" ? `user ${escapeHtml(String(r.user))}` : "",
          r.source === "event" ? "event" : "",
        ]
          .filter(Boolean)
          .join(" · ") || "—";
      return `
      <div class="tl" data-result="${r.result}">
        <span class="tl__ts">${timeText}</span>
        <span class="tl__mark"></span>
        <div class="tl__body">
          <div class="tl__head">
            <span class="tl__method">${method}</span>
            <span class="tl__result">${result}</span>
          </div>
          <span class="tl__detail">${detail}</span>
        </div>
      </div>`;
    })
    .join("");
}

/* ── 用户关联辅助 ──────────────────────────────────────────────────────── */
function userName(id) {
  if (id == null) return "";
  const u = state.users.find((x) => String(x.id) === String(id));
  return u?.name ?? "";
}

function userLabel(id) {
  const name = userName(id);
  return name ? `${id} · ${name}` : String(id);
}

function userOptions(selected) {
  return (
    `<option value="">选择用户</option>` +
    state.users
      .map(
        (u) =>
          `<option value="${u.id}" ${String(selected ?? "") === String(u.id) ? "selected" : ""}>${escapeHtml(u.id + " · " + u.name)}</option>`,
      )
      .join("")
  );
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
    state.users.map((u) => `<option value="${u.id}">${escapeHtml(u.id + " · " + u.name)}</option>`).join("");
  if (Array.from(sel.options).some((o) => o.value === prev)) sel.value = prev;
}

/* ── 密码：单一用户密码与用户关联 ──────────────────────────────────────── */
function renderPassword() {
  const sel = els.inpSetpwUser;
  const sig = state.users.map((u) => `${u.id}:${u.name}`).join("|");
  if (pwSelectUsersKey !== sig) {
    pwSelectUsersKey = sig;
    const prev = sel.value;
    sel.innerHTML =
      `<option value="">不关联用户</option>` +
      state.users.map((u) => `<option value="${u.id}">${escapeHtml(u.id + " · " + u.name)}</option>`).join("");
    if (Array.from(sel.options).some((o) => o.value === prev)) sel.value = prev;
    pwSelectSyncedTo = undefined;
  }
  if (pwSelectSyncedTo !== state.passwordUser) {
    sel.value = state.passwordUser ?? "";
    pwSelectSyncedTo = state.passwordUser;
  }
  els.pwBindNote.textContent = state.passwordErr
    ? `无法读取密码绑定：${state.passwordErr}`
    : state.passwordUser
      ? `当前关联用户：${userLabel(state.passwordUser)}（密码开锁计入该用户考勤）`
      : "当前未关联用户（密码开锁不计入个人考勤）";
}

/* ── PIN 长度能力（docs/04 §3、docs/42）────────────────────────────────── */
// 设备在已认证 HELLO 固件标识带 -p12 时支持 6～12 位；旧固件仅 6 位；未就绪时未知。
// 能力只来自设备（state.device.pinLong），不由浏览器自报或页面猜测。
function pinCapability() {
  const v = state.device?.pinLong;
  if (v === true) return "long";
  if (v === false) return "short";
  return "unknown";
}

/** 在密码与临时密码章节显示当前设备的长码能力，旧固件提示仅 6 位。 */
function renderPinCapability() {
  const cap = pinCapability();
  if (els.pinCapNote) {
    els.pinCapNote.textContent = cap === "short"
      ? "当前设备为旧固件（未声明 -p12），仅支持 6 位数字密码；7～12 位会被拒绝，请改用 6 位。"
      : cap === "long"
        ? "当前设备支持 6～12 位数字密码，保留前导零。"
        : "设备就绪后可读取长码能力；确认前仅提交 6 位最稳妥。";
    els.pinCapNote.dataset.kind = cap;
  }
  if (els.tempCapNote) {
    els.tempCapNote.textContent = cap === "short"
      ? "当前设备为旧固件，临时密码仅支持 6 位数字。"
      : cap === "long"
        ? "当前设备支持 6～12 位临时密码，保留前导零。"
        : "";
    els.tempCapNote.dataset.kind = cap;
  }
}

/** 按设备能力与错误码给出更明确的密码提示（参数错误时区分旧固件长码限制）。 */
function pinErrText(res) {
  if (res?.msg && res.msg !== "PARAM") return res.msg;
  if (res?.code === 7) return "用户密码需为 6～12 位数字（旧固件仅支持 6 位）";
  if (res?.code === 10) return "与已有临时密码重复或包含冲突，请先处理冲突的临时码";
  if (res?.code === 13) return "关联用户不存在";
  return errText(res);
}

/** 临时密码专用错误提示。 */
function tempErrText(res) {
  if (res?.msg && res.msg !== "PARAM") return res.msg;
  if (res?.code === 7) return "临时密码需为 6～12 位数字，且有效期与次数合法（旧固件仅支持 6 位）";
  if (res?.code === 10) return "与已有临时密码或用户密码重复 / 包含冲突";
  if (res?.code === 12) return "临时密码已达上限（最多 32 条）";
  if (res?.code === 4) return "临时密码不存在（可能已过期或已删除）";
  return errText(res);
}

/* ── 防窥密码开关 ──────────────────────────────────────────────────────── */
function renderPeek() {
  const on = state.peek;
  els.peekDot.dataset.on = on === true ? "1" : "0";
  els.peekState.textContent = on === true ? "已启用" : on === false ? "已停用" : "状态未知";
  els.peekHint.textContent = on === null ? "MODE PEEK" : `MODE PEEK ${on ? 1 : 0}`;

  // 选中态跟着真实值走，不做乐观更新：先等门锁应答再变
  for (const btn of [els.peekOn, els.peekOff]) {
    const want = btn.dataset.value === "1";
    btn.setAttribute("aria-pressed", String(on !== null && on === want));
    btn.disabled = !canOperate() || on === null;
  }

  els.peekNote.textContent = state.peekErr
    ? `无法读取当前状态：${state.peekErr}`
    : on === null
      ? "正在向门锁查询开关状态……"
      : "";
}

/* ── 卡片 ──────────────────────────────────────────────────────────────── */
function renderCards() {
  syncUserSelect(els.inpCardUser, "不关联用户");
  els.cardsCount.textContent = state.cards == null ? "—" : String(state.cards.length);
  if (state.cards == null) {
    els.cardsList.innerHTML = `<p class="empty">读取失败：设备离线或未认证。</p>`;
    return;
  }
  els.cardsList.innerHTML = state.cards.length
    ? state.cards
        .map((c) => {
          const label = state.labels.cards?.[c.uid];
          const bindText = c.user ? `绑定用户 ${userLabel(c.user)}` : "未绑定用户";
          return `
      <div class="row">
        <span class="row__idx">${String(c.idx + 1).padStart(2, "0")}</span>
        <div class="row__main">
          <span class="row__title">${c.uid}</span>
          <span class="row__meta">${escapeHtml(bindText)}${label ? " · " + escapeHtml(label) : ""}</span>
        </div>
        <div class="row__actions">
          <select class="input input--sm" data-card-bind-sel="${c.idx}" aria-label="第 ${c.idx + 1} 张卡绑定用户">${userOptions(c.user)}</select>
          <button class="btn btn--ghost" data-card-bind="${c.idx}" data-uid="${c.uid}" type="button">绑定</button>
          <button class="btn btn--danger" data-card-del="${c.idx}" data-uid="${c.uid}" type="button">删除</button>
        </div>
      </div>`;
        })
        .join("")
    : `<p class="empty">还没有登记卡片。</p>`;

  for (const btn of $$("[data-card-bind]", els.cardsList)) {
    btn.addEventListener("click", async () => {
      if (denyIfOffline()) return;
      const epoch = sessionEpoch;
      const idx = btn.dataset.cardBind;
      const sel = $(`[data-card-bind-sel="${idx}"]`, els.cardsList);
      const user = sel?.value ?? "";
      if (!user) {
        toast("请选择要绑定的用户", "err");
        return;
      }
      btn.disabled = true;
      const res = await link.cmd("CARDBIND", [btn.dataset.uid, user]);
      if (epoch !== sessionEpoch) return;
      toast(res.ok ? `第 ${Number(idx) + 1} 张卡已绑定用户 ${user}` : errText(res), res.ok ? "ok" : "err");
      await refreshCards();
      if (epoch !== sessionEpoch) return;
      render();
    });
  }

  for (const btn of $$("[data-card-del]", els.cardsList)) {
    btn.addEventListener("click", async () => {
      if (denyIfOffline()) return;
      const epoch = sessionEpoch;
      const idx = Number(btn.dataset.cardDel);
      if (!confirm(`删除第 ${idx + 1} 张卡？`)) return;
      btn.disabled = true;
      const res = await link.cmd("CARDDEL", [btn.dataset.uid]);
      if (epoch !== sessionEpoch) return;
      toast(res.ok ? `已删除第 ${idx + 1} 张` : errText(res), res.ok ? "ok" : "err");
      await refreshCards();
      if (epoch !== sessionEpoch) return;
      render();
    });
  }
}

/* ── 指纹 ──────────────────────────────────────────────────────────────── */
function renderFps() {
  els.fpsCount.textContent = state.fps == null ? "—" : String(state.fps.length);
  if (state.fps == null) {
    els.fpsList.innerHTML = `<p class="empty">读取失败：指纹模块未应答或设备离线。</p>`;
    return;
  }
  els.fpsList.innerHTML = state.fps.length
    ? state.fps
        .map((f) => {
          const label = state.labels.fps?.[String(f.page)];
          const bindText = f.user ? `绑定用户 ${userLabel(f.user)}` : "未绑定用户";
          return `
      <div class="row">
        <span class="row__idx">${String(f.page).padStart(2, "0")}</span>
        <div class="row__main">
          <span class="row__title">pageID ${f.page}</span>
          <span class="row__meta">${escapeHtml(bindText)}${label ? " · " + escapeHtml(label) : ""}</span>
        </div>
        <div class="row__actions">
          <select class="input input--sm" data-fp-bind-sel="${f.page}" aria-label="pageID ${f.page} 绑定用户">${userOptions(f.user)}</select>
          <button class="btn btn--ghost" data-fp-bind="${f.page}" type="button">绑定</button>
          <button class="btn btn--danger" data-fp-del="${f.page}" type="button">删除</button>
        </div>
      </div>`;
        })
        .join("")
    : `<p class="empty">还没有录入指纹。</p>`;

  for (const btn of $$("[data-fp-bind]", els.fpsList)) {
    btn.addEventListener("click", async () => {
      if (denyIfOffline()) return;
      const epoch = sessionEpoch;
      const page = btn.dataset.fpBind;
      const sel = $(`[data-fp-bind-sel="${page}"]`, els.fpsList);
      const user = sel?.value ?? "";
      if (!user) {
        toast("请选择要绑定的用户", "err");
        return;
      }
      btn.disabled = true;
      const res = await link.cmd("FPBIND", [page, user]);
      if (epoch !== sessionEpoch) return;
      toast(res.ok ? `pageID ${page} 已绑定用户 ${user}` : errText(res), res.ok ? "ok" : "err");
      await refreshFps();
      if (epoch !== sessionEpoch) return;
      render();
    });
  }

  for (const btn of $$("[data-fp-del]", els.fpsList)) {
    btn.addEventListener("click", async () => {
      if (denyIfOffline()) return;
      const epoch = sessionEpoch;
      const page = btn.dataset.fpDel;
      if (!confirm(`删除 pageID ${page} 的指纹？`)) return;
      btn.disabled = true;
      const res = await link.cmd("FPDEL", [page]);
      if (epoch !== sessionEpoch) return;
      toast(res.ok ? `已删除 pageID ${page}` : errText(res), res.ok ? "ok" : "err");
      await refreshFps();
      if (epoch !== sessionEpoch) return;
      render();
    });
  }
}

/* ── 记录 ──────────────────────────────────────────────────────────────── */
function renderRecords() {
  els.recordsCount.textContent = `${state.records.length} 条`;
  els.recordsTimeline.innerHTML = state.records.length
    ? renderTimeline(state.records)
    : `<p class="empty">没有符合条件的记录。</p>`;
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

/* ── 日志 ──────────────────────────────────────────────────────────────── */
function levelPass(level) {
  const rank = { debug: 10, info: 20, warn: 30, error: 40 };
  const min = state.logLevel === "debug" ? 0 : rank[state.logLevel] ?? 20;
  return (rank[level] ?? 20) >= min;
}

function renderLogs() {
  const items = state.logs.filter((l) => levelPass(l.level));
  els.logView.innerHTML = items
    .map(
      (l) => `
      <div class="log-line" data-level="${l.level}">
        <span class="log-line__t">${fmtTime(l.t)}</span>
        <span class="log-line__lv">${l.level === "info" ? "I" : l.level === "warn" ? "W" : l.level === "error" ? "E" : "D"}</span>
        <span class="log-line__tag">${l.tag}</span>
        <span class="log-line__msg">${escapeHtml(l.msg)}</span>
      </div>`,
    )
    .join("");
  els.logView.scrollTop = els.logView.scrollHeight;
}

/** 使用安全随机源生成 6 位临时密码（默认六位，无模偏差）。 */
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

/** PIN 输入不做裁剪/转换；粘贴或拖入非 6～12 位 ASCII 数字时直接拦截并提示，避免静默截断。 */
function guardPinPaste(input, label) {
  if (!input) return;
  const reject = (text, ev) => {
    if (!text) return;
    if (!lockPinValid(text)) {
      ev.preventDefault();
      toast(`${label}需为 6～12 位数字`, "err");
    }
  };
  input.addEventListener("paste", (ev) => reject(ev.clipboardData?.getData("text/plain") ?? "", ev));
  input.addEventListener("drop", (ev) => reject(ev.dataTransfer?.getData("text/plain") ?? "", ev));
}

function escapeHtml(s) {
  return String(s).replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" })[c]);
}

/* ── 用户与考勤 ────────────────────────────────────────────────────────── */
function renderUsers() {
  els.usersList.innerHTML = state.users.length
    ? state.users
        .map((u) => {
          const bound = [];
          if (String(state.passwordUser) === String(u.id)) bound.push("用户密码");
          for (const c of state.cards ?? []) {
            if (String(c.user) === String(u.id)) bound.push(`卡 ${c.uid}`);
          }
          for (const f of state.fps ?? []) {
            if (String(f.user) === String(u.id)) bound.push(`指纹 page ${f.page}`);
          }
          const bindText = bound.length ? `已绑定：${bound.join(" · ")}` : "暂无绑定凭据";
          return `
      <div class="row">
        <span class="row__idx">${String(u.id)}</span>
        <div class="row__main">
          <span class="row__title">${escapeHtml(u.name)}</span>
          <span class="row__meta">创建于 ${fmtDate(u.createdAt ?? Date.now())} · ${escapeHtml(bindText)}</span>
        </div>
        <div class="row__actions">
          <button class="btn btn--ghost" data-user-read="${u.id}" type="button">USER ${u.id}</button>
          <button class="btn btn--danger" data-user-del="${u.id}" type="button">删除</button>
        </div>
      </div>`;
        })
        .join("")
    : `<p class="empty">还没有用户。添加后即可把卡片 / 指纹 / 用户密码绑定到人，考勤才会按人统计。</p>`;

  for (const btn of $$("[data-user-read]", els.usersList)) {
    btn.addEventListener("click", async () => {
      if (denyIfOffline()) return;
      const epoch = sessionEpoch;
      const res = await link.cmd("USER", [btn.dataset.userRead]);
      if (epoch !== sessionEpoch) return;
      toast(`${btn.dataset.userRead} → ${res.ok ? res.args[0] : errText(res)}`, res.ok ? "ok" : "err");
    });
  }
  for (const btn of $$("[data-user-del]", els.usersList)) {
    btn.addEventListener("click", async () => {
      if (denyIfOffline()) return;
      const epoch = sessionEpoch;
      const id = btn.dataset.userDel;
      if (!confirm(`删除用户 ${id}？其名下卡片 / 指纹 / 用户密码会自动解绑（凭据本体保留）。`)) return;
      btn.disabled = true;
      const res = await link.cmd("USER", ["DEL", id]);
      if (epoch !== sessionEpoch) return;
      toast(res.ok ? `已删除用户 ${id}` : errText(res), res.ok ? "ok" : "err");
      refreshUsers();
      await Promise.all([refreshCards(), refreshFps(), refreshPassword()]);
      if (epoch !== sessionEpoch) return;
      render();
    });
  }

  els.attendanceList.innerHTML = state.attendance.length
    ? state.attendance
        .map(
          (a) => `
      <div class="row">
        <span class="row__idx">${String(a.userId)}</span>
        <div class="row__main">
          <span class="row__title">${escapeHtml(a.name)}</span>
          <span class="row__meta">上班 <time>${a.in ? fmtTime(a.in) : "--"}</time> · 下班 <time>${a.out ? fmtTime(a.out) : "--"}</time></span>
        </div>
        <div class="row__actions"><span class="mono">${a.minutes == null ? "缺勤" : a.minutes + " min"}</span></div>
      </div>`,
        )
        .join("")
    : `<p class="empty">${state.attendanceDate} 没有打卡数据。</p>`;
}

/* ── 临时密码 ──────────────────────────────────────────────────────────── */
function renderTemps() {
  els.tempCount.textContent = String(state.temps.length);
  els.tempList.innerHTML = state.temps.length
    ? state.temps
        .map((t) => {
          const left = Math.max(0, t.expire - Date.now());
          const expired = left <= 0;
          return `
      <div class="row">
        <span class="row__idx">${t.idx}</span>
        <div class="row__main">
          <span class="row__title mono">${t.ref}</span>
          <span class="row__meta">${expired ? "已过期" : `到期 ${fmtDate(t.expire)} ${fmtTime(t.expire)}（剩余 ${Math.max(1, Math.ceil(left / 60000))} 分钟）`} · 次数 ${t.maxUses === 0 ? "不限" : `${t.left}/${t.maxUses}`}</span>
        </div>
        <div class="row__actions">
          <button class="btn btn--danger" data-temp-del="${t.ref}" type="button">删除</button>
        </div>
      </div>`;
        })
        .join("")
    : `<p class="empty">没有有效临时密码。</p>`;

  for (const btn of $$("[data-temp-del]", els.tempList)) {
    btn.addEventListener("click", async () => {
      if (denyIfOffline()) return;
      const epoch = sessionEpoch;
      btn.disabled = true;
      const res = await link.cmd("TEMPPW", ["DEL", btn.dataset.tempDel]);
      if (epoch !== sessionEpoch) return;
      toast(res.ok ? "已删除" : tempErrText(res), res.ok ? "ok" : "err");
      await refreshTemps();
      if (epoch !== sessionEpoch) return;
      render();
    });
  }
}

/* ── 事件绑定 ──────────────────────────────────────────────────────────── */
function bindEvents() {
  els.loginForm.addEventListener("submit", doLogin);
  els.logoutBtn.addEventListener("click", logout);

  // 显示口令开关
  const reveal = document.getElementById("login-reveal");
  reveal?.addEventListener("change", () => {
    els.loginPwd.type = reveal.checked ? "text" : "password";
  });

  // 窄屏抽屉目录
  const menuBtn = document.getElementById("menu-btn");
  menuBtn?.addEventListener("click", () => setDrawer(!els.shell.classList.contains("toc-open")));
  document.getElementById("scrim")?.addEventListener("click", closeDrawer);
  window.addEventListener("keydown", (ev) => {
    if (ev.key === "Escape") closeDrawer();
  });

  // 目录事件委托一次绑定在容器上，目录节点不重建
  els.toc.addEventListener("click", (ev) => {
    const btn = ev.target.closest(".toc__item");
    if (btn) goChapter(btn.dataset.goto, { source: "toc" });
  });

  // 概览“查看记录”等任意 data-goto 跳转
  document.addEventListener("click", (ev) => {
    const target = ev.target.closest("[data-goto]");
    if (target && !target.classList.contains("toc__item")) goChapter(target.dataset.goto, { source: "content" });
  });

  els.unlockBtn.addEventListener("click", doUnlock);
  els.unlockBtn2.addEventListener("click", doUnlock);
  const refreshStat = async () => {
    if (!gatewayOpen()) return syncActionControls();
    const epoch = sessionEpoch;
    await refreshStatus();
    if (epoch !== sessionEpoch || !state.authed) return;
    toast("状态已刷新", "ok");
    render();
  };
  els.statBtn.addEventListener("click", refreshStat);
  els.statBtn2.addEventListener("click", refreshStat);

  guardPinPaste(els.inpSetpw, "用户密码");
  guardPinPaste(els.inpTempPw, "临时密码");

  els.formSetpw.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    const pin = els.inpSetpw.value;
    const user = els.inpSetpwUser.value;
    if (!lockPinValid(pin)) {
      toast("用户密码需为 6～12 位数字", "err");
      return;
    }
    // 旧固件（未声明 -p12）仅支持 6 位，提前拦截并给出明确原因，避免只看到“参数错误”。
    if (pinCapability() === "short" && pin.length > LOCK_PIN_DEFAULT_LEN) {
      toast("当前设备为旧固件，仅支持 6 位数字密码；7～12 位会被拒绝", "err");
      return;
    }
    const res = await link.cmd("SETPW", user ? [pin, user] : [pin]);
    if (epoch !== sessionEpoch) return;
    toast(res.ok
      ? (user ? `用户密码已更新并关联用户 ${user}` : "用户密码已更新（未关联用户）")
      : pinErrText(res), res.ok ? "ok" : "err");
    if (epoch !== sessionEpoch) return;
    els.inpSetpw.value = "";
    if (res.ok) {
      await refreshPassword();
      if (epoch !== sessionEpoch) return;
      pwSelectSyncedTo = undefined;
      render();
    }
  });
  els.formSetapw.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    if (!adminPassword(els.inpSetapw.value)) return toast("管理员口令需为 15～64 个字符", "err");
    const epoch = sessionEpoch;
    await simpleCmd("SETAPW", [els.inpSetapw.value], "管理员密码已更新");
    if (epoch !== sessionEpoch) return;
    els.inpSetapw.value = "";
  });

  els.peekOn.addEventListener("click", () => togglePeek("1"));
  els.peekOff.addEventListener("click", () => togglePeek("0"));

  els.cardAdd.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    const user = els.inpCardUser.value;
    if (user && !state.users.some((u) => String(u.id) === user)) {
      toast("请选择已存在的用户", "err");
      return;
    }
    const res = await link.cmd("CARDADD", user ? [user] : []);
    if (epoch !== sessionEpoch) return;
    const accepted = res.ok && res.payload?.status === "WAIT";
    toast(
      accepted
        ? `设备已受理（WAIT）${user ? `，绑定用户 ${user}` : ""}，请在门锁上刷卡（30 秒）`
        : res.ok
          ? "设备应答异常：未返回 WAIT，请核对设备状态"
          : errText(res),
      accepted ? "ok" : "err",
    );
    if (accepted) els.inpCardUser.value = "";
    render();
  });
  els.cardClear.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    if (!confirm("清空全部卡片？此操作不可撤销。")) return;
    const res = await link.cmd("CARDCLR");
    if (epoch !== sessionEpoch) return;
    toast(res.ok ? "卡片已清空" : errText(res), res.ok ? "ok" : "err");
    await refreshCards();
    if (epoch !== sessionEpoch) return;
    render();
  });

  els.fpAdd.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    const res = await link.cmd("FPADD");
    if (epoch !== sessionEpoch) return;
    const accepted = res.ok && res.payload?.status === "WAIT";
    toast(
      accepted
        ? "设备已受理（WAIT），请按压两次（30 秒），完成以设备终态为准"
        : res.ok
          ? "设备应答异常：未返回 WAIT，请核对设备状态"
          : errText(res),
      accepted ? "ok" : "err",
    );
    render();
  });
  els.fpClear.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    if (!confirm("清空全部指纹？此操作不可撤销。")) return;
    const res = await link.cmd("FPCLR");
    if (epoch !== sessionEpoch) return;
    toast(res.ok ? "指纹已清空" : errText(res), res.ok ? "ok" : "err");
    await refreshFps();
    if (epoch !== sessionEpoch) return;
    render();
  });

  els.formRecords.addEventListener("submit", (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    state.recordFilter = {
      method: els.fMethod.value || "",
      result: els.fResult.value || "",
      user: els.fUser.value.trim() || "",
    };
    link.send({
      type: "records",
      method: state.recordFilter.method || undefined,
      result: state.recordFilter.result || undefined,
      user: state.recordFilter.user || undefined,
      limit: 200,
    });
  });
  els.fReset.addEventListener("click", () => {
    if (denyIfOffline()) return;
    els.fMethod.value = "";
    els.fResult.value = "";
    els.fUser.value = "";
    state.recordFilter = { method: "", result: "", user: "" };
    link.send({ type: "records", limit: 200 });
  });

  els.logLevel.addEventListener("change", () => {
    state.logLevel = els.logLevel.value;
    renderLogs();
  });
  els.logClear.addEventListener("click", () => {
    state.logs = [];
    renderLogs();
  });

  els.formUser.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    const name = els.inpUserName.value.trim();
    if (!/^[\p{L}\p{N} _.-]{1,24}$/u.test(name)) {
      toast("请输入 1～24 个字符，可用文字、数字、空格、下划线、点和连字符", "err");
      return;
    }
    const button = els.formUser.querySelector("button");
    if (button.disabled) return;
    button.disabled = true;
    try {
      const res = await link.cmd("USER", ["ADD", name]);
      if (epoch !== sessionEpoch) return;
      if (res.ok) {
        toast("已添加用户，编号 " + res.userId, "ok");
        els.inpUserName.value = "";
      } else {
        toast(errText(res), "err");
      }
    } finally {
      if (epoch === sessionEpoch) button.disabled = false;
      syncActionControls();
    }
  });

  els.inpAttDate.addEventListener("change", () => {
    state.attendanceDate = els.inpAttDate.value || todayKey();
    loadAttendance(state.attendanceDate);
  });
  els.attLoad.addEventListener("click", () => loadAttendance(state.attendanceDate));
  els.attExport.addEventListener("click", exportCsv);

  els.userListBtn.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    const res = await link.cmd("USER", ["LIST"]);
    if (epoch !== sessionEpoch) return;
    els.userListOut.textContent = res.ok ? res.args[0] : errText(res);
  });

  els.formTemp.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    let pw = els.inpTempPw.value;
    if (pw === "") pw = randomPin(); /* 仅真正空串随机生成；不裁剪空格 */
    if (!lockPinValid(pw)) {
      toast("临时密码需为 6～12 位数字", "err");
      return;
    }
    if (pinCapability() === "short" && pw.length > LOCK_PIN_DEFAULT_LEN) {
      toast("当前设备为旧固件，临时密码仅支持 6 位数字；7～12 位会被拒绝", "err");
      return;
    }
    const expLocal = els.inpTempExp.value;
    const expire = expLocal ? Math.floor(new Date(expLocal).getTime() / 1000) : Math.floor(Date.now() / 1000) + 3600;
    if (!Number.isFinite(expire) || expire * 1000 <= Date.now()) {
      toast("有效期必须晚于当前时间", "err");
      return;
    }
    const uses = els.inpTempUses.value.trim() || "1";
    if (!/^(0|[1-9]\d{0,2})$/.test(uses) || Number(uses) > 255) {
      toast("可用次数需为 0～255 的整数（0 = 不限）", "err");
      return;
    }
    const res = await link.cmd("TEMPPW", ["ADD", pw, String(expire), uses]);
    if (epoch !== sessionEpoch) return;
    // 只在创建成功时回显一次 PIN，列表与后续读取只显示 ref
    toast(res.ok ? `临时密码 ${pw} 已生成（仅本次显示）` : tempErrText(res), res.ok ? "ok" : "err");
    if (res.ok) els.inpTempPw.value = "";
    await refreshTemps();
    if (epoch !== sessionEpoch) return;
    render();
  });
  els.tempListBtn.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    const res = await link.cmd("TEMPPW", ["LIST"]);
    if (epoch !== sessionEpoch) return;
    toast(res.ok ? `门锁回报：${res.args[0]}` : tempErrText(res), res.ok ? "ok" : "err");
    await refreshTemps();
    if (epoch !== sessionEpoch) return;
    render();
  });
  els.tempClear.addEventListener("click", async () => {
    if (denyIfOffline()) return;
    const epoch = sessionEpoch;
    if (!confirm("清空全部临时密码？")) return;
    const res = await link.cmd("TEMPPW", ["CLR"]);
    if (epoch !== sessionEpoch) return;
    toast(res.ok ? "已清空" : tempErrText(res), res.ok ? "ok" : "err");
    await refreshTemps();
    if (epoch !== sessionEpoch) return;
    render();
  });

  // 键盘可达：Alt+1..9 切章节（切到新章节标题，便于读屏/键盘继续）
  window.addEventListener("keydown", (ev) => {
    if (!ev.altKey || ev.ctrlKey || ev.metaKey) return;
    const n = Number(ev.key);
    if (n >= 1 && n <= CHAPTERS.length) {
      ev.preventDefault();
      goChapter(CHAPTERS[n - 1].id, { source: "content" });
    }
  });

  window.addEventListener("hashchange", () => {
    const id = location.hash.replace("#", "");
    if (!CHAPTERS.some((c) => c.id === id) || id === state.chapter) return;
    state.chapter = id;
    renderToc();
    els.main.scrollTo?.({ top: 0 });
    window.scrollTo({ top: 0 });
    focusChapterHeading(id);
  });
}

async function simpleCmd(cmd, args, okText) {
  if (denyIfOffline()) return { ok: false, code: 6, msg: "当前不可操作" };
  const epoch = sessionEpoch;
  const res = await link.cmd(cmd, args);
  if (epoch === sessionEpoch) toast(res.ok ? okText : errText(res), res.ok ? "ok" : "err");
  return res;
}

/** 防窥开关：写入成功后重新读取门锁权威状态再渲染，避免页面停在旧值。 */
async function togglePeek(flag) {
  if (denyIfOffline()) return;
  const epoch = sessionEpoch;
  els.peekOn.disabled = true;
  els.peekOff.disabled = true;
  const res = await simpleCmd(
    "MODE",
    ["PEEK", flag],
    flag === "1" ? "防窥密码已开启" : "防窥密码已关闭",
  );
  if (epoch !== sessionEpoch) return;
  if (res.ok) await refreshPeek();
  if (epoch !== sessionEpoch) return;
  render();
}

async function doUnlock() {
  if (!canOperate() || state.device.state !== 0) {
    syncActionControls();
    return;
  }
  const epoch = sessionEpoch;
  for (const btn of [els.unlockBtn, els.unlockBtn2]) btn.disabled = true;
  const res = await link.cmd("UNLOCK");
  if (epoch !== sessionEpoch) return;
  // 应答只表示“已受理”；实际开锁以 UNLOCK 事件 / 设备状态 4 为准，不伪造成功
  if (res.ok) {
    toast("远程开锁请求已受理", "ok");
  } else if (res.unknown) {
    toast("结果未知，请刷新状态（不会自动重发）", "err");
  } else {
    toast(errText(res), "err");
  }
  // 只读取一次真实状态（不靠计时器把状态改回待机），过期回调直接丢弃
  setTimeout(async () => {
    if (epoch !== sessionEpoch || !canOperate()) return;
    await refreshStatus();
    if (epoch !== sessionEpoch) return;
    render();
  }, 600);
}

/* ── CSV 导出 ──────────────────────────────────────────────────────────── */
function exportCsv() {
  const head = ["日期", "用户ID", "姓名", "上班", "下班", "工时(分钟)"];
  const rows = state.attendance.map((a) => [
    state.attendanceDate,
    a.userId,
    a.name,
    a.in ? fmtTime(a.in) : "",
    a.out ? fmtTime(a.out) : "",
    a.minutes ?? "",
  ]);
  const csv = [head, ...rows]
    .map((r) => r.map((v) => `"${String(v).replace(/"/g, '""')}"`).join(","))
    .join("\r\n");

  const blob = new Blob([`\ufeff${csv}`], { type: "text/csv;charset=utf-8" });
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = `attendance-${state.attendanceDate}.csv`;
  a.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}

/* ── 服务端推送 ────────────────────────────────────────────────────────── */
function bindServerEvents() {
  link.on("error", (m) => {
    if (m.code === 8) {
      // 身份失效/服务端撤销：清理全部敏感输入与旧提示，只在登录页展示原因
      dropAuth(m.msg || "会话已失效，请重新登录");
    }
  });

  link.on("hello", (m) => {
    if (m.device) state.device = { ...state.device, ...m.device };
    render();
    if (!state.authed && state.device.online && state.device.ready && link.hasSession() && !state.resuming) {
      tryResume();
    }
  });

  link.on("state", (m) => {
    if (!gatewayOpen()) return;
    state.device = { ...state.device, ...m, state: m.state ?? state.device.state };
    // 未认证时服务端只推 online/ready 摘要，其余字段不覆盖本地旧值
    render();
    if (!state.authed && state.device.online && state.device.ready && link.hasSession() && !state.resuming) {
      tryResume();
    }
  });

  link.on("event", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    if (m.name === "STATE") {
      state.device.state = Number(m.args?.[0]);
      render();
      return;
    }
    // UNLOCK / DENY 由服务端随后推送 records，这里只做提示
    if (m.name === "UNLOCK") {
      const [method, a, b] = m.args ?? [];
      const hasId = method === "R" || method === "F";
      const id = hasId ? a : null;
      const user = hasId ? b : a;
      const bound = user && user !== "--" ? `用户 ${user}${userName(user) ? `（${userName(user)}）` : ""}` : "";
      const who = [id, bound].filter(Boolean).join(" · ");
      toast(`门锁开锁：${METHOD_TEXT[method] ?? method}${who ? " · " + who : ""}`, "ok");
    }
    if (m.name === "DENY") toast("门锁验证失败", "err");
    if (m.name === "CARDADD") {
      toast(`录卡${m.args?.[0] === "OK" ? "成功：" + (m.args?.[1] ?? "") : "失败：" + (m.args?.[1] ?? "")}`, m.args?.[0] === "OK" ? "ok" : "err");
      refreshCards().then(render);
    }
    if (m.name === "FPADD") {
      const ok = m.args?.[0] === "OK";
      toast(`指纹录入${ok ? "成功：pageID " + (m.args?.[1] ?? "") : "失败：" + (m.args?.[1] ?? "")}`, ok ? "ok" : "err");
      // 真实 pageID 由随后的 FPLIST 重取，不在这里自行拼接，避免与设备状态不一致
      refreshFps().then(render);
    }
  });

  link.on("records", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    const items = m.items ?? [];
    if (!m.live) {
      state.records = items;
      render();
      return;
    }
    // 实时新事件只推最新一条：按 (deviceId,eventId) 合并去重，保留当前筛选结果，
    // 不把记录页整表替换成 1 条。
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
    if (els.inpAttDate.value !== state.attendanceDate) els.inpAttDate.value = state.attendanceDate;
    render();
  });

  link.on("users", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    state.users = (m.items ?? []).slice().sort((a, b) => a.id - b.id);
    render();
  });

  link.on("labels", (m) => {
    if (!state.authed || !gatewayOpen()) return;
    state.labels = { cards: m.cards ?? {}, fps: m.fps ?? {}, users: m.users ?? {} };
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
    // 只在日志章节可见时重绘，避免别的页面被无谓刷新
    if (state.chapter === "log") renderLogs();
  });
}

/* ── 启动 ──────────────────────────────────────────────────────────────── */
function startClock() {
  const tick = () => {
    els.clock.textContent = new Date().toTimeString().slice(0, 8);
    els.coverTime && (els.coverTime.textContent = new Date().toLocaleDateString("zh-CN", { year: "numeric", month: "2-digit", day: "2-digit", weekday: "short" }));
    updateSessionDisplay();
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
  renderToc();
  showGateHint();
  link.connect();
}

function toLocalInput(d) {
  const p = (n) => String(n).padStart(2, "0");
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())}T${p(d.getHours())}:${p(d.getMinutes())}`;
}

boot();
