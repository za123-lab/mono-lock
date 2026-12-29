import { headers, slotsLeft, readRoster, preview, exportRows, workbookBytes } from "./roster.mjs";

export function mountRoster({ state, link, peopleReady, validPersonName, userStatusText, toast, refreshUsers, epoch }) {
  const el = key => document.getElementById("roster-" + key);
  const dialog = el("dialog"), file = el("file"), body = el("body"), summary = el("summary");
  const start = el("start"), close = el("close"), report = el("report"), progress = el("progress");
  const ready = () => peopleReady() && state.usersLoaded && !state.people.allocationBlocked;
  let rows = [], generation = 0, running = false, stopping = false, finished = false;

  async function download(name, data) {
    const session = epoch();
    try {
      const X = await import("./xlsx.mjs");
      if (session !== epoch() || !state.authed) return;
      const url = URL.createObjectURL(new Blob([workbookBytes(X, data)]));
      const a = document.createElement("a");
      a.download = name + ".xlsx";
      a.href = url;
      a.click();
      setTimeout(() => URL.revokeObjectURL(url), 30000);
    } catch {
      toast("无法生成 Excel，请检查网关依赖", "err");
    }
  }

  el("template").onclick = () => download("人员导入模板", [headers]);
  el("export").onclick = () => download("人员名单", exportRows(state.users, state.labels.users, userStatusText));
  report.onclick = () => download("未导入明细", [[...headers, "原表行号", "原因"],
    ...rows.filter(r => !r.ok).map(r => [r.name, r.number, r.department, r.line, r.reason || "未选择"])]);
  function reset() {
    generation++;
    rows = [];
    running = stopping = finished = false;
    file.disabled = false;
    file.value = "";
    body.replaceChildren();
    body.closest("div").hidden = progress.hidden = report.hidden = true;
    start.hidden = false;
    start.disabled = true;
    close.textContent = "取消";
    close.disabled = false;
    summary.textContent = "";
    if (dialog.open) dialog.close();
  }

  function update() {
    el("open").disabled = !ready();
    el("export").disabled = !peopleReady() || !state.usersLoaded || !state.users.length;
    if (!dialog.open || running || finished) return;
    const count = rows.filter(r => r.selected).length;
    const left = slotsLeft(state.users);
    start.disabled = !ready() || !count || count > left;
    start.textContent = "确认导入 " + count + " 人";
    if (rows.length) {
      report.hidden = !rows.some(r => r.reason);
      summary.textContent = "共 " + rows.length + " 行 · 已选 " + count + " 人 · 剩余 " + left + " 个名额" +
        (!ready() ? " · 请等待名册核对" : count > left ? " · 超出容量，请取消部分勾选" : "");
    }
  }

  function display() {
    body.replaceChildren();
    for (const r of rows) {
      const tr = body.insertRow();
      const check = document.createElement("input");
      check.type = "checkbox";
      check.setAttribute("aria-label", "导入第 " + r.line + " 行");
      check.disabled = Boolean(r.reason);
      check.checked = r.selected;
      tr.insertCell().append(check);
      for (const value of [r.line, r.name, r.number, r.department]) tr.insertCell().textContent = value;
      const result = tr.insertCell();
      if (r.reason || r.confirm) result.className = "problem";
      result.textContent = r.reason || (r.confirm ? "同名无学号，请勾选确认" : "可导入");
      check.onchange = () => {
        r.selected = check.checked;
        update();
      };
    }
    body.closest("div").hidden = false;
    update();
  }

  el("open").onclick = () => {
    reset();
    dialog.showModal();
    summary.textContent = "请选择 XLSX 或 UTF-8 CSV（最多 2 MB）。剩余 " + slotsLeft(state.users) + " 个名额";
    update();
  };
  file.onchange = async () => {
    if (running || finished) return;
    const selected = file.files[0];
    if (!selected) return;
    const id = ++generation;
    rows = [];
    body.replaceChildren();
    report.hidden = body.closest("div").hidden = true;
    update();
    summary.textContent = "正在读取名单…";
    try {
      if (!/\.(xlsx|csv)$/i.test(selected.name) || selected.size > 2 * 1024 * 1024)
        throw Error("请选择 2 MB 以内的 XLSX 或 UTF-8 CSV 文件");
      const [X, bytes] = await Promise.all([import("./xlsx.mjs"), selected.arrayBuffer()]);
      if (id !== generation) return;
      rows = preview(readRoster(X, new Uint8Array(bytes), /\.csv$/i.test(selected.name)), state.users, validPersonName);
      display();
    } catch (err) {
      if (id === generation) {
        file.value = "";
        summary.textContent = "读取失败，请检查模板和编码。" + err.message;
      }
    }
  };

  close.onclick = () => {
    if (!running) return reset();
    stopping = true;
    close.disabled = true;
    close.textContent = "等待当前回执…";
  };
  dialog.oncancel = e => { e.preventDefault(); close.click(); };
  start.onclick = async () => {
    const chosen = rows.filter(r => r.selected);
    if (running || finished || !ready() || !chosen.length || chosen.length > slotsLeft(state.users)) return;
    const id = generation, session = epoch();
    running = true;
    start.hidden = report.hidden = true;
    file.disabled = true;
    close.textContent = "停止导入";
    progress.hidden = false;
    progress.max = chosen.length;
    progress.value = 0;
    for (const input of body.querySelectorAll("input")) input.disabled = true;
    let success = 0;
    for (const [index, row] of rows.entries()) {
      if (!row.selected) continue;
      const result = body.rows[index].lastElementChild;
      if (stopping || !ready() || session !== epoch()) {
        result.textContent = row.reason = "未执行";
        continue;
      }
      summary.textContent = "正在导入 " + row.name + " · " + progress.value + " / " + progress.max;
      result.textContent = "等待回执";
      const { name, number, department } = row;
      const res = await link.cmd("USER", ["ADD", name], 10000, { number, department })
        .catch(() => ({ unknown: true }));
      if (id !== generation) return;
      progress.value++;
      if (res.ok) {
        row.ok = true;
        success++;
        result.className = "";
        result.textContent = "已添加 #" + res.userId;
      } else {
        result.className = "problem";
        const uncertain = res.unknown || [6, 8, 9].includes(res.code) || res.userId;
        row.reason = uncertain ? "结果待核对，请勿重发" : res.msg || "导入失败";
        result.textContent = row.reason;
        if (![7, 10].includes(res.code) || uncertain) stopping = true;
      }
    }
    running = false;
    finished = true;
    summary.textContent = (stopping ? "已停止" : "导入完成") + " · 成功 " + success + " 人 · 未导入或待核对 " + (rows.length - success) + " 人";
    report.hidden = success === rows.length;
    close.disabled = false;
    close.textContent = "完成";
    refreshUsers();
  };
  return { reset, update };
}
