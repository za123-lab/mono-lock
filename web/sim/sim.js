// 门锁实验台 · 固件模拟器前端（docs/28）。
// 数据来自本机 Node 桥（/sim/ws）转发的 SIM-1 固件 C 进程 stdout JSON。
// 本页不推算开锁结果、不直写 unlock；一切状态只渲染进程回报。
// 卡片/手指只是“模拟输入设备”：只发送 card present/remove、finger match/miss/none，结果由固件 C 裁决。

const $ = (sel, root = document) => root.querySelector(sel);

const els = {
  modeTag: $("#mode-tag"),
  connDot: $("#conn-dot"),
  connText: $("#conn-text"),
  stateWord: $("#state-word"),
  countdown: $("#countdown"),
  doorWord: $("#door-word"),
  lockStage: $("#lock-stage"),
  lockface: $("#lockface"),
  lockDevice: $("#lock-device"),
  boltLabel: $("#bolt-label"),
  stopOverlay: $("#stop-overlay"),
  restartBtn: $("#restart-btn"),
  keypad: $("#keypad"),
  cardPad: $("#card-pad"),
  cardWallet: $("#card-wallet"),
  walletDeck: $("#wallet-deck"),
  fpHit: $("#fp-hit"),
  fpPicker: $("#fp-picker"),
  fpClose: $("#fp-picker-close"),
  fpAnim: $("#fp-anim"),
  envDoor: $("#env-door"),
  envTime: $("#env-time"),
  beepVal: $("#beep-val"),
  ledVal: $("#led-val"),
  backlog: $("#backlog"),
  pauseBtn: $("#pause-btn"),
  recentList: $("#recent-list"),
  debugToggle: $("#debug-toggle"),
  debug: $("#debug"),
  rawOut: $("#raw-out"),
  rawForm: $("#raw-form"),
  rawInput: $("#raw-input"),
  dSeq: $("#d-seq"),
  dNow: $("#d-now"),
  dAuthCode: $("#d-auth-code"),
  dFail: $("#d-fail"),
  dAttempts: $("#d-attempts"),
  dDeny: $("#d-deny"),
  dDeadline: $("#d-deadline"),
  dVoice: $("#d-voice"),
};

const STATE_WORD = { IDLE: "待机", UNLOCKED: "已授权", DENIED: "验证失败", LOCKOUT: "暂时锁定" };
const DOOR_WORD = { unknown: "门态未知", closed: "门已关", open: "门已开" };
const LED_WORD = { off: "灭", red: "红", green: "绿", blue: "蓝", yellow: "黄", cyan: "青", magenta: "紫", white: "白" };
const METHOD_WORD = { P: "密码", R: "刷卡", F: "指纹", T: "临时密码", U: "远程" };

/* 五张演示卡：命令与固件 SIM-1 的 `card present <A|B|C|D|11223344>` 对应。 */
const CARDS = [
  { id: "A", cmd: "A", tone: "a", name: "卡 A", meta: "已登记", num: "NO. A" },
  { id: "B", cmd: "B", tone: "b", name: "卡 B", meta: "已登记", num: "NO. B" },
  { id: "C", cmd: "C", tone: "c", name: "卡 C", meta: "已登记", num: "NO. C" },
  { id: "D", cmd: "D", tone: "d", name: "卡 D", meta: "已登记", num: "NO. D" },
  { id: "X", cmd: "11223344", tone: "x", name: "陌生卡", meta: "未登记", num: "1122 3344" },
];
const CARD_BY_ID = Object.fromEntries(CARDS.map((c) => [c.id, c]));

const CHIP_SVG =
  '<svg viewBox="0 0 30 22" aria-hidden="true"><rect x="1" y="1" width="28" height="20" rx="4"/>' +
  '<path d="M4 8h22M4 14h22M10 1v20M20 1v20M11 8h8v6h-8z"/></svg>';
const WAVE_SVG =
  '<svg viewBox="0 0 24 24" aria-hidden="true"><g fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round">' +
  '<path d="M5.5 9.2a7 7 0 0 1 0 5.6M9.2 7.4a10.5 10.5 0 0 1 0 9.2M12.9 5.6a14 14 0 0 1 0 12.8"/></g></svg>';

const state = {
  alive: false,
  paused: false,
  present: false,
  instance: null,
  last: null,
  logs: [],
  readyLogged: false,
  /* 卡片身份仅本窗口知道自己贴的那张；其他窗口/重连后只显示通用贴卡。 */
  localCardId: null,
  pendingPresentId: null,
  padKey: "",
  cardLock: false,
  fpOpen: false,
  fpBusy: false,
};
let pendingTimer = 0;
let cardLockTimer = 0;
let fpTimers = [];

