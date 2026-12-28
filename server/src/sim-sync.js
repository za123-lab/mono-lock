// 模拟设备 v6 协议适配层（docs/04 §1/§6、docs/27 §6 D1~D4）。
//
// 职责边界：
//   - 只做「按 docs/04 传输 C 事件窗口里已有的事件」：HELLO 首帧、应答 SYNC、
//     先回 count 再按 id 升序发旧快照，最后发送回放期间新增事件，再应答 STAT。
//   - 事件内容、事件号、发生时间、认证方式/结果、人员编号全部来自 C 事件窗口
//     （source）；本模块不生成、不推断、不补造任何认证成功/失败事件。
//   - 人员编号统一使用数字字段 personId（0 = 未绑定）；C 侧传输 JSON 由
//     lock_event_window_format_event() 输出同名字段。展示文本 "u#42"/"--" 只由
//     C 侧 lock_event_window_format_display() 生成，不参与输入解析。
//   - 刷卡 UID 只接受 4/7/10 字节的 8/14/20 位大写十六进制字符串（字段 uid），
//     其他长度明确拒绝，绝不截断。指纹页号字段 credentialRef 必填 0..999，
//     页号 0 合法，缺失不能默认成 0。
//   - 不持有跨连接的命令队列；断线重连不重发远程开锁（v6 UNLOCK 无操作号/
//     有效期，属协议缺口，见 gateRemoteUnlock 注释）。
//   - 与 06B 共用同一个 C 模拟器进程桥：source 由桥提供（见下方 EventSource
//     接口），本模块不启动第二个模拟器进程，也不创建第二套时钟。close() 只
//     退订并断开本连接的协议状态，不停止 source/C 进程。

import { encode, decode, LineSplitter } from "./frame.js";

export const EVENT_ID_MAX = Number.MAX_SAFE_INTEGER; // 2^53-1
export const EVENT_TIME_MAX = 8640000000000000;
const MAX_USER_ID = 0xffffffff;
const FP_PAGE_MAX = 999;
const METHODS = new Set(["P", "R", "F", "U", "T"]);
/** 协议允许的 UID 十六进制长度：4/7/10 字节 → 8/14/20 个字符。 */
export const UID_HEX_RE = /^[0-9A-F]+$/;
export const UID_HEX_LENGTHS = Object.freeze([8, 14, 20]);
const UID_BYTES_SUPPORTED = new Set(UID_HEX_LENGTHS.map((n) => n / 2));

function isIntIn(v, min, max) {
  return Number.isSafeInteger(v) && v >= min && v <= max;
}
function hasOwn(obj, key) {
  return Object.prototype.hasOwnProperty.call(obj, key);
}

/**
 * 校验并返回协议允许的 UID 大写十六进制串（4/7/10 字节）。
 * 其他长度/类型明确抛出错误，禁止截断。
 * @param {unknown} uid
 * @returns {string}
 */
export function validateUidHex(uid) {
  if (typeof uid !== "string") throw new TypeError("uid must be uppercase hex string");
  if (!/^[0-9A-F]*$/.test(uid) || (uid.length % 2) !== 0) {
    throw new TypeError("uid must be even-length uppercase hex digits");
  }
  const bytes = uid.length / 2;
  if (!UID_BYTES_SUPPORTED.has(bytes)) {
    throw new RangeError(`unsupported uid length ${bytes} bytes (supported: 4, 7, 10)`);
  }
  return uid;
}

/**
 * 展示用人员编号（仅日志，不参与输入解析）。0 → "--"。
 * @param {number} personId
 * @returns {string}
 */
export function formatPersonLabel(personId) {
  if (!isIntIn(personId, 0, MAX_USER_ID)) throw new TypeError("invalid personId");
  return personId === 0 ? "--" : `u#${personId}`;
}

/**
 * @typedef {object} WindowEvent
 * @property {number} id                 设备事件号（持久递增，1..2^53-1）
 * @property {number} occurredMs         原始发生时间 UTC 毫秒，0=未知
 * @property {"UNLOCK"|"DENY"|"STATE"|"ALERT"} kind
 * @property {"P"|"R"|"F"|"U"|"T"} [method]
 * @property {number} [personId]         脱敏人员编号（网关 userId，0=未绑定）
 * @property {number} [credentialRef]    F 指纹页号 0..999（必填，0 合法）
 * @property {string} [uid]              R 刷卡 UID 大写十六进制（4/7/10 字节）
 * @property {"ok"|"deny"} result
 * @property {boolean} timeTrusted       true 或 C 的 1；false 或 C 的 0；缺失拒绝
 * @property {number} [state]            STATE 状态码 0..8
 * @property {"door_long"} [alert]       ALERT 类型（docs/04 §4.2，首版仅 door_long）
 * @property {"active"|"recovered"} [status] ALERT 状态
 * @property {number} [refId]            ALERT recovered 指向的 active 事件号
 */

