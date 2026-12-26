/*
 * net_provision_stub.h —— 未执行本地配对时的占位配置（不含任何真实密码/密钥）。
 *
 * 真正配置由 `node tools/net-provision.mjs init` 生成到
 * `firmware/config/net_provision.local.h`（已被 .gitignore 排除，禁止提交）。
 * Keil 工程在已配对构建中加宏 `NET_PROVISION_LOCAL` 与包含路径 `firmware/config`，
 * net_board_port.c 会改为包含本地头文件；默认未配对构建使用本占位头，
 * net_board_port_init() 直接返回 -1，不启动网络、不携带任何凭据。
 */
#ifndef NET_PROVISION_STUB_H
#define NET_PROVISION_STUB_H

#define NET_PROVISION_ENABLED 0

#endif /* NET_PROVISION_STUB_H */
