// 跨环境启动适配（仅 Windows + WSL 场景，由 run-lock_event_window_node.sh 用
// `node --require tools/sim-wsl-spawn-preload.cjs --test ...` 预加载）。
//
// 背景：Windows 侧通常没有本机 gcc，C fixture 由 WSL(Ubuntu) 的 gcc 编成 Linux ELF。
// Windows 的 Node 不能直接 spawn ELF，必须经 `wsl -d <distro> -- ./<相对路径>` 运行。
//
// 做法：monkey-patch child_process.spawn —— 仅当 SIM_VIA_WSL=1 且被启动的可执行文件名
// 是本组的 C fixture（sim_event_source / lock_event_window_fixture，允许 .exe 后缀）时，
// 改走 wsl 执行仓库内的相对路径；其余 spawn 调用原样透传。syncBuiltinESMExports() 让
// 测试文件里的 `import { spawn } from "node:child_process"` 也拿到被替换的实现。
"use strict";

const cp = require("node:child_process");
const path = require("node:path");

const origSpawn = cp.spawn;
const ROOT = path.resolve(__dirname, "..");
const WIN = process.platform === "win32";
const VIA = process.env.SIM_VIA_WSL === "1";
const DISTRO = process.env.SIM_WSL_DISTRO || "Ubuntu-24.04";
const FIXTURE_RE = /(sim_event_source|lock_event_window_fixture)(\.exe)?$/;

cp.spawn = function spawnViaWslIfFixture(exe, args, opts) {
  if (WIN && VIA && typeof exe === "string" && FIXTURE_RE.test(exe)) {
    const abs = path.isAbsolute(exe) ? exe : path.resolve(ROOT, exe);
    let rel = path.relative(ROOT, abs).split(path.sep).join("/");
    if (!rel.startsWith("../")) rel = "./" + rel;
    const wslArgs = ["-d", DISTRO, "--", rel].concat(Array.isArray(args) ? args : []);
    const wslOpts = Object.assign({}, opts, { cwd: ROOT, windowsHide: true });
    return origSpawn.call(this, "wsl", wslArgs, wslOpts);
  }
  return origSpawn.apply(this, arguments);
};

try {
  require("node:module").syncBuiltinESMExports();
} catch (_) {
  /* 旧版 Node 无此 API，忽略（仅影响 ESM 命名导入的替换） */
}