/* ── 工具 ─────────────────────────────────────────── */
function pad2(n) {
  return String(n).padStart(2, "0");
}
function fmtClock(ms) {
  const total = Math.floor((ms || 0) / 1000);
  return `${pad2(Math.floor(total / 3600))}:${pad2(Math.floor((total % 3600) / 60))}:${pad2(total % 60)}`;
}
function toast(text) {
  let box = document.getElementById("sim-toast");
  if (!box) {
    box = document.createElement("div");
    box.id = "sim-toast";
    box.style.cssText =
      "position:fixed;right:20px;bottom:20px;max-width:320px;background:#12110f;color:#f6f4ef;padding:8px 12px;" +
      "border-radius:3px;font-size:13px;z-index:120;opacity:0;transition:opacity .16s";
    document.body.appendChild(box);
  }
  box.textContent = text;
  box.style.opacity = "1";
  clearTimeout(box._t);
  box._t = setTimeout(() => (box.style.opacity = "0"), 3400);
}
function prefersReducedMotion() {
  return Boolean(window.matchMedia && window.matchMedia("(prefers-reduced-motion: reduce)").matches);
}

/* ── WebSocket ────────────────────────────────────── */
const wsUrl = `${location.protocol === "https:" ? "wss:" : "ws:"}//${location.host}/sim/ws`;
let ws = null;
let retry = 0;
let closedByUser = false;

function connect() {
  setConn(false, "连接中…");
  try {
    ws = new WebSocket(wsUrl);
  } catch {
    scheduleReconnect();
    return;
  }
  ws.addEventListener("open", () => {
    retry = 0;
    setConn(true, "已连接");
    ws.send(JSON.stringify({ type: "cmd", line: "status" }));
  });
  ws.addEventListener("message", (ev) => {
    let m;
    try {
      m = JSON.parse(ev.data);
    } catch {
      return;
    }
    onMessage(m);
  });
  ws.addEventListener("close", () => {
    setAlive(false);
    setConn(false, "已断开");
    if (closedByUser) return;
    scheduleReconnect();
  });
  ws.addEventListener("error", () => {
    // close 事件会跟随，统一在 close 里重连
  });
}

function scheduleReconnect() {
  retry += 1;
  const delay = Math.min(500 * 2 ** Math.min(retry, 4), 5000);
  setConn(false, `连接已断开，正在重连…（${Math.round(delay / 1000)}s）`);
  if (retry === 3) {
    toast(`连不上本机桥。若内置浏览器受限，请用系统浏览器打开 ${location.origin}/sim/index.html`);
  }
  setTimeout(() => {
    if (!closedByUser) connect();
  }, delay);
}

function wsOpen() {
  return Boolean(ws && ws.readyState === WebSocket.OPEN);
}

function onMessage(m) {
  if (!m || typeof m !== "object") return;
  switch (m.type) {
    case "hello":
      if (m.simError) setConn(false, m.simError);
      applyServerState({
        alive: Boolean(m.simAlive),
        paused: Boolean(m.paused),
        cardPresent: Boolean(m.cardPresent),
        instance: m.instance,
      });
      break;
    case "state":
      applyServerState(m);
      break;
    case "sim":
      if (!state.alive) setAlive(true);
      applySnapshot(m.data);
      break;
    case "simdown":
      setAlive(false);
      if (m.error) toast(m.error);
      break;
    case "error":
      toast(m.msg || "模拟器错误");
      break;
    default:
      break;
  }
}

/* 暂停、持卡与实例代次只认桥广播，所有窗口保持一致。 */
function applyServerState(m) {
  if (m.instance !== undefined && m.instance !== state.instance) {
    resetInstance();
    state.instance = m.instance;
  }
  if (typeof m.paused === "boolean") state.paused = m.paused;
  if (typeof m.cardPresent === "boolean") {
    const next = m.cardPresent;
    if (next) {
      if (state.pendingPresentId) {
        /* 本窗口刚发出的贴卡：可确认身份 */
        state.localCardId = state.pendingPresentId;
        state.pendingPresentId = null;
        clearTimeout(pendingTimer);
      }
      /* 否则保持 localCardId 为空（其他窗口贴卡/重连恢复）→ 通用贴卡，不猜卡号 */
      state.cardLock = false;
    } else {
      state.localCardId = null;
      if (!state.pendingPresentId) {
        state.cardLock = false;
        clearTimeout(pendingTimer);
      }
    }
    state.present = next;
    syncCards();
  }
  if (typeof m.alive === "boolean") setAlive(m.alive);
  updatePauseUI();
}

