import { profileError } from "../../web/roster.mjs";
import { dateKey, validDay, validRule, isPunch } from "./attendance.js";
// 数据持久化：data/*.json（01 §7.1、02 §3.3）。
// 写文件一律「临时文件 + rename」，避免进程被杀时留下半截 JSON。
// 所有文件都是服务器侧数据，不进 git（.gitignore 已排除 server/data/）。

import fs from "node:fs/promises";
import path from "node:path";
import { randomUUID } from "node:crypto";
import { MAX_USER_ID, user as validUser, userName } from "./frame.js";
import { log } from "./log.js";

/**
 * @param {string} filePath
 * @param {any} fallback 文件不存在时返回的初始值
 */
async function readJson(filePath, fallback) {
  try {
    const text = await fs.readFile(filePath, "utf8");
    if (!text.trim()) throw new Error("空数据文件");
    return JSON.parse(text);
  } catch (err) {
    if (err.code === "ENOENT") return structuredClone(fallback);
    throw new Error(`读取 ${path.basename(filePath)} 失败，已停止加载`, { cause: err });
  }
}

/** 判断两条记录是否为同一业务事件（同号去重时用于区分「重复回放」与「同号异内容」）。 */
function sameRecord(a, b) {
  const keys = ["ts", "kind", "method", "id", "user", "result"];
  return keys.every((k) => (a[k] ?? null) === (b[k] ?? null));
}

/** 原子写：先写 .tmp 并 fsync，再 rename。 */
async function writeJsonAtomic(filePath, data) {
  const tmp = `${filePath}.tmp`;
  const handle = await fs.open(tmp, "w");
  try {
    await handle.writeFile(JSON.stringify(data, null, 2), "utf8");
    await handle.sync();
  } finally {
    await handle.close();
  }
  await fs.rename(tmp, filePath);
}

/**
 * 数据仓库。内存里是唯一活对象，落盘由 save() 触发（节流 + 关键路径立即落盘）。
 */
export class Store {
  /**
   * @param {string} dataDir
   * @param {{maxRecords:number}} cfg
   */
  constructor(dataDir, cfg) {
    this.dir = dataDir;
    this.maxRecords = cfg.maxRecords;

    this.files = {
      records: path.join(dataDir, "records.json"),
      users: path.join(dataDir, "users.json"),
      attendance: path.join(dataDir, "fingerprint-attendance.json"),

      labels: path.join(dataDir, "labels.json"),
      alerts: path.join(dataDir, "alerts.json"),
      operations: path.join(dataDir, "operations.json"),
    };

    /** 开锁记录（环形，新的在后）。 */
    this.records = [];
    /** 人员表：{ id, name, enabled, createdAt, syncState? }[]。 */
    this.users = [];
    /** 考勤：{ [date]: { [userId]: { in, out } } }，由服务端按自然日计算。 */
    this.attendance = {};
    this.rules = {};
    this.ruleFile = path.join(dataDir, "attendance-rules.json");
    /** 备注名：{ cards: {"1A2B3C4D": "门禁卡"}, fps: {"3": "右手食指"}, users: {"7": "张三"} }。 */
    this.labels = { cards: {}, fps: {}, users: {} };
    /** 告警记录（环形，新的在后）：{ deviceId, alertId, kind, status, ... }[]。 */
    this.alerts = [];
    /** 人员写入意图日志（最小字段，不含口令/模板）：pending → confirmed/failed/unknown。 */
    this.operations = [];
    /** 设备名册存在网关未登记的高编号时为 true，禁止继续发号，避免撞号。 */
    this.rosterConflict = false;

    /** 已提交的同步游标：{ deviceId, eventId }，优先于从 records 推导（docs/42 §3.B.5）。 */
    this._cursor = null;

    this._timers = new Map();
  }

