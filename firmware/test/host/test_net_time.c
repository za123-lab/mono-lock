/* test_net_time.c —— net_time 主机单测（仅验证本轮新增可信时间状态）。 */
#include <stdio.h>
#include <string.h>
#include "net_time.h"

typedef struct
{
    uint32_t rtc;
    uint32_t marker;
    int fail_get;
    int fail_set;
    int fail_marker;
} fake_rtc_t;

static int f_get(void *ctx, uint32_t *out)
{
    fake_rtc_t *f = (fake_rtc_t *)ctx;
    if (f->fail_get) return -1;
    *out = f->rtc;
    return 0;
}
static int f_set(void *ctx, uint32_t sec)
{
    fake_rtc_t *f = (fake_rtc_t *)ctx;
    if (f->fail_set) return -1;
    f->rtc = sec;
    return 0;
}
static int f_mget(void *ctx, uint32_t *out)
{
    fake_rtc_t *f = (fake_rtc_t *)ctx;
    *out = f->marker;
    return 0;
}
static int f_mset(void *ctx, uint32_t m)
{
    fake_rtc_t *f = (fake_rtc_t *)ctx;
    if (f->fail_marker) return -1;
    f->marker = m;
    return 0;
}

static int fails = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)

int main(void)
{
    fake_rtc_t f;
    net_time_backend_t be;
    net_time_t t;
    const uint32_t prov = 1798296000UL;

    be.ctx = &f;
    be.rtc_get = f_get;
    be.rtc_set = f_set;
    be.marker_get = f_mget;
    be.marker_set = f_mset;

    /* 1. 首次上电：只有 bsp_rtc 基准（非可信）→ 不可信，不写 RTC/标记。 */
    memset(&f, 0, sizeof(f));
    f.rtc = 1767225600UL;
    net_time_init(&t, &be, 0u);
    CHECK(net_time_is_trusted(&t) == 0u);
    CHECK(net_time_now(&t) == 0u);
    CHECK(f.marker == 0u);
    CHECK(t.first_local_init == 0u);

    /* 2. 镜像带本地预置校时：首次置 RTC 与可信标记。 */
    memset(&f, 0, sizeof(f));
    f.rtc = 1767225600UL;
    net_time_init(&t, &be, prov);
    CHECK(net_time_is_trusted(&t) == 1u);
    CHECK(t.first_local_init == 1u);
    CHECK(f.rtc == prov);
    CHECK(f.marker == NET_TIME_MARKER_MAGIC);
    CHECK(net_time_now(&t) == prov);

    /* 3. 标记有效 + RTC 合法：不再重写，不置 first_local_init。 */
    net_time_init(&t, &be, 0u);
    CHECK(net_time_is_trusted(&t) == 1u);
    CHECK(t.first_local_init == 0u);
    CHECK(net_time_now(&t) == prov);

    /* 4. 标记有效但 RTC 回退到基准：不可信；有预置则本地可信初始化。 */
    f.marker = NET_TIME_MARKER_MAGIC;
    f.rtc = 1767225600UL;
    net_time_init(&t, &be, 0u);
    CHECK(net_time_is_trusted(&t) == 0u);
    net_time_init(&t, &be, prov);
    CHECK(net_time_is_trusted(&t) == 1u);
    CHECK(t.first_local_init == 1u);

    /* 5. 本地维护校准：合法范围成功，越界失败且不改状态。 */
    memset(&f, 0, sizeof(f));
    net_time_init(&t, &be, 0u);
    CHECK(net_time_calibrate_local(&t, NET_TIME_MIN_TRUSTED_UNIX - 1u) != 0);
    CHECK(net_time_is_trusted(&t) == 0u);
    CHECK(net_time_calibrate_local(&t, prov) == 0);
    CHECK(net_time_is_trusted(&t) == 1u);
    CHECK(t.local_calib_count == 1u);
    CHECK(f.rtc == prov);
    CHECK(f.marker == NET_TIME_MARKER_MAGIC);

    /* 6. 网关校时：更新 RTC/计数。 */
    CHECK(net_time_sync_gateway(&t, prov + 3600u) == 0);
    CHECK(net_time_now(&t) == prov + 3600u);
    CHECK(t.gateway_sync_count == 1u);

    /* 7. RTC 读失败：返回 0（不可信值），不崩溃。 */
    f.fail_get = 1;
    CHECK(net_time_now(&t) == 0u);
    f.fail_get = 0;

    /* 8. RTC 值被回退越界：撤销可信。 */
    f.rtc = 1767225600UL;
    CHECK(net_time_now(&t) == 0u);
    CHECK(net_time_is_trusted(&t) == 0u);

    /* 9. 标记写失败：不置可信并返回错误。 */
    memset(&f, 0, sizeof(f));
    net_time_init(&t, &be, 0u);
    f.fail_marker = 1;
    CHECK(net_time_calibrate_local(&t, prov) != 0);
    CHECK(net_time_is_trusted(&t) == 0u);
    f.fail_marker = 0;

    if (fails == 0)
    {
        printf("test_net_time: PASS (9 cases)\n");
        return 0;
    }
    printf("test_net_time: FAIL (%d)\n", fails);
    return 1;
}
