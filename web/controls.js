// 门序 MONO 自制控件层：下拉选择器与日期时间面板。
// 原生 <select> / <input type="date|datetime-local"> 留在 DOM 里承担 value、change、disabled
// 与表单语义，画面上隐藏；这里只负责触发器、弹层与键盘交互，外观与全站一致。
// 约定：任何对原生控件的读写（.value / .disabled / innerHTML 重建 options）都继续有效，
// 触发器在打开时与每次 refresh() 时重新同步，不缓存旧选项。

/** 同一时刻只允许一个弹层打开。 */
let openLayer = null;

function closeLayer() {
  if (!openLayer) return;
  const { trigger, layer, onClose } = openLayer;
  openLayer = null;
  layer.remove();
  trigger.setAttribute("aria-expanded", "false");
  onClose?.();
}

document.addEventListener("pointerdown", (ev) => {
  if (!openLayer) return;
  if (openLayer.layer.contains(ev.target) || openLayer.trigger.contains(ev.target)) return;
  closeLayer();
});

document.addEventListener("keydown", (ev) => {
  if (ev.key === "Escape" && openLayer) {
    const { trigger } = openLayer;
    closeLayer();
    trigger.focus();
    ev.preventDefault();
  }
});

window.addEventListener("resize", closeLayer, { passive: true });
window.addEventListener("scroll", closeLayer, { capture: true, passive: true });

/** 把弹层挂到 body 并按触发器位置定位，贴边时翻转。 */
function placeLayer(trigger, layer, { align = "start", matchWidth = true } = {}) {
  layer.style.position = "fixed";
  layer.style.visibility = "hidden";
  document.body.append(layer);
  const r = trigger.getBoundingClientRect();
  if (matchWidth) {
    layer.style.minWidth = `${Math.round(r.width)}px`;
    layer.style.maxWidth = `min(360px, calc(100vw - 24px))`;
  }
  const lw = layer.offsetWidth;
  const lh = layer.offsetHeight;
  const vw = document.documentElement.clientWidth;
  const vh = document.documentElement.clientHeight;
  let left = align === "end" ? r.right - lw : r.left;
  left = Math.max(12, Math.min(left, vw - lw - 12));
  const below = r.bottom + 6;
  const above = r.top - lh - 6;
  const top = below + lh <= vh - 12 || above < 12 ? below : above;
  layer.style.left = `${Math.round(left)}px`;
  layer.style.top = `${Math.round(top)}px`;
  layer.style.visibility = "";
}

const CHEVRON =
  '<svg class="picker__chev" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" focusable="false"><path d="M6 9l6 6 6-6" /></svg>';

/* ── 下拉选择器 ───────────────────────────────────────────────────────── */

/**
 * 给一个原生 <select> 套上自制触发器与选项弹层。
 * @param {HTMLSelectElement} sel
 */
