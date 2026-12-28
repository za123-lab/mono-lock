#!/usr/bin/env node
// 本地设备配对 / 证书生成 / WiFi 参数配置工具（v0.4.0 / N1）。
//
// 安全边界（docs/07）：
//   - 仅在本机生成和保存真实密码、私钥；默认写入 `.security/net/`（.gitignore 已排除）
//     与 `firmware/config/net_provision.local.h`（*.local.h 已排除），禁止提交；
//   - 管理口令不以明文写入头文件/状态：只写 PBKDF2-HMAC-SHA256 的盐、迭代次数与哈希；
//   - 设备私钥只进本地头文件（用于编译进固件），不写入仓库任何受版本控制文件；
//   - 工具输出只显示指纹/路径/非敏感摘要，不回显口令与私钥。
//
// 用法：
//   node tools/net-provision.mjs init --device-id lock-net-01 --firmware 0.4.0-mcu \
//        --gateway-host 192.168.1.10 --gateway-port 4001 --gateway-name lock-gateway.local \
//        --ssid <WiFi名> --admin-password <15..64字符口令> [--wifi-password <8..63字符>]
//   node tools/net-provision.mjs wifi --ssid <新WiFi> --wifi-password <新口令> [--gateway-host ...]
//   node tools/net-provision.mjs show
// 口令也可用环境变量 NET_ADMIN_PASSWORD / NET_WIFI_PASSWORD 传入，避免出现在命令行历史。
import fs from "node:fs";
import path from "node:path";
import crypto from "node:crypto";
import { execFileSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const DEFAULT_OUT = path.join(ROOT, ".security", "net");
const DEFAULT_HEADER = path.join(ROOT, "firmware", "config", "net_provision.local.h");

export function parseArgs(argv) {
  const out = {};
  for (let i = 0; i < argv.length; i++) {
    const t = argv[i];
    if (!t.startsWith("--")) continue;
    const k = t.slice(2);
    const next = argv[i + 1];
    if (next !== undefined && !next.startsWith("--")) {
      out[k] = next;
      i++;
    } else {
      out[k] = true;
    }
  }
  return out;
}

function assert(cond, msg) {
  if (!cond) throw new Error(msg);
}

function validateDeviceId(id) {
  assert(typeof id === "string" && /^[A-Za-z0-9_-]{1,48}$/.test(id), "device-id 需为 1..48 位 [A-Za-z0-9_-]");
}

function validateFirmware(fw) {
  assert(typeof fw === "string" && /^[A-Za-z0-9_.-]{1,48}$/.test(fw), "firmware 需为 1..48 位 [A-Za-z0-9_.-]");
}

function validateHost(host) {
  assert(typeof host === "string" && /^[A-Za-z0-9.-]{1,63}$/.test(host), "gateway-host 需为 1..63 位主机名/IPv4");
}

function validateGatewayName(name) {
  assert(typeof name === "string" && /^[A-Za-z0-9]([A-Za-z0-9.-]{0,61}[A-Za-z0-9])?$/.test(name), "gateway-name 需为合法 DNS 名称");
}

function validatePort(port) {
  const n = Number(port);
  assert(Number.isInteger(n) && n >= 1 && n <= 65535, "gateway-port 需为 1..65535");
  return n;
}

function validateSsid(ssid) {
  const b = Buffer.byteLength(String(ssid ?? ""), "utf8");
  assert(b >= 1 && b <= 31, "ssid 需为 1..31 字节");
  assert(!/[\u0000-\u001f\u007f]/.test(String(ssid)), "ssid 不得含控制字符");
}

function validateWifiPassword(pw) {
  const s = String(pw ?? "");
  if (s.length === 0) return;
  const b = Buffer.byteLength(s, "utf8");
  assert(b >= 8 && b <= 63, "WiFi 口令需为空（开放网络）或 8..63 字节");
  assert(!/[\u0000-\u001f\u007f]/.test(s), "WiFi 口令不得含控制字符");
}

function validateAdminPassword(pw) {
  assert(typeof pw === "string" && pw.length > 0, "必须提供 --admin-password 或 NET_ADMIN_PASSWORD");
  const cps = [...pw].length;
  assert(cps >= 15 && cps <= 64, "管理口令需为 15..64 个字符");
  assert(!/[\u0000-\u001f\u007f]/.test(pw), "管理口令不得含控制字符");
  assert(pw.trim().length > 0, "管理口令不得全为空白");
}

/* 配网热点：设备独立 AP 名 SmartLock-XXXX + 独立 WPA2 口令（仅存本机头文件，不入库）。 */
const AP_PWD_ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789";

function validateApSsid(ssid) {
  assert(typeof ssid === "string" && /^SmartLock-[A-Z0-9]{4}$/.test(ssid), "热点名需为 SmartLock-XXXX（4 位大写字母/数字）");
}

function validateApPassword(pw) {
  assert(typeof pw === "string" && /^[\x20-\x7e]{8,63}$/.test(pw), "热点口令需为 8..63 位可打印 ASCII");
}

export function genApCredentials() {
  const suffix = crypto.randomBytes(2).toString("hex").toUpperCase();
  let apPassword = "";
  for (let i = 0; i < 20; i++) {
    apPassword += AP_PWD_ALPHABET[crypto.randomInt(AP_PWD_ALPHABET.length)];
  }
  return { apSsid: `SmartLock-${suffix}`, apPassword };
}

function ensureApCredentials(state) {
  if (!state.apSsid || !state.apPassword) {
    const ap = genApCredentials();
    state.apSsid = ap.apSsid;
    state.apPassword = ap.apPassword;
  }
  validateApSsid(state.apSsid);
  validateApPassword(state.apPassword);
}

export function pbkdf2(pw, salt, iterations = 4096) {
  const hash = crypto.pbkdf2Sync(Buffer.from(pw, "utf8"), salt, iterations, 32, "sha256");
  return hash;
}

function openssl(args, cwd) {
  try {
    return execFileSync("openssl", args, { cwd, encoding: "utf8", stdio: ["ignore", "pipe", "pipe"] });
  } catch (err) {
    const detail = err?.stderr ? String(err.stderr).trim() : String(err?.message ?? err);
    throw new Error(`openssl 失败（${args[0]}）：${detail}`);
  }
}

function isIPv4(host) {
  return /^\d{1,3}(\.\d{1,3}){3}$/.test(host);
}

function certFingerprint(certPath, cwd) {
  const out = openssl(["x509", "-in", certPath, "-noout", "-fingerprint", "-sha256"], cwd);
  const m = out.match(/Fingerprint=([0-9A-Fa-f:]+)/);
  assert(m, "无法读取证书指纹");
  return m[1].toUpperCase();
}

/**
 * 生成本地测试/演示 PKI（EC P-256：CA、服务端、设备客户端）。
 * @param {string} certDir
 * @param {{deviceId:string,gatewayHost:string,gatewayName:string,days?:number,force?:boolean}} opts
 */
export function createPki(certDir, opts) {
  const { deviceId, gatewayHost, gatewayName } = opts;
  const days = opts.days ?? 825;
  fs.mkdirSync(certDir, { recursive: true, mode: 0o700 });
  const files = {
    caKey: path.join(certDir, "ca.key"),
    caCert: path.join(certDir, "ca.crt"),
    serverKey: path.join(certDir, "server.key"),
    serverCert: path.join(certDir, "server.crt"),
    deviceKey: path.join(certDir, "device.key"),
    deviceCert: path.join(certDir, "device.crt"),
  };
  const allExist = Object.values(files).every((f) => fs.existsSync(f));
  if (allExist && opts.force !== true) {
    return { ...files, fingerprint: certFingerprint("device.crt", certDir) };
  }

  // CA
  openssl(["ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", "ca.key"], certDir);
  openssl(
    [
      "req", "-new", "-x509", "-key", "ca.key", "-out", "ca.crt",
      "-days", "3650", "-sha256", "-subj", "/CN=ErZhoumu Lock Local CA",
      "-addext", "basicConstraints=critical,CA:TRUE",
      "-addext", "keyUsage=critical,keyCertSign,cRLSign",
    ],
    certDir,
  );

  // 服务端（TLS 1.3 ECDSA P-256，SAN 含预配名称与本地回环）
  const sans = [`DNS:${gatewayName}`, "DNS:localhost", "IP:127.0.0.1"];
  if (isIPv4(gatewayHost)) sans.push(`IP:${gatewayHost}`);
  else if (gatewayHost !== gatewayName) sans.push(`DNS:${gatewayHost}`);
  const uniqSans = [...new Set(sans)].join(",");
  fs.writeFileSync(
    path.join(certDir, "server.ext"),
    [
      "basicConstraints=critical,CA:FALSE",
      "keyUsage=critical,digitalSignature",
      "extendedKeyUsage=serverAuth",
      `subjectAltName=${uniqSans}`,
      "",
    ].join("\n"),
  );
  openssl(["ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", "server.key"], certDir);
  openssl(["req", "-new", "-key", "server.key", "-out", "server.csr", "-subj", `/CN=${gatewayName}`], certDir);
  openssl(
    [
      "x509", "-req", "-in", "server.csr", "-CA", "ca.crt", "-CAkey", "ca.key",
      "-CAcreateserial", "-out", "server.crt", "-days", String(days), "-sha256",
      "-extfile", "server.ext",
    ],
    certDir,
  );

  // 设备客户端证书（CN=deviceId，clientAuth）
  fs.writeFileSync(
    path.join(certDir, "device.ext"),
    [
      "basicConstraints=critical,CA:FALSE",
      "keyUsage=critical,digitalSignature",
      "extendedKeyUsage=clientAuth",
      "",
    ].join("\n"),
  );
  openssl(["ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", "device.key"], certDir);
  openssl(["req", "-new", "-key", "device.key", "-out", "device.csr", "-subj", `/CN=${deviceId}`], certDir);
  openssl(
    [
      "x509", "-req", "-in", "device.csr", "-CA", "ca.crt", "-CAkey", "ca.key",
      "-CAcreateserial", "-out", "device.crt", "-days", String(days), "-sha256",
      "-extfile", "device.ext",
    ],
    certDir,
  );

  openssl(["verify", "-CAfile", "ca.crt", "server.crt"], certDir);
  openssl(["verify", "-CAfile", "ca.crt", "device.crt"], certDir);

  for (const f of ["ca.key", "server.key", "device.key"]) {
    try {
      fs.chmodSync(path.join(certDir, f), 0o600);
    } catch {
      /* Windows 上 chmod 可能无效果，仅尽力而为 */
    }
  }
  return { ...files, fingerprint: certFingerprint("device.crt", certDir) };
}

function cEscape(s) {
  // 生成 C 字符串字面量：非 ASCII 字节（如中文 SSID）按 UTF-8 字节转成三位八进制转义，
  // 使 ARMCC 5 在任意本地代码页下都能正确编译，且运行时字节与原 UTF-8 完全一致。
  let out = "";
  for (const b of Buffer.from(String(s), "utf8")) {
    if (b === 0x5c) out += "\\\\";
    else if (b === 0x22) out += '\\"';
    else if (b === 0x0d) out += "\\r";
    else if (b === 0x0a) out += "\\n";
    else if (b === 0x09) out += "\\t";
    else if (b >= 0x20 && b <= 0x7e) out += String.fromCharCode(b);
    else out += "\\" + b.toString(8).padStart(3, "0");
  }
  return out;
}

function readPem(p) {
  return fs.readFileSync(p, "utf8").replace(/\r\n/g, "\n");
}

function hexToCArray(name, hex) {
  const bytes = [...Buffer.from(hex, "hex")];
  const lines = [];
  for (let i = 0; i < bytes.length; i += 8) {
    lines.push("    " + bytes.slice(i, i + 8).map((b) => `0x${b.toString(16).padStart(2, "0")}u`).join(", ") + ",");
  }
  return `static const uint8_t ${name}[${bytes.length}] = {\n${lines.join("\n")}\n};`;
}

/**
 * 生成 C 头文件（包含私钥，必须写入 *.local.h 且不得提交）。
 */
export function writeProvisionHeader(headerPath, state, certDir) {
  const ca = readPem(path.join(certDir, "ca.crt"));
  const cert = readPem(path.join(certDir, "device.crt"));
  const key = readPem(path.join(certDir, "device.key"));
  const saltHex = state.adminSalt;
  const hashHex = state.adminHash;
  const content = `/*
 * 本文件由 tools/net-provision.mjs 自动生成，含本地 WiFi/管理口令验证值/设备私钥。
 * 已被 .gitignore 的 *.local.h 排除：禁止提交、禁止粘贴到聊天/工单/文档。
 * 生成时间：${state.generatedAt}
 * 设备：${state.deviceId}  网关：${state.gatewayHost}:${state.gatewayPort}（SN=${state.serverName}）
 */
#ifndef NET_PROVISION_LOCAL_H
#define NET_PROVISION_LOCAL_H

#define NET_PROVISION_ENABLED 1
#define NET_CFG_DEVICE_ID "${cEscape(state.deviceId)}"
#define NET_CFG_FIRMWARE "${cEscape(state.firmware)}"
#define NET_CFG_WIFI_SSID "${cEscape(state.ssid)}"
#define NET_CFG_WIFI_PASSWORD "${cEscape(state.wifiPassword)}"
#define NET_CFG_GATEWAY_HOST "${cEscape(state.gatewayHost)}"
#define NET_CFG_GATEWAY_PORT ${Number(state.gatewayPort)}u
#define NET_CFG_SERVER_NAME "${cEscape(state.serverName)}"
#define NET_CFG_TRUSTED_UNIX ${Number(state.trustedUnix)}UL
#define NET_CFG_DEVICE_CERT_SHA256 "${cEscape(state.fingerprint)}"
#define NET_CFG_ADMIN_ITER ${Number(state.adminIter)}u
#define NET_CFG_ADMIN_SALT_HEX "${saltHex}"
#define NET_CFG_ADMIN_HASH_HEX "${hashHex}"

/* v0.5.0 P1 手机配网（AP 热点凭据，本地受控预置，不入库；未预置则固件拒绝启动配网）。 */
#define NET_PROV_AP_SSID "${cEscape(state.apSsid)}"
#define NET_PROV_AP_PWD "${cEscape(state.apPassword)}"
/* 24C02 网关分区（0x80..0xBF）是否已实板核实可写：0=fail-closed 不读写。 */
#define NET_PROV_STORE_CONFIRMED ${state.storeConfirmed ? 1 : 0}

/* 以下为本地生成/嵌入内容（禁止外传）。 */
#define NET_CFG_CA_PEM "${cEscape(ca)}"
#define NET_CFG_CERT_PEM "${cEscape(cert)}"
#define NET_CFG_KEY_PEM "${cEscape(key)}"

#endif /* NET_PROVISION_LOCAL_H */
`;
  fs.mkdirSync(path.dirname(headerPath), { recursive: true });
  fs.writeFileSync(headerPath, content, { mode: 0o600 });
  // 供人阅读的 C 数组版本（可选，不参与编译；同样含密钥，放本地 secrets 目录）
  const helper = `/* 自动生成；仅本地参考，禁止提交 */\n#include <stdint.h>\n${hexToCArray("net_cfg_admin_salt", saltHex)}\n${hexToCArray("net_cfg_admin_hash", hashHex)}\n`;
  fs.writeFileSync(path.join(certDir, "net_cfg_admin_hash.local.h"), helper, { mode: 0o600 });
}

function writeGatewayEnv(envPath, state, certDir) {
  const toPosix = (p) => p.replace(/\\/g, "/");
  const lines = [
    `LOCK_CA=${toPosix(path.join(certDir, "ca.crt"))}`,
    `LOCK_CERT=${toPosix(path.join(certDir, "server.crt"))}`,
    `LOCK_KEY=${toPosix(path.join(certDir, "server.key"))}`,
    `LOCK_ID=${state.deviceId}`,
    `LOCK_SHA256=${state.fingerprint}`,
    `PORT_TCP=${state.gatewayPort}`,
    "",
  ];
  fs.writeFileSync(envPath, lines.join("\n"), { mode: 0o600 });
}

function loadState(outDir) {
  const p = path.join(outDir, "provision.json");
  if (!fs.existsSync(p)) return null;
  return JSON.parse(fs.readFileSync(p, "utf8"));
}

function saveState(outDir, state) {
  fs.mkdirSync(outDir, { recursive: true, mode: 0o700 });
  const p = path.join(outDir, "provision.json");
  fs.writeFileSync(p, JSON.stringify(state, null, 2), { mode: 0o600 });
}

function printSummary(state, outDir, headerPath, certDir) {
  console.log("设备配对配置完成（本地，未提交）：");
  console.log(`  设备 ID       : ${state.deviceId}`);
  console.log(`  固件标识      : ${state.firmware}`);
  console.log(`  网关地址      : ${state.gatewayHost}:${state.gatewayPort}`);
  console.log(`  服务端名称(SAN): ${state.serverName}`);
  console.log(`  WiFi SSID     : ${state.ssid}（口令：${state.wifiPassword ? "已配置（不显示）" : "开放网络"}）`);
  console.log(`  配网热点 AP   : ${state.apSsid}（WPA2 口令：${state.apPassword}；手机连此热点后访问 http://192.168.4.1/）`);
  console.log(`  24C02 网关确认: ${state.storeConfirmed ? "已确认（允许写 0x80..0xBF）" : "未确认（fail-closed，不写 24C02）"}`);
  console.log(`  管理口令      : 仅保存 PBKDF2-HMAC-SHA256 验证值（迭代 ${state.adminIter}，不显示）`);
  console.log(`  首次可信校时  : ${state.trustedUnix}（Unix 秒）`);
  console.log(`  设备证书指纹  : ${state.fingerprint}`);
  console.log(`  设备头文件    : ${headerPath}（*.local.h，已忽略）`);
  console.log(`  本地证书目录  : ${certDir}`);
  console.log(`  网关环境文件  : ${path.join(outDir, "gateway.env")}`);
  console.log("");
  console.log("启动网关（Git Bash）：");
  console.log(`  set -a; source "${path.join(outDir, "gateway.env").replace(/\\/g, "/")}"; set +a; node server/index.js`);
}

function resolveDirs(args) {
  const outDir = path.resolve(args.out ?? DEFAULT_OUT);
  const headerPath = path.resolve(args.header ?? DEFAULT_HEADER);
  const certDir = path.join(outDir, "certs");
  return { outDir, headerPath, certDir };
}

/**
 * 生成 01 net_link 的本地联网配置头（firmware/include/net_link.local.h，*.local.h 已忽略）。
 * 与配对头同源，避免 WiFi/网关地址出现两份不一致配置；口令绝不写日志。
 */
export function writeNetLinkHeader(linkHeaderPath, state) {
  const content = `/*
 * 本文件由 tools/net-provision.mjs 自动生成，含现场 WiFi 口令；禁止提交/外传。
 * 生成时间：${state.generatedAt}
 * 设备：${state.deviceId}  网关：${state.gatewayHost}:${state.gatewayPort}
 */
#ifndef NET_LINK_LOCAL_H
#define NET_LINK_LOCAL_H
#define NET_LINK_SSID "${cEscape(state.ssid)}"
#define NET_LINK_PWD "${cEscape(state.wifiPassword)}"
#define NET_LINK_HOST "${cEscape(state.gatewayHost)}"
#define NET_LINK_PORT ${Number(state.gatewayPort)}u
#define NET_LINK_RETRY_MIN_MS 3000u
#define NET_LINK_RETRY_MAX_MS 30000u
#endif /* NET_LINK_LOCAL_H */
`;
  fs.mkdirSync(path.dirname(linkHeaderPath), { recursive: true });
  fs.writeFileSync(linkHeaderPath, content, { mode: 0o600 });
}

function netLinkHeaderPath(headerPath) {
  const realProvision = path.resolve(ROOT, "firmware", "config", "net_provision.local.h");
  if (path.resolve(headerPath) === realProvision) {
    return path.join(ROOT, "firmware", "include", "net_link.local.h");
  }
  // 测试/自定义 --header 时写到同目录，避免污染工程内的本地联网配置。
  return path.join(path.dirname(path.resolve(headerPath)), "net_link.local.h");
}

export function cmdInit(args) {
  const { outDir, headerPath, certDir } = resolveDirs(args);
  const prev = loadState(outDir) ?? {};
  const deviceId = String(args["device-id"] ?? prev.deviceId ?? "lock-net-01");
  const firmware = String(args.firmware ?? prev.firmware ?? "0.4.0-mcu");
  const gatewayHost = String(args["gateway-host"] ?? prev.gatewayHost ?? "127.0.0.1");
  const gatewayPort = validatePort(args["gateway-port"] ?? prev.gatewayPort ?? 4001);
  const serverName = String(args["gateway-name"] ?? prev.serverName ?? "lock-gateway.local");
  const ssid = String(args.ssid ?? prev.ssid ?? "");
  const wifiPassword = String(args["wifi-password"] ?? process.env.NET_WIFI_PASSWORD ?? prev.wifiPassword ?? "");
  validateDeviceId(deviceId);
  validateFirmware(firmware);
  validateHost(gatewayHost);
  validateGatewayName(serverName);
  validateSsid(ssid);
  validateWifiPassword(wifiPassword);

  let adminSalt = prev.adminSalt;
  let adminHash = prev.adminHash;
  let adminIter = Number(args["pbkdf2-iter"] ?? prev.adminIter ?? 4096);
  const adminPw = args["admin-password"] ?? process.env.NET_ADMIN_PASSWORD;
  if (adminPw !== undefined) {
    validateAdminPassword(String(adminPw));
    assert(Number.isInteger(adminIter) && adminIter >= 1000 && adminIter <= 1000000, "pbkdf2-iter 需为 1000..1000000");
    adminSalt = crypto.randomBytes(16).toString("hex").toUpperCase();
    adminHash = pbkdf2(String(adminPw), Buffer.from(adminSalt, "hex"), adminIter).toString("hex").toUpperCase();
  } else {
    assert(adminSalt && adminHash, "首次 init 必须提供 --admin-password 或 NET_ADMIN_PASSWORD");
  }
  const trustedUnix = Number(args["trusted-unix"] ?? Math.floor(Date.now() / 1000));
  assert(Number.isInteger(trustedUnix) && trustedUnix > 1767225600, "trusted-unix 非法");
  const storeConfirmed = (args["store-confirmed"] === true) || (String(args["store-confirmed"] ?? "") === "1") ||
    (prev.storeConfirmed === true && args["store-confirmed"] === undefined);
  const apNew = genApCredentials();

  const pki = createPki(certDir, {
    deviceId,
    gatewayHost,
    gatewayName: serverName,
    force: args.force === true,
  });
  const state = {
    deviceId,
    firmware,
    gatewayHost,
    gatewayPort,
    serverName,
    ssid,
    wifiPassword,
    adminSalt,
    adminHash,
    adminIter,
    trustedUnix,
    apSsid: (prev.apSsid && (args["rotate-ap"] !== true)) ? prev.apSsid : apNew.apSsid,
    apPassword: (prev.apPassword && (args["rotate-ap"] !== true)) ? prev.apPassword : apNew.apPassword,
    storeConfirmed,
    fingerprint: pki.fingerprint,
    generatedAt: new Date().toISOString(),
  };
  ensureApCredentials(state);
  saveState(outDir, state);
  writeProvisionHeader(headerPath, state, certDir);
  writeNetLinkHeader(netLinkHeaderPath(headerPath), state);
  writeGatewayEnv(path.join(outDir, "gateway.env"), state, certDir);
  printSummary(state, outDir, headerPath, certDir);
}

export function cmdWifi(args) {
  const { outDir, headerPath, certDir } = resolveDirs(args);
  const state = loadState(outDir);
  assert(state, "未找到本地配对状态，请先执行 init");
  if (args.ssid !== undefined) state.ssid = String(args.ssid);
  if (args["wifi-password"] !== undefined || process.env.NET_WIFI_PASSWORD !== undefined) {
    state.wifiPassword = String(args["wifi-password"] ?? process.env.NET_WIFI_PASSWORD);
  }
  if (args["gateway-host"] !== undefined) state.gatewayHost = String(args["gateway-host"]);
  if (args["gateway-port"] !== undefined) state.gatewayPort = validatePort(args["gateway-port"]);
  if (args["gateway-name"] !== undefined) state.serverName = String(args["gateway-name"]);
  if (args["rotate-ap"] === true)
  {
    const ap = genApCredentials();
    state.apSsid = ap.apSsid;
    state.apPassword = ap.apPassword;
  }
  if (args["store-confirmed"] !== undefined)
  {
    state.storeConfirmed = (args["store-confirmed"] === true) || (String(args["store-confirmed"]) === "1");
  }
  ensureApCredentials(state);
  validateDeviceId(state.deviceId);
  validateFirmware(state.firmware);
  validateHost(state.gatewayHost);
  validateGatewayName(state.serverName);
  validateSsid(state.ssid);
  validateWifiPassword(state.wifiPassword);
  assert(fs.existsSync(path.join(certDir, "device.crt")), "证书不存在，请先 init");
  saveState(outDir, state);
  writeProvisionHeader(headerPath, state, certDir);
  writeNetLinkHeader(netLinkHeaderPath(headerPath), state);
  writeGatewayEnv(path.join(outDir, "gateway.env"), state, certDir);
  printSummary(state, outDir, headerPath, certDir);
}

export function cmdShow(args) {
  const { outDir, headerPath, certDir } = resolveDirs(args);
  const state = loadState(outDir);
  assert(state, "未找到本地配对状态，请先执行 init");
  console.log(JSON.stringify({
    deviceId: state.deviceId,
    firmware: state.firmware,
    gatewayHost: state.gatewayHost,
    gatewayPort: state.gatewayPort,
    serverName: state.serverName,
    ssid: state.ssid,
    wifiPasswordSet: Boolean(state.wifiPassword),
    apSsid: state.apSsid,
    apPasswordSet: Boolean(state.apPassword),
    storeConfirmed: Boolean(state.storeConfirmed),
    adminSalt: state.adminSalt,
    adminHash: state.adminHash,
    adminIter: state.adminIter,
    trustedUnix: state.trustedUnix,
    fingerprint: state.fingerprint,
    headerPath,
    certDir,
    outDir,
  }, null, 2));
}

function main() {
  const [cmd, ...rest] = process.argv.slice(2);
  const args = parseArgs(rest);
  if (cmd === "init") cmdInit(args);
  else if (cmd === "wifi") cmdWifi(args);
  else if (cmd === "show") cmdShow(args);
  else {
    console.error("用法：node tools/net-provision.mjs <init|wifi|show> [--options]");
    process.exit(2);
  }
}

if (process.argv[1] && path.resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
  try {
    main();
  } catch (err) {
    console.error(`错误：${err.message}`);
    process.exit(1);
  }
}