  async init() {
    await fs.mkdir(this.dir, { recursive: true });
    const [records, users, attendance, labels, alerts, operations] = await Promise.all([
      readJson(this.files.records, []),
      readJson(this.files.users, []),
      readJson(this.files.attendance, {}),
      readJson(this.files.labels, { cards: {}, fps: {} }),
      readJson(this.files.alerts, []),
      readJson(this.files.operations, []),
    ]);
    this.records = Array.isArray(records) ? records : [];
    this.rules = await readJson(this.ruleFile, {});
    if (!this.rules || Array.isArray(this.rules) || typeof this.rules !== "object" ||
        Object.entries(this.rules).some(([date, rule]) => !validDay(date) || !validRule(rule))) {
      throw new Error("考勤规则无效，请恢复配置");
    }
    this.counterFile = path.join(this.dir, "last-user-id.json");
    this.allocations = Promise.resolve();
    try {
      this.lastId = JSON.parse(await fs.readFile(this.counterFile, "utf8"));
    } catch (err) {
      if (err.code !== "ENOENT" || users.length || records.length || Object.keys(attendance).length ||
          Object.keys(await readJson(path.join(this.dir, "attendance.json"), {})).length) {
        throw new Error("用户序列缺失或损坏，请恢复完整备份或指定全新数据目录", { cause: err });
      }
      this.lastId = 0;
      await writeJsonAtomic(this.counterFile, 0);
    }
    if (!Number.isInteger(this.lastId) || this.lastId < 0 || this.lastId > MAX_USER_ID ||
        !Array.isArray(users) || users.some(u => !Number.isInteger(u.id) || !validUser(u.id) ||
          !userName(u.name) || (u.profile !== undefined && profileError(u.profile)) ||
          (u.enabled !== undefined && u.enabled !== null && typeof u.enabled !== "boolean")) ||
        new Set(users.map(u => u.id)).size !== users.length) {
      throw new Error("用户表或发号序列无效");
    }
    // 旧版本 users.json 没有 enabled：按 12 §0 标为待同步，绝不当作已启用。
    this.users = users.map(u => ({
      ...u,
      enabled: typeof u.enabled === "boolean" ? u.enabled : null,
      ...(typeof u.enabled === "boolean" ? {} : { syncState: u.syncState ?? "pending" }),
    }));
    this.rosterConflict = this.users.some(u => u.id > this.lastId);
    this.operations = Array.isArray(operations)
      ? operations.filter(o => o && typeof o.id === "string").slice(-200)
      : [];
    // 上次进程在发送后、确认前退出：不能断言设备未生效，标为结果未知待核对。
    for (const op of this.operations) {
      if (op.state === "pending") {
        op.state = "unknown";
        op.updatedAt = Date.now();
      }
    }
    this.attendance = attendance && typeof attendance === "object" ? attendance : {};
    // 旧 attendance.json 混入刷卡等事件，保留原件，只按可核实的原始事件补建。
    let changed = false;
    for (const rec of this.records) if (this.recordPunch(rec, false)) changed = true;
    if (changed && !(await this.save("attendance"))) throw new Error("指纹考勤重建保存失败");
    this.labels = {
      cards: labels?.cards ?? {},
      fps: labels?.fps ?? {},
      users: labels?.users ?? {},
    };
    this.alerts = Array.isArray(alerts) ? alerts : [];
    // 持久同步游标：损坏时按 §3.B.5 拒绝静默归零，要求恢复备份或换全新目录。
    this.cursorFile = path.join(this.dir, "sync-cursor.json");
    try {
      const raw = JSON.parse(await fs.readFile(this.cursorFile, "utf8"));
      if (!raw || typeof raw.deviceId !== "string" || !Number.isSafeInteger(raw.eventId) || raw.eventId < 0) {
        throw new Error("同步游标字段无效");
      }
      this._cursor = { deviceId: raw.deviceId, eventId: raw.eventId };
    } catch (err) {
      if (err.code !== "ENOENT") {
        throw new Error("同步游标文件损坏，请恢复完整备份或指定全新数据目录", { cause: err });
      }
      this._cursor = null;
    }
    log.info("STORE", `数据已加载：记录 ${this.records.length} 条，用户 ${this.users.length} 个，告警 ${this.alerts.length} 条，游标 ${this._cursor ? this._cursor.eventId : "无"}`);
    return this;
  }

