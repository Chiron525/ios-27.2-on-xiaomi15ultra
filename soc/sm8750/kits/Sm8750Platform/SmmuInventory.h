// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only SMMUv2 inventory. An unused register is NOT a resource lease.
#pragma once
#include <stdint.h>
struct smmu_inventory_io {void *context;int (*read)(void *,uint32_t,uint32_t *);};
struct smmu_inventory {
    uint32_t id0,id1,id2,scr0,fault;
    unsigned groups,banks,page_bytes,cb_offset,matching,active_routes;
    unsigned fault_slots,first_fault_slot,disabled_unreferenced,first_bank;
};
static inline int smmu_inventory_read(const struct smmu_inventory_io *io,uint32_t bytes,uint16_t sid,struct smmu_inventory *out){
    if(!io || !io->read || !out || bytes<0xc04)return -22;
    struct smmu_inventory r={0,0,0,0,0,0,0,0,0,0,0,0,~0u,0,~0u};
    if(io->read(io->context,0x20,&r.id0) || io->read(io->context,0x24,&r.id1) ||
       io->read(io->context,0x28,&r.id2) || io->read(io->context,0,&r.scr0) ||
       io->read(io->context,0x48,&r.fault))return -5;
    r.groups=r.id0&255;r.banks=r.id1&255;r.page_bytes=(r.id1>>31)?65536:4096;
    uint64_t cb=(uint64_t)r.page_bytes*(1u<<(((r.id1>>28)&7)+1));
    if(!(r.id0&(1u<<27)) || !r.groups || !r.banks || r.banks>128 ||
       0xc00u+4*r.groups>bytes || cb+(uint64_t)r.banks*r.page_bytes>bytes)return -19;
    r.cb_offset=(unsigned)cb;
    unsigned char referenced[128]={0};unsigned exids=(r.id0>>8)&1;
    unsigned sidbits=(r.id0>>9)&15;
    uint32_t sidmask=exids?0xffffu:(1u<<sidbits)-1;
    if(sid&~sidmask)return -22;
    for(unsigned i=0;i<r.groups;i++){
        uint32_t smr=0,s2cr=0;
        if(io->read(io->context,0x800+i*4,&smr) || io->read(io->context,0xc00+i*4,&s2cr))return -5;
        if(smr==0xffffffffu || s2cr==0xffffffffu)return -19;
        unsigned valid=exids?!!(s2cr&0x400):!!(smr&0x80000000u);
        if(!valid){if(s2cr==0x20000){if(!r.fault_slots)r.first_fault_slot=i;r.fault_slots++;}continue;}
        r.active_routes++;
        unsigned type=(s2cr>>16)&3,bank=s2cr&255;
        if(!type){if(bank>=r.banks)return -19;referenced[bank]=1;}
        uint32_t mask=(smr>>16)&(exids?0xffffu:0x7fffu);
        if(!((smr^sid)&~mask&sidmask))r.matching++;
    }
    for(unsigned bank=0;bank<r.banks;bank++){
        uint32_t control=0;
        if(io->read(io->context,r.cb_offset+bank*r.page_bytes,&control))return -5;
        if(control==0xffffffffu)return -19;
        if(!(control&1) && !referenced[bank]){
            if(!r.disabled_unreferenced)r.first_bank=bank;
            r.disabled_unreferenced++;
        }
    }
    *out=r;return 0;
}
