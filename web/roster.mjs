// Pure helpers shared by the browser, gateway and Node tests.
export const headers = ["姓名", "学号/工号", "班级/部门"];
export const slotsLeft = users => Math.max(0, 32 - users.filter(u => u.syncState !== "missing").length);

export function profileError(p) {
  if (!p || typeof p !== "object" || Object.keys(p).length !== 2 ||
      typeof p.number !== "string" || typeof p.department !== "string") return "名单字段错误";
  if (!/^[\p{L}\p{N}_.-]{0,32}$/u.test(p.number)) return "学号/工号无效（最多 32 字）";
  if (p.department.trim() !== p.department || /\p{Cc}/u.test(p.department) ||
      Array.from(p.department).length > 48) return "班级/部门无效（最多 48 字）";
  return "";
}

export function readRoster(X, bytes, csv) {
  const data = csv ? new TextDecoder("utf-8", { fatal: true }).decode(bytes) : bytes;
  if (!csv && (bytes[0] !== 80 || bytes[1] !== 75)) throw Error("请选择有效的 XLSX 文件");
  const book = X.read(data, { type: csv ? "string" : "array", raw: true, sheets: 0, sheetRows: 502 });
  const sheet = book.Sheets[book.SheetNames[0]];
  if (!sheet?.["!ref"]) throw Error("首张工作表为空");
  const end = X.utils.decode_range(sheet["!ref"]).e;
  if (end.r > 500 || end.c > 31) throw Error("请将名单控制在 500 行、32 列以内");
  const matrix = X.utils.sheet_to_json(sheet, { header: 1, range: 0, defval: "", raw: false, blankrows: true });
  const titles = matrix[0].map(s => String(s).trim());
  const column = aliases => {
    const hits = titles.flatMap((t, i) => aliases.includes(t) ? [i] : []);
    if (hits.length > 1) throw Error("表头重复：" + aliases[0]);
    return hits[0];
  };
  const cols = [column(["姓名"]), column(["学号/工号", "学号", "工号"]), column(["班级/部门", "班级", "部门"])];
  if (cols[0] === undefined) throw Error("首行必须包含“姓名”，请使用名单模板");
  const rows = [];
  matrix.slice(1).forEach((cells, i) => {
    let error = "";
    const [name, number, department] = cols.map(c => {
      if (c === undefined) return "";
      const cell = sheet[X.utils.encode_cell({ r: i + 1, c })];
      if (cell?.f || cell?.t === "e") error = "请将公式或错误值改为文本";
      if (c === cols[1] && cell?.t === "n" && (!Number.isSafeInteger(cell.v) || cell.v >= 1e15))
        error = "请将长编号设为文本后重新填写";
      return String(cells[c] ?? "").trim();
    });
    if (error || cells.some(v => String(v).trim())) rows.push({ line: i + 2, name, number, department, error });
  });
  if (!rows.length) throw Error("没有可读取的人员数据");
  return rows;
}

export function preview(rows, users, validName) {
  const seen = new Set(users.map(u => u.profile?.number).filter(Boolean));
  const names = new Set(users.map(u => u.name));
  return rows.map(row => {
    const { name, number, department } = row;
    const error = row.error || (!validName(name) && "姓名为空、格式错误或超过 24 字") ||
      profileError({ number, department }) || (number && seen.has(number) && "学号/工号重复");
    const confirm = !error && !number && names.has(name);
    if (!error) {
      names.add(name);
      if (number) seen.add(number);
    }
    return { ...row, reason: error || "", confirm, selected: !error && !confirm };
  });
}

export function exportRows(users, labels, status) {
  return [[...headers, "人员编号", "状态", "备注"], ...users.map(u => [
    u.name, u.profile?.number ?? "", u.profile?.department ?? "", String(u.id), status(u), labels?.[u.id] ?? "",
  ])];
}

export function workbookBytes(X, rows) {
  const sheet = X.utils.aoa_to_sheet(rows);
  sheet["!cols"] = rows[0].map((_, i) => ({ wch: [20, 34, 32, 16, 18, 32][i] ?? 36 }));
  // Excel 默认把 001 转为数字。预设模板中 32 个编号单元格为文本。
  if (rows.length === 1 && rows[0].length === 3) {
    for (let i = 2; i <= 33; i++) sheet["B" + i] = { t: "s", v: "", z: "@" };
    sheet["!ref"] = "A1:C33";
  }
  const book = X.utils.book_new();
  X.utils.book_append_sheet(book, sheet, "人员名单");
  return X.write(book, { type: "array", bookType: "xlsx" });
}