/* 新 C 实例：丢弃上一实例的快照、日志、持卡显示、手指选择与动画，等待新快照重建。 */
function resetInstance() {
  clearPendingCard();
  cancelDrag();
  cancelFingerAction();
  closePicker();
  state.last = null;
  state.paused = false;
  state.present = false;
  state.localCardId = null;
  state.padKey = "";
  state.logs = [];
  state.readyLogged = false;
  els.recentList.innerHTML = "";
  els.rawOut.textContent = "";
  els.stateWord.dataset.state = "idle";
  els.stateWord.textContent = STATE_WORD.IDLE;
  els.countdown.textContent = "—";
  els.doorWord.textContent = DOOR_WORD.unknown;
  els.envDoor.textContent = "未知";
  els.lockface.dataset.state = "idle";
  els.lockface.dataset.door = "unknown";
  els.boltLabel.textContent = "锁舌已伸出";
  els.envTime.textContent = "--:--";
  els.beepVal.textContent = "静止";
  els.ledVal.textContent = "灭";
  for (const el of [els.dSeq, els.dNow, els.dAuthCode, els.dFail, els.dAttempts, els.dDeny, els.dDeadline, els.dVoice]) {
    el.textContent = "—";
  }
  for (const b of document.querySelectorAll("button[data-door]")) b.classList.remove("is-active");
  updatePauseUI();
  syncCards();
}

function rawSend(line) {
  if (!wsOpen()) return false;
  if (!state.alive) return false;
  ws.send(JSON.stringify({ type: "cmd", line }));
  return true;
}

function send(line) {
  if (!wsOpen()) {
    toast("桥未连接");
    return false;
  }
  if (!state.alive) {
    toast("模拟器未运行，请先重新启动");
    return false;
  }
  ws.send(JSON.stringify({ type: "cmd", line }));
  return true;
}

function setConn(ok, text) {
  els.connDot.dataset.on = ok ? "1" : "0";
  els.connText.textContent = text;
}

const DEVICE_CONTROLS =
  "#keypad [data-key], button[data-door], [data-adv], #pause-btn, #raw-input, #raw-form button[type='submit'], " +
  "#fp-hit, #fp-picker .finger-opt, #wallet-deck .ic-card, #card-pad .pad-card";

function applyDisabled(disabled) {
  for (const el of document.querySelectorAll(DEVICE_CONTROLS)) el.disabled = disabled;
}

function setAlive(alive) {
  const was = state.alive;
  state.alive = alive;
  els.modeTag.dataset.on = alive ? "1" : "0";
  els.stopOverlay.hidden = alive;
  if (!alive) {
    cancelDrag();
    cancelFingerAction();
    closePicker();
    clearPendingCard();
    state.present = false;
    state.localCardId = null;
    state.padKey = "";
    syncCards();
  }
  applyDisabled(!alive);
  if (!alive) return;
  if (!was || !state.readyLogged) {
    if (!state.readyLogged) {
      state.readyLogged = true;
      pushLog(fmtClock(state.last?.nowMs ?? 0), "模拟器就绪（SIM-1）", "");
    }
  }
}

function updatePauseUI() {
  els.pauseBtn.textContent = state.paused ? "继续计时" : "暂停计时";
  els.pauseBtn.setAttribute("aria-pressed", String(state.paused));
}

/* ── 渲染 ─────────────────────────────────────────── */
function applySnapshot(d) {
  if (!d || typeof d !== "object") return;
  state.last = d;
  if (d.event && d.event !== "snapshot") appendEvent(d);
  renderDebug(d);

  // 暂停只停止桥的自动推进；C 返回的快照与手动步进结果始终渲染。
  const auth = String(d.authState || "IDLE");
  const st = auth.toLowerCase();
  els.stateWord.dataset.state = st;
  els.stateWord.textContent = STATE_WORD[auth] || auth;

  els.countdown.textContent = countdownText(d, auth);
  const doorTxt = DOOR_WORD[d.door] || "门态未知";
  els.doorWord.textContent = doorTxt;
  els.envDoor.textContent = doorTxt;
  els.lockface.dataset.state = st;
  els.lockface.dataset.door = String(d.door || "unknown");
  els.boltLabel.textContent = auth === "UNLOCKED" ? "锁舌已收回" : "锁舌已伸出";

  els.envTime.textContent = `运行 ${fmtClock(d.nowMs)}`;
  els.beepVal.textContent = d.beep === "on" ? "鸣响" : "静止";
  els.ledVal.textContent = LED_WORD[d.rgb] || "灭";
  for (const b of document.querySelectorAll("button[data-door]")) {
    const on = (d.door === "open" && b.dataset.door === "near") || (d.door === "closed" && b.dataset.door === "far");
    b.classList.toggle("is-active", on);
  }
}

function countdownText(d, auth) {
  const rem = Math.max(0, (d.deadlineMs || 0) - (d.nowMs || 0));
  if (auth === "UNLOCKED") return `还剩 ${(rem / 1000).toFixed(1)} 秒`;
  if (auth === "LOCKOUT") return `锁定剩余 ${Math.ceil(rem / 1000)} 秒`;
  if (auth === "DENIED") return "验证失败，2 秒后回待机";
  return "等待认证";
}

function renderDebug(d) {
  els.dSeq.textContent = d.seq ?? "—";
  els.dNow.textContent = fmtClock(d.nowMs);
  els.dAuthCode.textContent = d.authCode ?? "—";
  els.dFail.textContent = d.failCount ?? "—";
  els.dAttempts.textContent = d.attempts ?? "—";
  els.dDeny.textContent = d.denyCount ?? "—";
  els.dDeadline.textContent = d.deadlineMs ?? "—";
  els.dVoice.textContent = d.voice ?? "—";
  els.rawOut.textContent = JSON.stringify(d, null, 2);
}

