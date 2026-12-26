// SIM-1 本机进程桥（docs/28 §7、docs/27 §7）。
//
// 职责：管理**一个**固件命令行模拟器（SIM-1，`firmware/build/sim/lock_sim --interactive`）
// 子进程；把浏览器 WebSocket（路径 /sim/ws）与本机进程的 stdin/stdout 对接。
//
// 边界（务必遵守）：
//   - 只在本机回环、显式演示模式下运行；不修改 v6 线上协议（/v6/ws 与 contract.mjs 不动）。
//   - 网页只能发“本机模拟命令”给 SIM-1（key/card/finger/door/advance/status/reset ...），
//     不能直写 unlock=true；所有开锁/拒绝/回锁结果都由固件 C 代码产生并经 stdout JSON 回传。
//   - 协议格式见 docs/04 附录「模拟器本机桥接」。消息均为 JSON 文本。
//
// 浏览器 → 桥：
//   { type:"cmd",     line:"key 1" }     发送一行 SIM-1 命令
//   { type:"restart" }                   重启 SIM-1 子进程
//   { type:"ping" }                      探活
// 桥 → 浏览器：
//   { type:"hello", source, wsPath, simAlive, simError }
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
    this.building = false;
    /** true = 暂停自动推进模拟时钟（所有观看者共享）。 */
    this.paused = false;
    this.tickTimer = null;
    this._lastTick = 0;
  }

  attach(httpServer) {
    this.wss = new WebSocketServer({ server: httpServer, path: SIM_WS_PATH, maxPayload: MAX_MSG_BYTES });
    this.wss.on("connection", (ws) => this._onConnection(ws));
    return this;
  }

  /** 首次连接时确保子进程已启动（单实例，多页面共享）。 */
  _ensureStarted() {
    if (this.child) return;
    if (this.opts.noSim) return;
    if (!this.opts.prebuilt && !buildSimulator({ log: console })) {
      this.simError = "模拟器构建失败";
      this._broadcast({ type: "hello", source: "firmware-host", wsPath: SIM_WS_PATH, simAlive: false, simError: this.simError });
      return;
    }
    this._spawn();
  }

  _spawn() {
    const cmd = resolveSimCmd();
    let child;
    try {
      child = spawn(cmd.file, cmd.args, {
        cwd: cmd.cwd,
        shell: cmd.shell,
        stdio: ["pipe", "pipe", "pipe"],
        windowsHide: true,
      });
    } catch (err) {
      this.simError = `无法启动模拟器：${err.message}`;
      this._broadcast({ type: "hello", source: "firmware-host", wsPath: SIM_WS_PATH, simAlive: false, simError: this.simError });
      return;
    }
    this.child = child;
    this.alive = false;
    this.simError = null;
    this.stdoutBuf = "";
    this.stderrBuf = "";

    child.stdout.setEncoding("utf8");
    child.stderr.setEncoding("utf8");
    child.stdout.on("data", (chunk) => this._onStdout(chunk));
    child.stderr.on("data", (chunk) => this._onStderr(chunk));
    child.on("spawn", () => {
      this.alive = true;
      this.paused = false;
      this._startTick();
      this._broadcast({ type: "hello", source: "firmware-host", wsPath: SIM_WS_PATH, simAlive: true, simError: null });
    });
    child.on("error", (err) => {
      this.alive = false;
      this.simError = `模拟器进程错误：${err.message}`;
      this._broadcast({ type: "simdown", code: null, signal: null, error: this.simError });
    });
    child.on("exit", (code, signal) => {
      this._stopTick();
      this.alive = false;
      this.child = null;
      this._broadcast({ type: "simdown", code, signal, error: this.simError });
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
    });
    if (this.lastSnapshot) this._send(ws, { type: "sim", data: this.lastSnapshot });
    this._ensureStarted();
    // 主动拉一次当前快照，便于新页面立即就绪
    this._write("status");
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
      if (!this._write(v.line)) this._send(ws, { type: "error", msg: "模拟器未运行" });
      return;
    }
    if (msg.type === "restart") {
      this._restart();
      return;
    }
    if (msg.type === "pause") {
      this.paused = Boolean(msg.paused);
      return this._send(ws, { type: "paused", paused: this.paused });
    }
    if (msg.type === "skip") {
      const ms = Number(msg.ms);
      if (!Number.isFinite(ms) || ms <= 0 || ms > 600000) {
        return this._send(ws, { type: "error", msg: "非法的加速时长" });
      }
      if (!this._write(`advance ${Math.round(ms)}`)) this._send(ws, { type: "error", msg: "模拟器未运行" });
      return;
    }
    if (msg.type === "ping") {
      return this._send(ws, { type: "pong", t: Date.now(), simAlive: this.alive });
    }
    this._send(ws, { type: "error", msg: `未知消息类型 ${msg.type}` });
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
    if (this.child) {
      try {
        this.child.kill();
      } catch {
        // 忽略
      }
      this.child = null;
    }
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
    if (this.child) {
      try {
        this.child.kill();
      } catch {
        // 忽略
      }
      this.child = null;
    }
    this.clients.clear();
    this.wss?.close();
  }
}