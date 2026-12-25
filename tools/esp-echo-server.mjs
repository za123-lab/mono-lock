#!/usr/bin/env node
/**
 * M2_ESP 单件上板测试用轻量 TCP 二进制回声服务端（零依赖）。
 *
 * 用法：
 *   node tools/esp-echo-server.mjs [--host 0.0.0.0] [--port 4002]
 *
 * 行为：
 *   将每个 TCP 客户端发来的任意二进制字节流原样回发，供板端 M2_ESP 控制台执行
 *   `tcp <PC_IP> 4002` 与 `bin 256` / `bin 1024` 校验 0x00..0xFF 逐字节完整性。
 *   仅用于教学台架单件联通测试，不承载锁控协议，不打印载荷原文。
 */
import net from "node:net";

const argv = process.argv.slice(2);
let host = "0.0.0.0";
let port = 4002;
for (let i = 0; i < argv.length; i++) {
  if (argv[i] === "--host" && argv[i + 1]) { host = argv[++i]; }
  else if (argv[i] === "--port" && argv[i + 1]) { port = Number(argv[++i]); }
}
if (!Number.isInteger(port) || port < 1 || port > 65535) {
  console.error("Invalid --port");
  process.exit(1);
}

const server = net.createServer((socket) => {
  const peer = `${socket.remoteAddress ?? "?"}:${socket.remotePort ?? "?"}`;
  let rxBytes = 0;
  let chunks = 0;
  socket.setNoDelay(true);
  console.log(`[ECHO] connected ${peer}`);

  socket.on("data", (chunk) => {
    chunks += 1;
    rxBytes += chunk.length;
    socket.write(chunk);
    console.log(`[ECHO] ${peer} chunk=#${chunks} len=${chunk.length} total=${rxBytes}`);
  });
  socket.on("error", (err) => {
    console.warn(`[ECHO] ${peer} error: ${err.message}`);
  });
  socket.on("close", () => {
    console.log(`[ECHO] closed ${peer} total=${rxBytes} bytes`);
  });
});

server.listen(port, host, () => {
  console.log(`[ECHO] listening on ${host}:${port} (Ctrl+C to stop)`);
});
