// 数据目录来源绑定（docs/42 §3.A）：
// 每个数据目录首次使用时建档，记录运行模式（mock/real）、已登记 deviceId、当前历史记录
// 上界与建档时间。之后启动若 mode/deviceId 与档案不符，拒绝混写并给出恢复指引，
// 避免把「旧演示数据 / 另一台设备 / 另一模式」的历史嫁接到当前设备游标上。
// 只做来源绑定校验，不改动 records/users 等既有结构；不删除任何历史。
import fs from "node:fs/promises";
import path from "node:path";
import { log } from "./log.js";

const META_NAME = "gateway-meta.json";

async function writeAtomic(filePath, data) {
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

function historyCeiling(records) {
  let maxEventId = 0;
  let minEventId = 0;
  for (const r of records ?? []) {
    if (!Number.isSafeInteger(r.eventId)) continue;
    if (r.eventId > maxEventId) maxEventId = r.eventId;
    if (minEventId === 0 || r.eventId < minEventId) minEventId = r.eventId;
  }
  return { recordCount: (records ?? []).length, maxEventId, minEventId };
}

/**
 * 读取或首次建立数据目录来源档案。
 * @param {string} dataDir
 * @param {{mode:"mock"|"real", deviceId:string, records:any[]}} cur
 * @returns {Promise<{meta:object, created:boolean, preview:object}>}
 * @throws 档案损坏或 mode/deviceId 不符时抛错（code=SOURCE_MISMATCH / META_CORRUPT）
 */
export async function loadOrInitMeta(dataDir, cur) {
  const file = path.join(dataDir, META_NAME);
  const preview = historyCeiling(cur.records);
  let meta = null;
  try {
    meta = JSON.parse(await fs.readFile(file, "utf8"));
  } catch (err) {
    if (err.code !== "ENOENT") {
      const e = new Error(`数据目录来源档案 ${META_NAME} 损坏：${err.message}`);
      e.code = "META_CORRUPT";
      throw e;
    }
  }
  if (!meta) {
    const created = {
      v: 1,
      mode: cur.mode,
      deviceId: String(cur.deviceId ?? "unknown"),
      createdAt: Date.now(),
      recordsCeiling: { recordCount: preview.recordCount, maxEventId: preview.maxEventId },
      note: "首次建档：目录来源与当前运行模式/身份绑定",
    };
    await writeAtomic(file, created);
    log.info("META", `数据目录首次建档 mode=${created.mode} deviceId=${created.deviceId} 记录=${preview.recordCount} 上界=${preview.maxEventId}`);
    return { meta: created, created: true, preview };
  }
  if (meta.v !== 1 || typeof meta.mode !== "string" || typeof meta.deviceId !== "string") {
    const e = new Error(`${META_NAME} 字段无效，拒绝启动以避免误写`);
    e.code = "META_CORRUPT";
    throw e;
  }
  if (meta.mode !== cur.mode || meta.deviceId !== String(cur.deviceId ?? "unknown")) {
    const e = new Error(
      `数据目录来源不符：已绑定 mode=${meta.mode} deviceId=${meta.deviceId}，` +
      `当前 mode=${cur.mode} deviceId=${cur.deviceId}。禁止混写。` +
      `请用 --data 指定该设备的独立目录；或核对后隔离旧目录（保留副本）并新建目录。`,
    );
    e.code = "SOURCE_MISMATCH";
    e.meta = meta;
    e.current = { mode: cur.mode, deviceId: cur.deviceId };
    throw e;
  }
  log.info("META", `数据目录来源匹配 mode=${meta.mode} deviceId=${meta.deviceId}（建档 ${new Date(meta.createdAt).toISOString()}）`);
  return { meta, created: false, preview };
}

export { META_NAME };