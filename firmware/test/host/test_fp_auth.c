/* Run the production parser and polling loop against scripted UART replies. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "bsp_usart2.h"
#include "fp_auth.h"
#include "fpm10a.h"

static uint8_t rx[64], image, feature, search;
static uint32_t pending, now, images, features, searches, ok, fail;
static uint16_t last_page = FP_AUTH_PAGE_NONE; /* 最近一次 FP_AUTH_OK 命中的页号 */
static int offline;

void bsp_usart2_init(void) { pending = 0; }
void bsp_usart2_flush_rx(void) { pending = 0; }

uint32_t bsp_usart2_read(uint8_t *dst, uint32_t cap)
{
    uint32_t n = pending;
    assert(n <= cap);
    memcpy(dst, rx, n);
    pending = 0;
    return n;
}

int bsp_usart2_send(const uint8_t *data, uint32_t len)
{
    uint8_t body[17] = {0};
    uint16_t size = 1;
    int n;
    assert(len > 9 && !pending);
    if (offline) { return 0; }
    switch (data[9])
    {
    case FPM10A_CMD_READ_SYS_PARA:
        body[6] = 100;
        size = 17;
        break;
    case FPM10A_CMD_GEN_IMG:
        images++;
        body[0] = image;
        break;
    case FPM10A_CMD_IMG2TZ:
        features++;
        body[0] = feature;
        break;
    case FPM10A_CMD_SEARCH:
        searches++;
        body[0] = search;
        if (search == FPM10A_ACK_OK) { size = 5; body[2] = 3; }
        break;
    default: assert(0);
    }
    n = fpm10a_build_frame(FPM10A_PID_ACK, 0xffffffffu, body, size, rx, sizeof(rx));
    assert(n > 0);
    pending = (uint32_t)n;
    return 0;
}

static void run(uint8_t ack, unsigned ms)
{
    image = ack;
    for (; ms; ms -= 10, now += 10)
    {
        uint16_t pg = FP_AUTH_PAGE_NONE;
        int result = fp_auth_poll_page(now, &pg);
        if (result == FP_AUTH_OK) { last_page = pg; }
        ok += result == FP_AUTH_OK;
        fail += result == FP_AUTH_FAIL;
    }
}

int main(void)
{
    fp_auth_init();
    run(FPM10A_ACK_NO_FINGER, 60000);
    run(FPM10A_ACK_IMG_FAIL, 2000);
    assert(images > 300 && !features && !searches && !fail && !ok);
    feature = FPM10A_ACK_FEW_FEATURES;
    run(FPM10A_ACK_OK, 2000);
    assert(features && !searches && !fail && !ok);
    feature = FPM10A_ACK_OK;
    search = FPM10A_ACK_NOT_FOUND;
    run(FPM10A_ACK_OK, 12000);
    assert(searches == 1 && fail == 1 && !ok);
    assert(last_page == FP_AUTH_PAGE_NONE); /* 未命中：不产生有效页号 */
    /* One empty sample, then a held finger and UART interruption. */
    {
        uint32_t before = images;
        while (images == before && now < 78000) { run(FPM10A_ACK_NO_FINGER, 10); }
        assert(images == before + 1);
    }
    run(FPM10A_ACK_OK, 500);
    offline = 1;
    run(FPM10A_ACK_OK, 3000);
    offline = 0;
    run(FPM10A_ACK_OK, 3000);
    assert(searches == 1 && fail == 1 && !ok);
    run(FPM10A_ACK_NO_FINGER, 1500);
    search = FPM10A_ACK_OK;
    run(FPM10A_ACK_OK, 12000);
    assert(searches == 2 && fail == 1 && ok == 1);
    assert(last_page == 3u); /* Search 应答 page=3：命中页号正确向上层传递 */
    puts("test_fp_auth: PASS");
    return 0;
}
