// 上位机前端：状态 → 重渲染章节（02 §3.3），不逐节点手改 DOM。
// 数据来源只有 ws.js 一个出口；渲染函数按章节拆分，入口是 render()。

import { Link, bindReplies } from "./ws.js";
import { CHAPTERS, els, $, $$ } from "./ui.js";

/* ── 全局状态 ──────────────────────────────────────────────────────────── */
const state = {
  /** 设备状态（服务端推送的 state 消息） */
  device: { online: false, ready: false, fw: null, state: 0, cards: null, fps: null },
  authed: false,
  chapter: "overview",
  records: [],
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

/** 清空登录后才会拿到的敏感视图，避免会话失效后旧数据残留。 */
function clearSensitiveState() {
  state.records = [];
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

function dropAuth(reason = "会话已失效，请重新登录") {
  link.clearSession();
  state.authed = false;
  state.resuming = false;
  state.gateMsg = reason;
  clearSensitiveState();
  renderAuth();
  render();
  updateSessionDisplay();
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
  setTimeout(() => node.remove(), 3400);
}

function errText(res) {
  if (res?.msg) return res.msg;
  return ERR_TEXT[res?.code] ?? `错误 ${res?.code ?? "?"}`;
}

/* ── 连接状态 ──────────────────────────────────────────────────────────── */
function onStatus(s) {
  if (s === "open") {
    setConnText("已连接");
    // 刷新页面或断线重连后，优先用未过期的会话令牌恢复登录态
    if (link.hasSession()) tryResume();
    else if (!state.authed) showGateHint();
  } else if (s === "closed") {
    setConnText("已断开");
    // 不因短暂断线清空登录态与令牌：重连后自动 resume，超时或撤销由服务端裁决
    if (!state.authed) showGateHint(state.gateMsg || "连接已断开，正在重连……");
  } else {
    setConnText("连接中");
  }
}

function setConnText(text) {
  els.connText.textContent = text;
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
  const text = message || state.gateMsg;
  els.loginMsg.textContent = text || (
    state.device.online
      ? "设备在线，请输入管理员密码。"
      : "门锁当前不在线：登录需要门锁校验密码，请确认设备已上电并连上服务端。"
  );
  els.loginBtn.disabled = !state.device.online || state.resuming;
}

async function doLogin(ev) {
  ev?.preventDefault();
  if (state.resuming) return;
  const pwd = els.loginPwd.value.trim();
  if (!/^\d{6}$/.test(pwd)) {
    state.gateMsg = "密码需为 6 位数字。";
    els.loginMsg.textContent = state.gateMsg;
    return;
  }
  state.gateMsg = "";
  els.loginBtn.disabled = true;
  els.loginMsg.textContent = "正在认证……";

  const res = await link.login(pwd);
  els.loginPwd.value = "";
  if (res.ok) {
    state.authed = true;
    state.gateMsg = "";
    els.gate.hidden = true;
    els.shell.hidden = false;
    els.loginMsg.textContent = "";
    els.logoutBtn.hidden = false;
    toast("登录成功", "ok");
    entered = false;
    enterApp();
  } else {
    state.gateMsg = `认证失败：${errText(res)}`;
    els.loginMsg.textContent = state.gateMsg;
    els.loginBtn.disabled = !state.device.online;
  }
  updateSessionDisplay();
}

let resumingPromise = null;
async function tryResume() {
  if (state.resuming || resumingPromise) return resumingPromise;
  if (!link.hasSession()) {
    if (!state.authed) showGateHint();
    return;
  }
  state.resuming = true;
  if (!state.authed) {
    state.gateMsg = "正在恢复会话……";
    els.loginMsg.textContent = state.gateMsg;
    els.loginBtn.disabled = true;
  }
  resumingPromise = link.resume();
  const res = await resumingPromise;
  resumingPromise = null;
  state.resuming = false;
  if (res.ok) {
    const wasAuthed = state.authed;
    state.authed = true;
    state.gateMsg = "";
    els.gate.hidden = true;
    els.shell.hidden = false;
    els.loginMsg.textContent = "";
    els.logoutBtn.hidden = false;
    if (!wasAuthed) toast("已恢复会话", "ok");
    entered = false;
    enterApp();
  } else if (res.code === 8) {
    dropAuth(res.msg || "会话已失效，请重新登录");
    toast(res.msg || "会话已失效，请重新登录", "err");
  } else {
    // 设备未就绪或网络异常：保留令牌，等设备/连接恢复后自动重试
    state.gateMsg = res.msg || "设备未就绪，稍后自动恢复会话";
    if (!state.authed) showGateHint(state.gateMsg);
  }
  updateSessionDisplay();
}

function logout() {
  link.send({ type: "logout" });
  location.hash = "";
  dropAuth("");
}

function renderAuth() {
  if (state.authed) {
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
  await refreshStatus();
  await refreshCards();
  await refreshFps();
  await refreshUsers();
  await refreshPassword();
  await refreshPeek();
  await refreshTemps();
  await loadAttendance(state.attendanceDate);
  link.send({ type: "records", limit: 200 });
  link.send({ type: "logs" });
  link.send({ type: "labels" });
}

/* ── 数据刷新 ──────────────────────────────────────────────────────────── */
async function refreshStatus() {
  const res = await link.cmd("STAT");
  if (res.ok) applyStat(res.data);
  return res;
}

function applyStat(data) {
  // 应答形如 "STAT <state> <cards> <fps>"
  const nums = String(data ?? "")
    .split(/\s+/)
    .map(Number)
    .filter(Number.isFinite);
  if (nums.length < 3) return;
  const [st, cards, fps] = nums.slice(-3);
  state.device.state = st;
  state.device.cards = cards;
  state.device.fps = fps;
}

async function refreshCards() {
  const cnt = await link.cmd("CARDS");
  if (!cnt.ok) {
    state.cards = null;
    return;
  }
  const n = Number((cnt.data ?? "").replace(/[^\d]/g, "")) || 0;
  state.cards = [];
  for (let i = 0; i < n; i++) {
    const res = await link.cmd("CARD", [String(i)]);
    // 应答形如 "CARD <uid> [user]"；user 为 "--" 表示未绑定
    const raw = (res.data ?? "").replace(/^CARD\s+/, "").trim();
    const [uid = "(读取失败)", userRaw = ""] = raw.split(/\s+/);
    const user = userRaw && userRaw !== "--" && userRaw !== "-" ? userRaw : null;
    state.cards.push({ idx: i, uid: res.ok ? uid : "(读取失败)", user: res.ok ? user : null });
  }
  state.device.cards = n;
}

/** 读取单一用户密码当前关联的用户（协议 v5：PWINFO → user 或 --）。 */
async function refreshPassword() {
  const res = await link.cmd("PWINFO");
  if (!res.ok) {
    state.passwordUser = null;
    state.passwordErr = errText(res);
    return;
  }
  const body = String(res.data ?? "").replace(/^PWINFO\s*/, "").trim();
  state.passwordUser = body && body !== "--" && body !== "-" ? body : null;
  state.passwordErr = "";
}

async function refreshFps() {
  // v5 §3：FPCNT 只给数量，FPLIST 给真实 pageID —— 删除必须按真实 page，不能猜 1..n
  const list = await link.cmd("FPLIST");
  if (list.ok) {
    // 应答形如 "FPLIST 3,1 5,--"：data 去掉操作名后按空格切分
    const body = String(list.data ?? "").replace(/^FPLIST\s*/, "").trim();
    const groups = body ? body.split(/\s+/) : [];
    state.fps = groups.map((g) => {
      const [page, user] = g.split(",");
      return { page, user: user === "--" ? null : user };
    });
    state.fpsErr = "";
    state.device.fps = state.fps.length;
    return;
  }

  // 设备不支持 FPLIST（旧固件）时降级：只显示数量，删除不可用，避免误删
  const cnt = await link.cmd("FPCNT");
  if (!cnt.ok) {
    state.fps = null;
    state.fpsErr = errText(cnt);
    return;
  }
  const n = Number((cnt.data ?? "").replace(/[^\d]/g, "")) || 0;
  state.device.fps = n;
  state.fps = [];
  state.fpsErr = n > 0 ? "设备未实现 FPLIST，无法取得真实 pageID；为避免误删，删除已禁用" : "";
}

async function refreshUsers() {
  // 服务端缓存了姓名；门锁侧的 USER LIST 只给数量
  link.send({ type: "users" });
}

/**
 * 读取防窥密码开关状态（协议 v5 §3：`MODE PEEK` 无参 → `OK MODE [flag]`）。
 * 读到之前 state.peek 为 null，页面显示「未知」，绝不假装是关闭。
 */
async function refreshPeek() {
  const res = await link.cmd("MODE", ["PEEK"]);
  if (!res.ok) {
    state.peek = null;
    state.peekErr = res.code === 7 ? "设备未实现 MODE PEEK 查询" : errText(res);
    return;
  }
  // v5 应答形如 "MODE 1"，取最后一个数字
  const m = /(\d)\s*$/.exec(res.data ?? "");
  state.peek = m ? m[1] === "1" : null;
  state.peekErr = state.peek === null ? "应答无法解析" : "";
}

async function refreshTemps() {
  // 04 §3：TEMPPW LIST 返回有效项数量，index 为 0..31，按 ref 删除，绝不回读 PIN
  const cnt = await link.cmd("TEMPPW", ["LIST"]);
  if (!cnt.ok) {
    state.temps = [];
    return;
  }
  const n = Math.min(32, Number(String(cnt.data ?? "").trim().split(/\s+/).pop()) || 0);
  const list = [];
  for (let i = 0; i < n; i++) {
    const res = await link.cmd("TEMPPW", [String(i)]);
    if (!res.ok) continue;
    // 应答形如 "TEMPPW <ref> <expireSec> <maxUses> <left>"
    const [, ref, exp, max, left] = (res.data ?? "").split(/\s+/);
    if (!ref) continue;
    list.push({
      idx: i,
      ref,
      expire: Number(exp) * 1000,
      maxUses: Number(max),
      left: Number(left),
    });
  }
  state.temps = list;
}

async function loadAttendance(date) {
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
  renderCards();
  renderFps();
  renderRecords();
  renderLogs();
  renderUsers();
  renderTemps();
  renderAuth();
}

/* ── 目录 ──────────────────────────────────────────────────────────────── */
function renderToc() {
  const idx = CHAPTERS.findIndex((c) => c.id === state.chapter);
  els.toc.innerHTML = CHAPTERS.map(
    (c, i) => `
      <button class="toc__item" data-goto="${c.id}" aria-current="${c.id === state.chapter}" type="button">
        <span class="idx">${String(i + 1).padStart(2, "0")}</span>
        <span class="label">${c.label}</span>
      </button>`,
  ).join("");
  els.progress.style.width = `${((idx + 1) / CHAPTERS.length) * 100}%`;

  for (const btn of $$(".toc__item", els.toc)) {
    btn.addEventListener("click", () => goChapter(btn.dataset.goto));
  }

  // 章节显示/隐藏
  for (const sec of $$(".chapter")) {
    sec.dataset.active = sec.dataset.chapter === state.chapter ? "1" : "0";
  }
  els.main.scrollTo?.({ top: 0 });
  window.scrollTo({ top: 0 });
}

function goChapter(id) {
  if (!CHAPTERS.some((c) => c.id === id)) return;
  state.chapter = id;
  location.hash = id;
  renderToc();
}

/* ── 封面与概览 ────────────────────────────────────────────────────────── */
function deviceWord() {
  if (!state.device.online) return { word: "离线", sub: "服务端未收到门锁心跳", kind: "offline" };
  const st = state.device.state;
  if (st === 4) return { word: "已开锁", sub: "5 秒后自动回锁", kind: "unlocked" };
  if (st === 5) return { word: "已拒绝", sub: "验证失败，2 秒后回待机", kind: "denied" };
  if (st === 8) return { word: "已锁定", sub: "连续失败触发 60 秒锁定", kind: "denied" };
  if (st === 6 || st === 7) return { word: "录入中", sub: "等待刷卡 / 指纹，30 秒超时", kind: "locked" };
  return { word: "已锁定", sub: STATE_TEXT[st] ?? "待机", kind: "locked" };
}

function renderCover() {
  const { word, sub, kind } = deviceWord();
  els.coverWord.textContent = word;
  els.coverWord.dataset.state = kind;
  els.coverSub.textContent = sub;

  els.factOnline.textContent = state.device.online ? (state.device.ready ? "在线" : "握手中") : "离线";
  els.factCards.textContent = state.device.cards ?? "—";
  els.factFps.textContent = state.device.fps ?? "—";
  els.fwLabel.textContent = state.device.fw ? `firmware ${state.device.fw}` : "firmware —";

  els.tocDot.dataset.on = state.device.online ? "1" : "0";
  els.tocState.textContent = state.device.online ? STATE_TEXT[state.device.state] ?? "在线" : "设备离线";

  const banner = $("#banner");
  banner.dataset.show = state.device.online ? "0" : "1";
  els.bannerText.textContent = "设备离线：门锁未连接服务端，远程操作暂不可用";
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
          <span class="row__idx">${String(a.userId).padStart(2, "0")}</span>
          <div class="row__main">
            <span class="row__title">${a.name}</span>
            <span class="row__meta">上班 <time>${a.in ? fmtTime(a.in) : "--"}</time> · 下班 <time>${a.out ? fmtTime(a.out) : "--"}</time></span>
          </div>
          <div class="row__actions"><span class="mono">${a.minutes == null ? "—" : a.minutes + " min"}</span></div>
        </div>`,
        )
        .join("")
    : `<p class="empty">今天还没有打卡记录。</p>`;

  // 按钮可用性：离线或非待机都禁用远程开锁（门锁会回 BUSY，这里提前拦下更直观）
  const canUnlock = state.device.online && state.device.state === 0 && state.authed;
  for (const btn of [els.unlockBtn, els.unlockBtn2]) btn.disabled = !canUnlock;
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
          ? `${fmtDate(r.ts)} ${fmtTime(r.ts)} · 时间待核`
          : `${fmtDate(r.ts)} ${fmtTime(r.ts)}`;
      const detail =
        [
          r.id ? `credential ${r.id}` : "",
          r.user && r.user !== "--" ? `user ${r.user}` : "",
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
          `<option value="${u.id}" ${String(selected ?? "") === String(u.id) ? "selected" : ""}>${escapeHtml(userLabel(u.id))}</option>`,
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
    state.users.map((u) => `<option value="${u.id}">${escapeHtml(userLabel(u.id))}</option>`).join("");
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
      state.users.map((u) => `<option value="${u.id}">${escapeHtml(userLabel(u.id))}</option>`).join("");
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
    btn.disabled = !state.authed || !state.device.online || on === null;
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
          <button class="btn btn--ghost" data-card-bind="${c.idx}" type="button">绑定</button>
          <button class="btn btn--danger" data-card-del="${c.idx}" type="button">删除</button>
        </div>
      </div>`;
        })
        .join("")
    : `<p class="empty">还没有登记卡片。</p>`;

  for (const btn of $$("[data-card-bind]", els.cardsList)) {
    btn.addEventListener("click", async () => {
      const idx = btn.dataset.cardBind;
      const sel = $(`[data-card-bind-sel="${idx}"]`, els.cardsList);
      const user = sel?.value ?? "";
      if (!user) {
        toast("请选择要绑定的用户", "err");
        return;
      }
      btn.disabled = true;
      const res = await link.cmd("CARDBIND", [idx, user]);
      toast(res.ok ? `第 ${Number(idx) + 1} 张卡已绑定用户 ${user}` : errText(res), res.ok ? "ok" : "err");
      await refreshCards();
      render();
    });
  }

  for (const btn of $$("[data-card-del]", els.cardsList)) {
    btn.addEventListener("click", async () => {
      const idx = Number(btn.dataset.cardDel);
      if (!confirm(`删除第 ${idx + 1} 张卡？`)) return;
      const res = await link.cmd("CARDDEL", [String(idx)]);
      toast(res.ok ? `已删除第 ${idx + 1} 张` : errText(res), res.ok ? "ok" : "err");
      await refreshCards();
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
      const page = btn.dataset.fpBind;
      const sel = $(`[data-fp-bind-sel="${page}"]`, els.fpsList);
      const user = sel?.value ?? "";
      if (!user) {
        toast("请选择要绑定的用户", "err");
        return;
      }
      btn.disabled = true;
      const res = await link.cmd("FPBIND", [page, user]);
      toast(res.ok ? `pageID ${page} 已绑定用户 ${user}` : errText(res), res.ok ? "ok" : "err");
      await refreshFps();
      render();
    });
  }

  for (const btn of $$("[data-fp-del]", els.fpsList)) {
    btn.addEventListener("click", async () => {
      const page = btn.dataset.fpDel;
      if (!confirm(`删除 pageID ${page} 的指纹？`)) return;
      btn.disabled = true;
      const res = await link.cmd("FPDEL", [page]);
      toast(res.ok ? `已删除 pageID ${page}` : errText(res), res.ok ? "ok" : "err");
      await refreshFps();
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

/** 使用安全随机源生成 6 位临时密码（无模偏差）。 */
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
        <span class="row__idx">${String(u.id).padStart(2, "0")}</span>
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
      const res = await link.cmd("USER", [btn.dataset.userRead]);
      toast(`${btn.dataset.userRead} → ${res.ok ? res.data : errText(res)}`, res.ok ? "ok" : "err");
    });
  }
  for (const btn of $$("[data-user-del]", els.usersList)) {
    btn.addEventListener("click", async () => {
      const id = btn.dataset.userDel;
      if (!confirm(`删除用户 ${id}？其名下卡片 / 指纹 / 用户密码会自动解绑（凭据本体保留）。`)) return;
      const res = await link.cmd("USER", ["DEL", id]);
      toast(res.ok ? `已删除用户 ${id}` : errText(res), res.ok ? "ok" : "err");
      refreshUsers();
      await Promise.all([refreshCards(), refreshFps(), refreshPassword()]);
      render();
    });
  }

  els.attendanceList.innerHTML = state.attendance.length
    ? state.attendance
        .map(
          (a) => `
      <div class="row">
        <span class="row__idx">${String(a.userId).padStart(2, "0")}</span>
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
          <span class="row__meta">${expired ? "已过期" : `剩余 ${Math.ceil(left / 60000)} 分钟`} · 次数 ${t.maxUses === 0 ? "不限" : `${t.left}/${t.maxUses}`}</span>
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
      const res = await link.cmd("TEMPPW", ["DEL", btn.dataset.tempDel]);
      toast(res.ok ? "已删除" : errText(res), res.ok ? "ok" : "err");
      await refreshTemps();
      render();
    });
  }
}

/* ── 事件绑定 ──────────────────────────────────────────────────────────── */
function bindEvents() {
  els.loginForm.addEventListener("submit", doLogin);
  els.logoutBtn.addEventListener("click", logout);

  els.unlockBtn.addEventListener("click", doUnlock);
  els.unlockBtn2.addEventListener("click", doUnlock);
  els.statBtn.addEventListener("click", async () => {
    await refreshStatus();
    toast("状态已刷新", "ok");
    render();
  });
  els.statBtn2.addEventListener("click", async () => {
    await refreshStatus();
    toast("状态已刷新", "ok");
    render();
  });

  els.formSetpw.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    const pin = els.inpSetpw.value.trim();
    const user = els.inpSetpwUser.value;
    if (!/^\d{6}$/.test(pin)) {
      toast("用户密码需为 6 位数字", "err");
      return;
    }
    const res = await simpleCmd(
      "SETPW",
      user ? [pin, user] : [pin],
      user ? `用户密码已更新并关联用户 ${user}` : "用户密码已更新（未关联用户）",
    );
    els.inpSetpw.value = "";
    if (res.ok) {
      await refreshPassword();
      pwSelectSyncedTo = undefined;
      render();
    }
  });
  els.formSetapw.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    await simpleCmd("SETAPW", [els.inpSetapw.value.trim()], "管理员密码已更新");
    els.inpSetapw.value = "";
  });

  els.peekOn.addEventListener("click", () => togglePeek("1"));
  els.peekOff.addEventListener("click", () => togglePeek("0"));

  els.cardAdd.addEventListener("click", async () => {
    const user = els.inpCardUser.value;
    if (user && !state.users.some((u) => String(u.id) === user)) {
      toast("请选择已存在的用户", "err");
      return;
    }
    const res = await link.cmd("CARDADD", user ? [user] : []);
    toast(
      res.ok
        ? `已进入录卡模式${user ? `（将绑定用户 ${user}）` : ""}，请在门锁上刷卡（30 秒）`
        : errText(res),
      res.ok ? "ok" : "err",
    );
    if (res.ok) els.inpCardUser.value = "";
    render();
  });
  els.cardClear.addEventListener("click", async () => {
    if (!confirm("清空全部卡片？此操作不可撤销。")) return;
    const res = await link.cmd("CARDCLR");
    toast(res.ok ? "卡片已清空" : errText(res), res.ok ? "ok" : "err");
    await refreshCards();
    render();
  });

  els.fpAdd.addEventListener("click", async () => {
    const res = await link.cmd("FPADD");
    toast(res.ok ? "已进入录指纹模式，请按压两次（30 秒）" : errText(res), res.ok ? "ok" : "err");
  });
  els.fpClear.addEventListener("click", async () => {
    if (!confirm("清空全部指纹？此操作不可撤销。")) return;
    const res = await link.cmd("FPCLR");
    toast(res.ok ? "指纹已清空" : errText(res), res.ok ? "ok" : "err");
    await refreshFps();
    render();
  });

  els.formRecords.addEventListener("submit", (ev) => {
    ev.preventDefault();
    link.send({
      type: "records",
      method: els.fMethod.value || undefined,
      result: els.fResult.value || undefined,
      user: els.fUser.value.trim() || undefined,
      limit: 200,
    });
  });
  els.fReset.addEventListener("click", () => {
    els.fMethod.value = "";
    els.fResult.value = "";
    els.fUser.value = "";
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
    const id = els.inpUserId.value.trim();
    const name = els.inpUserName.value.trim();
    if (!/^[1-9]\d?$/.test(id) || !name) {
      toast("请填写 1~99 的用户 ID 与姓名", "err");
      return;
    }
    const res = await link.cmd("USER", ["ADD", id, name]);
    if (res.ok) {
      // 服务端在 USER ADD 成功后同步用户表并广播 users
      toast(`用户 ${id} 已保存`, "ok");
      els.inpUserId.value = "";
      els.inpUserName.value = "";
    } else {
      toast(errText(res), "err");
    }
  });

  els.fpBind.addEventListener("click", async () => {
    const [pid, uid] = els.inpFpbind.value.trim().split(/\s+/);
    if (!pid || !uid) {
      toast("格式：pageID userID", "err");
      return;
    }
    const res = await link.cmd("FPBIND", [pid, uid]);
    toast(res.ok ? `pageID ${pid} 已绑定用户 ${uid}` : errText(res), res.ok ? "ok" : "err");
    if (res.ok) {
      els.inpFpbind.value = "";
      await refreshFps();
      render();
    }
  });

  els.inpAttDate.addEventListener("change", () => {
    state.attendanceDate = els.inpAttDate.value || todayKey();
    loadAttendance(state.attendanceDate);
  });
  els.attLoad.addEventListener("click", () => loadAttendance(state.attendanceDate));
  els.attExport.addEventListener("click", exportCsv);

  els.userListBtn.addEventListener("click", async () => {
    const res = await link.cmd("USER", ["LIST"]);
    els.userListOut.textContent = res.ok ? res.data : errText(res);
  });

  els.formTemp.addEventListener("submit", async (ev) => {
    ev.preventDefault();
    let pw = els.inpTempPw.value.trim();
    if (!pw) pw = randomPin();
    if (!/^\d{6}$/.test(pw)) {
      toast("临时密码需为 6 位数字", "err");
      return;
    }
    const expLocal = els.inpTempExp.value;
    const expire = expLocal ? Math.floor(new Date(expLocal).getTime() / 1000) : Math.floor(Date.now() / 1000) + 3600;
    const uses = els.inpTempUses.value.trim() || "1";
    const res = await link.cmd("TEMPPW", ["ADD", pw, String(expire), uses]);
    // 只在创建成功时回显一次 PIN，列表与后续读取只显示 ref
    toast(res.ok ? `临时密码 ${pw} 已生成（仅本次显示）` : errText(res), res.ok ? "ok" : "err");
    if (res.ok) els.inpTempPw.value = "";
    await refreshTemps();
    render();
  });
  els.tempListBtn.addEventListener("click", async () => {
    const res = await link.cmd("TEMPPW", ["LIST"]);
    toast(res.ok ? `门锁回报：${res.data}` : errText(res), res.ok ? "ok" : "err");
    await refreshTemps();
    render();
  });
  els.tempClear.addEventListener("click", async () => {
    if (!confirm("清空全部临时密码？")) return;
    const res = await link.cmd("TEMPPW", ["CLR"]);
    toast(res.ok ? "已清空" : errText(res), res.ok ? "ok" : "err");
    await refreshTemps();
    render();
  });

  // 键盘可达：Alt+1..9 切章节
  window.addEventListener("keydown", (ev) => {
    if (!ev.altKey || ev.ctrlKey || ev.metaKey) return;
    const n = Number(ev.key);
    if (n >= 1 && n <= CHAPTERS.length) {
      ev.preventDefault();
      goChapter(CHAPTERS[n - 1].id);
    }
  });

  window.addEventListener("hashchange", () => {
    const id = location.hash.replace("#", "");
    if (CHAPTERS.some((c) => c.id === id)) {
      state.chapter = id;
      renderToc();
    }
  });
}

async function simpleCmd(cmd, args, okText) {
  const res = await link.cmd(cmd, args);
  toast(res.ok ? okText : errText(res), res.ok ? "ok" : "err");
  return res;
}

/** 防窥开关：写入成功后重新读取门锁权威状态再渲染，避免页面停在旧值。 */
async function togglePeek(flag) {
  els.peekOn.disabled = true;
  els.peekOff.disabled = true;
  const res = await simpleCmd(
    "MODE",
    ["PEEK", flag],
    flag === "1" ? "防窥密码已开启" : "防窥密码已关闭",
  );
  if (res.ok) await refreshPeek();
  render();
}

async function doUnlock() {
  for (const btn of [els.unlockBtn, els.unlockBtn2]) btn.disabled = true;
  const res = await link.cmd("UNLOCK");
  toast(res.ok ? "远程开锁成功" : errText(res), res.ok ? "ok" : "err");
  setTimeout(async () => {
    await refreshStatus();
    render();
  }, 400);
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
      dropAuth(m.msg || "会话已失效，请重新登录");
      toast(m.msg || "会话已失效，请重新登录", "err");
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
    state.device = { ...state.device, ...m, state: m.state ?? state.device.state };
    render();
    if (!state.authed && state.device.online && state.device.ready && link.hasSession() && !state.resuming) {
      tryResume();
    }
  });

  link.on("event", (m) => {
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
    state.records = m.items ?? [];
    render();
  });

  link.on("attendance", (m) => {
    state.attendance = m.items ?? [];
    state.attendanceDate = m.date ?? state.attendanceDate;
    if (els.inpAttDate.value !== state.attendanceDate) els.inpAttDate.value = state.attendanceDate;
    render();
  });

  link.on("users", (m) => {
    state.users = (m.items ?? []).slice().sort((a, b) => a.id - b.id);
    render();
  });

  link.on("labels", (m) => {
    state.labels = { cards: m.cards ?? {}, fps: m.fps ?? {}, users: m.users ?? {} };
    // 服务端还存了用户姓名（labels.users）
    for (const [id, name] of Object.entries(state.labels.users)) {
      const cur = state.users.find((u) => String(u.id) === String(id));
      if (cur) cur.name = name;
      else state.users.push({ id: Number(id), name, createdAt: Date.now() });
    }
    state.users.sort((a, b) => a.id - b.id);
    render();
  });

  link.on("logs", (m) => {
    state.logs = m.items ?? [];
    renderLogs();
  });

  link.on("log", (m) => {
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

  renderToc();
  showGateHint();
  link.connect();
}

function toLocalInput(d) {
  const p = (n) => String(n).padStart(2, "0");
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())}T${p(d.getHours())}:${p(d.getMinutes())}`;
}

boot();