/* ── 最近动作 ─────────────────────────────────────── */
function appendEvent(d) {
  const t = fmtClock(d.nowMs || 0);
  let text = "";
  let cls = "";
  switch (d.event) {
    case "unlock":
      text = "开锁通知（授权）";
      cls = "ok";
      break;
    case "attempt": {
      const [m, ok] = String(d.detail || "").split(":");
      text = `${METHOD_WORD[m] || "认证"}${ok === "1" ? " 通过" : " 拒绝"}`;
      cls = ok === "1" ? "ok" : "no";
      break;
    }
    case "auth":
      text = `状态 → ${STATE_WORD[d.detail] || d.detail}`;
      cls = d.detail === "UNLOCKED" ? "ok" : d.detail === "DENIED" || d.detail === "LOCKOUT" ? "no" : "";
      break;
    case "door":
      text = `门磁 → ${d.detail === "closed" ? "关门" : d.detail === "open" ? "开门" : d.detail}`;
      break;
    default:
      return; // beep/rgb/voice 只在调试栏显示，避免刷屏
  }
  pushLog(t, text, cls);
}

function pushLog(t, text, cls) {
  state.logs.push({ t, text, cls });
  if (state.logs.length > 8) state.logs.shift();
  els.recentList.innerHTML = "";
  for (const item of state.logs.slice().reverse()) {
    const li = document.createElement("li");
    const tEl = document.createElement("span");
    tEl.className = "t mono";
    tEl.textContent = item.t;
    const xEl = document.createElement("span");
    if (item.cls) xEl.className = item.cls;
    xEl.textContent = item.text;
    li.append(tEl, xEl);
    els.recentList.appendChild(li);
  }
}

/* ── 实体 IC 卡包与感应区 ─────────────────────────── */

function cardFaceHTML(card) {
  return (
    '<span class="card-face">' +
    '<span class="card-face__row">' +
    '<span class="card-face__ident">' +
    `<span class="card-face__name">${card.name}</span>` +
    `<span class="card-face__meta">${card.meta}</span>` +
    "</span>" +
    `<span class="card-face__chip" aria-hidden="true">${CHIP_SVG}</span>` +
    `<span class="card-face__wave" aria-hidden="true">${WAVE_SVG}</span>` +
    "</span>" +
    `<span class="card-face__num mono">${card.num}</span>` +
    "</span>"
  );
}

function genericFaceHTML() {
  return (
    '<span class="card-face card-face--generic">' +
    `<span class="card-face__wave" aria-hidden="true">${WAVE_SVG}</span>` +
    '<span class="card-face__name">已贴卡</span>' +
    '<span class="card-face__meta">点击移开</span>' +
    "</span>"
  );
}

function buildWallet() {
  els.walletDeck.innerHTML = "";
  CARDS.forEach((card, i) => {
    const btn = document.createElement("button");
    btn.type = "button";
    btn.className = "ic-card";
    btn.dataset.card = card.id;
    btn.dataset.tone = card.tone;
    btn.style.setProperty("--i", String(i));
    btn.setAttribute("aria-label", `${card.name}，${card.meta}，点击贴到感应区，或拖到锁面感应区`);
    btn.innerHTML = cardFaceHTML(card);
    btn.addEventListener("pointerdown", (e) => onCardPointerDown(e, btn, card.id, false));
    els.walletDeck.appendChild(btn);
  });
}

function clearPendingCard() {
  clearTimeout(pendingTimer);
  clearTimeout(cardLockTimer);
  state.pendingPresentId = null;
  state.cardLock = false;
}

function armPendingTimer() {
  clearTimeout(pendingTimer);
  pendingTimer = setTimeout(() => {
    state.pendingPresentId = null;
    state.cardLock = false;
  }, 2600);
}

function armCardLock() {
  clearTimeout(cardLockTimer);
  cardLockTimer = setTimeout(() => {
    state.cardLock = false;
  }, 900);
}

function renderPad() {
  const localId = state.present ? state.localCardId : null;
  const key = !state.present ? "" : localId || "generic";
  const existing = els.cardPad.querySelector(".pad-card");
  /* 仅当缓存键与真实 DOM 一致时才跳过重建：复位/停止流程会先清空 padKey，不能留下旧卡。 */
  if (key === state.padKey && (key === "" ? !existing : Boolean(existing))) {
    if (existing) existing.disabled = !state.alive;
    return;
  }
  state.padKey = key;
  els.cardPad.innerHTML = "";
  els.lockface.dataset.card = state.present ? "1" : "0";
  if (!key) return;

  const card = localId ? CARD_BY_ID[localId] : null;
  const btn = document.createElement("button");
  btn.type = "button";
  btn.className = "pad-card";
  if (card) {
    btn.dataset.card = card.id;
    btn.dataset.tone = card.tone;
    btn.setAttribute("aria-label", `${card.name} 已贴在感应区，点击移开，或拖离感应区`);
    btn.innerHTML = cardFaceHTML(card);
    btn.addEventListener("pointerdown", (e) => onCardPointerDown(e, btn, card.id, true));
  } else {
    btn.classList.add("pad-card--generic");
    btn.setAttribute("aria-label", "卡片已贴靠在感应区（其他窗口持卡），点击移开");
    btn.innerHTML = genericFaceHTML();
    btn.addEventListener("pointerdown", (e) => onCardPointerDown(e, btn, null, true));
  }
  btn.disabled = !state.alive;
  els.cardPad.appendChild(btn);
}

