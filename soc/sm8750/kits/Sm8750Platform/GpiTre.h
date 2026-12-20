// SPDX-License-Identifier: BSD-2-Clause-Patent
// Independent bounded encoder; bit format from Qualcomm include/linux/msm_gpi.h.
// Caller must supply an owned, mapped IOVA; numeric checks do not establish DMA ownership.
#pragma once
#include <stdint.h>
struct gpi_dma_tre {uint32_t word[4];};
static inline int gpi_encode_dma(struct gpi_dma_tre *out,uint64_t iova,uint32_t length,unsigned dma_bits,unsigned flags){
    // flags: chain bit0, IEOB bit8, IEOT bit9, BEI bit10, link-RX bit11.
    if(!out || !length || length>0xffffff || dma_bits<32 || dma_bits>48 || (flags&~0xf01u))return -22;
    uint64_t limit=1ULL<<dma_bits;
    if(!iova || iova>=limit || length>limit-iova)return -22;
    struct gpi_dma_tre result={{(uint32_t)iova,(uint32_t)(iova>>32),length,0x100000u|flags}};
    *out=result;return 0;
}