/**
 * 真实 C 事件流接入接口（由 06B 的 sim-bridge 在同一个 C 模拟器进程实例上实现，
 * 05 不另建进程/时钟/认证逻辑）：
 *
 * @typedef {object} EventSource
 * @property {(afterId:number)=>({code:number,count:number,events:WindowEvent[],gap?:{from:number,to:number}|null}|Promise<object>)} syncSnapshot
 *   对应同一 C 实例内 lock_event_window_sync_plan()/sync_begin() + peek_at()/sync_next()：
 *     code=0  返回快照时点 id>afterId 的旧事件数组（严格按 id 升序，count === 长度）
 *     code=10 游标早于已淘汰事件，返回 gap={from,to}（明确缺口，不静默跳过）
 *     afterId=0 按 docs/04 §3 从最早保留事件开始，即使已发生淘汰也返回保留窗口
 *   返回的每条事件必须来自 C 的 lock_event_window_format_event() 原始 JSON 字段。
 * @property {()=>{state:number,cards:number,fps:number}|Promise<object>} stat
 *   对应同一 C 模拟器实例当前 authState/cards/fps，用于应答 STAT 校准。
 * @property {(listener:(event:WindowEvent)=>void)=>()=>void} subscribe
 *   订阅同一 C 实例新 record() 产生的事件；返回退订函数。桥应把新增事件从该
 *   C 进程转出；断线/close() 只调用退订函数，绝不停止 C 进程。
 */

/**
 * 校验并归一化 C 事件窗口输出的一条事件。
 * 规则：必须有合法 kind 或 result（二者都有时必须一致），禁止缺失时默认推断为
 * UNLOCK；门久开 ALERT（docs/04 §4.2）走 alert/status 字段，不携带 kind/result、
 * method、personId 或凭据引用，active 无 refId、recovered 必须带合法 refId；
 * timeTrusted 必须显式给出且只能是 true/false 或 0/1；occurredMs 与
 * personId 必须显式给出；R 必须有合法 uid（4/7/10 字节），F 必须显式给出页号
 * （0..999），缺失/非法直接抛错，不生成成功事件。
 * @param {object} raw
 * @returns {WindowEvent}
 */
