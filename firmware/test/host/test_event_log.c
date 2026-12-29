#include <assert.h>
#include <string.h>
#include <stdio.h>
#include "lock_event_log.h"
static uint8_t area[8192];
static int cut;
static unsigned offset(uint32_t a, unsigned n)
{
    assert(a>=0x8b2000 && a+n<=0x8b4000);
    return a-0x8b2000;
}
static int rd(void *c,uint32_t a,uint8_t *b,uint16_t n)
{
    (void)c; memcpy(b,area+offset(a,n),n); return 0;
}
static int erase(void *c,uint32_t a)
{
    (void)c; assert(a%4096==0); memset(area+offset(a,4096),255,4096); return 0;
}
static int wr(void *c,uint32_t a,const uint8_t *b,uint16_t n)
{
    (void)c; assert(a%256+n<=256);
    if (cut && n==4) return -1;
    while(n--) {unsigned j=offset(a++,1); assert(area[j]==255); area[j]=*b++;}
    return 0;
}
int main(void)
{
    lock_event_log_t l;
    lock_event_window_t w;
    lock_event_t e={0};
    lock_event_sync_plan_t plan;
    lock_store_w25q_io_t io={NULL,rd,erase,wr,NULL};
    unsigned k;
    lock_event_window_init(&w);
    assert(lock_event_log_open(&l,&io,&w)<0);
    memset(area,255,sizeof(area));
    w.last_id=238;
    assert(!lock_event_log_open(&l,&io,&w));
    e.person_id=1; e.method=LOCK_EVENT_METHOD_FP; e.credential_ref=3; e.time_trusted=1;
    for (k=1;k<=330;k++) {
        e.id=238+k; e.occurred_ms=1700000000000ULL+1000*k;
        if(k==11) {
            cut=1; assert(lock_event_log_append(&l,&e)<0); cut=0;
            lock_event_window_init(&w);
            assert(!lock_event_log_open(&l,&io,&w));
            assert(w.last_id==248 && w.count==10);
        }
        assert(!lock_event_log_append(&l,&e));
        lock_event_window_init(&w);
        assert(!lock_event_log_open(&l,&io,&w));
        assert(w.count==(k<64?k:64) && w.last_id==e.id);
        assert(!memcmp(&w.entries[(w.first+w.count-1)%64],&e,sizeof(e)));
        assert(!lock_event_window_sync_plan(&w,e.id-1,&plan) && plan.count==1);
        assert(!lock_event_window_sync_plan(&w,e.id,&plan) && plan.count==0);
        if(k>64) assert(lock_event_window_sync_plan(&w,e.id-65,&plan)==LOCK_EVENT_CONFLICT);
    }
    puts("event log: 330 reloads, sector rotation, interrupted commit, conflict and replay passed");
    return 0;
}
