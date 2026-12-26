// 维护口令强度校验单测（② 整改）：LOCK_MAINT_PASSWORD 必须 15～64 字符，拒绝单字符。
import test from "node:test";
import assert from "node:assert/strict";

import { loadConfig } from "../src/config.js";

test("LOCK_MAINT_PASSWORD 长度校验：短口令拒绝、合法接受、未配置为 undefined", () => {
  const oldA = process.env.MOCK_ADMIN_PASSWORD;
  const oldM = process.env.LOCK_MAINT_PASSWORD;
  try {
    process.env.MOCK_ADMIN_PASSWORD = "test-admin-passphrase";

    process.env.LOCK_MAINT_PASSWORD = "x"; // 单字符
    assert.throws(() => loadConfig(["--mock"]), /LOCK_MAINT_PASSWORD/, "单字符维护口令必须拒绝");

    process.env.LOCK_MAINT_PASSWORD = "a-valid-maintenance-passphrase-2026";
    assert.equal(loadConfig(["--mock"]).maintPassword, "a-valid-maintenance-passphrase-2026");

    delete process.env.LOCK_MAINT_PASSWORD;
    assert.equal(loadConfig(["--mock"]).maintPassword, undefined, "未配置应禁用维护入口");
  } finally {
    if (oldA === undefined) delete process.env.MOCK_ADMIN_PASSWORD; else process.env.MOCK_ADMIN_PASSWORD = oldA;
    if (oldM === undefined) delete process.env.LOCK_MAINT_PASSWORD; else process.env.LOCK_MAINT_PASSWORD = oldM;
  }
});