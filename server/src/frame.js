import { VERSION, adminPassword, lockPinValid, pack, unpack } from "../../web/contract.mjs";
export const ERR_NAMES = Object.freeze({
  1: "BUSY",
  2: "CARD_FAIL",
  3: "CARD_FULL",
  4: "CARD_NF",
  5: "FP_FAIL",
  6: "NET",
  7: "PARAM",
  8: "NOT_ADMIN",
  9: "TIMEOUT",
  10: "CONFLICT",
  11: "LOCKED",
  12: "TEMP_FULL",
  13: "USER_FAIL",
  14: "STORE",
  15: "UNSUPPORTED",
});

/** 协议 §4.1 状态码。 */
export const LOCK_STATES = Object.freeze([
  "S_IDLE",
  "S_PWD_INPUT",
  "S_RFID_WAIT",
  "S_FP_AUTH",
  "S_UNLOCKED",
  "S_DENIED",
  "S_CARD_ADD",
  "S_FP_ADD",
  "S_LOCKOUT",
]);

/** 协议 §4.1 状态码的中文说明，给页面直接显示。 */
export const LOCK_STATE_TEXT = Object.freeze({
  0: "待机",
  1: "密码输入中",
  2: "等待刷卡",
  3: "指纹认证中",
  4: "已开锁",
  5: "验证失败",
  6: "录卡模式",
  7: "录指纹模式",
  8: "失败锁定",
});


// RFC 7464 子集。内部参数按位置校验，外部对象由 contract.mjs 编解码。
export const MAX_BYTES = 2048;
export const NO_AUTH_CMDS = new Set(["PING", "STAT"]);
const pin = s => lockPinValid(s);
export const uid = /^(?:[A-F0-9]{8}|[A-F0-9]{14}|[A-F0-9]{20})$/;
export const MAX_USER_ID = 0xffffffff;
export const user = s => /^[1-9]\d{0,9}$/.test(s) && Number(s) <= MAX_USER_ID;
// 姓名：1～24 个码点、UTF-8 最多 96 字节，不允许首尾空格，允许同名（docs/04 §3.1）。
export const userName = s => typeof s === "string" && s.trim() === s &&
  /^[\p{L}\p{N} _.-]{1,24}$/u.test(s) && Buffer.byteLength(s, "utf8") <= 96;