  /** 读取已提交的持久游标；deviceId 不符或未建档返回 null。 */
  getCursor(deviceId) {
    if (!this._cursor) return null;
    if (deviceId && this._cursor.deviceId && this._cursor.deviceId !== deviceId) return null;
    return this._cursor.eventId;
  }

  /** 原子提交持久游标；写失败返回 false（调用方不得据此提前就绪，docs/42 §3.B.4）。 */
  async commitCursor(deviceId, eventId) {
    const next = { deviceId: String(deviceId ?? "unknown"), eventId: Number(eventId) };
    if (!Number.isSafeInteger(next.eventId) || next.eventId < 0) return false;
    try {
      await writeJsonAtomic(this.cursorFile, next);
      this._cursor = next;
      return true;
    } catch (err) {
      log.error("STORE", `写入 sync-cursor.json 失败：${err.message}`);
      return false;
    }
  }

  /** 每个文件串行写，写入期间收到的新事件合并到下一次快照。 */
  save(name) {
    const file = this.files[name];
    if (!file) throw new Error(`unknown store file: ${name}`);
    const pending = this._timers.get(name);
    if (pending) {
      pending.dirty = true;
      return pending.promise;
    }
    const job = {dirty:false};
    this._timers.set(name,job);
    job.promise = (async () => {
      try {
        do {
          job.dirty = false;
          await writeJsonAtomic(file,this[name]);
        } while (job.dirty);
        return true;
      } catch (err) {
        log.error("STORE", `写入 ${name}.json 失败：${err.message}`);
        return false;
      } finally {
        this._timers.delete(name);
      }
    })();
    return job.promise;
  }

  async flush() {
    await this.allocations;
    await Promise.all(Object.keys(this.files).map(name => this.save(name)));
  }

  // ── 记录 ────────────────────────────────────────────────

  /**
   * 追加一条开锁记录。按设备和事件号去重。
   * @param {{ts:number, kind:string, method?:string, id?:string, user?:string, result:string, source?:string}} rec
   * @returns {boolean} true = 新增，false = 重复被丢弃
   */
  addRecord(rec) {
    if (rec.eventId !== undefined && rec.eventId !== null) {
      const existing = this.records.find(r => r.deviceId === rec.deviceId && r.eventId === rec.eventId);
      if (existing) {
        // 同号同内容 = 重复回放，静默去重；同号异内容 = 序号复用/异源，保留历史不覆盖并留痕待核对。
        if (!sameRecord(existing, rec)) {
          log.error("STORE", `同号异内容事件 device=${rec.deviceId} event=${rec.eventId}，保留历史不覆盖（需人工核对来源）`);
        }
        return false;
      }
    }
    this.records.push(rec);
    if (this.records.length > this.maxRecords) {
      this.records.splice(0, this.records.length - this.maxRecords);
    }
    this.save("records");
    return true;
  }

  /** 按筛选条件取记录（新的在前）。 */
  queryRecords({ method, result, from, to, user, limit = 500 } = {}) {
    const out = [];
    for (let i = this.records.length - 1; i >= 0; i--) {
      const r = this.records[i];
      if (method && r.method !== method) continue;
      if (result && r.result !== result) continue;
      if (user && String(r.user ?? "--") !== String(user)) continue;
      if (from && r.ts < from) continue;
      if (to && r.ts > to) continue;
      out.push(r);
      if (out.length >= limit) break;
    }
    return out;
  }

  /** 最近一条成功开锁记录。 */
  lastUnlock() {
    for (let i = this.records.length - 1; i >= 0; i--) {
      if (this.records[i].kind === "UNLOCK" && this.records[i].result === "ok") return this.records[i];
    }
    return null;
  }

