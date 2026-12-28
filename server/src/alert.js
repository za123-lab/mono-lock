// 告警业务层（Agent 05 事件记录与告警）：实现告警记录、网关接收、历史保存与前端通知。
//
// 设计边界（严格遵循 docs/04 与 docs/17 §4、docs/27 §6、归档 docs/37 的既有口径）：
//   - 「优先复用已有协议和事件通道」：连续错误锁定与告警恢复用既有 STATE 事件派生
//     （docs/04 §4.1 状态 8 = 本地失败锁定，§4.2 STATE 事件已定义），不新增协议字段。
//   - 「门久开」等尚无 docs/04 契约的告警：不在此自行造协议；提供通用 ingestAlert() 入口，
//     待 docs/37 最小协议变更建议经网络 Agent / 01 评审并更新 docs/04 后，由 01 把设备
//     告警事件接到同一入口（禁止冒充认证事件写入 lock_event_window）。
//   - 告警独立于认证事件记录（不与 UNLOCK/DENY 混存、不计考勤），单独持久化到 store.alerts。
//   - 去重按「设备 ID + 告警 ID」；告警 ID 由触发事件号派生，天然稳定，重复回放不重复入库。
//   - 本模块不读写 web/（06A 独占），只通过 broadcast({type:"alert",...}) 给出通知接口，
//     由 06A 决定展示；历史查询见 listAlerts()/store.queryAlerts()。

export const ALERT_KIND = Object.freeze({
  LOCKOUT: "lockout",     // 连续错误锁定（STATE=8 进入 active / 离开 recovered）
  DOOR_LONG: "door_long", // 门久开（待 docs/04 协议评审后再接入，当前不由本模块产生）
});

export const ALERT_STATUS = Object.freeze({
  ACTIVE: "active",
  RECOVERED: "recovered",
});

const STATE_LOCKOUT = 8;

export class AlertManager {
  /**
   * @param {import("./store.js").Store} store
   * @param {{broadcast?:(msg:object)=>void, deviceId?:string}} [opts]
   */
  constructor(store, opts = {}) {
    this.store = store;
    this.broadcast = typeof opts.broadcast === "function" ? opts.broadcast : () => {};
    this.deviceId = opts.deviceId ?? null;
    /** 每设备上一拍 STATE（锁定边沿识别）。 */
    this._lastState = new Map();
    /** 每设备当前 active 的锁定告警 alertId（恢复时定位并更新）。 */
    this._activeLockout = new Map();
  }

  _deviceId(frame) {
    return frame?.deviceId || this.deviceId || "unknown-device";
  }

  /**
   * 处理一条设备事件帧（与 protocol.handleEvent 同源，独立订阅 device.on("event")）。
   * 目前只从 STATE 派生锁定告警/恢复；未来 ALERT 事件在协议确认后于此处接入。
   * @param {{kind:string, cmd?:string, name?:string, args?:string[], ts?:number, seq?:number}} frame
   */
  handleEvent(frame) {
    if (!frame || frame.kind !== "event") return;
    const op = frame.cmd ?? frame.name;
    if (op === "STATE") this._onState(frame);
    else if (op === "ALERT") this._onAlert(frame);
  }

