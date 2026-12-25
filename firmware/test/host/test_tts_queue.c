/*
 * test_tts_queue.c — TTS 播报队列主机单测（纯 C，假时钟）。
 * 覆盖：FIFO、满队拒绝、重复合并（含锁定升级）、过期丢弃、锁定优先取出、
 *       锁定淘汰普通、锁定覆盖、uint32 回绕、峰值、NULL/id 防御。
 * 期望值来自 tts_queue.h 的语义约定。
 */
#include <stdio.h>
#include <stdint.h>
#include "tts_queue.h"

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) \
    do \
    { \
        g_checks++; \
        if (!(cond)) \
        { \
            g_failures++; \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

static void test_init_and_null(void)
{
    tts_queue_t q;
    tts_queue_item_t it;

    tts_queue_init(&q);
    CHECK(tts_queue_used(&q) == 0U);
    CHECK(q.pushed == 0U);
    CHECK(q.high_water == 0U);
    CHECK(tts_queue_pop(&q, 0U, &it) == 0);

    /* NULL / id==0 防御。 */
    CHECK(tts_queue_push(NULL, 1U, 100U, 0U) == TTS_Q_INVALID);
    CHECK(tts_queue_push_lock(NULL, 1U, 100U, 0U) == TTS_Q_INVALID);
    CHECK(tts_queue_push(&q, 0U, 100U, 0U) == TTS_Q_INVALID);
    CHECK(tts_queue_push_lock(&q, 0U, 100U, 0U) == TTS_Q_INVALID);
    CHECK(tts_queue_pop(NULL, 0U, &it) == 0);
    CHECK(tts_queue_used(NULL) == 0U);
    tts_queue_init(NULL); /* 不崩溃 */
    CHECK(tts_queue_push(&q, 1U, 100U, 0U) == TTS_Q_OK);
}

static void test_fifo(void)
{
    tts_queue_t q;
    tts_queue_item_t it;

    tts_queue_init(&q);
    CHECK(tts_queue_push(&q, 1U, 1000U, 0U) == TTS_Q_OK);
    CHECK(tts_queue_push(&q, 2U, 1000U, 0U) == TTS_Q_OK);
    CHECK(tts_queue_push(&q, 3U, 1000U, 0U) == TTS_Q_OK);
    CHECK(tts_queue_used(&q) == 3U);
    CHECK(q.high_water == 3U);

    CHECK(tts_queue_pop(&q, 0U, &it) == 1);
    CHECK(it.id == 1U);
    CHECK(it.is_lock == 0U);
    CHECK(tts_queue_pop(&q, 0U, &it) == 1);
    CHECK(it.id == 2U);
    CHECK(tts_queue_pop(&q, 0U, &it) == 1);
    CHECK(it.id == 3U);
    CHECK(tts_queue_pop(&q, 0U, &it) == 0);
    CHECK(q.popped == 3U);
}

static void test_full_reject(void)
{
    tts_queue_t q;
    int i;

    tts_queue_init(&q);
    for (i = 1; i <= 4; i++)
    {
        CHECK(tts_queue_push(&q, (uint8_t)i, 1000U, 0U) == TTS_Q_OK);
    }
    CHECK(tts_queue_used(&q) == 4U);
    CHECK(tts_queue_push(&q, 5U, 1000U, 0U) == TTS_Q_REJECTED_FULL);
    CHECK(q.rejected_full == 1U);
    CHECK(tts_queue_used(&q) == 4U);
}

static void test_merge_and_upgrade(void)
{
    tts_queue_t q;
    tts_queue_item_t it;

    tts_queue_init(&q);
    CHECK(tts_queue_push(&q, 7U, 1000U, 0U) == TTS_Q_OK);
    CHECK(tts_queue_push(&q, 7U, 1000U, 0U) == TTS_Q_MERGED);
    CHECK(q.merged == 1U);
    CHECK(tts_queue_used(&q) == 1U);

    /* 已存在的普通项再以锁定入队：合并并把该槽升级为锁定。 */
    CHECK(tts_queue_push_lock(&q, 7U, 1000U, 0U) == TTS_Q_MERGED);
    CHECK(q.merged == 2U);
    CHECK(tts_queue_used(&q) == 1U);
    CHECK(tts_queue_pop(&q, 0U, &it) == 1);
    CHECK(it.id == 7U);
    CHECK(it.is_lock == 1U);
}

static void test_expired_drop(void)
{
    tts_queue_t q;
    tts_queue_item_t it;

    tts_queue_init(&q);
    CHECK(tts_queue_push(&q, 1U, 100U, 0U) == TTS_Q_OK); /* T+100 到期 */
    CHECK(tts_queue_push(&q, 2U, 1000U, 0U) == TTS_Q_OK);

    /* now=T+500：id1 过期被丢，id2 仍有效。 */
    CHECK(tts_queue_pop(&q, 500U, &it) == 1);
    CHECK(it.id == 2U);
    CHECK(q.dropped_expired == 1U);
    CHECK(tts_queue_pop(&q, 500U, &it) == 0);
}

static void test_lock_priority_pop(void)
{
    tts_queue_t q;
    tts_queue_item_t it;

    tts_queue_init(&q);
    CHECK(tts_queue_push(&q, 2U, 1000U, 0U) == TTS_Q_OK);      /* 普通先入 */
    CHECK(tts_queue_push_lock(&q, 4U, 1000U, 0U) == TTS_Q_OK); /* 锁定后入 */
    CHECK(tts_queue_used(&q) == 2U);

    /* 锁定优先：先取锁定项。 */
    CHECK(tts_queue_pop(&q, 0U, &it) == 1);
    CHECK(it.id == 4U);
    CHECK(it.is_lock == 1U);
    CHECK(tts_queue_pop(&q, 0U, &it) == 1);
    CHECK(it.id == 2U);
    CHECK(it.is_lock == 0U);
}

static void test_lock_evicts_normal(void)
{
    tts_queue_t q;
    tts_queue_item_t it;
    int i;

    tts_queue_init(&q);
    for (i = 1; i <= 4; i++)
    {
        CHECK(tts_queue_push(&q, (uint8_t)i, 1000U, 0U) == TTS_Q_OK);
    }
    /* 满队来锁定项：淘汰一个普通项，仍占 4 槽。 */
    CHECK(tts_queue_push_lock(&q, 9U, 1000U, 0U) == TTS_Q_EVICTED);
    CHECK(q.evicted == 1U);
    CHECK(tts_queue_used(&q) == 4U);

    /* 锁定项优先取出。 */
    CHECK(tts_queue_pop(&q, 0U, &it) == 1);
    CHECK(it.id == 9U);
    CHECK(it.is_lock == 1U);
}

static void test_lock_overwrite(void)
{
    tts_queue_t q;
    tts_queue_item_t it;
    int i;

    tts_queue_init(&q);
    for (i = 1; i <= 4; i++)
    {
        CHECK(tts_queue_push_lock(&q, (uint8_t)i, 1000U, 0U) == TTS_Q_OK);
    }
    CHECK(tts_queue_used(&q) == 4U);
    /* 全锁定再入锁定：覆盖最早的锁定项（id1），不新增槽。 */
    CHECK(tts_queue_push_lock(&q, 5U, 1000U, 0U) == TTS_Q_OVERWROTE);
    CHECK(q.overwrote_lock == 1U);
    CHECK(tts_queue_used(&q) == 4U);

    /* 覆盖后最早锁定项为 id2。 */
    CHECK(tts_queue_pop(&q, 0U, &it) == 1);
    CHECK(it.id == 2U);
    CHECK(it.is_lock == 1U);
}

static void test_uint32_wrap(void)
{
    tts_queue_t q;
    tts_queue_item_t it;
    const uint32_t now0 = 0xFFFFFF00U;

    tts_queue_init(&q);
    /* deadline 在回绕之后（now0 + 256 回绕到 0）。 */
    CHECK(tts_queue_push(&q, 6U, now0 + 256U, now0) == TTS_Q_OK);

    /* 回绕后 128 ms（now0+128），仍未到期。 */
    CHECK(tts_queue_pop(&q, now0 + 128U, &it) == 1);
    CHECK(it.id == 6U);

    /* 再入一项，now 到 deadline（now0+256=0x0），到期被丢。 */
    CHECK(tts_queue_push(&q, 8U, now0 + 256U, now0) == TTS_Q_OK);
    CHECK(tts_queue_pop(&q, now0 + 256U, &it) == 0);
    CHECK(q.dropped_expired == 1U);
}

static void test_purge_on_push(void)
{
    tts_queue_t q;
    tts_queue_item_t it;

    tts_queue_init(&q);
    /* 过期项在入队新项前被清掉，避免占用槽或误合并。 */
    CHECK(tts_queue_push(&q, 3U, 50U, 0U) == TTS_Q_OK);      /* T+50 到期 */
    CHECK(tts_queue_push(&q, 3U, 5000U, 100U) == TTS_Q_OK);  /* now=T+100，旧项已过期 */
    CHECK(q.dropped_expired == 1U);
    CHECK(tts_queue_used(&q) == 1U);
    CHECK(tts_queue_pop(&q, 100U, &it) == 1);
    CHECK(it.id == 3U);
}

int main(void)
{
    test_init_and_null();
    test_fifo();
    test_full_reject();
    test_merge_and_upgrade();
    test_expired_drop();
    test_lock_priority_pop();
    test_lock_evicts_normal();
    test_lock_overwrite();
    test_uint32_wrap();
    test_purge_on_push();

    printf("test_tts_queue: %d checks, %d passed, %d failed\n",
           g_checks, g_checks - g_failures, g_failures);
    return (g_failures == 0) ? 0 : 1;
}
