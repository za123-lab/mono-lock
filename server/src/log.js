// 统一日志：`[HH:MM:SS] 级别 TAG: 内容`（02 §3.4）。
// 所有需要人看的输出都走这里，不吞错误、不散落 console.log。

const LEVELS = { debug: 10, info: 20, warn: 30, error: 40 };

/** 最近 N 条日志留在内存里，供页面「通信日志」章节回放。 */
export class LogBuffer {
  constructor(max = 500) {
    this.max = max;
    /** @type {Array<{t:number, level:string, tag:string, msg:string}>} */
    this.items = [];
  }

  push(entry) {
    this.items.push(entry);
    if (this.items.length > this.max) this.items.splice(0, this.items.length - this.max);
  }
}

/** 日志条目的监听者（WebSocket 层用它把日志推给浏览器）。 */
const sinks = new Set();

/**
 * 订阅日志。返回取消订阅函数。
 * @param {(entry:{t:number, level:string, tag:string, msg:string}) => void} fn
 */
export function onLog(fn) {
  sinks.add(fn);
  return () => sinks.delete(fn);
}

let minLevel = LEVELS.info;
let buffer = new LogBuffer(500);
let initialized = false;

/** 在 initLog 之前发生的日志，补进缓冲区，免得页面一开始就缺一截。 */
let pendingEntries = [];

/** @param {{logLevel?:string, maxLogs?:number}} cfg */
export function initLog(cfg) {
  minLevel = LEVELS[cfg.logLevel] ?? LEVELS.info;
  buffer = new LogBuffer(cfg.maxLogs ?? 500);
  for (const entry of pendingEntries) buffer.push(entry);
  pendingEntries = [];
  initialized = true;
}

export function logHistory() {
  return buffer.items.slice();
}

function emit(level, tag, msg) {
  if (LEVELS[level] < minLevel) return;
  const now = Date.now();
  const stamp = new Date(now).toTimeString().slice(0, 8);
  const line = `[${stamp}] ${level === "info" ? "I" : level === "warn" ? "W" : level === "error" ? "E" : "D"} ${tag}: ${msg}`;
  if (level === "error") console.error(line);
  else console.log(line);
  const entry = { t: now, level, tag, msg: String(msg) };
  if (initialized) buffer.push(entry);
  else pendingEntries.push(entry);
  for (const sink of sinks) {
    try {
      sink(entry);
    } catch {
      // 推送失败（浏览器已断开）不影响主流程
    }
  }
}

export const log = {
  debug: (tag, msg) => emit("debug", tag, msg),
  info: (tag, msg) => emit("info", tag, msg),
  warn: (tag, msg) => emit("warn", tag, msg),
  error: (tag, msg) => emit("error", tag, msg),
};
