// 静态托管 web/（零构建单页）。本机与受控局域网共用同一处理器；
// 局域网只放行管理页明确白名单（04 §7.1），不暴露 sim/、调试页或任何数据文件。

import fsSync from "node:fs";
import http from "node:http";
import https from "node:https";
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

/** 局域网入口静态资源精确白名单：只含现有管理台运行所需文件。 */
export const LAN_STATIC_ALLOW = new Set([
  "/index.html",
  "/styles.css",
  "/door-alert.css",
  "/app.js",
  "/ws.js",
  "/ui.js",
  "/controls.js",
  "/contract.mjs",
  "/roster.mjs",
  "/roster-ui.mjs",
  "/xlsx.mjs",
  "/door-alert.mjs",
]);

const COMMON_HEADERS = {
  "X-Content-Type-Options": "nosniff",
  "Referrer-Policy": "no-referrer",
};

const LAN_CSP = [
  "default-src 'none'",
  "script-src 'self'",
  "style-src 'self' 'unsafe-inline'",
  "img-src 'self' data:",
  "connect-src 'self' wss:",
  "font-src 'self'",
  "base-uri 'none'",
  "form-action 'none'",
  "frame-ancestors 'none'",
].join("; ");

function send(res, status, type, body, extra = {}) {
  res.writeHead(status, { ...COMMON_HEADERS, "Content-Type": type, ...extra });
  res.end(body);
}

/**
 * 可复用的静态处理器。lan=true 时仅开放管理页白名单并附加严格 CSP。
 * @param {{webDir:string}} cfg
 * @param {{lan?:boolean}} [opts]
 */
export function createStaticHandler(cfg, { lan = false } = {}) {
  const root = path.resolve(cfg.webDir);
  const security = lan ? { "Content-Security-Policy": LAN_CSP } : {};
  return async (req, res) => {
    const method = String(req.method ?? "GET").toUpperCase();
    if (method !== "GET" && method !== "HEAD") {
      return send(res, 405, MIME[".txt"], "method not allowed", { Allow: "GET, HEAD", ...security });
    }

    let url;
    try {
      url = new URL(req.url ?? "/", "http://localhost");
    } catch {
      return send(res, 400, MIME[".txt"], "bad request");
    }

    if (url.pathname === "/api/health") {
      return send(res, 200, MIME[".json"], JSON.stringify({ ok: true, ts: Date.now() }), {
        "Cache-Control": "no-store",
        ...security,
      });
    }

    let rel;
    try {
      rel = decodeURIComponent(url.pathname);
    } catch {
      return send(res, 400, MIME[".txt"], "bad request");
    }
    if (rel.includes("\0")) return send(res, 400, MIME[".txt"], "bad request");
    if (rel === "/" || rel === "") rel = "/index.html";
    if (lan && !LAN_STATIC_ALLOW.has(rel)) {
      return send(res, 404, MIME[".txt"], "not found", security);
    }

    const target = path.resolve(root, `.${rel}`);
    const relative = path.relative(root, target);
    if (!relative || relative.startsWith("..") || path.isAbsolute(relative)) {
      return send(res, 403, MIME[".txt"], "forbidden", security);
    }

    const ext = path.extname(target).toLowerCase();
    if (!MIME[ext]) return send(res, 404, MIME[".txt"], "not found", security);

    try {
      // Only expose the browser module, never the dependency directory.
      const body = await fs.readFile(rel === "/xlsx.mjs"
        ? new URL(import.meta.resolve("@e965/xlsx/xlsx.mjs")) : target);
      res.writeHead(200, {
        ...COMMON_HEADERS,
        ...security,
        "Content-Type": MIME[ext],
        // 开发期禁用缓存，改完刷新就能看到
        "Cache-Control": "no-cache",
      });
      res.end(method === "HEAD" ? undefined : body);
    } catch {
      send(res, 404, MIME[".txt"], "not found", security);
      log.debug("HTTP", `404 ${rel}`);
    }
  };
}

/**
 * 本机回环 HTTP 入口（原行为不变）。
 * @param {{webDir:string}} cfg
 * @param {(req:http.IncomingMessage, res:http.ServerResponse)=>boolean} intercept 先给 WebSocket 升级让路
 */
export function createHttpServer(cfg, intercept = () => false) {
  const handler = createStaticHandler(cfg, { lan: false });
  return http.createServer((req, res) => {
    if (intercept(req, res)) return;
    handler(req, res).catch((err) => {
      log.warn("HTTP", `请求处理失败：${err?.message ?? err}`);
      try { res.destroy(); } catch { /* 已断开 */ }
    });
  });
}

/**
 * 受控局域网 HTTPS 静态入口（04 §7.1）：显式证书 + 白名单资源。
 * @param {{webDir:string, lan:{enabled:boolean, cert:string, key:string}}} cfg
 */
export function createLanHttpServer(cfg) {
  const lan = cfg.lan;
  if (!lan?.enabled) throw new Error("局域网管理入口未启用");
  const handler = createStaticHandler(cfg, { lan: true });
  const expectedHost = `${String(lan.bind).toLowerCase()}:${lan.port}`;
  const server = https.createServer({
    cert: fsSync.readFileSync(lan.cert),
    key: fsSync.readFileSync(lan.key),
    minVersion: "TLSv1.2",
  }, (req, res) => {
    const host = String(req.headers.host ?? "").toLowerCase();
    const forwarded = Object.keys(req.headers).some((key) => {
      const k = key.toLowerCase();
      return k === "forwarded" || k.startsWith("x-forwarded-");
    });
    if (host !== expectedHost || forwarded) {
      return send(res, 403, MIME[".txt"], "forbidden", { "Content-Security-Policy": LAN_CSP });
    }
    handler(req, res).catch((err) => {
      log.warn("LAN", `HTTPS 请求处理失败：${err?.message ?? err}`);
      try { res.destroy(); } catch { /* 已断开 */ }
    });
  });
  return server;
}