export function normalizeWindowEvent(raw) {
  if (!raw || typeof raw !== "object" || Array.isArray(raw)) {
    throw new TypeError("event must be object");
  }
  if (!hasOwn(raw, "id")) throw new TypeError("missing event id");
  const id = raw.id;
  if (!isIntIn(id, 1, EVENT_ID_MAX)) throw new TypeError("invalid event id");

  if (!hasOwn(raw, "occurredMs")) throw new TypeError("missing occurredMs");
  const occurredMs = raw.occurredMs;
  if (!isIntIn(occurredMs, 0, EVENT_TIME_MAX)) throw new TypeError("invalid occurredMs");

  if (!hasOwn(raw, "timeTrusted")) throw new TypeError("missing timeTrusted");
  let timeTrusted;
  if (raw.timeTrusted === true || raw.timeTrusted === 1) timeTrusted = true;
  else if (raw.timeTrusted === false || raw.timeTrusted === 0) timeTrusted = false;
  else throw new TypeError("invalid timeTrusted (expected boolean or 0/1)");

  if (hasOwn(raw, "alert")) {
    if (raw.alert !== "door_long") throw new TypeError("invalid alert type");
    if (hasOwn(raw, "kind") || hasOwn(raw, "result")) throw new TypeError("ALERT must not carry kind/result");
    for (const key of ["method", "uid", "credentialRef", "personId", "userId", "state"]) {
      if (hasOwn(raw, key)) throw new TypeError(`ALERT event must not carry ${key}`);
    }
    if (raw.status === "active") {
      if (hasOwn(raw, "refId")) throw new TypeError("ALERT active must not carry refId");
      return { id, occurredMs, kind: "ALERT", alert: "door_long", status: "active", timeTrusted };
    }
    if (raw.status === "recovered") {
      if (!hasOwn(raw, "refId") || !isIntIn(raw.refId, 1, EVENT_ID_MAX)) {
        throw new TypeError("ALERT recovered requires refId");
      }
      return { id, occurredMs, kind: "ALERT", alert: "door_long", status: "recovered", refId: raw.refId, timeTrusted };
    }
    throw new TypeError("invalid alert status");
  }

  // 显式 undefined 视同缺失（JSON 传输不会有 undefined）；null 属非法类型。
  const hasKind = hasOwn(raw, "kind") && raw.kind !== undefined;
  const hasResult = hasOwn(raw, "result") && raw.result !== undefined;
  if (!hasKind && !hasResult) throw new TypeError("missing kind/result");

  let kind = null;
  if (hasKind) {
    if (raw.kind !== "UNLOCK" && raw.kind !== "DENY" && raw.kind !== "STATE") {
      throw new TypeError("invalid event kind");
    }
    kind = raw.kind;
  }
  let result = null;
  if (hasResult) {
    if (raw.result !== "ok" && raw.result !== "deny") throw new TypeError("invalid result");
    result = raw.result;
    const resultKind = result === "ok" ? "UNLOCK" : "DENY";
    if (kind !== null && kind !== resultKind) throw new TypeError("result/kind mismatch");
    kind = resultKind;
  }

  if (kind === "STATE") {
    if (hasResult) throw new TypeError("STATE must not carry result");
    for (const key of ["method", "uid", "credentialRef", "personId", "userId"]) {
      if (hasOwn(raw, key)) throw new TypeError(`STATE event must not carry ${key}`);
    }
    if (!hasOwn(raw, "state") || !isIntIn(raw.state, 0, 8)) {
      throw new TypeError("invalid state");
    }
    return { id, occurredMs, kind: "STATE", state: raw.state, timeTrusted };
  }

  if (!hasOwn(raw, "method") || !METHODS.has(raw.method)) throw new TypeError("invalid method");
  const method = raw.method;

  if (!hasOwn(raw, "personId")) throw new TypeError("missing personId");
  const personId = raw.personId;
  if (!isIntIn(personId, 0, MAX_USER_ID)) throw new TypeError("invalid personId");

  result = result ?? (kind === "UNLOCK" ? "ok" : "deny");

  if (method === "R") {
    const hasUid = hasOwn(raw, "uid");
    const hasCred = hasOwn(raw, "credentialRef");
    if (hasUid && hasCred) throw new TypeError("R event must use uid only (not credentialRef)");
    let uid = null;
    if (hasUid) {
      uid = validateUidHex(raw.uid);
    } else if (hasCred) {
      // 兼容旧 JS 事件源的 4 字节数值写法：仅 0..0xffffffff 按 4 字节 UID 无损转 8 位大写十六进制。
      const c = raw.credentialRef;
      if (!isIntIn(c, 0, MAX_USER_ID)) throw new TypeError("invalid R credentialRef (4-byte numeric)");
      if (c === 0) {
        if (kind === "UNLOCK") throw new TypeError("R unlock requires uid (4/7/10 bytes hex)");
      } else {
        uid = c.toString(16).toUpperCase().padStart(8, "0");
      }
    }
    if (kind === "UNLOCK" && uid === null) {
      throw new TypeError("R unlock requires uid (4/7/10 bytes hex)");
    }
    return { id, occurredMs, kind, method, personId, result, timeTrusted, uid };
  }

  if (method === "F") {
    if (hasOwn(raw, "uid")) throw new TypeError("F event must not carry uid");
    if (!hasOwn(raw, "credentialRef")) throw new TypeError("F event requires credentialRef page");
    const page = raw.credentialRef;
    if (!isIntIn(page, 0, FP_PAGE_MAX)) throw new TypeError("invalid F page (0..999 required)");
    return { id, occurredMs, kind, method, personId, result, timeTrusted, credentialRef: page };
  }

  // P / U / T：不得携带凭据引用。
  if (hasOwn(raw, "uid")) throw new TypeError(`${method} event must not carry uid`);
  if (hasOwn(raw, "credentialRef") && raw.credentialRef !== 0) {
    throw new TypeError(`${method} event must not carry credentialRef`);
  }
  return { id, occurredMs, kind, method, personId, result, timeTrusted };
}