function syncCards() {
  const localId = state.present ? state.localCardId : null;
  for (const btn of els.walletDeck.querySelectorAll(".ic-card")) {
    const away = Boolean(localId && btn.dataset.card === localId);
    btn.classList.toggle("is-away", away);
    btn.tabIndex = away ? -1 : 0;
    btn.disabled = !state.alive;
  }
  renderPad();
}

function presentCard(cardId) {
  if (!state.alive || state.cardLock) return;
  if (!wsOpen()) {
    toast("桥未连接");
    return;
  }
  const card = CARD_BY_ID[cardId];
  if (!card) return;
  if (state.present && state.localCardId === cardId) return; // 同一张卡持续贴靠：不重复发
  state.cardLock = true;
  if (state.present) {
    /* 换卡：先移开上一张，再贴新卡；两次都只发一条真实命令 */
    if (!rawSend("card remove")) {
      state.cardLock = false;
      return;
    }
    state.localCardId = null;
  }
  state.pendingPresentId = cardId;
  if (!rawSend(`card present ${card.cmd}`)) {
    state.pendingPresentId = null;
    state.cardLock = false;
    return;
  }
  armPendingTimer();
  armCardLock();
}

function removeCard() {
  if (!state.alive || state.cardLock || !state.present) return;
  if (!wsOpen()) {
    toast("桥未连接");
    return;
  }
  state.cardLock = true;
  state.pendingPresentId = null;
  clearTimeout(pendingTimer);
  if (!rawSend("card remove")) {
    state.cardLock = false;
    return;
  }
  armCardLock();
}

/* ── 拖拽（鼠标/触屏）；点击是主入口，拖拽是增强 ───── */
let drag = null;
let suppressEl = null;
let suppressTimer = 0;

function suppressNextClick(el) {
  suppressEl = el;
  clearTimeout(suppressTimer);
  suppressTimer = setTimeout(() => {
    suppressEl = null;
  }, 400);
}

function consumeSuppressed(el) {
  if (suppressEl && suppressEl === el) {
    suppressEl = null;
    return true;
  }
  return false;
}

function pointInPad(x, y) {
  const r = els.cardPad.getBoundingClientRect();
  const slop = 4;
  return x >= r.left - slop && x <= r.right + slop && y >= r.top - slop && y <= r.bottom + slop;
}

function padCardTargetRect() {
  const r = els.cardPad.getBoundingClientRect();
  const w = r.width * (140 / 236);
  const h = r.height * (88 / 96);
  return { left: r.left + (r.width - w) / 2, top: r.top + (r.height - h) / 2, width: w, height: h };
}

function makeGhost(cardId, rect) {
  const ghost = document.createElement("div");
  ghost.className = "drag-ghost";
  const card = cardId ? CARD_BY_ID[cardId] : null;
  if (card) {
    ghost.dataset.tone = card.tone;
    ghost.innerHTML = cardFaceHTML(card);
  } else {
    ghost.dataset.tone = "g";
    ghost.innerHTML = genericFaceHTML();
  }
  ghost.style.width = `${rect.width}px`;
  ghost.style.height = `${rect.height}px`;
  document.body.appendChild(ghost);
  return ghost;
}

function positionGhost(ghost, x, y, w, h) {
  ghost.style.transform = `translate3d(${x - w / 2}px, ${y - h / 2}px, 0) rotate(-2deg) scale(1.04)`;
}

function animateGhostTo(ghost, rect, done) {
  if (!ghost || !ghost.isConnected) {
    done?.();
    return;
  }
  let finished = false;
  const finish = () => {
    if (finished) return;
    finished = true;
    if (ghost.isConnected) ghost.remove();
    done?.();
  };
  if (prefersReducedMotion() || typeof ghost.animate !== "function") {
    finish();
    return;
  }
  const gw = ghost.offsetWidth;
  const gh = ghost.offsetHeight;
  const cx = rect.left + rect.width / 2;
  const cy = rect.top + rect.height / 2;
  const scale = rect.width / gw;
  const current = ghost.style.transform || "translate3d(0px, 0px, 0)";
  const target = `translate3d(${cx - gw / 2}px, ${cy - gh / 2}px, 0) rotate(0deg) scale(${scale})`;
  try {
    const anim = ghost.animate(
      [
        { transform: current, opacity: 1 },
        { transform: target, opacity: 0.88 },
      ],
      { duration: 200, easing: "cubic-bezier(0.2, 0.7, 0.2, 1)", fill: "forwards" }
    );
    anim.addEventListener("finish", finish);
    anim.addEventListener("cancel", finish);
  } catch {
    finish();
    return;
  }
  setTimeout(finish, 360);
}

