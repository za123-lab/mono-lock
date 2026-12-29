import test from "node:test";
import assert from "node:assert/strict";
import * as X from "@e965/xlsx/xlsx.mjs";
import { headers, preview, readRoster, exportRows, slotsLeft, workbookBytes } from "../../web/roster.mjs";
import { userName } from "../src/frame.js";

const csv = text => readRoster(X, new TextEncoder().encode(text), true);
const excel = rows => new Uint8Array(workbookBytes(X, rows));

test("名单 CSV 保留文本编号、引号、原行号，同名需确认，错误行不占用编号", () => {
  const rows = csv('\uFEFF姓名,学号,班级\r\n,001,甲\r\n张三,001,"甲,乙"\r\n张三,002,甲\r\n张三,,甲\r\n李四,001,丙');
  const result = preview(rows, [], userName);
  assert.deepEqual(result.map(r => r.selected), [false,true,true,false,false]);
  assert.equal(result[1].department, "甲,乙");
  assert.equal(result[1].number, "001");
  assert.equal(result[3].confirm, true);
  assert.equal(result[4].line, 6);
  assert.match(result[4].reason, /重复/);
  assert.throws(() => csv("姓名,学号,工号\n李四,01,02"), /重复/);
  assert.throws(() => csv("工号\n01"), /姓名/);
  assert.equal(slotsLeft([...Array(32).fill({}), { syncState:"missing" }]), 0);
  assert.equal(slotsLeft([{ syncState:"missing" }, { enabled:false }]), 31);
});

test("Excel 模板编号文本格式，导出只含六列，回读去重且不执行备注公式", () => {
  const opts = { type: "array", cellNF: true };
  assert.equal(X.read(excel([headers]), opts).Sheets["人员名单"].B2.z, "@");
  const users = [{ id: 7, name: "李四", profile: { number: "0007", department: "一班" }, pin: "secret" }];
  const data = excel(exportRows(users, {7:"=1+1"}, () => "停用"));
  const sheet = X.read(data, opts).Sheets["人员名单"];
  assert.equal(sheet["!ref"], "A1:F2");
  assert.equal(sheet.F2.f, undefined);
  assert.equal(sheet.F2.v, "=1+1");
  const rows = readRoster(X, data, false);
  assert.equal(rows[0].number, "0007");
  assert.match(preview(rows, users, userName)[0].reason, /重复/);
  assert.equal(preview(rows, [], userName)[0].selected, true);
});