  recordPunch(rec, persist = true) {
    if (!isPunch(rec) || !validUser(String(rec.user))) return false;
    const day = (this.attendance[dateKey(rec.ts)] ??= {});
    const key = JSON.stringify([rec.deviceId, rec.eventId]);
    const entry = day[rec.user];
    if (!entry) {
      day[rec.user] = { in: rec.ts, out: null, firstKey: key };
    } else if (entry.firstKey === key) {
      return false;
    } else if (rec.ts < entry.in) {
      entry.out ??= entry.in;
      entry.in = rec.ts;
      entry.firstKey = key;
    } else if (entry.out == null || rec.ts > entry.out) {
      entry.out = rec.ts;
    } else {
      return false;
    }
    if (persist) this.save("attendance");
    return true;
  }

  async setAttendanceRule(day, rule) {
    if (!validDay(day) || !validRule(rule)) throw new Error("上下班时段无效");
    const next = { ...this.rules, [day]: { ...rule } };
    await writeJsonAtomic(this.ruleFile, next);
    this.rules = next;
  }

  // ── 告警 ────────────────────────────────────────────────

  /**
   * 追加一条告警记录。按「设备 ID + 告警 ID」去重（docs/04 §6.5 语义，事件号唯一）。
   * @param {{deviceId:string, alertId:string, kind:string, status:string, ...}} alert
   * @returns {boolean} true=新增，false=重复被丢弃或参数非法
   */
  addAlert(alert) {
    if (!alert || !alert.deviceId || alert.alertId === undefined || alert.alertId === null) return false;
    if (this.alerts.some(a => a.deviceId === alert.deviceId && a.alertId === alert.alertId)) {
      return false;
    }
    this.alerts.push(alert);
    const max = this.maxRecords ?? 2000;
    if (this.alerts.length > max) {
      this.alerts.splice(0, this.alerts.length - max);
    }
    this.save("alerts");
    return true;
  }

  /** 更新一条已存在告警的字段（如恢复），找不到返回 false。 */
  updateAlert(deviceId, alertId, patch) {
    const a = this.alerts.find(x => x.deviceId === deviceId && x.alertId === alertId);
    if (!a) return false;
    Object.assign(a, patch ?? {});
    this.save("alerts");
    return true;
  }

  /** 按筛选取告警（新的在前）。 */
  queryAlerts({ kind, status, deviceId, from, to, limit = 200 } = {}) {
    const out = [];
    for (let i = this.alerts.length - 1; i >= 0; i--) {
      const a = this.alerts[i];
      if (kind && a.kind !== kind) continue;
      if (status && a.status !== status) continue;
      if (deviceId && a.deviceId !== deviceId) continue;
      const t = a.occurredAt ?? a.receivedAt ?? 0;
      if (from && t < from) continue;
      if (to && t > to) continue;
      out.push(a);
      if (out.length >= limit) break;
    }
    return out;
  }

  // ── 人员写入意图 ────────────────────────────────────────

  /**
   * 发送设备前先落盘一条最小意图（动作、目标编号、业务键、期望值、结果）。
   * 不保存口令、PIN、指纹模板或完整帧。
   */
  beginOperation({ kind, target = null, key = null, desired = null, deviceId = null }) {
    const op = {
      id: randomUUID(),
      deviceId,
      kind: String(kind),
      target: target == null ? null : String(target),
      key: key == null ? null : String(key),
      desired,
      state: "pending",
      code: null,
      createdAt: Date.now(),
      updatedAt: Date.now(),
    };
    this.operations.push(op);
    if (this.operations.length > 200) this.operations.splice(0, this.operations.length - 200);
    this.save("operations");
    return op;
  }

  /** 记录设备确认结果；失败不自动重放，由页面显示待核对。 */
  finishOperation(id, { state, code = null } = {}) {
    const op = this.operations.find(o => o.id === id);
    if (!op) return null;
    op.state = ["confirmed", "failed", "unknown"].includes(state) ? state : "unknown";
    op.code = code;
    op.updatedAt = Date.now();
    this.save("operations");
    return op;
  }