function onCardPointerDown(e, el, cardId, fromPad) {
  if (drag) return;
  if (e.pointerType === "mouse" && e.button !== 0) return;
  if (!state.alive || el.disabled) return;
  drag = {
    id: e.pointerId,
    el,
    cardId,
    fromPad,
    startX: e.clientX,
    startY: e.clientY,
    rect: el.getBoundingClientRect(),
    moved: false,
    ghost: null,
    overPad: false,
  };
  window.addEventListener("pointermove", onDragMove, { passive: false });
  window.addEventListener("pointerup", onDragEnd);
  window.addEventListener("pointercancel", onDragCancel);
}

function onDragMove(e) {
  if (!drag || e.pointerId !== drag.id) return;
  const dx = e.clientX - drag.startX;
  const dy = e.clientY - drag.startY;
  if (!drag.moved) {
    if (Math.hypot(dx, dy) < 7) return;
    drag.moved = true;
    e.preventDefault();
    drag.el.classList.add("is-dragging");
    if (drag.fromPad) drag.el.classList.add("is-lifted");
    drag.ghost = makeGhost(drag.cardId, drag.rect);
    document.body.classList.add("is-card-dragging");
  }
  e.preventDefault();
  positionGhost(drag.ghost, e.clientX, e.clientY, drag.rect.width, drag.rect.height);
  const over = pointInPad(e.clientX, e.clientY);
  if (over !== drag.overPad) {
    drag.overPad = over;
    els.cardPad.classList.toggle("is-target", over);
  }
}

function cleanupDragListeners() {
  window.removeEventListener("pointermove", onDragMove);
  window.removeEventListener("pointerup", onDragEnd);
  window.removeEventListener("pointercancel", onDragCancel);
}

function cancelDrag() {
  if (!drag) return;
  const d = drag;
  cleanupDragListeners();
  drag = null;
  els.cardPad.classList.remove("is-target");
  document.body.classList.remove("is-card-dragging");
  d.el.classList.remove("is-dragging", "is-lifted");
  if (d.ghost) animateGhostTo(d.ghost, d.rect, () => d.ghost.remove());
}

function onDragCancel(e) {
  if (!drag || (e && e.pointerId !== drag.id)) return;
  cancelDrag();
}

function onDragEnd(e) {
  if (!drag || e.pointerId !== drag.id) return;
  const d = drag;
  cleanupDragListeners();
  drag = null;
  els.cardPad.classList.remove("is-target");
  document.body.classList.remove("is-card-dragging");
  if (!d.moved) return; // 未移动：交给原生 click 处理

  const over = pointInPad(e.clientX, e.clientY);
  d.el.classList.remove("is-dragging");
  suppressNextClick(d.el);
  if (over && d.fromPad) {
    /* 从感应区拿起又放回感应区：不产生新命令，幽灵卡落回后恢复实体卡 */
    animateGhostTo(d.ghost, d.el.getBoundingClientRect(), () => {
      d.ghost.remove();
      d.el.classList.remove("is-lifted");
    });
    return;
  }
  d.el.classList.remove("is-lifted");
  if (over) {
    const target = padCardTargetRect();
    presentCard(d.cardId);
    animateGhostTo(d.ghost, target, () => d.ghost.remove());
  } else if (d.fromPad) {
    /* 拖离感应区：移卡并回到卡包 */
    const packEl = d.cardId ? els.walletDeck.querySelector(`.ic-card[data-card="${d.cardId}"]`) : null;
    const back = packEl ? packEl.getBoundingClientRect() : d.rect;
    removeCard();
    animateGhostTo(d.ghost, back, () => d.ghost.remove());
  } else {
    /* 拖到感应区之外：自动归位，不发命令 */
    animateGhostTo(d.ghost, d.rect, () => d.ghost.remove());
  }
}

/* ── 指纹识别器与仿真手指 ─────────────────────────── */

function focusableFingerOpts() {
  return [...els.fpPicker.querySelectorAll(".finger-opt")].filter((b) => !b.disabled);
}

