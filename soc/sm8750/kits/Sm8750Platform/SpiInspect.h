// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only QUP1 SE0 or SE4 inspection. GCC facts match PeripheralIO.h in this repo.
// The callback exposes no write operation; board mapping and opt-in are external.
#pragma once
#include <stdint.h>
struct sm8750_spi_observer {void *context;int (*read)(void *,unsigned,uint32_t,uint32_t *);};
struct sm8750_spi_snapshot {uint32_t vote,branch[5],status,if_disable,firmware,hw;unsigned se_reads;};
static inline int sm8750_spi_inspect_engine(const struct sm8750_spi_observer *io,unsigned engine,
                                           struct sm8750_spi_snapshot *out){
    if(engine!=0 && engine!=4)return -22;
    const uint32_t branches[5]={0x2315c,0x23148,0x23140,0x23144,engine==0?0x18004u:0x183ccu};
    if(!io || !io->read || !out)return -22;
    *out=(struct sm8750_spi_snapshot){0,{0,0,0,0,0},0,0,0,0,0};
    if(io->read(io->context,0,0x52008,&out->vote))return -5;
    for(unsigned i=0;i<5;i++)if(io->read(io->context,0,branches[i],&out->branch[i]))return -5;
    // Conservative adoption: missing apps votes or any halted branch means no SE access.
    const uint32_t votes=(15u<<18)|(1u<<(22+engine));
    if((out->vote&votes)!=votes || out->vote==0xffffffffu)return -11;
    for(unsigned i=0;i<5;i++)if(out->branch[i]&0x80000000u)return -11;
    const uint32_t offsets[4]={0x40,0x64,0x68,0xe24};
    uint32_t *values[4]={&out->status,&out->if_disable,&out->firmware,&out->hw};
    for(unsigned i=0;i<4;i++){
        if(io->read(io->context,1,offsets[i],values[i]))return -5;
        out->se_reads++;
    }
    return 0;
}

static inline int sm8750_spi_inspect(const struct sm8750_spi_observer *io,struct sm8750_spi_snapshot *out){
    return sm8750_spi_inspect_engine(io,4,out);
}