const num = max => s => /^(0|[1-9]\d*)$/.test(s) && Number(s) <= max;
const index = num(255), page = num(999), seconds = num(4294967295);
const ref = /^t[0-9a-f]{16}$/;
const flag = /^[01]$/, state = /^[0-8]$/, person = s => s === "--" || user(s);
// 显式 null 在内部位置参数里记作 "--"；空字符串/数字字符串/0 都不能代替 null。
const bindUser = s => s === "--" || user(s);
const rules = {
  PING:[[]], STAT:[[]], AUTH:[[adminPassword]], UNLOCK:[[]], SETPW:[[pin],[pin,user]], SETAPW:[[adminPassword]],
  PWINFO:[[]],
  CARDS:[[]], CARDLIST:[[],[index]], CARD:[[index]], CARDADD:[[],[user]], CARDBIND:[[uid,bindUser]], CARDDEL:[[uid]], CARDCLR:[[]],
  FPCNT:[[]], FPADD:[[]], FPLIST:[[],[page]], FPDEL:[[page]], FPCLR:[[]], FPBIND:[[page,bindUser]],
  PINBIND:[[bindUser]],
  TIME:[[seconds]], SYNC:[[safeDecimal]], MODE:[["PEEK"],["PEEK",flag]],
  TEMPPW:[["ADD",pin,seconds,index],["LIST"],["CLR"],["DEL",ref],[num(31)]],
  USER:[["ADD",user,userName],["DEL",user],["LIST"],["NEXT"],["NEXT",user],["RENAME",user,userName],["SET_ENABLED",user,flag],[user]]
};
function safeDecimal(s) { return num(Number.MAX_SAFE_INTEGER)(s); }
/** FPLIST 应答的整体校验：0~20 个 "page,user" 组，page 0~999 升序，user 为用户编号或 "--"。 */
function fpList(args) {
  if (args.length > 20) return false;
  let prev = -1;
  for (const item of args) {
    const parts = item.split(",");
    if (parts.length !== 2 || !num(999)(parts[0]) || !person(parts[1])) return false;
    const page = Number(parts[0]);
    if (page <= prev) return false;
    prev = page;
  }
  return true;
}
const events = {
  STATE:[[state]], CARDADD:[["OK",uid],["FAIL",/^(?:[1-9]|1[0-5])$/]], FPADD:[["OK",page],["FAIL",/^(?:[1-9]|1[0-5])$/]],
  UNLOCK:[[/^[PUT]$/],[/^[PUT]$/,person],["R",uid],["R",uid,person],["F",page],["F",page,person]],
  DENY:[[/^[PRFUT]$/,person]],
  // ALERT（docs/04 §4.2）：type,status[,refId]；active 无 refId，recovered 必带触发事件号
  ALERT:[[/^door_long$/,/^active$/],[/^door_long$/,/^recovered$/,safeDecimal]]
};
const results = {
  HELLO:[[seconds]], STAT:[[state,num(256),num(1000)]], CARDS:[[num(256)]], CARD:[[uid],[uid,person]],
  PWINFO:[[person]],
  FPCNT:[[num(1000)]], CARDADD:[["WAIT"]], FPADD:[["WAIT"]], SYNC:[[safeDecimal]],
  // FPLIST：0~20 个 "page,user" 组，page 升序，未绑定用户记 "--"（04 §3）
  FPLIST:[[fpList]],
  MODE:[[],[flag]], TEMPPW:[[],[num(32)],[ref,seconds,index,index]],
  // USER：空对象成功、单值姓名/数量、NEXT 的 userId+name+enabled。
  USER:[[],[userName],[num(MAX_USER_ID)],[user,userName,flag]]
};
function matches(patterns, args) {
  return patterns.some(row => row.length === args.length && row.every((r,i) =>
    typeof r === "string" ? r === args[i] : typeof r === "function" ? r(args[i]) : r.test(args[i])));
}

/**
 * 请求子操作与应答形状关联检查（04 §3）。
 * decode 只校验单帧形状，这里补上「这个请求应该得到哪种结果」。
 */