  /**
   * ALERT 事件（docs/04 §4.2）：首版 type=door_long。
   * active：按 deviceId+事件号生成稳定 alertId 并新增；recovered：用 refId 关联同一 alertId 就地更新。
   * 去重：deviceId+alertId（store.addAlert），重复回放不重复推送；晚到的旧恢复只命中旧 alertId，
   * 不关闭新告警；仅有恢复帧（找不到 active）标待核，occurredAt=0，不虚构开始时间。
   * @param {{args?:string[], seq?:number, ts?:number, cmd?:string, name?:string}} frame
   */
  _onAlert(frame) {
    const deviceId = this._deviceId(frame);
    const [type, status, refRaw] = Array.isArray(frame.args) ? frame.args : [];
    if (type !== ALERT_KIND.DOOR_LONG) return; // 首版仅门久开
    const eventId = Number.isSafeInteger(frame.seq) ? frame.seq : null;
    const ts = Number.isSafeInteger(frame.ts) && frame.ts > 0 ? frame.ts : 0;

    if (status === ALERT_STATUS.ACTIVE) {
      const alertId = `door_long:${deviceId}:${eventId ?? "na"}`;
      const alert = {
        deviceId, alertId, kind: ALERT_KIND.DOOR_LONG, status: ALERT_STATUS.ACTIVE,
        triggerEventId: eventId, occurredAt: ts, receivedAt: Date.now(),
        recoveredAt: null, recoveredEventId: null,
      };
      if (this.store.addAlert(alert)) this.broadcast({ type: "alert", alert });
      return;
    }

    if (status === ALERT_STATUS.RECOVERED) {
      const refId = Number.parseInt(refRaw, 10);
      const alertId = `door_long:${deviceId}:${Number.isSafeInteger(refId) ? refId : "na"}`;
      const existing = this.store.alerts.find(a => a.deviceId === deviceId && a.alertId === alertId);
      if (existing) {
        if (existing.status === ALERT_STATUS.RECOVERED) return; // 重复回放不重复推送
        const patch = {
          status: ALERT_STATUS.RECOVERED,
          recoveredAt: ts > 0 ? ts : Date.now(),
          recoveredEventId: eventId ?? null,
        };
        if (this.store.updateAlert(deviceId, alertId, patch)) {
          const updated = this.store.alerts.find(a => a.deviceId === deviceId && a.alertId === alertId);
          this.broadcast({ type: "alert", alert: { ...updated }, recovered: true });
        }
        return;
      }
      // 仅有恢复帧/丢失关联：标待核，不虚构开始时间，不误关其他告警
      const alert = {
        deviceId, alertId, kind: ALERT_KIND.DOOR_LONG, status: ALERT_STATUS.RECOVERED,
        triggerEventId: Number.isSafeInteger(refId) ? refId : null, occurredAt: 0,
        receivedAt: Date.now(), recoveredAt: ts > 0 ? ts : Date.now(),
        recoveredEventId: eventId ?? null, pending: true,
      };
      if (this.store.addAlert(alert)) this.broadcast({ type: "alert", alert });
    }
  }

  _onState(frame) {
    const deviceId = this._deviceId(frame);
    const raw = Array.isArray(frame.args) ? frame.args[0] : frame.state;
    const state = Number(raw);
    if (!Number.isInteger(state)) return;
    const eventId = Number.isSafeInteger(frame.seq) ? frame.seq : null;
    const ts = Number.isSafeInteger(frame.ts) && frame.ts > 0 ? frame.ts : 0;
    const prev = this._lastState.get(deviceId);
    this._lastState.set(deviceId, state);

    if (state === STATE_LOCKOUT && prev !== STATE_LOCKOUT) {
      this._raiseLockout(deviceId, eventId, ts);
    } else if (state !== STATE_LOCKOUT && prev === STATE_LOCKOUT) {
      this._recoverLockout(deviceId, eventId, ts);
    }
  }

  _raiseLockout(deviceId, eventId, ts) {
    const alertId = `lockout:${deviceId}:${eventId ?? "na"}`;
    const alert = {
      deviceId,
      alertId,
      kind: ALERT_KIND.LOCKOUT,
      status: ALERT_STATUS.ACTIVE,
      triggerEventId: eventId,
      occurredAt: ts,
      receivedAt: Date.now(),
      recoveredAt: null,
      recoveredEventId: null,
    };
    if (this.store.addAlert(alert)) {
      this._activeLockout.set(deviceId, alertId);
      this.broadcast({ type: "alert", alert });
    }
  }

  _recoverLockout(deviceId, eventId, ts) {
    const activeId = this._activeLockout.get(deviceId);
    if (!activeId) return; // 未见 active 锁定，忽略（避免孤立恢复记录）
    const patch = {
      status: ALERT_STATUS.RECOVERED,
      recoveredAt: ts > 0 ? ts : Date.now(),
      recoveredEventId: eventId ?? null,
    };
    if (this.store.updateAlert(deviceId, activeId, patch)) {
      this._activeLockout.delete(deviceId);
      const updated = this.store.alerts.find(a => a.deviceId === deviceId && a.alertId === activeId);
      this.broadcast({ type: "alert", alert: { ...updated }, recovered: true });
    }
  }

  /**
   * 通用告警入口（供协议确认后的门久开/其他告警接入；去重按 deviceId+alertId）。
   * @param {{alertId:string, kind:string, deviceId?:string, status?:string, occurredAt?:number, [k:string]:any}} input
   * @returns {boolean} 是否新增入库（重复/已存在返回 false）
   */
  ingestAlert(input) {
    if (!input || !input.alertId || !input.kind) return false;
    const alert = {
      ...input,
      deviceId: input.deviceId || this.deviceId || "unknown-device",
      status: input.status || ALERT_STATUS.ACTIVE,
    };
    if (!this.store.addAlert(alert)) return false;
    this.broadcast({ type: "alert", alert });
    return true;
  }

  /** 历史查询（新的在前）。 */
  listAlerts(opts) {
    return this.store.queryAlerts(opts);
  }
}

export default AlertManager;