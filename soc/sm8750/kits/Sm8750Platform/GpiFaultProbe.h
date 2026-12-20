// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure register planning for one bounded GPI transfer-channel pair.
// Register facts are from the pinned OnePlus msm_gpi_mmio.h. This header does
// not prove ownership, access hardware or authorize a DMA transaction.
#pragma once
#include <stdint.h>

#define GPI_FAULT_EE_OFFSET 0x10000u
#define GPI_FAULT_WINDOW_BYTES 0x60000u
#define GPI_FAULT_TRE_BYTES 16u
#define GPI_FAULT_RING_BYTES 0x400u
#define GPI_FAULT_EVENT_RING_BYTES 0x800u

struct gpi_fault_plan {
    uint32_t instance;
    uint32_t ch0_ctx,ch1_ctx,ev_ctx;
    uint32_t ch0_db,ch1_db,ev_db;
    uint32_t ch_cmd,ev_cmd;
    uint32_t ch0_scratch0,ch1_scratch0;
    uint32_t ch0_qos,ch1_qos;
    uint32_t type_irq,ch_irq_status,ev_irq_status,ch_irq_clear,ev_irq_clear;
    uint32_t global_irq_status,error_log,error_clear;
    uint32_t ch0_config,ch1_config,ev_config;
    uint32_t ch_ring_bytes,ev_ring_bytes;
    uint64_t tx_ring,ch0_ring,ch1_ring,ev_ring,fault_iova;
};
struct gpi_fault_tre {uint32_t word[4];};

static inline uint32_t gpi_fault_window_offset(uint32_t logical)
{
    return logical>=GPI_FAULT_EE_OFFSET ? logical-GPI_FAULT_EE_OFFSET : UINT32_MAX;
}

static inline uint32_t gpi_fault_ch_config(unsigned direction)
{
    // 16-byte TRE/event, event-ring index zero, GPI channel protocol 2.
    return (GPI_FAULT_TRE_BYTES<<24)|((direction&1u)<<3)|2u;
}

static inline uint32_t gpi_fault_ev_config(void)
{
    // 16-byte event elements, IRQ event delivery, GPI event channel type.
    return (GPI_FAULT_TRE_BYTES<<24)|(1u<<16)|2u;
}

static inline uint32_t gpi_fault_cmd(uint32_t opcode,uint32_t chid)
{
    return (opcode<<24)|(chid&255u);
}

// SPI Config0, GO and DMA TREs from the pinned vendor register format.
// mode_flags uses Config0 bits 0/3/4/5; only mode-0 attributes are exposed.
static inline int gpi_fault_spi_config0(struct gpi_fault_tre *out,
    unsigned word_bits,unsigned cpha,unsigned cpol,unsigned clk_sel,
    unsigned clk_div)
{
    if(!out || word_bits<4 || word_bits>32 || clk_sel>15 || clk_div>0xfff)
        return -22;
    unsigned flags=((cpha&1)?(1u<<4):0u)|((cpol&1)?(1u<<5):0u);
    out->word[0]=(3u<<24)|(flags<<8)|((word_bits-4)&0x1f);
    out->word[1]=0;
    out->word[2]=(clk_sel<<16)|clk_div;
    out->word[3]=(0x22u<<16)|1;
    return 0;
}

static inline int gpi_fault_spi_go(struct gpi_fault_tre *out,unsigned command,
    unsigned chip_select,unsigned rx_len,unsigned fragment)
{
    if(!out || command<1 || command>10 || chip_select>15 || rx_len>0xffffff)
        return -22;
    unsigned chain=(command==1u),link=(command&2u)?1u:0u,eob=(command==2u);
    out->word[0]=((fragment&1)?(1u<<26):0u)|(chip_select<<8)|command;
    out->word[1]=0;
    out->word[2]=rx_len;
    out->word[3]=(0x20u<<16)|(link<<11)|(eob<<8)|chain;
    return 0;
}

static inline int gpi_fault_ranges_overlap(uint64_t a,uint64_t an,uint64_t b,uint64_t bn)
{
    return a<bn && b<an;
}

