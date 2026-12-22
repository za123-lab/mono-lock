# server/ 本地服务端（Node.js 单进程）

职责：TCP :4001 接 ESP8266（协议见 docs/04）、WebSocket/HTTP :8080 接浏览器并托管 web/、data/*.json 落盘。
启动：`npm ci && npm start`；`npm start -- --mock` 为无板子演示模式。
规范：见 docs/02 §3.3。
