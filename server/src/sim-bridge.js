// SIM-1 本机进程桥（docs/28 §7、docs/27 §7）。
//
// 职责：管理**一个**固件命令行模拟器（SIM-1，`firmware/build/sim/lock_sim --interactive`）
// 子进程；把浏览器 WebSocket（路径 /sim/ws）与本机进程的 stdin/stdout 对接。
//
// 边界（务必遵守）：
//   - 只在显式演示模式、本机回环运行；不修改 v6 线上协议（/v6/ws 与 contract.mjs 不动）。
//   - WebSocket 仅接受回环来源与同源浏览器 Origin；拒绝非回环 Host/Origin。
//   - 网页只能发“本机模拟命令”给 SIM-1（key/card/finger/door/advance/status/reset ...），
//     不能直写 unlock=true；所有开锁/拒绝/回锁结果都由固件 C 代码产生并经 stdout JSON 回传。
//   - 暂停、持卡与实例代次由桥统一持有并广播，所有窗口和新连接看到同一状态。
//   - 协议格式见 docs/04 附录「模拟器本机桥接」。消息均为 JSON 文本。
//
// 浏览器 → 桥：
//   { type:"cmd",     line:"key 1" }     发送一行 SIM-1 命令
//   { type:"restart" }                   重启 SIM-1 子进程
//   { type:"pause",   paused:true }      暂停/恢复桥自动推进（全局共享）
//   { type:"skip",    ms:5000 }          手动推进模拟时间（暂停时也可用）
//   { type:"ping" }                      探活
// 桥 → 浏览器：
//   { type:"hello", source, wsPath, simAlive, simError, paused, cardPresent, instance }
//   { type:"state", alive, paused, cardPresent, instance, simError }  状态变化时广播
//   { type:"sim",   data:{...} }         SIM-1 输出的一行 JSON（快照/事件）
//   { type:"diag",  line:"..." }         SIM-1 的 stderr 诊断行（不含 PIN）
//   { type:"simdown", code, signal }     子进程退出
//   { type:"error", msg }

import { spawn, spawnSync } from "node:child_process";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { WebSocketServer } from "ws";

const here = path.dirname(fileURLToPath(import.meta.url));
/** 仓库根目录（server/src 上两级）。 */
export const ROOT = path.resolve(here, "..", "..");

/** 模拟器本机通道的 WebSocket 路径（与 v6 的 /v6/ws 隔离）。 */
export const SIM_WS_PATH = "/sim/ws";

/** 允许浏览器转发的 SIM-1 命令前缀白名单（严格本机模拟，不含任何解锁直写）。
 *  注意：不含 advance —— 时钟由桥统一推进，客户端发 advance 会被拒，杜绝多页面叠加。 */
const CMD_WHITELIST = /^(key|press|release|card|finger|door|status|reset)\b/;

