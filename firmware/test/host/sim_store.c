/*
 * sim_store — lock_access 主机文件存储适配器实现。
 * 见 sim_store.h。要点：
 *   读：严格区分「快照确实不存在」（NOTFOUND，可装演示数据）与「路径错误/读取失败」（ERR）。
 *   写：写临时副本后原子 rename；rename 失败只清理临时文件，绝不删除旧快照。
 */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "sim_store.h"

static void parent_dir(const char *path, char *out, size_t cap)
{
    const char *slash = strrchr(path, '/');

    if (slash == NULL)
    {
        (void)snprintf(out, cap, ".");
        return;
    }
    {
        size_t n = (size_t)(slash - path);
        if (n == 0u) { (void)snprintf(out, cap, "/"); return; }
        if (n >= cap) { n = cap - 1u; }
        memcpy(out, path, n);
        out[n] = '\0';
    }
}

static int sim_store_read(void *ctx, char *buf, uint32_t cap, uint32_t *out_len)
{
    sim_store_ctx_t *c = (sim_store_ctx_t *)ctx;
    FILE *f;
    size_t n;
    size_t got;

    if ((c == NULL) || (buf == NULL) || (cap < 2u)) { return LOCK_ACCESS_STORE_ERR; }

    f = fopen(c->path, "rb");
    if (f == NULL)
    {
        if (errno == ENOENT)
        {
            char pdir[560];
            struct stat st;
            parent_dir(c->path, pdir, sizeof(pdir));
            if ((stat(pdir, &st) == 0) && S_ISDIR(st.st_mode))
            {
                return LOCK_ACCESS_STORE_NOTFOUND; /* 目录有效、文件确实不存在 = 首次 */
            }
            return LOCK_ACCESS_STORE_ERR; /* 父目录不存在 = 路径错误 */
        }
        return LOCK_ACCESS_STORE_ERR; /* ENOTDIR / EACCES 等 = 路径或权限错误 */
    }

    n = (size_t)(cap - 1u);
    got = fread(buf, 1u, n, f);
    if (ferror(f))
    {
        (void)fclose(f);
        return LOCK_ACCESS_STORE_ERR;
    }
    (void)fclose(f);
    buf[got] = '\0';
    if (out_len != NULL) { *out_len = (uint32_t)got; }
    return LOCK_ACCESS_STORE_OK;
}

static int sim_store_write(void *ctx, const char *buf, uint32_t len)
{
    sim_store_ctx_t *c = (sim_store_ctx_t *)ctx;
    char tmp[560];
    FILE *f;
    size_t wrote;
    int rc = 0;

    if ((c == NULL) || (buf == NULL)) { return -1; }
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s.tmp", c->path) >= sizeof(tmp)) { return -1; }

    f = fopen(tmp, "wb");
    if (f == NULL) { return -1; }
    wrote = fwrite(buf, 1u, (size_t)len, f);
    if (wrote != (size_t)len) { rc = -1; }
    if (fflush(f) != 0) { rc = -1; }
    if (fclose(f) != 0) { rc = -1; }
    if (rc != 0)
    {
        (void)remove(tmp);
        return -1; /* 保留旧快照 */
    }

    /* POSIX rename 覆盖目标为原子替换；Windows C 运行库 rename 不覆盖已存在目标，
     * 主机测试用 MoveFileEx 做等价替换。失败时清理临时文件、保留旧快照，绝不先删旧文件。 */
#ifdef _WIN32
    if (MoveFileExA(tmp, c->path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0)
#else
    if (rename(tmp, c->path) != 0)
#endif
    {
        (void)remove(tmp);
        return -1;
    }
    return 0;
}

void sim_store_init(sim_store_ctx_t *ctx, const char *path)
{
    if (ctx == NULL) { return; }
    memset(ctx, 0, sizeof(*ctx));
    if (path != NULL) { (void)snprintf(ctx->path, sizeof(ctx->path), "%s", path); }
}

void sim_store_bind(sim_store_ctx_t *ctx, lock_access_store_t *out)
{
    if (out == NULL) { return; }
    out->read = sim_store_read;
    out->write = sim_store_write;
    out->ctx = ctx;
}
