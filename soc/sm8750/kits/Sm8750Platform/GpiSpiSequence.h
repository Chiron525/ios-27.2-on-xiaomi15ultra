// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure sequential duplex ring planning/qualification. Numeric plans do not
// establish ownership: caller must audit mappings, quiescence and MMIO bounds.
// TRE/event wire fields follow the pinned msm_gpi.h; no hardware callbacks here.
#pragma once
#include <stdint.h>
struct gpi_spi_cursor {uint32_t tx,rx,event,completed,poisoned;};
struct gpi_spi_step {
    uint32_t tx[3],rx,event[2],next_tx,next_rx,next_event,credit;
    uint32_t length,tx_eot,rx_eot;
};
static inline int gpi_spi_plan(const struct gpi_spi_cursor *c,uint32_t length,
    struct gpi_spi_step *out)
{
    if(!c || !out || !length || length>4096 || c->tx>=64 || c->rx>=64 ||
       c->event>=128 || c->completed==UINT32_MAX || c->poisoned)return -22;
    struct gpi_spi_step p={{c->tx,(c->tx+1)&63u,(c->tx+2)&63u},c->rx,
        {c->event,(c->event+1)&127u},(c->tx+3)&63u,(c->rx+1)&63u,
        (c->event+2)&127u,(c->event+1)&127u,length,0,0};
    p.tx_eot=p.tx[2]*16;p.rx_eot=p.rx*16;
    *out=p;return 0;
}
// Validate an EOT against the current submission, in either completion order.
// Repeated, stale, short, unexpected and wrong-address events are refused.
static inline int gpi_spi_take_event(const struct gpi_spi_step *p,uint32_t tx_base,
    uint32_t rx_base,const uint32_t words[4],unsigned *seen)
{
    if(!p || !words || !seen || (*seen&~3u))return -22;
    unsigned channel=words[3]>>24;
    if(channel>1 || ((words[3]>>16)&255u)!=0x22 || (words[3]&0xffffu)!=3 ||
       (words[2]>>24)!=2 || (words[2]&0xffffffu)!=p->length || words[1])return -71;
    uint32_t expected=channel?rx_base+p->rx_eot:tx_base+p->tx_eot;
    unsigned bit=1u<<channel;
    if(words[0]!=expected || (*seen&bit))return -71;
    *seen|=bit;return 0;
}
// Commit only after both EOTs, exact pointers, IRQ/source acknowledgement and
// event-credit readback. A failed hardware attempt must poison its cursor.
static inline int gpi_spi_commit(struct gpi_spi_cursor *c,const struct gpi_spi_step *p,
    unsigned seen,int settled)
{
    if(!c || !p)return -22;
    struct gpi_spi_step expected;
    if(gpi_spi_plan(c,p->length,&expected) || p->tx[0]!=expected.tx[0] ||
       p->tx[1]!=expected.tx[1] || p->tx[2]!=expected.tx[2] || p->rx!=expected.rx ||
       p->event[0]!=expected.event[0] || p->event[1]!=expected.event[1] ||
       p->next_tx!=expected.next_tx || p->next_rx!=expected.next_rx ||
       p->next_event!=expected.next_event || p->credit!=expected.credit ||
       p->tx_eot!=expected.tx_eot || p->rx_eot!=expected.rx_eot || seen!=3 || !settled) {
        c->poisoned=1;return -71;
    }
    c->tx=p->next_tx;c->rx=p->next_rx;c->event=p->next_event;++c->completed;
    return 0;
}