/** 命令只允许字母数字、空格和键盘符号，禁止 shell 元字符（; | & $ ` 换行等）。 */
const CMD_CHARSET = /^[A-Za-z0-9 .#*_-]+$/;

/**
 * 校验一条来自浏览器的本机模拟命令。纯函数，便于单测拒绝各类非法输入。
 * @param {unknown} raw
 * @returns {{ok:true, line:string} | {ok:false, error:string}}
 */
export function validateCmdLine(raw) {
  const line = String(raw ?? "").trim();
  if (!line) return { ok: false, error: "空命令" };
  if (line.length > 120) return { ok: false, error: "命令过长" };
  if (!CMD_WHITELIST.test(line)) return { ok: false, error: "非本机模拟命令" };
  if (!CMD_CHARSET.test(line)) return { ok: false, error: "命令含非法字符" };
  return { ok: true, line };
}

const MAX_MSG_BYTES = 4 * 1024;

function distro() {
  return process.env.SIM_WSL_DISTRO || "Ubuntu-24.04";
}

/** 是否 Windows（用 WSL 跑 Linux 目标固件模拟器）。 */
function isWin() {
  return process.platform === "win32";
}

/* ── 本机回环与浏览器来源校验 ─────────────────────── */
function stripBrackets(host) {
  const h = String(host ?? "");
  return h.startsWith("[") && h.endsWith("]") ? h.slice(1, -1) : h;
}

/** 判断主机名是否为回环（localhost / 127.0.0.0/8 / ::1）。 */
export function isLoopbackHostname(hostname) {
  const h = stripBrackets(String(hostname ?? "").trim().toLowerCase());
  if (!h) return false;
  if (h === "localhost" || h === "::1") return true;
  const m = /^127\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/.exec(h);
  if (!m) return false;
  return m.slice(1).every((part) => Number(part) <= 255);
}

/** 判断对端套接字地址是否为回环（处理 IPv4-mapped IPv6）。 */
export function isLoopbackAddress(address) {
  const a = String(address ?? "").trim().toLowerCase();
  if (!a) return false;
  if (a === "::1") return true;
  if (a.startsWith("::ffff:")) return isLoopbackHostname(a.slice(7));
  return isLoopbackHostname(a);
}

/** 解析 HTTP Host 头（支持 IPv6 方括号），返回规范化 host/port。 */
export function parseHostHeader(value) {
  const raw = String(value ?? "").trim().toLowerCase();
  if (!raw) return null;
  let host;
  let port = "";
  if (raw.startsWith("[")) {
    const end = raw.indexOf("]");
    if (end < 0) return null;
    host = raw.slice(1, end);
    const rest = raw.slice(end + 1);
    if (rest) {
      if (!/^:\d{1,5}$/.test(rest)) return null;
      port = rest.slice(1);
    }
  } else {
    const first = raw.indexOf(":");
    const last = raw.lastIndexOf(":");
    if (first !== last) return null;
    if (last >= 0) {
      host = raw.slice(0, last);
      port = raw.slice(last + 1);
      if (!/^\d{1,5}$/.test(port)) return null;
    } else {
      host = raw;
    }
  }
  if (!host) return null;
  if (port) {
    const n = Number(port);
    if (!Number.isInteger(n) || n < 1 || n > 65535) return null;
  }
  return { host, port, portNumber: port ? Number(port) : null };
}

/**
 * 校验 `/sim/ws` 升级请求：对端必须是回环地址、Host 必须是回环，
 * 浏览器携带 Origin 时必须与本机 Host 同源（端口一致）。非浏览器本机客户端无 Origin 时放行。
 */
export function isAllowedWsRequest(req) {
  const addr = req?.socket?.remoteAddress ?? req?.connection?.remoteAddress;
  if (!isLoopbackAddress(addr)) return false;
  const host = parseHostHeader(req?.headers?.host);
  if (!host || !isLoopbackHostname(host.host)) return false;
  const originHeader = req?.headers?.origin;
  if (originHeader === undefined) return true;
  let origin;
  try {
    origin = new URL(String(originHeader));
  } catch {
    return false;
  }
  if (origin.protocol !== "http:" && origin.protocol !== "https:") return false;
  const encrypted = Boolean(req?.socket?.encrypted);
  if ((origin.protocol === "https:") !== encrypted) return false;
  const originHost = stripBrackets(origin.hostname.toLowerCase());
  if (!isLoopbackHostname(originHost)) return false;
  if (originHost !== host.host) return false;
  const defaultPort = encrypted ? "443" : "80";
  const originPort = origin.port || (origin.protocol === "https:" ? "443" : "80");
  const hostPort = host.port || defaultPort;
  return originPort === hostPort;
}

/**
 * 解析启动 SIM-1 子进程的方式。
 * 优先尊重 SIM_CMD（空格分隔，便于 CI/其他环境覆盖）；
 * Windows 默认用 WSL，cwd 由 Node 传入仓库根，避免在命令行里传中文路径。
 */
export function resolveSimCmd() {
  if (process.env.SIM_CMD) {
    const parts = process.env.SIM_CMD.trim().split(/\s+/);
    return { file: parts[0], args: parts.slice(1), cwd: ROOT, shell: false };
  }
  if (isWin()) {
    return {
      file: "wsl",
      args: ["-d", distro(), "--", "./firmware/build/sim/lock_sim", "--interactive"],
      cwd: ROOT,
      shell: false,
    };
  }
  return { file: "./firmware/build/sim/lock_sim", args: ["--interactive"], cwd: ROOT, shell: false };
}

/** 构建 SIM-1 主机模拟器（调用 01 共享脚本，只编译）。成功返回 true。 */
export function buildSimulator({ timeoutMs = 180000, log = console } = {}) {
  const exe = path.join(ROOT, "firmware", "build", "sim", isWin() ? "lock_sim" : "lock_sim");
  // 已有可执行文件时可直接用；否则构建。
  let args;
  let file;
  if (isWin()) {
    file = "wsl";
    args = ["-d", distro(), "--", "bash", "tools/run-lock-sim.sh", "--build"];
  } else {
    file = "bash";
    args = ["tools/run-lock-sim.sh", "--build"];
  }
  const r = spawnSync(file, args, { cwd: ROOT, encoding: "utf8", timeout: timeoutMs });
  if (r.error) {
    log.error?.("[sim] 构建失败：", r.error.message);
    return false;
  }
  if (r.status !== 0) {
    log.error?.("[sim] 构建返回非零：", r.status, "\n", (r.stderr || "").slice(-2000));
    return false;
  }
  log.info?.(`[sim] 模拟器已构建：${exe}`);
  return true;
}

export class SimBridge {
  constructor(opts = {}) {
    this.opts = opts;
    /** @type {Set<import("ws").WebSocket>} */
    this.clients = new Set();
    /** @type {import("node:child_process").ChildProcessWithoutNullStreams|null} */
    this.child = null;
    this.alive = false;
    this.stdoutBuf = "";
    this.stderrBuf = "";
    this.lastSnapshot = null;
    this.simError = null;
    this.wss = null;
    /** true = 暂停自动推进模拟时钟（所有观看者共享）。 */
    this.paused = false;
    /** 模拟卡是否保持贴住（由桥按命令维护，重启/复位清零）。 */
    this.cardPresent = false;
    /** 模拟器实例代次，每次拉起新进程递增，供页面重建界面。 */
    this.instance = 0;
    /** 进程退出后保持停止，必须显式重启；新连接不会静默拉起。 */
    this.awaitingRestart = false;
    this.tickTimer = null;
    this._lastTick = 0;
  }

  attach(httpServer) {
    this.wss = new WebSocketServer({
      server: httpServer,
      path: SIM_WS_PATH,
      maxPayload: MAX_MSG_BYTES,
      verifyClient: (info) => isAllowedWsRequest(info.req),
    });
    this.wss.on("connection", (ws) => this._onConnection(ws));
    return this;
  }

  _stateMessage() {
    return {
      type: "state",
      alive: this.alive,
      paused: this.paused,
      cardPresent: this.cardPresent,
      instance: this.instance,
      simError: this.simError,
    };
  }

  _broadcastState() {
    this._broadcast(this._stateMessage());
  }

  /** 首次连接时确保子进程已启动（单实例，多页面共享）。 */
  _ensureStarted() {
    if (this.child) return;
    if (this.opts.noSim) return;
    if (this.awaitingRestart) return;
    if (!this.opts.prebuilt && !buildSimulator({ log: console })) {
      this.simError = "模拟器构建失败";
      this.awaitingRestart = true;
      this._broadcastState();
      return;
    }
    this._spawn();
  }

  _spawn() {
    const cmd = resolveSimCmd();
    let child;
    this.instance += 1;
    this.awaitingRestart = false;
    this.lastSnapshot = null;
    this.paused = false;
    this.cardPresent = false;
    this.alive = false;
    this.simError = null;
    this.stdoutBuf = "";
    this.stderrBuf = "";
    try {
      child = spawn(cmd.file, cmd.args, {
        cwd: cmd.cwd,
        shell: cmd.shell,
        stdio: ["pipe", "pipe", "pipe"],
        windowsHide: true,
      });
    } catch (err) {
      this.simError = `无法启动模拟器：${err.message}`;
      this.awaitingRestart = true;
      this._broadcastState();
      return;
    }
    this.child = child;

    child.stdout.setEncoding("utf8");
    child.stderr.setEncoding("utf8");
    child.stdout.on("data", (chunk) => {
      if (this.child === child) this._onStdout(chunk);
    });
    child.stderr.on("data", (chunk) => {
      if (this.child === child) this._onStderr(chunk);
    });
    child.on("spawn", () => {
      if (this.child !== child) return;
      this.alive = true;
      this.awaitingRestart = false;
      this.paused = false;
      this.cardPresent = false;
      this._startTick();
      this._broadcastState();
    });
    child.on("error", (err) => {
      if (this.child !== child) return;
      this.alive = false;
      this.awaitingRestart = true;
      this.simError = `模拟器进程错误：${err.message}`;
      this._broadcast({ type: "simdown", code: null, signal: null, error: this.simError });
      this._broadcastState();
    });
    child.on("exit", (code, signal) => {
      if (this.child !== child) return;
      this._stopTick();
      this.alive = false;
      this.child = null;
      this.awaitingRestart = true;
      this.paused = false;
      this.cardPresent = false;
      this._broadcast({ type: "simdown", code, signal, error: this.simError });
      this._broadcastState();
    });
  }

  _onStdout(chunk) {
    this.stdoutBuf += chunk;
    let idx;
    while ((idx = this.stdoutBuf.indexOf("\n")) >= 0) {
      const line = this.stdoutBuf.slice(0, idx).trim();
      this.stdoutBuf = this.stdoutBuf.slice(idx + 1);
      this._handleLine(line);
    }
  }

  _handleLine(line) {
    if (!line) return;
    let data;
    try {
      data = JSON.parse(line);
    } catch {
      this._broadcast({ type: "diag", line });
      return;
    }
    if (data && typeof data === "object") {
      this.lastSnapshot = data;
      this._broadcast({ type: "sim", data });
    }
  }

  _onStderr(chunk) {
    this.stderrBuf += chunk;
    let idx;
    while ((idx = this.stderrBuf.indexOf("\n")) >= 0) {
      const line = this.stderrBuf.slice(0, idx).replace(/\s+$/, "");
      this.stderrBuf = this.stderrBuf.slice(idx + 1);
      if (line) this._broadcast({ type: "diag", line });
    }
  }

  _onConnection(ws) {
    this.clients.add(ws);
    ws.on("message", (raw) => this._onMessage(ws, raw));
    ws.on("close", () => this.clients.delete(ws));
    ws.on("error", () => this.clients.delete(ws));

    this._send(ws, {
      type: "hello",
      source: "firmware-host",
      wsPath: SIM_WS_PATH,
      simAlive: this.alive,
      simError: this.simError,
      paused: this.paused,
      cardPresent: this.cardPresent,
      instance: this.instance,
    });
    if (this.lastSnapshot) this._send(ws, { type: "sim", data: this.lastSnapshot });
    this._ensureStarted();
    // 主动拉一次当前快照，便于新页面立即就绪
    if (this.alive) this._write("status");
  }

  _onMessage(ws, raw) {
    if (raw.length > MAX_MSG_BYTES) return this._send(ws, { type: "error", msg: "消息过大" });
    let msg;
    try {
      msg = JSON.parse(String(raw));
    } catch {
      return this._send(ws, { type: "error", msg: "消息不是合法 JSON" });
    }
    if (!msg || typeof msg !== "object") return this._send(ws, { type: "error", msg: "消息格式错误" });

    if (msg.type === "cmd") {
      const v = validateCmdLine(msg.line);
      if (!v.ok) {
        return this._send(ws, { type: "error", msg: `本机模拟命令被拒：${v.error}` });
      }
      if (!this.alive || !this._write(v.line)) {
        return this._send(ws, { type: "error", msg: "模拟器未运行" });
      }
      this._trackCommand(v.line);
      return;
    }
    if (msg.type === "restart") {
      this._restart();
      return;
    }
    if (msg.type === "pause") {
      if (!this.alive) return this._send(ws, { type: "error", msg: "模拟器未运行" });
      this.paused = Boolean(msg.paused);
      this._broadcastState();
      return;
    }
    if (msg.type === "skip") {
      const ms = Number(msg.ms);
      if (!Number.isFinite(ms) || ms <= 0 || ms > 600000) {
        return this._send(ws, { type: "error", msg: "非法的加速时长" });
      }
      if (!this.alive || !this._write(`advance ${Math.round(ms)}`)) {
        return this._send(ws, { type: "error", msg: "模拟器未运行" });
      }
      return;
    }
    if (msg.type === "ping") {
      return this._send(ws, { type: "pong", t: Date.now(), simAlive: this.alive });
    }
    this._send(ws, { type: "error", msg: `未知消息类型 ${msg.type}` });
  }

  /** 按成功写入的命令同步桥侧持卡状态，再广播给全部窗口。 */
  _trackCommand(line) {
    if (/^card\s+present\b/.test(line)) {
      if (!this.cardPresent) {
        this.cardPresent = true;
        this._broadcastState();
      }
      return;
    }
    if (/^card\s+remove\b/.test(line) || /^reset\s*$/.test(line)) {
      if (this.cardPresent) {
        this.cardPresent = false;
        this._broadcastState();
      }
    }
  }

  _write(line) {
    if (!this.child || !this.child.stdin || !this.child.stdin.writable) return false;
    try {
      this.child.stdin.write(line + "\n");
      return true;
    } catch {
      return false;
    }
  }

  _restart() {
    const old = this.child;
    this.child = null;
    if (old) {
      try {
        old.kill();
      } catch {
        // 忽略
      }
    }
    this._stopTick();
    this.alive = false;
    this.paused = false;
    this.cardPresent = false;
    this.lastSnapshot = null;
    this.simError = null;
    this.awaitingRestart = false;
    if (this.opts.noSim) {
      this.simError = "模拟器未启用";
      this.awaitingRestart = true;
      this._broadcastState();
      return;
    }
    this._broadcastState();
    this._spawn();
  }

  _send(ws, msg) {
    if (ws.readyState !== 1) return;
    ws.send(JSON.stringify(msg));
  }

  _broadcast(msg) {
    const text = JSON.stringify(msg);
    for (const ws of this.clients) {
      if (ws.readyState === 1) ws.send(text);
    }
  }

  /** 桥统一推进被模拟的设备时钟：按真实经过时间步进（补偿定时器抖动），多页面共享不叠加。 */
  _startTick() {
    this._stopTick();
    this._lastTick = Date.now();
    this.tickTimer = setInterval(() => {
      const now = Date.now();
      const dt = now - this._lastTick;
      this._lastTick = now;
      if (this.paused || !this.alive || this.clients.size === 0) return;
      if (dt <= 0) return;
      this._write(`advance ${Math.min(dt, 500)}`);
    }, 100);
  }

  _stopTick() {
    if (this.tickTimer) {
      clearInterval(this.tickTimer);
      this.tickTimer = null;
    }
  }

  stop() {
    this._stopTick();
    const child = this.child;
    this.child = null;
    this.alive = false;
    if (child) {
      try {
        child.kill();
      } catch {
        // 忽略
      }
    }
    this.clients.clear();
    this.wss?.close();
  }
}