/**
 * 把一条已校验的窗口事件映射为 docs/04 §4.2 的线上事件参数。
 * 人员只输出网关 userId（未绑定 DENY 用 "--"，成功事件省略）；不携带姓名、PIN、
 * 模板或输入值（DENY 不携带 UID/页号）。时间不可信时按 docs/04 §2 发送 ts=0。
 * @param {WindowEvent} ev
 * @returns {{op:string,args:string[],ts:number}}
 */
export function windowEventToWire(ev) {
  if (!ev || typeof ev !== "object") throw new TypeError("event must be object");
  if (typeof ev.timeTrusted !== "boolean") throw new TypeError("timeTrusted must be boolean");
  if (!isIntIn(ev.occurredMs, 0, EVENT_TIME_MAX)) throw new TypeError("invalid occurredMs");
  const ts = ev.timeTrusted ? ev.occurredMs : 0;

  if (ev.kind === "STATE") {
    if (!isIntIn(ev.state, 0, 8)) throw new TypeError("invalid state");
    return { op: "STATE", args: [String(ev.state)], ts };
  }
  if (ev.kind === "ALERT") {
    if (ev.alert !== "door_long") throw new TypeError("invalid alert type");
    if (ev.status === "active") return { op: "ALERT", args: ["door_long", "active"], ts };
    if (!isIntIn(ev.refId, 1, EVENT_ID_MAX)) throw new TypeError("ALERT recovered requires refId");
    return { op: "ALERT", args: ["door_long", "recovered", String(ev.refId)], ts };
  }
  if (ev.kind !== "UNLOCK" && ev.kind !== "DENY") throw new TypeError("invalid event kind");
  if (!METHODS.has(ev.method)) throw new TypeError("invalid method");
  if (!isIntIn(ev.personId, 0, MAX_USER_ID)) throw new TypeError("invalid personId");

  if (ev.kind === "DENY") {
    // DENY 只带方式和用户，绝不携带 UID/页号等输入值。
    return {
      op: "DENY",
      args: [ev.method, ev.personId ? String(ev.personId) : "--"],
      ts,
    };
  }

  const person = ev.personId ? [String(ev.personId)] : [];
  if (ev.method === "R") {
    const uid = validateUidHex(ev.uid);
    return { op: "UNLOCK", args: ["R", uid, ...person], ts };
  }
  if (ev.method === "F") {
    if (!hasOwn(ev, "credentialRef") || !isIntIn(ev.credentialRef, 0, FP_PAGE_MAX)) {
      throw new TypeError("F unlock requires explicit page 0..999");
    }
    return { op: "UNLOCK", args: ["F", String(ev.credentialRef), ...person], ts };
  }
  return { op: "UNLOCK", args: [ev.method, ...person], ts };
}

/**
 * 生成一条完整的 RFC 7464 事件帧（事件帧 id 即设备事件号，独立于请求号）。
 * @param {WindowEvent} ev
 * @returns {string}
 */
export function encodeWindowEvent(ev) {
  const wire = windowEventToWire(ev);
  return encode(ev.id, "event", wire.op, wire.args, wire.ts);
}

/**
 * 接收端按「设备身份 + 事件号」去重（docs/04 §6.5）。
 * 不以时刻去重：同一毫秒内不同事件号的事件必须全部保留。
 */
export class DeviceEventDeduper {
  constructor() { this.seen = new Set(); }
  static key(deviceId, eventId) {
    if (typeof deviceId !== "string" || deviceId.length === 0) throw new TypeError("invalid deviceId");
    if (!isIntIn(eventId, 1, EVENT_ID_MAX)) throw new TypeError("invalid eventId");
    return `${deviceId}\u0000${eventId}`;
  }
  /** 已接受返回 false（重复）；首次接受返回 true。 */
  accept(deviceId, eventId) {
    const key = DeviceEventDeduper.key(deviceId, eventId);
    if (this.seen.has(key)) return false;
    this.seen.add(key);
    return true;
  }
  has(deviceId, eventId) {
    return this.seen.has(DeviceEventDeduper.key(deviceId, eventId));
  }
  get size() { return this.seen.size; }
  clear() { this.seen.clear(); }
}