export function enhanceSelect(sel) {
  if (!sel || sel.dataset.picker === "1") return;
  sel.dataset.picker = "1";

  const wrap = document.createElement("div");
  wrap.className = `picker${sel.classList.contains("input--sm") ? " picker--sm" : ""}`;
  const trigger = document.createElement("button");
  trigger.type = "button";
  trigger.className = "picker__trigger";
  trigger.setAttribute("aria-haspopup", "listbox");
  trigger.setAttribute("aria-expanded", "false");
  const label = document.createElement("span");
  label.className = "picker__label";
  trigger.append(label, document.createRange().createContextualFragment(CHEVRON).firstChild);

  sel.classList.add("picker__native");
  sel.after(wrap);
  wrap.append(trigger, sel);

  const syncLabel = () => {
    const opt = sel.selectedOptions[0] ?? sel.options[0];
    label.textContent = opt ? opt.textContent.trim() : "";
    label.classList.toggle("picker__label--placeholder", !opt || opt.value === "");
    trigger.disabled = sel.disabled;
    trigger.setAttribute("aria-invalid", sel.getAttribute("aria-invalid") ?? "false");
    if (sel.getAttribute("aria-label")) trigger.setAttribute("aria-label", sel.getAttribute("aria-label"));
    else if (!trigger.getAttribute("aria-label")) {
      const lbl = sel.closest("label");
      const t = lbl?.querySelector(".field__label")?.textContent?.trim();
      if (t) trigger.setAttribute("aria-label", t);
    }
  };

  const open = () => {
    if (sel.disabled) return;
    closeLayer();
    syncLabel();

    const layer = document.createElement("div");
    layer.className = "picker__layer";
    layer.setAttribute("role", "listbox");
    const list = document.createElement("ul");
    list.className = "picker__list";

    const opts = Array.from(sel.options);
    let active = Math.max(0, opts.findIndex((o) => o.selected));
    const items = opts.map((o, i) => {
      const li = document.createElement("li");
      li.className = "picker__opt";
      li.setAttribute("role", "option");
      li.dataset.value = o.value;
      li.setAttribute("aria-selected", String(o.selected));
      li.textContent = o.textContent.trim();
      li.classList.toggle("picker__opt--placeholder", o.value === "");
      li.addEventListener("pointerdown", (e) => e.preventDefault());
      li.addEventListener("click", () => {
        commit(i);
      });
      li.addEventListener("pointerenter", () => setActive(i));
      list.append(li);
      return li;
    });
    layer.append(list);

    const setActive = (i) => {
      active = Math.max(0, Math.min(opts.length - 1, i));
      items.forEach((li, k) => li.classList.toggle("is-active", k === active));
      items[active]?.scrollIntoView({ block: "nearest" });
    };

    const commit = (i) => {
      const o = opts[i];
      if (!o) return;
      closeLayer();
      if (sel.value !== o.value) {
        sel.value = o.value;
        sel.dispatchEvent(new Event("change", { bubbles: true }));
      }
      syncLabel();
      trigger.focus();
    };

    const onKey = (ev) => {
      if (ev.key === "ArrowDown") {
        setActive(active + 1);
        ev.preventDefault();
      } else if (ev.key === "ArrowUp") {
        setActive(active - 1);
        ev.preventDefault();
      } else if (ev.key === "Home") {
        setActive(0);
        ev.preventDefault();
      } else if (ev.key === "End") {
        setActive(opts.length - 1);
        ev.preventDefault();
      } else if (ev.key === "Enter" || ev.key === " ") {
        commit(active);
        ev.preventDefault();
      } else if (ev.key === "Tab") {
        closeLayer();
      }
    };

    layer.addEventListener("keydown", onKey);
    placeLayer(trigger, layer, { matchWidth: true });
    trigger.setAttribute("aria-expanded", "true");
    setActive(active);
    sel._pickerOpen = true;
    openLayer = {
      trigger,
      layer,
      onClose: () => {
        layer.removeEventListener("keydown", onKey);
        sel._pickerOpen = false;
      },
    };
    layer.tabIndex = -1;
    layer.focus({ preventScroll: true });
  };

  trigger.addEventListener("click", () => {
    if (openLayer?.trigger === trigger) closeLayer();
    else open();
  });

  trigger.addEventListener("keydown", (ev) => {
    if (ev.key === "ArrowDown" || ev.key === "ArrowUp" || ev.key === "Enter" || ev.key === " ") {
      ev.preventDefault();
      open();
    }
  });

  // 原生控件被外部改动时同步触发器：选项重建、value 赋值、disabled / aria-invalid 切换
  new MutationObserver(syncLabel).observe(sel, {
    childList: true,
    attributes: true,
    attributeFilter: ["disabled", "aria-invalid", "aria-label"],
  });
  sel.addEventListener("change", syncLabel);
  const proto = Object.getOwnPropertyDescriptor(HTMLSelectElement.prototype, "value");
  Object.defineProperty(sel, "value", {
    get() {
      return proto.get.call(this);
    },
    set(v) {
      proto.set.call(this, v);
      syncLabel();
    },
    configurable: true,
  });
  // 外部调用 sel.focus() 时把焦点交给可见触发器
  sel.focus = () => trigger.focus({ preventScroll: true });

  syncLabel();
  sel._pickerSync = syncLabel;
}

/* ── 日期与日期时间面板 ───────────────────────────────────────────────── */

