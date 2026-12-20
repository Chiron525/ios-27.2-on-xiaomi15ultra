// SPDX-License-Identifier: BSD-2-Clause-Patent
// Register facts: OnePlus msm_gpi_mmio.h 745702d5ed2c0435f2b1d3bb78bc4f48422d4191.
// Offsets are relative to DT reg after subtracting qcom,gpi-ee-offset.
#pragma once
#include <stdint.h>
struct gpi_inspect_io {void *context;int (*read)(void *,uint32_t,uint32_t *);};
struct gpi_instance_snapshot {uint32_t config[3],base[3][2],length[3];};
static inline int gpi_inspect_instance(const struct gpi_inspect_io *io,unsigned instance,uint32_t ee_offset,uint32_t window,struct gpi_instance_snapshot *out){
    if(!io || !io->read || !out || instance>=12 || (ee_offset&0xfff))return -22;
    uint64_t start=(uint64_t)0x20000+0x4000*instance;
    if(start<ee_offset || start+0x1010-ee_offset>window)return -22;
    struct gpi_instance_snapshot result={ {0,0,0},{{0,0},{0,0},{0,0}},{0,0,0} };
    for(unsigned k=0;k<3;k++){
        uint32_t offset=(uint32_t)start-ee_offset+(k==2?0x1000:0x80*k);
        if(io->read(io->context,offset,&result.config[k]) || io->read(io->context,offset+4,&result.length[k]) ||
            io->read(io->context,offset+8,&result.base[k][0]) || io->read(io->context,offset+12,&result.base[k][1]))return -5;
        if(result.config[k]==0xffffffffu)return -19;
    }
    *out=result;return 0;
}
