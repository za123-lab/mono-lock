#ifdef LOCK_INTEG
#include <string.h>
#include "lock_event_log.h"
#include "lock_store_frame.h"

/* Each sector holds 16 pages x 5 slots. 16 spare slots allow torn writes
 * without sacrificing the 64-event window when the opposite sector rotates.
 * EL01 is the little-endian ARM layout of the fixed-width event snapshot. */
#define BASE 0x8B2000u
#define PER 80u
#define TOTAL (2u * PER)
#define SIZE 48u
typedef char check_event_size[(sizeof(lock_event_t)==40u && LOCK_EVENT_WINDOW_CAPACITY==64u)?1:-1];

static uint32_t addr(uint32_t i) { return BASE + i/5u*256u + i%5u*SIZE; }

static int blank(const uint8_t *b, uint32_t n)
{
    while (n != 0u) { if (b[--n] != 0xffu) { return 0; } }
    return 1;
}

/* 0 erased, 1 committed, 2 interrupted, -1 unknown partition or IO error. */
static int read_slot(lock_event_log_t *l, uint32_t i, lock_event_t *ev)
{
    uint8_t b[64];
    uint32_t crc;
    uint16_t n = (i%5u == 4u) ? 64u : 48u;
    if (l->io->read(l->io->ctx, addr(i), b, n) != 0 ||
        !blank(b+SIZE, n-SIZE)) { return -1; }
    if (blank(b,SIZE)) { return 0; }
    if (memcmp(b,"EL01",4u)!=0) { return -1; }
    memcpy(&crc,b+44u,4u);
    if (crc != lock_store_frame_crc32(b,44u)) { return 2; }
    memcpy(ev,b+4u,sizeof(*ev));
    if (ev->id==0u || ev->id>LOCK_EVENT_ID_MAX || ev->uid_len>sizeof(ev->uid) ||
        ev->method>LOCK_EVENT_METHOD_DOOR_RECOVER || ev->result>1u) { return -1; }
    return 1;
}

int lock_event_log_open(lock_event_log_t *l, const lock_store_w25q_io_t *io,
                        lock_event_window_t *w)
{
    uint32_t i, latest=0u, used[2]={0u,0u}, bank;
    lock_event_t e;
    int rc;
    memset(l,0,sizeof(*l));
    l->io=io;
    for (i=0u;i<TOTAL;i++) {
        rc=read_slot(l,i,&e);
        if (rc<0) { return -1; }
        if (rc!=0) { used[i/PER]=i%PER+1u; }
        if (rc!=1) { continue; }
        l->valid[i/PER]++;
        if (e.id>l->newest) { l->newest=e.id; latest=i; }
    }
    bank=latest/PER;
    l->next=(bank*PER+used[bank])%TOTAL;
    if (l->newest>w->last_id) { w->last_id=l->newest; }
    /* Expose only a contiguous suffix. Missing committed records must still
     * cause CONFLICT instead of silently advancing the gateway cursor. */
    for (i=0u;i<TOTAL && w->count<LOCK_EVENT_WINDOW_CAPACITY;i++) {
        rc=read_slot(l,(latest+TOTAL-i)%TOTAL,&e);
        if (rc<0) { return -1; }
        if (rc!=1) { continue; }
        if (e.id!=w->last_id-w->count) { break; }
        w->first=(w->first+LOCK_EVENT_WINDOW_CAPACITY-1u)%LOCK_EVENT_WINDOW_CAPACITY;
        w->entries[w->first]=e;
        w->count++;
    }
    w->evicted_through=w->last_id-w->count;
    l->ready=1u;
    return 0;
}

int lock_event_log_append(lock_event_log_t *l, const lock_event_t *e)
{
    uint8_t b[SIZE];
    uint32_t crc, i=l->next, bank=i/PER;
    lock_event_t verify;
    const lock_store_w25q_io_t *io=l->io;
    if (!l->ready || e->id<=l->newest) { return -1; }
    l->ready=0u; /* IO errors require a fresh scan before another write. */
    if (i%PER==0u && l->newest!=0u) {
        if (l->valid[1u-bank]<LOCK_EVENT_WINDOW_CAPACITY ||
            io->erase_sector(io->ctx,addr(i))!=0) { return -1; }
        l->valid[bank]=0u;
    }
    if (read_slot(l,i,&verify)!=0) { return -1; }
    memcpy(b,"EL01",4u);
    memcpy(b+4u,e,sizeof(*e));
    crc=lock_store_frame_crc32(b,44u);
    memcpy(b+44u,&crc,4u);
    if (io->page_program(io->ctx,addr(i),b,44u)!=0 ||
        io->page_program(io->ctx,addr(i)+44u,b+44u,4u)!=0 ||
        read_slot(l,i,&verify)!=1 || memcmp(e,&verify,sizeof(*e))!=0) { return -1; }
    l->newest=e->id;
    l->valid[bank]++;
    l->next=(i+1u)%TOTAL;
    l->ready=1u;
    return 0;
}
#endif /* LOCK_INTEG */
