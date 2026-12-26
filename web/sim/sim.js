// 门锁实验台 · 固件模拟器前端（docs/28）。
// 数据来自本机 Node 桥（/sim/ws）转发的 SIM-1 固件 C 进程 stdout JSON。
// 本页不推算开锁结果、不直写 unlock；一切状态只渲染进程回报。

const $ = (sel, root = document) => root.querySelector(sel);

const els = {
  modeTag: $("#mode-tag"),
  connDot: $("#conn-dot"),
  connText: $("#conn-text"),
  stateWord: $("#state-word"),
  countdown: $("#countdown"),
  doorWord: $("#door-word"),
  lockface: $("#lockface"),
  boltLabel: $("#bolt-label"),
  stopOverlay: $("#stop-overlay"),
  restartBtn: $("#restart-btn"),
  keypad: $("#keypad"),
  cardSel: $("#card-sel"),
  cardBtn: $("#card-btn"),
  fingerSel: $("#finger-sel"),
  fingerBtn: $("#finger-btn"),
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

const state = {
  alive: false,
  paused: false,
  present: false,
  instance: null,
  last: null,
  logs: [],
  readyLogged: false,
};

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
      "border-radius:3px;font-size:13px;z-index:50;opacity:0;transition:opacity .16s";
    document.body.appendChild(box);
  }
  box.textContent = text;
  box.style.opacity = "1";
  clearTimeout(box._t);
  box._t = setTimeout(() => (box.style.opacity = "0"), 3400);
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
      setAlive(true);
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

/* 暂停、贴卡与实例代次只认桥广播，所有窗口保持一致。 */
function applyServerState(m) {
  if (m.instance !== undefined && m.instance !== state.instance) {
    resetInstance();
    state.instance = m.instance;
  }
  if (typeof m.paused === "boolean") state.paused = m.paused;
  if (typeof m.cardPresent === "boolean") state.present = m.cardPresent;
  if (typeof m.alive === "boolean") setAlive(m.alive);
  els.pauseBtn.textContent = state.paused ? "继续计时" : "暂停计时";
  els.pauseBtn.setAttribute("aria-pressed", String(state.paused));
  els.cardBtn.textContent = state.present ? "移开" : "贴卡";
  els.cardBtn.setAttribute("aria-pressed", String(state.present));
}

/* 新 C 实例：丢弃上一实例的快照、日志与持卡显示，等待新快照重建。 */
function resetInstance() {
  state.last = null;
  state.paused = false;
  state.present = false;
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
}

function send(line) {
  if (!ws || ws.readyState !== WebSocket.OPEN) {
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

function setAlive(alive) {
  state.alive = alive;
  els.modeTag.dataset.on = alive ? "1" : "0";
  els.stopOverlay.hidden = alive;
  const disable = !alive;
  for (const el of document.querySelectorAll(
    "[data-key], button[data-door], [data-adv], #card-btn, #finger-btn, #card-sel, #finger-sel, #pause-btn, #raw-input, #raw-form button[type=submit]"
  )) {
    el.disabled = disable;
  }
  if (!alive) return;
  if (!state.readyLogged) {
    state.readyLogged = true;
    pushLog(fmtClock(state.last?.nowMs ?? 0), "模拟器就绪（SIM-1）", "");
  }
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
    const on = (d.door === "open" && b.dataset.door === "far") || (d.door === "closed" && b.dataset.door === "near");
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

/* ── 交互 ─────────────────────────────────────────── */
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

els.cardBtn.addEventListener("click", () => {
  if (state.present) {
    send("card remove");
  } else {
    const v = els.cardSel.value;
    send(v === "X" ? "card present 11223344" : `card present ${v}`);
  }
});

els.fingerBtn.addEventListener("click", () => send(`finger ${els.fingerSel.value}`));

document.querySelectorAll("button[data-door]").forEach((btn) => {
  btn.addEventListener("click", () => send(`door ${btn.dataset.door}`));
});

document.querySelectorAll("[data-adv]").forEach((btn) => {
  btn.addEventListener("click", () => {
    if (!state.alive) return;
    const ms = Number(btn.dataset.adv);
    if (ws && ws.readyState === WebSocket.OPEN) ws.send(JSON.stringify({ type: "skip", ms }));
  });
});

els.pauseBtn.addEventListener("click", () => {
  if (ws && ws.readyState === WebSocket.OPEN) {
    ws.send(JSON.stringify({ type: "pause", paused: !state.paused }));
  }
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
  if (!ws || ws.readyState !== WebSocket.OPEN) {
    connect();
    return;
  }
  state.readyLogged = false;
  ws.send(JSON.stringify({ type: "restart" }));
  toast("正在重新启动模拟器…");
});

// 时钟推进由本机桥统一负责（每 200ms 一次 advance），多个页面共享同一子进程时不会叠加。
// 页面只观察桥推来的快照；开锁/拒绝/回锁仍由固件 C 裁决。
connect();