function positionFpPicker() {
  if (!state.fpOpen) return;
  if (!window.matchMedia("(min-width: 1220px)").matches) {
    els.fpPicker.style.left = "";
    els.fpPicker.style.top = "";
    els.fpPicker.style.removeProperty("--caret-y");
    return;
  }
  const lf = els.lockface.getBoundingClientRect();
  const dev = els.lockDevice.getBoundingClientRect();
  const hit = els.fpHit.getBoundingClientRect();
  const pw = els.fpPicker.offsetWidth;
  const ph = els.fpPicker.offsetHeight;
  const left = dev.right - lf.left + 16;
  const centerY = hit.top + hit.height / 2 - lf.top;
  let top = centerY - ph / 2;
  top = Math.max(6, Math.min(top, els.lockface.offsetHeight - ph - 6));
  els.fpPicker.style.left = `${Math.round(left)}px`;
  els.fpPicker.style.top = `${Math.round(top)}px`;
  const caretY = Math.max(18, Math.min(ph - 18, centerY - top));
  els.fpPicker.style.setProperty("--caret-y", `${Math.round(caretY)}px`);
}

function openPicker() {
  if (!state.alive || state.fpOpen || state.fpBusy) return;
  state.fpOpen = true;
  els.fpPicker.hidden = false;
  els.fpHit.setAttribute("aria-expanded", "true");
  positionFpPicker();
  const first = focusableFingerOpts()[0];
  first?.focus({ preventScroll: true });
}

function closePicker({ restoreFocus = false } = {}) {
  if (!state.fpOpen) return;
  state.fpOpen = false;
  els.fpPicker.hidden = true;
  els.fpHit.setAttribute("aria-expanded", "false");
  if (restoreFocus && state.alive) els.fpHit.focus({ preventScroll: true });
}

function clearFpTimers() {
  for (const t of fpTimers) clearTimeout(t);
  fpTimers = [];
}

function showFpAnim(show) {
  /* SVGElement 没有 HTMLElement 的 hidden IDL 属性，直接操作 hidden 特性 */
  if (show) els.fpAnim.removeAttribute("hidden");
  else els.fpAnim.setAttribute("hidden", "");
}

function cancelFingerAction() {
  clearFpTimers();
  state.fpBusy = false;
  showFpAnim(false);
  els.fpAnim.classList.remove("is-run");
  els.lockface.classList.remove("is-scanning");
}

function finishFingerAction() {
  clearFpTimers();
  state.fpBusy = false;
  showFpAnim(false);
  els.fpAnim.classList.remove("is-run");
  els.lockface.classList.remove("is-scanning");
}

function startFingerAction(kind) {
  if (!state.alive || state.fpBusy) return;
  if (!wsOpen()) {
    toast("桥未连接");
    return;
  }
  state.fpBusy = true;
  if (prefersReducedMotion()) {
    /* 减少动态效果：不播放手指动画，仍只发一次真实命令 */
    rawSend(`finger ${kind}`);
    fpTimers.push(
      setTimeout(() => {
        state.fpBusy = false;
        fpTimers = [];
      }, 220)
    );
    return;
  }
  showFpAnim(true);
  els.fpAnim.classList.remove("is-run");
  void els.fpAnim.getBoundingClientRect();
  els.fpAnim.classList.add("is-run");
  fpTimers = [];
  fpTimers.push(
    setTimeout(() => {
      if (state.fpBusy) els.lockface.classList.add("is-scanning");
    }, 300)
  );
  fpTimers.push(
    setTimeout(() => {
      if (state.alive && state.fpBusy) rawSend(`finger ${kind}`);
    }, 330)
  );
  fpTimers.push(
    setTimeout(() => {
      els.lockface.classList.remove("is-scanning");
    }, 800)
  );
  fpTimers.push(
    setTimeout(() => {
      finishFingerAction();
    }, 930)
  );
}

function selectFinger(kind, ev) {
  if (!state.alive || state.fpBusy) return;
  if (!wsOpen()) {
    toast("桥未连接");
    return;
  }
  const fromKeyboard = Boolean(ev && ev.detail === 0);
  closePicker({ restoreFocus: false });
  startFingerAction(kind);
  if (fromKeyboard && state.alive) {
    /* 键盘选择后把焦点还给识别器，便于连续键盘操作；鼠标选择交给 document 统一释放焦点 */
    setTimeout(() => {
      if (state.alive) els.fpHit.focus({ preventScroll: true });
    }, 0);
  } else if (document.activeElement && els.fpPicker.contains(document.activeElement)) {
    document.activeElement.blur();
  }
}

/* ── 交互绑定 ─────────────────────────────────────── */

/* 键帽短时橙色反馈；只做样式，不新增命令入口。 */
function flashKey(btn) {
  if (!btn || btn.disabled) return;
  btn.classList.add("is-pressed");
  clearTimeout(btn._pressTimer);
  btn._pressTimer = setTimeout(() => btn.classList.remove("is-pressed"), 130);
}

els.keypad.addEventListener("click", (e) => {
  const btn = e.target.closest("[data-key]");
  if (!btn) return;
  if (send(`key ${btn.dataset.key}`)) flashKey(btn);
});