/**
 * 单个模拟设备连接上的 v6 协议适配器。
 * 一次构造对应一条 TCP 连接；断线后旧实例 close()，重连必须新建实例重新 HELLO。
 * C 模拟器进程与事件窗口（source）不随连接关闭而停止。
 *
 * 就绪链路：HELLO 确认 → 当前 SYNC 快照/回放完成 → 本次同步后的 STAT 校准成功。
 * 任何一次新的 SYNC 开始立即撤销旧就绪（synced/syncAccepted/calibrated 全清），
 * CONFLICT、快照非法、写入失败都不得再进入 ready。
 */
export class SimSyncDevice {
  /**
   * @param {object} opts
   * @param {import("node:net").Socket} opts.socket 已建立的本机 TCP 连接（06B 进程桥）
   * @param {string} opts.deviceId 已登记设备身份
   * @param {string} [opts.firmware] 固件版本串
   * @param {EventSource} opts.source C 事件窗口/状态源
   * @param {(ev:WindowEvent)=>void} [opts.afterEventSent] 观测钩子（测试回放中插入新事件）
   * @param {(level:string,msg:string)=>void} [opts.onLog] 诊断日志（不含敏感值）
   * @param {(frame:object,dev:SimSyncDevice)=>boolean|Promise<boolean>} [opts.onRequest]
   *   非握手管理请求交给上层桥（本模块不执行远程开锁、不生成认证结果）
   */
  constructor(opts) {
    if (!opts || !opts.socket || typeof opts.socket.write !== "function") throw new TypeError("socket required");
    if (!opts.deviceId) throw new TypeError("deviceId required");
    if (!opts.source || typeof opts.source.syncSnapshot !== "function" ||
        typeof opts.source.stat !== "function" || typeof opts.source.subscribe !== "function") {
      throw new TypeError("source must implement syncSnapshot/stat/subscribe");
    }
    this.socket = opts.socket;
    this.deviceId = opts.deviceId;
    this.firmware = opts.firmware ?? "1.0.0";
    this.source = opts.source;
    this.afterEventSent = opts.afterEventSent ?? null;
    this.onLog = opts.onLog ?? (() => {});
    this.onRequest = opts.onRequest ?? null;

    this.splitter = new LineSplitter();
    this.requestSeq = 1;
    this.helloSeq = null;
    this.helloDone = false;
    this.helloUnixSec = null;
    this.synced = false;
    this.syncAccepted = false;
    this.calibrated = false;
    this.replaying = false;
    this.syncInProgress = false;
    this.closed = false;
    this.unsubscribe = null;
    this.liveQueue = [];
    this.sentIds = new Set();
    this.cursor = 0;       // 本连接已接受（已发送/已确认游标）的最大事件号
    this.syncAfterId = 0;  // 当前/最近一次 SYNC 的 afterId
    this.lastConflict = null;
    this.queue = Promise.resolve();
    this.stats = {
      hellos: 0, syncRequests: 0, syncReplies: 0, conflicts: 0,
      snapshotEventsSent: 0, liveEventsSent: 0, statReplies: 0,
      invalidFrames: 0, invalidEvents: 0, writeFailures: 0,
      rejectedSnapshots: 0, staleEvents: 0,
      lastSyncAfterId: null, lastSyncCount: 0, lastSentEventId: 0,
    };

    this._onData = (chunk) => this._handleData(chunk);
    this._onClose = () => this._cleanup();
    this._onError = (err) => {
      this.onLog("warn", `socket error: ${err?.message ?? "unknown"}`);
    };
    this.socket.on("data", this._onData);
    this.socket.on("close", this._onClose);
    this.socket.on("error", this._onError);
  }

  get ready() {
    return this.helloDone && this.synced && this.syncAccepted && this.calibrated && !this.closed;
  }

  /** 连接建立后调用：订阅同一 C 模拟器的新事件并发送 HELLO 首帧。 */
  start() {
    if (this.closed) return false;
    this.unsubscribe = this.source.subscribe((raw) => this._onSourceEvent(raw));
    this.helloSeq = this.requestSeq++;
    return this._writeRaw(encode(this.helloSeq, "request", "HELLO", [this.deviceId, this.firmware]));
  }

  /**
   * 关闭当前协议连接：停止订阅并丢弃回放/缓冲状态；不触碰 source/C 进程。
   * 重连必须重建实例并重新 HELLO（设备断连后需重新登录，见 docs/27 §6）。
   */
  close() {
    this._cleanup();
    if (this.socket && !this.socket.destroyed) {
      try { this.socket.destroy(); } catch { /* 已断开 */ }
    }
  }

