// v6 线上字段映射。位置参数只在进程内部使用。取值范围由网关和设备独立检查。
export const VERSION = 6;
export const WS_PATH = "/v6/ws";
const requests = {
  HELLO: "deviceId firmware", AUTH: "password", SETPW: "pin userId", SETAPW: "password",
  CARD: "index", CARDLIST: "offset", CARDADD: "userId", CARDBIND: "uid userId", CARDDEL: "uid",
  FPLIST: "afterPage", FPDEL: "page", FPBIND: "page userId", PINBIND: "userId",
  TIME: "unixSec", SYNC: "afterEventId", MODE: "mode enabled"
};
const replies = {
  HELLO: "unixSec", STAT: "state cards fingerprints", CARDS: "count", CARD: "uid userId",
  PWINFO: "userId", FPCNT: "count", CARDADD: "status", FPADD: "status", SYNC: "count",
  MODE: "enabled"
};
const integers = new Set(("state cards fingerprints userId page afterPage afterUserId index offset unixSec " +
  "afterEventId expireSec maxUses left count code refId").split(" "));

function fields(kind, op, args, browser) {
  const [first] = args;
  if (kind === "error") return "code";
  if (kind === "event") {
    if (op === "ALERT") return "type status refId";
    if (op === "STATE") return "state";
    if (op === "DENY") return "method userId";
    if (op === "UNLOCK") return first === "R" ? "method uid userId" :
      first === "F" ? "method page userId" : "method userId";
    return first === "FAIL" ? "status code" : op === "FPADD" ? "status page" : "status uid";
  }
  if (kind === "reply") {
    if (op === "TEMPPW") return args.length === 1 ? "count" : "ref expireSec maxUses left";
    // USER 应答按形状区分：NEXT 为 userId/name/enabled，查询为 value，LIST 为数量。
    if (op === "USER") {
      if (args.length === 3) return "userId name enabled";
      return "value";
    }
    return replies[op];
  }
  if (op === "USER") {
    if (first === "ADD") return browser ? "action name" : "action userId name";
    if (first === "DEL") return "action userId";
    if (first === "RENAME") return "action userId name";
    if (first === "SET_ENABLED") return "action userId enabled";
    if (first === "LIST") return "action";
    if (first === "NEXT") return args.length === 1 ? "action" : "action afterUserId";
    return "userId";
  }
  if (op === "TEMPPW") {
    if (first === "ADD") return "action pin expireSec maxUses";
    if (first === "DEL") return "action ref";
    return first === "LIST" || first === "CLR" ? "action" : "index";
  }
  return requests[op];
}

function value(key, raw) {
  if (key === "userId" && (raw === null || raw === "--")) return null;
  if (key === "enabled") {
    if (raw !== "1" && raw !== "0") throw new TypeError("invalid flag");
    return raw === "1";
  }
  if (!integers.has(key)) return raw;
  const n = Number(raw);
  if (!Number.isSafeInteger(n) || String(n) !== raw) throw new TypeError("invalid integer");
  return n;
}

const isPage = (kind, op) => kind === "reply" && (op === "CARDLIST" || op === "FPLIST");
export function pack(kind, op, args, browser = false) {
  if (isPage(kind, op)) {
    const key = op === "CARDLIST" ? "uid" : "page";
    return { items: args.map(pair => {
      const [id, user] = pair.split(",");
      return { [key]: value(key, id), userId: value("userId", user) };
    }) };
  }
  if (!args.length) return {};
  const keys = fields(kind, op, args, browser)?.split(" ");
  if (!keys || keys.length < args.length) throw new TypeError("invalid payload");
  // 事件允许省略尾部可选字段（UNLOCK 的 userId、ALERT 的 refId）；请求仅 MODE/SETPW 可省尾字段。
  if (kind !== "event" && keys.length !== args.length && op !== "MODE" && op !== "SETPW") {
    throw new TypeError("invalid payload");
  }
  return Object.fromEntries(args.map((raw, i) => [keys[i], value(keys[i], raw)]));
}

function scalar(v) {
  if (v === null) return "--";
  if (typeof v === "boolean") return v ? "1" : "0";
  if (typeof v === "string" || Number.isSafeInteger(v)) return String(v);
  throw new TypeError("invalid scalar");
}

export function unpack(kind, op, payload, browser = false) {
  if (!payload || Array.isArray(payload) || typeof payload !== "object") throw new TypeError("invalid payload");
  const args = isPage(kind, op)
    ? payload.items.map(row => Object.values(row).map(scalar).join(","))
    : Object.values(payload).map(scalar);
  if (JSON.stringify(pack(kind, op, args, browser)) !== JSON.stringify(payload)) {
    throw new TypeError("invalid fields");
  }
  return args;
}

// 管理口令不裁剪空格。禁止控制字符、孤立代理项和纯空白。
export function adminPassword(s) {
  return typeof s === "string" && /^[^\p{Cc}\p{Cs}]{15,64}$/u.test(s) && /\S/u.test(s);
}

// 可变长度 PIN 公共边界（docs/42，B1 定义；B2～B5 已接入固件、网关、网页与 Mock）。
// 与 firmware/include/lock_pin_limits.h 同义；网关按已认证 HELLO 固件标识（-p12 后缀）
// 决定是否向设备下发 7～12 位长码，未声明的旧设备仍只允许六位。
export const LOCK_PIN_MIN_LEN = 6;
export const LOCK_PIN_MAX_LEN = 12;
export const LOCK_PIN_DEFAULT_LEN = 6;
export const LOCK_PIN_INPUT_MAX = 16;
export const LOCK_PIN_TEXT_CAP = LOCK_PIN_MAX_LEN + 1;

// 纯字符串规则：仅 6～12 位 ASCII 数字 [0-9]，保留前导零；不裁剪、不转数值、不做全角/Unicode 归一化。
export function lockPinValid(s) {
  return typeof s === "string" && /^[0-9]{6,12}$/.test(s);
}
