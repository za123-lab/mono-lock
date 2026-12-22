// 静态托管 web/（零构建单页）。只放行白名单后缀，防目录穿越与误暴露 server/data。

import http from "node:http";
import fs from "node:fs/promises";
import path from "node:path";
import { log } from "./log.js";

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".mjs": "text/javascript; charset=utf-8",
  ".json": "application/json; charset=utf-8",
  ".svg": "image/svg+xml",
  ".png": "image/png",
  ".jpg": "image/jpeg",
  ".jpeg": "image/jpeg",
  ".webp": "image/webp",
  ".ico": "image/x-icon",
  ".woff2": "font/woff2",
  ".txt": "text/plain; charset=utf-8",
};

/**
 * @param {{webDir:string}} cfg
 * @param {(req:http.IncomingMessage, res:http.ServerResponse)=>boolean} intercept 先给 WebSocket 升级让路
 */
export function createHttpServer(cfg, intercept = () => false) {
  return http.createServer(async (req, res) => {
    if (intercept(req, res)) return;

    const url = new URL(req.url ?? "/", "http://localhost");
    let rel = decodeURIComponent(url.pathname);

    if (url.pathname === "/api/health") {
      res.writeHead(200, { "Content-Type": MIME[".json"] });
      res.end(JSON.stringify({ ok: true, ts: Date.now() }));
      return;
    }

    if (rel === "/" || rel === "") rel = "/index.html";

    const target = path.normalize(path.join(cfg.webDir, rel));
    if (!target.startsWith(cfg.webDir)) {
      res.writeHead(403).end("forbidden");
      return;
    }
    if (!MIME[path.extname(target).toLowerCase()]) {
      res.writeHead(404).end("not found");
      return;
    }

    try {
      const body = await fs.readFile(target);
      res.writeHead(200, {
        "Content-Type": MIME[path.extname(target).toLowerCase()],
        // 开发期禁用缓存，改完刷新就能看到
        "Cache-Control": "no-cache",
      });
      res.end(body);
    } catch {
      res.writeHead(404, { "Content-Type": MIME[".txt"] }).end("not found");
      log.debug("HTTP", `404 ${rel}`);
    }
  });
}