  _revokeReady() {
    this.synced = false;
    this.syncAccepted = false;
    this.calibrated = false;
  }

  _cleanup() {
    if (this.closed) return;
    this.closed = true;
    this.helloDone = false;
    this._revokeReady();
    this.replaying = false;
    this.syncInProgress = false;
    this.liveQueue = [];
    this.sentIds = new Set();
    if (this.unsubscribe) {
      try { this.unsubscribe(); } catch { /* 忽略退订异常 */ }
      this.unsubscribe = null;
    }
    this.socket.off?.("data", this._onData);
    this.socket.off?.("close", this._onClose);
    this.socket.off?.("error", this._onError);
  }

  _writeRaw(str) {
    if (this.closed || !this.socket || this.socket.destroyed) return false;
    try {
      this.socket.write(str);
      return true;
    } catch {
      this.stats.writeFailures++;
      return false;
    }
  }

  _handleData(chunk) {
    const { lines, dropped } = this.splitter.push(chunk);
    if (dropped) this.onLog("warn", `丢弃 ${dropped} 条损坏记录`);
    for (const line of lines) {
      const frame = decode(line);
      if (!frame) {
        this.stats.invalidFrames++;
        this.onLog("warn", "非法 v6 记录已忽略");
        continue;
      }
      // 串行处理，保证 SYNC 回放与后续请求不交错。
      this.queue = this.queue
        .then(() => this._handleFrame(frame))
        .catch((err) => this.onLog("warn", `处理记录异常: ${err?.message ?? err}`));
    }
  }

  _onSourceEvent(raw) {
    if (this.closed) return;
    let ev;
    try {
      ev = normalizeWindowEvent(raw);
    } catch (err) {
      this.stats.invalidEvents++;
      this.onLog("warn", `窗口事件非法已拒绝: ${err?.message ?? err}`);
      return;
    }
    if (this.replaying || this.syncInProgress || !this.syncAccepted) {
      this.liveQueue.push(ev);
      return;
    }
    this._deliverLive(ev);
  }

  _deliverLive(ev) {
    if (ev.id <= this.cursor) {
      if (this.sentIds.has(ev.id)) return; // 已发送过的同号事件（重复推送）不重发
      this.stats.staleEvents++;
      this.onLog("warn", `拒绝过期/倒序实时事件 id=${ev.id} cursor=${this.cursor}`);
      return false;
    }
    this.sentIds.add(ev.id);
    this.cursor = ev.id;
    if (!this._sendEvent(ev)) return false;
    if (ev.kind !== "STATE") this.stats.liveEventsSent++;
    return true;
  }

  _sendEvent(ev) {
    const wire = encodeWindowEvent(ev);
    if (!this._writeRaw(wire)) {
      this.stats.writeFailures++;
      return false;
    }
    this.stats.lastSentEventId = Math.max(this.stats.lastSentEventId, ev.id);
    if (this.afterEventSent) {
      try { this.afterEventSent(ev); } catch (err) { this.onLog("warn", `钩子异常: ${err?.message ?? err}`); }
    }
    return true;
  }

  _drainLive() {
    const queued = this.liveQueue;
    this.liveQueue = [];
    // 回放期间缓冲的新事件按事件号升序发送；小于等于当前游标的旧/倒序条目明确拒绝。
    queued.sort((a, b) => a.id - b.id);
    for (const ev of queued) {
      if (this.closed) return false;
      if (this.sentIds.has(ev.id)) continue;
      if (ev.id <= this.cursor) {
        this.stats.staleEvents++;
        this.onLog("warn", `拒绝过期/倒序缓冲事件 id=${ev.id} cursor=${this.cursor}`);
        continue;
      }
      this.sentIds.add(ev.id);
      this.cursor = ev.id;
      if (!this._sendEvent(ev)) return false;
      if (ev.kind !== "STATE") this.stats.liveEventsSent++;
    }
    return true;
  }

