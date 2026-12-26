#ifndef SIM_STORE_H
#define SIM_STORE_H

#include <stdint.h>
#include "lock_access.h"

/*
 * sim_store — lock_access 的主机文件存储适配器（仅主机测试 / 模拟服务使用）。
 *
 * 沿用项目 Node 侧的「临时文件 + rename 原子替换」写入方式（server/src/store.js），
 * 把 lock_access 的文本快照整份读写到 dataDir 下的独立文件。板端持久化不在本期。
 *
 * 用法：
 *   sim_store_ctx_t ctx;
 *   lock_access_store_t backend;
 *   sim_store_init(&ctx, "/path/to/lock_access_state.txt");
 *   sim_store_bind(&ctx, &backend);
 *   lock_access_init(&acc, &backend);
 */

typedef struct
{
    char path[512];
} sim_store_ctx_t;

/* 初始化上下文；path 为目标快照文件路径（不存在时首次 init 会装载演示数据）。 */
void sim_store_init(sim_store_ctx_t *ctx, const char *path);

/* 绑定 read/write 回调到 out（ctx 指向 sim_store_ctx_t）。 */
void sim_store_bind(sim_store_ctx_t *ctx, lock_access_store_t *out);

#endif /* SIM_STORE_H */