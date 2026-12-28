import { user as validUser } from "./frame.js";
// 协议业务层：把 MCU 的 EVT 翻译成记录、打卡、页面推送（协议 §4、§7）。
// 只做「记录 + 统计」，不做业务裁决——密码/卡片/指纹的增删改归 MCU。


import { LOCK_STATE_TEXT } from "./frame.js";
import { log } from "./log.js";

/** 开锁方式 → 中文。 */
export const METHOD_TEXT = Object.freeze({
  P: "密码",
  R: "刷卡",
  F: "指纹",
  U: "远程",
  T: "临时密码",
});

/** 本地自然日键（YYYY-MM-DD），考勤按自然日切分（01 §3.1 F15）。 */
export function dateKey(ts) {
  const d = new Date(ts);
  const y = d.getFullYear();
  const m = String(d.getMonth() + 1).padStart(2, "0");
  const day = String(d.getDate()).padStart(2, "0");
  return `${y}-${m}-${day}`;
}

/** 绑定用户归一：`--`、空、越界都当成「未绑定」。 */
function normUser(v) {
  if (v === undefined || v === null) return "--";
  const s = String(v).trim();
  return validUser(s) ? s : "--";
}

/** 设备时间可信度：0 为未知，超过当前时间 5 分钟视为异常待核。 */
const MAX_FUTURE_SKEW_MS = 5 * 60_000;
function timeStatus(ts) {
  if (!ts) return "unknown";
  if (ts > Date.now() + MAX_FUTURE_SKEW_MS) return "suspect";
  return "ok";
}

export class Protocol {
  /**
   * @param {import("./store.js").Store} store
   * @param {import("./device.js").DeviceLink} device
   * @param {(msg:object)=>void} broadcast 推给所有浏览器
   */
  constructor(store, device, broadcast) {
    this.store = store;
    this.device = device;
    this.broadcast = broadcast;
  }

  /**
   * 处理一条 MCU 事件帧。
   * @param {{seq:number, name:string, args:string[]}} frame
   */
  handleEvent(frame) {
    const { name, args, ts, seq } = frame;

    switch (name) {
      case "UNLOCK":
        return this._onUnlock(args, ts, seq);
      case "DENY":
        return this._onDeny(args, ts, seq);
      case "STATE":
        return this._onState(args, ts);
      case "CARDADD":
        return this._onCardAdd(args, ts);
      case "FPADD":
        return this._onFpAdd(args, ts);
      case "ALERT":
        // 门久开等告警由 AlertManager 独立订阅 device "event" 落 store.alerts（docs/04 §4.2），
        // 不进入认证记录/考勤，避免在协议层重复广播或误记。
        return;
      default:
        log.warn("PROTO", `未知事件 ${name}，仅记录`);
        this.broadcast({ type: "event", name, args, ts });
    }
  }

  /** EVT UNLOCK <P|R|F|U|T> [id] [userID]（协议 §4.2） */
  _onUnlock(args, ts, seq) {
    const [method = "P", a, b] = args;
    // P/U 无 id；R 跟 UID；F 跟 pageID；T 无 id。userID 在尾部。
    const hasId = method === "R" || method === "F";
    const id = hasId ? a : null;
    const user = normUser(hasId ? b : a);

    const status = timeStatus(ts);
    const rec = {
      ts,
      deviceId:this.device.cfg.deviceId, eventId:seq,
      kind: "UNLOCK",
      method,
      id,
      user,
      result: "ok",
      source: "event",
      timeStatus: status,
    };
    const added = this.store.addRecord(rec);
    if (!added) return; // 重复回放：不再计考勤、不重复推送

    // 只有时间可信且已绑定用户的成功开锁计入考勤
    if (status === "ok" && user !== "--") this.store.markAttendance(dateKey(ts), user, ts);
    if (status !== "ok") log.warn("PROTO", `开锁事件时间${status === "unknown" ? "未知" : "异常"}（事件 ${seq}），已标记待核`);
    log.info("PROTO", "开锁方式 " + (METHOD_TEXT[method] ?? method));

    this.broadcast({ type: "event", name: "UNLOCK", args, ts });
    this.broadcast({ type: "records", items: this.store.queryRecords({ limit: 1 }), live: true });
  }

  /** EVT DENY <P|R|F> [userID] */
  _onDeny(args, ts, seq) {
    const [method = "P", a] = args;
    const status = timeStatus(ts);
    const rec = { ts, deviceId:this.device.cfg.deviceId, eventId:seq, kind: "DENY", method, id: null, user: normUser(a), result: "deny", source: "event", timeStatus: status };
    if (!this.store.addRecord(rec)) return;
    if (status !== "ok") log.warn("PROTO", `失败事件时间${status === "unknown" ? "未知" : "异常"}（事件 ${seq}），已标记待核`);
    log.info("PROTO", `验证失败 ${METHOD_TEXT[method] ?? method}`);
    this.broadcast({ type: "event", name: "DENY", args, ts });
    this.broadcast({ type: "records", items: this.store.queryRecords({ limit: 1 }), live: true });
  }

  /** EVT STATE <n>：只推送不落盘（协议 §7）。 */
  _onState(args, ts) {
    const n = Number(args[0]);
    if (!Number.isInteger(n)) return;
    this.device.stat.state = n;
    this.device.stat.at = ts;
    log.debug("PROTO", `状态 → ${LOCK_STATE_TEXT[n] ?? n}`);
    this.broadcast({ type: "event", name: "STATE", args: [String(n)], ts, text: LOCK_STATE_TEXT[n] ?? String(n) });
    this.broadcast({ type: "state", ...this.device.state() });
  }

  /** EVT CARDADD OK <uid> | FAIL <code> */
  _onCardAdd(args, ts) {
    const [verdict = "", detail = ""] = args;
    if (verdict === "OK") {
      log.info("PROTO", "录卡成功");
    } else {
      log.warn("PROTO", `录卡失败 code=${detail}`);
    }
    this.broadcast({ type: "event", name: "CARDADD", args, ts });
    if (verdict === "OK") this._recalibrate();
  }

  /** EVT FPADD OK <id> | FAIL <code> */
  _onFpAdd(args, ts) {
    const [verdict = "", detail = ""] = args;
    if (verdict === "OK") {
      log.info("PROTO", `指纹录入成功 pageID=${detail}`);
    } else {
      log.warn("PROTO", `指纹录入失败 code=${detail}`);
    }
    this.broadcast({ type: "event", name: "FPADD", args, ts });
    if (verdict === "OK") this._recalibrate();
  }

  /** 录卡/录指纹终态成功后重取 STAT，避免用本地推断更新卡片/指纹数。 */
  _recalibrate() {
    if (!this.device.ready) return;
    this.device.send("STAT", [], { silent: true }).then((res) => {
      if (res?.ok) this.applyStat(res.args);
    }).catch(() => {});
  }

  /**
   * 从已校验的 STAT 结果同步设备状态。
   */
  applyStat(args) {
    const [state, cards, fps] = args.map(Number);
    this.device.stat = { state, cards, fps, at: Date.now() };
    this.broadcast({ type: "state", ...this.device.state() });
    return true;
  }

  /** 管理指令成功 → MCU 侧会话刷新，同步更新服务端视图。 */
  noteAdminAction(ok) {
    if (ok) this.device.adminSessionAt = Date.now();
  }
}