  async _handleFrame(frame) {
    if (this.closed) return;
    if (frame.kind === "reply") {
      if (frame.cmd === "HELLO" && frame.seq === this.helloSeq && !this.helloDone) {
        this.helloDone = true;
        this.helloUnixSec = frame.args.length ? Number(frame.args[0]) : null;
        this.stats.hellos++;
        this.onLog("info", `HELLO ok fw=${this.firmware}`);
      }
      return;
    }
    if (frame.kind !== "request") return;

    if (!this.helloDone && frame.cmd !== "PING") {
      this.onLog("warn", `HELLO 未确认忽略 ${frame.cmd}`);
      return;
    }

    switch (frame.cmd) {
      case "PING":
        this._writeRaw(encode(frame.seq, "reply", "PING", []));
        return;
      case "TIME":
        if (frame.args.length === 1) {
          const sec = Number(frame.args[0]);
          if (Number.isSafeInteger(sec) && sec >= 0 && sec <= 0xffffffff) this.lastTimeSec = sec;
        }
        this._writeRaw(encode(frame.seq, "reply", "TIME", []));
        return;
      case "SYNC":
        await this._handleSync(frame);
        return;
      case "STAT":
        await this._handleStat(frame);
        return;
      default:
        if (this.onRequest) {
          let handled = false;
          try { handled = await this.onRequest(frame, this); } catch (err) {
            this.onLog("warn", `onRequest 异常: ${err?.message ?? err}`);
          }
          if (handled) return;
        }
        // 本模块不执行管理/开锁命令，也不补发旧命令；未接入的请求明确回 BUSY。
        this._writeRaw(encode(frame.seq, "error", frame.cmd, ["1"]));
    }
  }

  async _handleSync(frame) {
    if (this.syncInProgress || this.replaying) {
      this._writeRaw(encode(frame.seq, "error", "SYNC", ["1"]));
      return;
    }
    const afterId = Number(frame.args[0]);
    if (!isIntIn(afterId, 0, EVENT_ID_MAX)) {
      this._writeRaw(encode(frame.seq, "error", "SYNC", ["7"]));
      return;
    }

    this.stats.syncRequests++;
    // 新一次同步开始即撤销旧就绪与旧校准；当前连接后续必须重新完成 SYNC+STAT。
    this._revokeReady();
    this.syncInProgress = true;
    this.replaying = false;
    this.syncAfterId = afterId;
    this.cursor = afterId;
    this.sentIds = new Set();
    this.liveQueue = [];
    this.lastConflict = null;

    let snap;
    try {
      snap = await Promise.resolve(this.source.syncSnapshot(afterId));
    } catch (err) {
      this.onLog("warn", `SYNC 查询失败: ${err?.message ?? err}`);
      this.syncInProgress = false;
      this.liveQueue = [];
      this._writeRaw(encode(frame.seq, "error", "SYNC", ["1"]));
      return;
    }
    if (this.closed) return;

    if (!snap || typeof snap !== "object" || !Number.isInteger(snap.code)) {
      this.stats.rejectedSnapshots++;
      this.onLog("warn", "SYNC 快照缺少合法 code");
      this.syncInProgress = false;
      this.liveQueue = [];
      this._writeRaw(encode(frame.seq, "error", "SYNC", ["7"]));
      return;
    }

    const code = snap.code;
    if (code === 10) {
      const gapFrom = isIntIn(snap.gap?.from, 0, EVENT_ID_MAX) ? snap.gap.from : null;
      const gapTo = isIntIn(snap.gap?.to, 0, EVENT_ID_MAX) ? snap.gap.to : null;
      this.lastConflict = { afterId, from: gapFrom, to: gapTo };
      this.stats.conflicts++;
      this.onLog("warn", `SYNC CONFLICT afterId=${afterId} gap=${gapFrom}..${gapTo}`);
      this.syncInProgress = false;
      this.liveQueue = [];
      this._revokeReady();
      this._writeRaw(encode(frame.seq, "error", "SYNC", ["10"]));
      return;
    }
    if (code !== 0) {
      this.stats.rejectedSnapshots++;
      this.onLog("warn", `SYNC 失败 code=${code}`);
      this.syncInProgress = false;
      this.liveQueue = [];
      this._revokeReady();
      this._writeRaw(encode(frame.seq, "error", "SYNC", ["7"]));
      return;
    }

    let events;
    try {
      if (!Array.isArray(snap.events)) throw new TypeError("snapshot events must be array");
      if (!Number.isInteger(snap.count) || snap.count !== snap.events.length) {
        throw new TypeError("snapshot count mismatch");
      }
      events = snap.events.map((raw, index) => {
        try {
          return normalizeWindowEvent(raw);
        } catch (err) {
          throw new TypeError(`snapshot event[${index}] invalid: ${err?.message ?? err}`);
        }
      });
      for (let i = 0; i < events.length; i++) {
        if (events[i].id <= afterId) {
          throw new RangeError(`snapshot event id ${events[i].id} <= afterId ${afterId}`);
        }
        if (i > 0 && events[i].id <= events[i - 1].id) {
          throw new RangeError(`snapshot ids not strictly ascending at id ${events[i].id}`);
        }
      }
    } catch (err) {
      this.stats.rejectedSnapshots++;
      this.onLog("warn", `SYNC 快照非法（拒绝回放）: ${err?.message ?? err}`);
      this.syncInProgress = false;
      this.liveQueue = [];
      this._revokeReady();
      this._writeRaw(encode(frame.seq, "error", "SYNC", ["7"]));
      return;
    }

    // docs/04 §6.5：先返回快照数量，再按 id 升序发完旧快照，最后发回放期间新增事件。
    if (!this._writeRaw(encode(frame.seq, "reply", "SYNC", [String(events.length)]))) {
      this.syncInProgress = false;
      this.liveQueue = [];
      this._revokeReady();
      return;
    }
    this.stats.syncReplies++;
    this.stats.lastSyncAfterId = afterId;
    this.stats.lastSyncCount = events.length;

    this.replaying = true;
    for (const ev of events) {
      this.sentIds.add(ev.id);
      if (!this._sendEvent(ev)) {
        this.replaying = false;
        this.syncInProgress = false;
        this.liveQueue = [];
        this._revokeReady();
        return;
      }
      this.cursor = ev.id;
      this.stats.snapshotEventsSent++;
    }
    this.replaying = false;

    if (!this._drainLive()) {
      this.syncInProgress = false;
      this.liveQueue = [];
      this._revokeReady();
      return;
    }

    this.syncInProgress = false;
    this.synced = true;
    this.syncAccepted = true;
    this.calibrated = false; // 必须等本次同步完成后的 STAT 校准才能恢复 ready
  }