els.walletDeck.addEventListener("click", (e) => {
  const btn = e.target.closest(".ic-card");
  if (!btn || btn.classList.contains("is-away")) return;
  if (consumeSuppressed(btn)) return;
  if (!state.alive) return;
  presentCard(btn.dataset.card);
  if (!prefersReducedMotion()) {
    const rect = btn.getBoundingClientRect();
    const ghost = makeGhost(btn.dataset.card, rect);
    ghost.style.transform = `translate3d(${rect.left}px, ${rect.top}px, 0) rotate(-3deg)`;
    animateGhostTo(ghost, padCardTargetRect(), () => ghost.remove());
  }
});

els.cardPad.addEventListener("click", (e) => {
  const btn = e.target.closest(".pad-card");
  if (!btn) return;
  if (consumeSuppressed(btn)) return;
  if (!state.alive) return;
  removeCard();
});

els.fpHit.addEventListener("click", () => {
  if (!state.alive || state.fpBusy) return;
  if (state.fpOpen) closePicker({ restoreFocus: true });
  else openPicker();
});

els.fpClose.addEventListener("click", (e) => {
  closePicker({ restoreFocus: e.detail === 0 });
});

els.fpPicker.addEventListener("click", (e) => {
  const opt = e.target.closest(".finger-opt");
  if (!opt) return;
  selectFinger(opt.dataset.finger, e);
});

/* 点击空白关闭指纹选择面板；Esc 关闭或取消拖拽。 */
document.addEventListener("click", (e) => {
  if (!state.fpOpen) return;
  if (e.target.closest && e.target.closest("#fp-picker, #fp-hit")) return;
  closePicker();
});

document.addEventListener(
  "keydown",
  (e) => {
    if (e.key !== "Escape") return;
    if (drag) {
      e.preventDefault();
      cancelDrag();
      return;
    }
    if (state.fpOpen) {
      e.preventDefault();
      closePicker({ restoreFocus: true });
    }
  },
  true
);

window.addEventListener("resize", () => {
  if (state.fpOpen) positionFpPicker();
});

/* 按钮/链接保持原生 Enter、Space 激活；仅无交互元素聚焦时启用键盘快捷输入。 */
const INTERACTIVE_SEL = "button, a[href], input, select, textarea, summary, [contenteditable='true'], [role='button'], [role='link']";
document.addEventListener("keydown", (e) => {
  if (e.defaultPrevented || e.ctrlKey || e.metaKey || e.altKey) return;
  const active = document.activeElement;
  if (active && active !== document.body && active.matches?.(INTERACTIVE_SEL)) return;
  if (!state.alive) return;
  let token = null;
  if (/^[0-9]$/.test(e.key)) token = e.key;
  else if (e.key === "Enter") token = "#";
  else if (e.key === "Backspace") token = "*";
  else if (e.key === "*") token = "*";
  else if (/^[a-dA-D]$/.test(e.key)) token = e.key.toUpperCase();
  else if (e.key === "#") token = "#";
  if (token) {
    e.preventDefault();
    if (send(`key ${token}`)) {
      flashKey([...els.keypad.querySelectorAll("[data-key]")].find((b) => b.dataset.key === token));
    }
  }
});

// 鼠标点按后释放按钮焦点，便于继续用实体键盘输入；Tab 聚焦后的键盘激活不受影响。
document.addEventListener("click", (e) => {
  if (e.detail > 0) {
    const btn = e.target.closest?.("button");
    if (btn) btn.blur();
  }
});

document.querySelectorAll("button[data-door]").forEach((btn) => {
  btn.addEventListener("click", () => send(`door ${btn.dataset.door}`));
});

document.querySelectorAll("[data-adv]").forEach((btn) => {
  btn.addEventListener("click", () => {
    if (!state.alive) return;
    const ms = Number(btn.dataset.adv);
    if (wsOpen()) ws.send(JSON.stringify({ type: "skip", ms }));
  });
});

els.pauseBtn.addEventListener("click", () => {
  if (!state.alive) return;
  if (wsOpen()) ws.send(JSON.stringify({ type: "pause", paused: !state.paused }));
});

els.debugToggle.addEventListener("click", () => {
  const open = els.debug.hidden;
  els.debug.hidden = !open;
  els.debugToggle.textContent = open ? "收起调试" : "展开调试";
  els.debugToggle.setAttribute("aria-expanded", String(open));
});

els.rawForm.addEventListener("submit", (e) => {
  e.preventDefault();
  const line = els.rawInput.value.trim();
  if (!line) return;
  if (send(line)) els.rawInput.value = "";
});

els.restartBtn.addEventListener("click", () => {
  if (!wsOpen()) {
    connect();
    return;
  }
  state.readyLogged = false;
  ws.send(JSON.stringify({ type: "restart" }));
  toast("正在重新启动模拟器…");
});

/* ── 初始化 ───────────────────────────────────────── */
buildWallet();
syncCards();
applyDisabled(true);
updatePauseUI();

// 时钟推进由本机桥统一负责（每 200ms 一次 advance），多个页面共享同一子进程时不会叠加。
// 页面只观察桥推来的快照；开锁/拒绝/回锁仍由固件 C 裁决。
connect();
