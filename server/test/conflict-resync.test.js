// CONFLICT 恢复受控入口单测（Agent 05，本轮新增）：
// 真实 DeviceLink（mock 模式）+ 假设备：先制造 SYNC 游标缺口（CONFLICT，撤销就绪），
// 再经 resyncFromZero() 从 0 重新拉取保留窗口、回放事件、重新 STAT 校准并恢复 ready。
// 另验证 store 侧按 deviceId+eventId 去重且保留历史。
import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import fs from "node:fs/promises";
import os from "node:os";
import path from "node:path";

import { DeviceLink } from "../src/device.js";
import { Store } from "../src/store.js";
import { encode, decode, LineSplitter } from "../src/frame.js";

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function freePort() {
  return new Promise((resolve, reject) => {
    const s = net.createServer();
    s.once("error", reject);
    s.listen(0, "127.0.0.1", () => {
      const { port } = s.address();
      s.close(() => resolve(port));
    });
  });
}

async function waitFor(fn, ms = 3000) {
  const t0 = Date.now();
  while (Date.now() - t0 < ms) {
    if (fn()) return true;
    await sleep(20);
  }
  return false;
}

test("CONFLICT 未就绪 → 受控 resyncFromZero 从 0 重拉并恢复就绪", async () => {
  const tcpPort = await freePort();
  const link = new DeviceLink({
    mock: true, tcpPort, deviceId: "mock-01",
    pingMs: 1000, deviceSilenceMs: 5000, cmdTimeoutMs: 1000, cmdRetries: 0,
    timeSyncMs: 60000, sessionMs: 300000, cursor: 100, syncTimeoutMs: 2000,
  });
  const seenEvents = [];
  link.on("event", (f) => seenEvents.push(f));
  await link.start();

  const sock = net.connect(tcpPort, "127.0.0.1");
  const sp = new LineSplitter();
  let sawSync0 = false;

  sock.on("data", (chunk) => {
    const { lines } = sp.push(chunk);
    for (const line of lines) {
      const f = decode(line);
      if (!f || f.kind !== "request") continue;
      if (f.cmd === "SYNC") {
        const after = Number(f.args[0]);
        if (after === 0) {
          // 从 0 重拉：回放保留窗口 2 条（id 101/102）
          sawSync0 = true;
          sock.write(encode(f.seq, "reply", "SYNC", ["2"]));
          sock.write(encode(101, "event", "UNLOCK", ["R", "1A2B3C4D", "1"], Date.now()));
          sock.write(encode(102, "event", "DENY", ["P", "--"], Date.now()));
        } else {
          // 首次以游标 100 请求：报缺口
          sock.write(encode(f.seq, "error", "SYNC", ["10"]));
        }
      } else if (f.cmd === "STAT") {
        sock.write(encode(f.seq, "reply", "STAT", ["0", "2", "1"]));
      } else if (f.cmd === "PING") {
        sock.write(encode(f.seq, "reply", "PING", []));
      } else if (f.cmd === "TIME") {
        sock.write(encode(f.seq, "reply", "TIME", []));
      }
    }
  });
  sock.on("connect", () => {
    sock.write(encode(1, "request", "HELLO", ["mock-01", "1.0.0"]));
  });

  try {
    // 检测到记录缺口：保持未就绪
    assert.ok(await waitFor(() => link.syncError === "CONFLICT", 3000), "应检测到 CONFLICT");
    assert.equal(link.ready, false);
    assert.equal(link.syncError, "CONFLICT");

    // 人工核对后受控从 0 重拉
    assert.equal(link.resyncFromZero(), true);
    assert.ok(await waitFor(() => link.ready === true, 4000), "重拉 + STAT 后应恢复就绪");
    assert.equal(link.syncError, null);
    assert.ok(sawSync0, "应向设备发出 SYNC 0");
    // 回放事件被接收（未丢）
    assert.ok(seenEvents.some((e) => e.seq === 101));
    assert.ok(seenEvents.some((e) => e.seq === 102));
  } finally {
    sock.destroy();
    link.stop();
  }
});

test("resync 保留历史：store 按 deviceId+eventId 去重，重放不新增", async () => {
  const dir = await fs.mkdtemp(path.join(os.tmpdir(), "lock-resync-"));
  try {
    const store = await new Store(dir, { maxRecords: 2000 }).init();
    const rec1 = { deviceId: "mock-01", eventId: 101, kind: "UNLOCK", method: "R", result: "ok", ts: 1 };
    const rec2 = { deviceId: "mock-01", eventId: 102, kind: "DENY", method: "P", result: "deny", ts: 2 };
    assert.equal(store.addRecord(rec1), true);
    assert.equal(store.addRecord(rec2), true);
    // 重放同一批：去重、历史不丢
    assert.equal(store.addRecord({ ...rec1 }), false);
    assert.equal(store.addRecord({ ...rec2 }), false);
    assert.equal(store.records.length, 2);
    await store.flush();
    const reloaded = await new Store(dir, { maxRecords: 2000 }).init();
    assert.equal(reloaded.records.length, 2);
  } finally {
    await fs.rm(dir, { recursive: true, force: true });
  }
});