  async _handleStat(frame) {
    let stat;
    try {
      stat = await Promise.resolve(this.source.stat());
      const state = stat?.state;
      const cards = stat?.cards;
      const fps = stat?.fps;
      if (!isIntIn(state, 0, 8) || !isIntIn(cards, 0, 256) || !isIntIn(fps, 0, 1000)) {
        throw new TypeError("invalid stat snapshot");
      }
      if (!this._writeRaw(encode(frame.seq, "reply", "STAT",
        [String(state), String(cards), String(fps)]))) {
        this.calibrated = false;
        return;
      }
      this.stats.statReplies++;
      // STAT 只校准已完成当前 SYNC 的连接；早于/冲突中的 STAT 不得恢复就绪。
      this.calibrated = this.synced && this.syncAccepted && !this.closed;
    } catch (err) {
      this.calibrated = false;
      this.onLog("warn", `STAT 快照非法: ${err?.message ?? err}`);
      this._writeRaw(encode(frame.seq, "error", "STAT", ["7"]));
    }
  }

  /**
   * 远程 UNLOCK 前置门禁（禁止补执行过期远程开锁）。
   *
   * 协议缺口（交 01 协调）：v6 UNLOCK 请求不携带操作号与签发/有效期，
   * 服务端断线前的在途 UNLOCK 无法在设备端与重连后的新命令区分。因此：
   *   - 本模块不缓存任何跨连接命令，断线即丢弃；
   *   - 桥转发前必须显式提供 expiresAtMs（本机派发截止时刻）并调用本门禁；
   *   - 未就绪、无有效期、已过期一律拒绝，且本模块绝不自行生成 UNLOCK 事件。
   * @param {number} expiresAtMs
   * @param {number} [nowMs]
   * @returns {{ok:boolean,code:number,reason:string}}
   */
  gateRemoteUnlock(expiresAtMs, nowMs = Date.now()) {
    if (this.closed || !this.socket || this.socket.destroyed) {
      return { ok: false, code: 6, reason: "DISCONNECTED" };
    }
    if (!this.ready) return { ok: false, code: 1, reason: "NOT_READY" };
    if (!Number.isFinite(expiresAtMs)) return { ok: false, code: 7, reason: "NO_EXPIRY" };
    if (!Number.isFinite(nowMs) || nowMs > expiresAtMs) {
      return { ok: false, code: 9, reason: "EXPIRED" };
    }
    return { ok: true, code: 0, reason: "ALLOW_DELEGATE_TO_C_AUTH" };
  }
}

export default SimSyncDevice;