  /** 尚未确认的写操作（用于页面“待同步”提示）。 */
  pendingOperations() {
    return this.operations
      .filter(o => o.state === "pending" || o.state === "unknown" || (o.state === "failed" && o.code === 9))
      .slice(-20);
  }

  // ── 用户 ────────────────────────────────────────────────

  // 单进程独占目录。先持久保留，超时或设备拒绝也不回收。
  reserveUserId() {
    const next = this.allocations.then(async () => {
      if (this.rosterConflict || this.users.some(u => u.id > this.lastId)) {
        throw new RangeError("设备名册存在网关未登记编号，禁止发号");
      }
      if (this.lastId >= MAX_USER_ID) throw new RangeError("用户编号已耗尽");
      const id = this.lastId + 1;
      await writeJsonAtomic(this.counterFile, id);
      this.lastId = id;
      return id;
    });
    this.allocations = next.catch(() => {});
    return next;
  }

  findUser(id) {
    return this.users.find((u) => String(u.id) === String(id)) ?? null;
  }

  /**
   * 新建或更新人员。enabled 为设备确认的布尔状态；旧调用不传时按启用处理。
   * syncState 仅用于体面地区分“待同步 / 设备有网关无 / 设备无网关有”。
   */
  upsertUser(id, name, enabled = true, syncState = undefined, profile = undefined) {
    if (!validUser(id) || Number(id) > this.lastId || !userName(name) ||
        (enabled !== null && typeof enabled !== "boolean")) throw new Error("用户数据无效");
    const existing = this.findUser(id);
    if (existing) {
      existing.name = name;
      existing.enabled = enabled;
      if (syncState === undefined) delete existing.syncState;
      else existing.syncState = syncState;
      this.save("users");
      return existing;
    }
    const user = { id: Number(id), name, enabled, createdAt: Date.now() };
    if (profile) user.profile = profile;
    if (syncState) user.syncState = syncState;
    this.users.push(user);
    this.users.sort((a, b) => a.id - b.id);
    this.save("users");
    return user;
  }

  renameUser(id, name) {
    const u = this.findUser(id);
    if (!u || !userName(name)) return null;
    u.name = name;
    this.save("users");
    return u;
  }

  setUserEnabled(id, enabled) {
    const u = this.findUser(id);
    if (!u || typeof enabled !== "boolean") return null;
    u.enabled = enabled;
    this.save("users");
    return u;
  }

  /**
   * 设备 LIST/NEXT 全量核对后更新本地投影：
   * - 已知人员：以设备为准更新 name/enabled；
   * - 设备新出现：登记为 device-only（不因此重建发号高水位）；
   * - 本地有设备无：保留记录并标 missing，供页面显示待同步，绝不静默删除历史。
   */
  applyDeviceRoster(deviceUsers) {
    const seen = new Set();
    for (const du of deviceUsers ?? []) {
      if (!validUser(du.id) || !userName(du.name) || typeof du.enabled !== "boolean") continue;
      seen.add(String(du.id));
      const existing = this.findUser(du.id);
      if (existing) {
        existing.name = du.name;
        existing.enabled = du.enabled;
        delete existing.syncState;
      } else {
        this.users.push({ id: Number(du.id), name: du.name, enabled: du.enabled, createdAt: null, syncState: "device-only" });
      }
    }
    for (const u of this.users) {
      if (!seen.has(String(u.id)) && !u.syncState) u.syncState = "missing";
    }
    this.users.sort((a, b) => a.id - b.id);
    this.rosterConflict = this.users.some(u => u.id > this.lastId);
    this.save("users");
    return { total: this.users.length, conflict: this.rosterConflict };
  }

  removeUser(id) {
    const idx = this.users.findIndex((u) => String(u.id) === String(id));
    if (idx < 0) return false;
    this.users.splice(idx, 1);
    this.save("users");
    return true;
  }
}