const WEEK = ["一", "二", "三", "四", "五", "六", "日"];
const pad2 = (n) => String(n).padStart(2, "0");
const ymd = (d) => `${d.getFullYear()}-${pad2(d.getMonth() + 1)}-${pad2(d.getDate())}`;
const hm = (d) => `${pad2(d.getHours())}:${pad2(d.getMinutes())}`;

function parseValue(raw, withTime) {
  if (!raw) return null;
  const m = withTime
    ? /^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2})/
    : /^(\d{4})-(\d{2})-(\d{2})$/;
  const k = raw.match(m);
  if (!k) return null;
  return new Date(Number(k[1]), Number(k[2]) - 1, Number(k[3]), withTime ? Number(k[4]) : 0, withTime ? Number(k[5]) : 0);
}

/**
 * 给原生 <input type="date|datetime-local"> 套上自制触发器与日历面板。
 * @param {HTMLInputElement} input
 */
export function enhanceDate(input) {
  if (!input || input.dataset.picker === "1") return;
  const timeOnly = input.type === "time";
  const withTime = timeOnly || input.type === "datetime-local";
  const read = () => timeOnly
    ? (/^([01]\d|2[0-3]):[0-5]\d$/.test(input.value) ? new Date("2000-01-01T"+input.value) : null)
    : parseValue(input.value, withTime);
  const prompt = timeOnly ? "选择时间" : "选择日期";
  if (!withTime && input.type !== "date") return;
  input.dataset.picker = "1";

  const wrap = document.createElement("div");
  wrap.className = "picker picker--date";
  const trigger = document.createElement("button");
  trigger.type = "button";
  trigger.className = "picker__trigger picker__trigger--date mono";
  trigger.setAttribute("aria-haspopup", "dialog");
  trigger.setAttribute("aria-expanded", "false");
  const label = document.createElement("span");
  label.className = "picker__label";
  trigger.append(label, document.createRange().createContextualFragment(CHEVRON).firstChild);

  const nativeType = input.type;
  input.classList.add("picker__native");
  if (!timeOnly) input.type = "text";
  input.tabIndex = -1;
  input.setAttribute("aria-hidden", "true");
  input.after(wrap);
  wrap.append(trigger, input);

  const fmt = (d) => (withTime ? `${ymd(d)} ${hm(d)}` : ymd(d));
  const syncLabel = () => {
    const d = read();
    label.textContent = d ? (timeOnly ? hm(d) : fmt(d)) : prompt;
    label.classList.toggle("picker__label--placeholder", !d);
    trigger.disabled = input.disabled;
    trigger.setAttribute("aria-invalid", input.getAttribute("aria-invalid") ?? "false");
    if (!trigger.getAttribute("aria-label")) {
      const lbl = input.closest("label")?.querySelector(".field__label")?.textContent?.trim();
      trigger.setAttribute("aria-label", lbl || prompt);
    }
  };

  const write = (d, { close = false } = {}) => {
    input.value = timeOnly ? hm(d) : withTime ? `${ymd(d)}T${hm(d)}` : ymd(d);
    input.dispatchEvent(new Event("input", { bubbles: true }));
    input.dispatchEvent(new Event("change", { bubbles: true }));
    syncLabel();
    if (close) {
      closeLayer();
      trigger.focus();
    }
  };

  const open = () => {
    if (input.disabled) return;
    closeLayer();
    syncLabel();

    const base = read() ?? new Date();
    let view = new Date(base.getFullYear(), base.getMonth(), 1);
    let cursor = new Date(base);
    let hour = base.getHours();
    let minute = base.getMinutes();

    const layer = document.createElement("div");
    layer.className = "picker__layer picker__layer--date";
    layer.setAttribute("role", "dialog");
    layer.setAttribute("aria-label", prompt);

    const head = document.createElement("div");
    head.className = "cal__head";
    const prev = document.createElement("button");
    prev.type = "button";
    prev.className = "cal__nav";
    prev.setAttribute("aria-label", "上个月");
    prev.innerHTML = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M15 6l-6 6 6 6" /></svg>';
    const title = document.createElement("span");
    title.className = "cal__title mono";
    const next = document.createElement("button");
    next.type = "button";
    next.className = "cal__nav";
    next.setAttribute("aria-label", "下个月");
    next.innerHTML = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M9 6l6 6-6 6" /></svg>';
    head.append(prev, title, next);

    const week = document.createElement("div");
    week.className = "cal__week";
    week.innerHTML = WEEK.map((w) => `<span>${w}</span>`).join("");

    const grid = document.createElement("div");
    grid.className = "cal__grid";

    const paint = () => {
      title.textContent = `${view.getFullYear()} 年 ${view.getMonth() + 1} 月`;
      const first = new Date(view.getFullYear(), view.getMonth(), 1);
      const lead = (first.getDay() + 6) % 7;
      const days = new Date(view.getFullYear(), view.getMonth() + 1, 0).getDate();
      const today = ymd(new Date());
      grid.innerHTML = "";
      for (let i = 0; i < lead; i++) grid.append(document.createElement("span"));
      for (let d = 1; d <= days; d++) {
        const b = document.createElement("button");
        b.type = "button";
        b.className = "cal__day mono";
        b.textContent = String(d);
        const key = ymd(new Date(view.getFullYear(), view.getMonth(), d));
        b.dataset.day = String(d);
        b.classList.toggle("is-today", key === today);
        b.classList.toggle("is-cursor", view.getMonth() === cursor.getMonth() && d === cursor.getDate());
        b.addEventListener("pointerdown", (e) => e.preventDefault());
        b.addEventListener("click", () => {
          cursor = new Date(view.getFullYear(), view.getMonth(), d, hour, minute);
          if (withTime) paint();
          else write(cursor, { close: true });
        });
        grid.append(b);
      }
    };

    prev.addEventListener("click", () => {
      view = new Date(view.getFullYear(), view.getMonth() - 1, 1);
      paint();
    });
    next.addEventListener("click", () => {
      view = new Date(view.getFullYear(), view.getMonth() + 1, 1);
      paint();
    });

    if (!timeOnly) layer.append(head, week, grid);

    let timeRow = null;
    if (withTime) {
      timeRow = document.createElement("div");
      timeRow.className = "cal__time";
      const mk = (max, get, set, unit) => {
        const col = document.createElement("label");
        col.className = "cal__time-col";
        const cap = document.createElement("span");
        cap.className = "cal__time-cap";
        cap.textContent = unit;
        const step = document.createElement("div");
        step.className = "cal__step";
        const up = document.createElement("button");
        up.type = "button";
        up.className = "cal__step-btn";
        up.setAttribute("aria-label", `${unit}加一`);
        up.innerHTML = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M6 15l6-6 6 6" /></svg>';
        const val = document.createElement("span");
        val.className = "cal__time-val mono";
        const down = document.createElement("button");
        down.type = "button";
        down.className = "cal__step-btn";
        down.setAttribute("aria-label", `${unit}减一`);
        down.innerHTML = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true"><path d="M6 9l6 6 6-6" /></svg>';
        const paintVal = () => {
          val.textContent = pad2(get());
        };
        const bump = (d) => {
          set((get() + d + max + 1) % (max + 1));
          paintVal();
          cursor = new Date(cursor.getFullYear(), cursor.getMonth(), cursor.getDate(), hour, minute);
          write(cursor);
        };
        up.addEventListener("click", () => bump(1));
        down.addEventListener("click", () => bump(-1));
        step.append(up, val, down);
        col.append(cap, step);
        paintVal();
        return col;
      };
      timeRow.append(
        mk(23, () => hour, (v) => (hour = v), "时"),
        mk(59, () => minute, (v) => (minute = v), "分"),
      );
      layer.append(timeRow);
    }

    const foot = document.createElement("div");
    foot.className = "cal__foot";
    const todayBtn = document.createElement("button");
    todayBtn.type = "button";
    todayBtn.className = "cal__link";
    todayBtn.textContent = "今天";
    todayBtn.addEventListener("click", () => {
      const n = new Date();
      cursor = new Date(n.getFullYear(), n.getMonth(), n.getDate(), withTime ? hour : 0, withTime ? minute : 0);
      view = new Date(cursor.getFullYear(), cursor.getMonth(), 1);
      if (withTime) {
        hour = n.getHours();
        minute = n.getMinutes();
        write(cursor);
        paint();
      } else write(cursor, { close: true });
    });
    const okBtn = document.createElement("button");
    okBtn.type = "button";
    okBtn.className = "cal__link cal__link--primary";
    okBtn.textContent = "确定";
    okBtn.addEventListener("click", () => write(cursor, { close: true }));
    if (!timeOnly) foot.append(todayBtn);
    foot.append(okBtn);
    layer.append(foot);

    const onKey = (ev) => {
      if (timeOnly && ev.target !== layer) return;
      if (timeOnly && ev.key.startsWith("Arrow")) {
        const delta = { ArrowLeft: -60, ArrowRight: 60, ArrowUp: 1, ArrowDown: -1 }[ev.key];
        if (delta) {
          cursor.setMinutes(cursor.getMinutes()+delta);
          hour=cursor.getHours();
          minute=cursor.getMinutes();
          const values=timeRow.querySelectorAll(".cal__time-val");
          values[0].textContent=pad2(hour);
          values[1].textContent=pad2(minute);
          write(cursor);
          ev.preventDefault();
        }
        return;
      }
      const step = { ArrowLeft: -1, ArrowRight: 1, ArrowUp: -7, ArrowDown: 7 }[ev.key];
      if (step) {
        cursor = new Date(cursor.getFullYear(), cursor.getMonth(), cursor.getDate() + step, hour, minute);
        view = new Date(cursor.getFullYear(), cursor.getMonth(), 1);
        paint();
        if (withTime) write(cursor);
        ev.preventDefault();
      } else if (ev.key === "Enter") {
        write(cursor, { close: true });
        ev.preventDefault();
      } else if (ev.key === "Tab") {
        closeLayer();
      }
    };
    layer.addEventListener("keydown", onKey);

    if (!timeOnly) paint();
    placeLayer(trigger, layer, { matchWidth: false });
    trigger.setAttribute("aria-expanded", "true");
    input._pickerOpen = true;
    openLayer = {
      trigger,
      layer,
      onClose: () => {
        layer.removeEventListener("keydown", onKey);
        input._pickerOpen = false;
      },
    };
    layer.tabIndex = -1;
    layer.focus({ preventScroll: true });
  };

  trigger.addEventListener("click", () => {
    if (openLayer?.trigger === trigger) closeLayer();
    else open();
  });

  trigger.addEventListener("keydown", (ev) => {
    if (ev.key === "ArrowDown" || ev.key === "ArrowUp" || ev.key === "Enter" || ev.key === " ") {
      ev.preventDefault();
      open();
    }
  });

  new MutationObserver(syncLabel).observe(input, {
    attributes: true,
    attributeFilter: ["disabled", "aria-invalid"],
  });
  const proto = Object.getOwnPropertyDescriptor(HTMLInputElement.prototype, "value");
  Object.defineProperty(input, "value", {
    get() {
      return proto.get.call(this);
    },
    set(v) {
      proto.set.call(this, v);
      syncLabel();
    },
    configurable: true,
  });
  // 外部调用 input.focus() 时把焦点交给可见触发器
  input.focus = () => trigger.focus({ preventScroll: true });

  syncLabel();
  input._pickerSync = syncLabel;
  input._nativeType = nativeType;
}

/** 给 root 下所有尚未增强的原生下拉与日期控件套上自制外观。 */
export function enhanceControls(root = document) {
  for (const sel of root.querySelectorAll("select:not([data-picker])")) enhanceSelect(sel);
  for (const inp of root.querySelectorAll('input[type="date"]:not([data-picker]), input[type="datetime-local"]:not([data-picker]), input[type="time"]:not([data-picker])')) {
    enhanceDate(inp);
  }
}

/** 外部重渲染后调用：让已增强控件重新同步显示，并给新插入的控件补上外观。 */
export function refreshControls(root = document) {
  enhanceControls(root);
  for (const el of root.querySelectorAll("[data-picker]")) el._pickerSync?.();
}

export { closeLayer as closeControlLayer };