static inline int gpi_fault_plan_build(unsigned instance,uint64_t tx_ring,
    uint64_t ch0_ring,uint64_t ch1_ring,uint64_t ev_ring,uint64_t fault_iova,
    uint32_t window_bytes,struct gpi_fault_plan *out)
{
    if(!out || instance<1 || instance>4 || window_bytes!=GPI_FAULT_WINDOW_BYTES)
        return -22;
    const uint64_t limit=1ULL<<36;
    if(!tx_ring || (tx_ring&4095) || (ch0_ring&4095) || (ch1_ring&4095) ||
       (ev_ring&4095) || (fault_iova&4095))
        return -22;
    const uint64_t ranges[]={tx_ring,ch0_ring,ch1_ring,ev_ring,fault_iova};
    const uint32_t bytes[]={GPI_FAULT_TRE_BYTES,GPI_FAULT_RING_BYTES,
        GPI_FAULT_RING_BYTES,GPI_FAULT_EVENT_RING_BYTES,GPI_FAULT_TRE_BYTES};
    for(unsigned i=0;i<5;i++){
        if(!ranges[i] || ranges[i]>=limit || bytes[i]>limit-ranges[i])return -22;
        for(unsigned j=0;j<i;j++)
            if(gpi_fault_ranges_overlap(ranges[i],ranges[i]+bytes[i],
                                        ranges[j],ranges[j]+bytes[j]))return -22;
    }
#ifdef __cplusplus
    struct gpi_fault_plan p{};
#else
    struct gpi_fault_plan p={0};
#endif
    p.instance=instance;
    const uint32_t n=instance;
    const uint32_t base=0x20000u+0x4000u*n;
    const uint32_t ev=0x21000u+0x4000u*n;
    const uint32_t db=0x22000u+0x4000u*n;
    p.ch0_ctx=gpi_fault_window_offset(base);
    p.ch1_ctx=gpi_fault_window_offset(base+0x80);
    p.ev_ctx=gpi_fault_window_offset(ev);
    p.ch0_db=gpi_fault_window_offset(db);
    p.ch1_db=gpi_fault_window_offset(db+8);
    p.ev_db=gpi_fault_window_offset(0x22100u+0x4000u*n);
    p.ch_cmd=gpi_fault_window_offset(0x23008u+0x4000u*n);
    p.ev_cmd=gpi_fault_window_offset(0x23010u+0x4000u*n);
    p.ch0_scratch0=gpi_fault_window_offset(0x20060u+0x4000u*n);
    p.ch1_scratch0=gpi_fault_window_offset(0x200e0u+0x4000u*n);
    p.ch0_qos=gpi_fault_window_offset(0x2005cu+0x4000u*n);
    p.ch1_qos=gpi_fault_window_offset(0x200dcu+0x4000u*n);
    p.ch_irq_status=gpi_fault_window_offset(0x23090u+0x4000u*n);
    p.ev_irq_status=gpi_fault_window_offset(0x23094u+0x4000u*n);
    p.ch_irq_clear=gpi_fault_window_offset(0x230a0u+0x4000u*n);
    p.ev_irq_clear=gpi_fault_window_offset(0x230a4u+0x4000u*n);
    p.type_irq=gpi_fault_window_offset(0x23080u+0x4000u*n);
    p.global_irq_status=gpi_fault_window_offset(0x23100u+0x4000u*n);
    p.error_log=gpi_fault_window_offset(0x23200u+0x4000u*n);
    p.error_clear=gpi_fault_window_offset(0x23210u+0x4000u*n);
    p.ch0_config=gpi_fault_ch_config(1);
    p.ch1_config=gpi_fault_ch_config(0);
    p.ev_config=gpi_fault_ev_config();
    p.ch_ring_bytes=GPI_FAULT_RING_BYTES;
    p.ev_ring_bytes=GPI_FAULT_EVENT_RING_BYTES;
    p.tx_ring=tx_ring;
    p.ch0_ring=ch0_ring;
    p.ch1_ring=ch1_ring;
    p.ev_ring=ev_ring;
    p.fault_iova=fault_iova;
    const uint32_t offsets[]={p.ch0_ctx,p.ch1_ctx,p.ev_ctx,p.ch0_db,p.ch1_db,
        p.ev_db,p.ch_cmd,p.ev_cmd,p.ch0_scratch0,p.ch1_scratch0,p.ch0_qos,
        p.ch1_qos,p.ch_irq_status,p.ev_irq_status,p.ch_irq_clear,p.ev_irq_clear,
        p.type_irq,p.global_irq_status,p.error_log,p.error_clear};
    for(unsigned i=0;i<sizeof(offsets)/sizeof(offsets[0]);i++){
        if(offsets[i]==UINT32_MAX || offsets[i]+4>window_bytes)return -22;
        for(unsigned j=0;j<i;j++)if(offsets[i]==offsets[j])return -22;
    }
    *out=p;
    return 0;
}
