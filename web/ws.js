// 网络层唯一出口（02 §3.3）：浏览器只经这里跟服务端说话。
// 消息格式见 docs/04-通信协议.md §7。断线自动重连，重连后需要重新登录。

/** @typedef {(msg:any)=>void} Handler */

/** 写操作超时意味着结果未知，页面不得自动重放。 */
const WRITE_CMDS = new Set([
  "UNLOCK", "SETPW", "SETAPW", "CARDADD", "CARDDEL", "CARDCLR",
  "FPADD", "FPDEL", "FPCLR", "FPBIND", "TEMPPW",
]);
function isWrite(cmd, args = []) {
  const c = String(cmd ?? "").toUpperCase();
  if (c === "USER") return args[0] === "ADD" || args[0] === "DEL";
  if (c === "MODE") return args.length > 1;
  if (c === "TEMPPW") return args[0] !== "LIST" && !(args.length === 1 && /^\d+$/.test(String(args[0])));
  return WRITE_CMDS.has(c);
}
const UNKNOWN_MSG = "结果未知：写操作可能已执行，请先查询状态或核对记录，禁止自动重放";

export class Link {
  /**
   * @param {(msg:string)=>void} onStatus 连接状态回调：connecting / open / closed
   */
  constructor(onStatus = () => {}) {
    /** @type {WebSocket|null} */
    this.ws = null;
    /** @type {Map<string, Handler[]>} */
    this.listeners = new Map();
    /** @type {Map<number, {resolve:Function, timer:number}>} */
    this.pending = new Map();
    this.nextId = 1;
    this.onStatus = onStatus;
    /** @type {string|null} */
    this.token = null;
    this.retry = 0;
    this.closedByUser = false;
  }

  connect() {
    this.closedByUser = false;
    const proto = location.protocol === "https:" ? "wss:" : "ws:";
    const url = `${proto}//${location.host}/ws`;
    this.onStatus("connecting");

    const ws = new WebSocket(url);
    this.ws = ws;

    ws.addEventListener("open", () => {
      this.retry = 0;
      this.onStatus("open");
      this._emit("open", {});
    });

    ws.addEventListener("message", (ev) => {
      let msg;
      try {
        msg = JSON.parse(ev.data);
      } catch {
        return;
      }
      this._emit(msg.type, msg);
    });

    ws.addEventListener("close", () => {
      this.onStatus("closed");
      this._emit("closed", {});
      // 未决请求全部失败，避免界面一直转圈；写操作标记结果未知
      for (const slot of this.pending.values()) {
        clearTimeout(slot.timer);
        if (slot.write) slot.resolve({ ok: false, code: 6, unknown: true, msg: `连接已断开；${UNKNOWN_MSG}` });
        else slot.resolve({ ok: false, code: 6, msg: "连接已断开" });
      }
      this.pending.clear();

      if (this.closedByUser) return;
      // 指数退避重连，最长 5 s
      const delay = Math.min(500 * 2 ** this.retry, 5000);
      this.retry += 1;
      setTimeout(() => this.connect(), delay);
    });

    ws.addEventListener("error", () => {
      // close 事件会跟着来，这里不重复处理
    });
  }

  /** 主动断开（退出登录时用）。 */
  close() {
    this.closedByUser = true;
    this.ws?.close();
  }

  /**
   * 订阅服务端消息。
   * @param {string} type
   * @param {Handler} fn
   */
  on(type, fn) {
    const list = this.listeners.get(type) ?? [];
    list.push(fn);
    this.listeners.set(type, list);
    return () => {
      const cur = this.listeners.get(type) ?? [];
      this.listeners.set(
        type,
        cur.filter((f) => f !== fn),
      );
    };
  }

  _emit(type, msg) {
    for (const fn of this.listeners.get(type) ?? []) {
      try {
        fn(msg);
      } catch (err) {
        console.error("[link] 处理消息出错", err);
      }
    }
  }

  /**
   * 发一条指令并等应答。
   * @param {string} cmd
   * @param {string[]} args
   * @param {number} timeoutMs 默认 10 秒，覆盖只读查询 3 秒 × 3 次的重试预算
   * @returns {Promise<{ok:boolean, data?:string, code?:number, msg?:string, unknown?:boolean}>}
   */
  async cmd(cmd, args = [], timeoutMs = 10000) {
    const write = isWrite(cmd, args);
    const res = await this._request({ type: "cmd", cmd, args }, timeoutMs);
    if (!res.ok && res.code === 9 && write) {
      return { ...res, unknown: true, msg: UNKNOWN_MSG };
    }
    return res;
  }

  login(password) {
    return this._request({ type: "login", password }, 10000);
  }

  /** 其他 JSON 消息（records / attendance / labels / logs …），不带应答的直接发。 */
  send(msg) {
    if (this.ws?.readyState === WebSocket.OPEN) this.ws.send(JSON.stringify(msg));
  }

  _request(msg, timeoutMs) {
    return new Promise((resolve) => {
      if (this.ws?.readyState !== WebSocket.OPEN) {
        resolve({ ok: false, msg: "尚未连接到服务端" });
        return;
      }
      const type = msg.type === "login" ? "auth" : "reply";
      if (type === "auth") {
        // 登录应答走 auth 类型，单独挂一次性监听
        const off = this.on("auth", (m) => {
          off();
          clearTimeout(timer);
          resolve(m);
        });
        const timer = setTimeout(() => {
          off();
          resolve({ ok: false, msg: "登录超时" });
        }, timeoutMs);
        this.ws.send(JSON.stringify(msg));
        return;
      }

      const id = this.nextId++;
      const timer = setTimeout(() => {
        this.pending.delete(id);
        if (isWrite(msg.cmd, msg.args)) {
          resolve({ ok: false, code: 9, unknown: true, msg: UNKNOWN_MSG });
        } else {
          resolve({ ok: false, code: 9, msg: "TIMEOUT（服务端未在时限内应答）" });
        }
      }, timeoutMs);
      this.pending.set(id, { resolve, timer, write: isWrite(msg.cmd, msg.args) });
      this.ws.send(JSON.stringify({ ...msg, id }));
    });
  }
}

/** 让 reply 消息接到对应的等待者上（由 App 在构造时挂一次）。 */
export function bindReplies(link) {
  link.on("reply", (m) => {
    const slot = link.pending.get(m.id);
    if (!slot) return;
    clearTimeout(slot.timer);
    link.pending.delete(m.id);
    slot.resolve(m);
  });
}