export function replyMatchesRequest(cmd, reqArgs, replyArgs) {
  if (!Array.isArray(reqArgs) || !Array.isArray(replyArgs)) return false;
  if (cmd === "CARDLIST") return Number(reqArgs[0] ?? 0) + replyArgs.length <= 256;
  if (cmd === "FPLIST") {
    return fpList(replyArgs) && (!reqArgs.length || !replyArgs.length ||
      Number(replyArgs[0].split(",")[0]) > Number(reqArgs[0]));
  }
  if (cmd === "USER") {
    const sub = reqArgs[0];
    if (sub === "ADD" || sub === "DEL" || sub === "RENAME" || sub === "SET_ENABLED") return replyArgs.length === 0;
    if (sub === "LIST") return replyArgs.length === 1 && num(MAX_USER_ID)(replyArgs[0]);
    if (sub === "NEXT") {
      return replyArgs.length === 0 ||
        (replyArgs.length === 3 && user(replyArgs[0]) && userName(replyArgs[1]) && flag.test(replyArgs[2]));
    }
    return replyArgs.length === 1 && userName(replyArgs[0]);
  }
  if (cmd === "TEMPPW") {
    const sub = reqArgs[0];
    if (sub === "ADD" || sub === "DEL" || sub === "CLR") return replyArgs.length === 0;
    if (sub === "LIST") return replyArgs.length === 1 && num(32)(replyArgs[0]);
    return replyArgs.length === 4 && ref.test(replyArgs[0]);
  }
  if (cmd === "MODE") {
    return reqArgs.length === 1
      ? replyArgs.length === 1 && flag.test(replyArgs[0])
      : replyArgs.length === 0;
  }
  return true;
}
function valid([v, seq, kind, cmd, args, ts], length) {
  if (v !== VERSION || !Number.isSafeInteger(seq) || seq < 1 || typeof cmd !== "string" ||
      !Array.isArray(args) || !args.every(s => typeof s === "string")) return false;
  // FPLIST 是整体校验：0~20 个 "page,user" 组，args 长度本身不固定（可超过 4 项）。
  if (kind === "reply" && cmd === "FPLIST") return length === 5 && fpList(args);
  if (kind === "reply" && cmd === "CARDLIST") {
    const seen = new Set();
    return length === 5 && args.length <= 32 && args.every(item => {
      const parts = item.split(",");
      if (parts.length !== 2 || !uid.test(parts[0]) || !person(parts[1]) || seen.has(parts[0])) return false;
      seen.add(parts[0]);
      return true;
    });
  }
  if (args.length > 4) return false;
  if (kind === "event") return length === 6 && Number.isSafeInteger(ts) && ts >= 0 &&
    ts <= 8640000000000000 && Object.hasOwn(events,cmd) && matches(events[cmd],args);
  if (length !== 5 || (cmd !== "HELLO" && !Object.hasOwn(rules,cmd))) return false;
  if (kind === "request") return matches(cmd === "HELLO" ?
    [[/^[a-zA-Z0-9_-]{1,48}$/, /^[a-zA-Z0-9_.-]{1,48}$/]] : rules[cmd], args);
  if (kind === "error") return matches([[/^([1-9]|1[0-5])$/]],args);
  return kind === "reply" && matches(results[cmd] ?? [[]],args);
}
export function encode(seq, kind, cmd, args = [], ts) {
  const row = [VERSION,seq,kind,cmd,args];
  if (kind === "event") row.push(ts);
  if (!valid(row,row.length)) throw new TypeError("invalid v6 record");
  const payload = pack(kind, cmd, args);
  const wire = "\x1e" + JSON.stringify({ v: VERSION, id: seq, kind, op: cmd, payload, ts: row[5] }) + "\n";
  if (Buffer.byteLength(wire) > MAX_BYTES) throw new RangeError("oversize");
  return wire;
}
export function decode(line) {
  try {
    // v6 数值字段只收十进制整数，避免浮点舍入后碰撞。
    if (typeof line !== "string" || Buffer.byteLength(line) > MAX_BYTES - 2 ||
        /[\r\n]/.test(line)) return null;
    const { v, id: seq, kind, op: cmd, payload, ts } = JSON.parse(line);
    if (v !== VERSION || typeof cmd !== "string" || (kind === "event") !== (ts !== undefined)) return null;
    const args = unpack(kind, cmd, payload);
    // 重编码同时检查重复键、非规范数字、字段顺序和所有业务约束。
    if (encode(seq, kind, cmd, args, ts).slice(1, -1) !== line) return null;
    return { seq, kind, cmd, args, payload, ts, name: cmd, code: kind === "error" ? payload.code : undefined };
  } catch { return null; }
}
export class LineSplitter {
  buf = Buffer.alloc(MAX_BYTES - 2);
  decoder = new TextDecoder("utf-8", {fatal:true,ignoreBOM:true});
  size = -1;
  reset() { this.size = -1; }
  push(chunk) {
    let dropped = 0;
    const lines = [];
    for (const b of Buffer.from(chunk)) {
      if (b === 30) {
        if (this.size >= 0) dropped++;
        this.size = 0;
      } else if (this.size < 0) continue;
      else if (b === 10) {
        try { lines.push(this.decoder.decode(this.buf.subarray(0,this.size))); }
        catch { dropped++; }
        this.reset();
      } else if (this.size === this.buf.length) {
        dropped++;
        this.reset();
      } else this.buf[this.size++] = b;
    }
    return {lines,dropped};
  }
}
