// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded read-only planning UNDER the platform's global configuration lease.
// The caller owns that lease and keeps all intended masters quiescent. This
// does not allocate a bank or route a stream merely by returning a snapshot.
#pragma once
#include <stdint.h>
struct smmu_lease_io {void *context;int (*read32)(void *,uint32_t,uint32_t *);int (*read64)(void *,uint32_t,uint64_t *);};
struct smmu_lease_plan {uint32_t id0,id1,id2,scr0,bank,slot,asid,cb,actlr,initial_smr,initial_s2cr;};
static inline int smmu_plan_lease(const struct smmu_lease_io *io,uint32_t bytes,uint16_t sid,unsigned bank,struct smmu_lease_plan *out){
    if(!io || !io->read32 || !io->read64 || !out)return -22;
    struct smmu_lease_plan p={0,0,0,0,bank,~0u,0,0,0,0,0};uint32_t fault=0;
    if(io->read32(io->context,0x20,&p.id0) || io->read32(io->context,0x24,&p.id1) ||
       io->read32(io->context,0x28,&p.id2) || io->read32(io->context,0,&p.scr0) || io->read32(io->context,0x48,&fault))return -5;
    unsigned banks=p.id1&255,groups=p.id0&255,pages=1u<<(((p.id1>>28)&7)+1),s2=(p.id1>>16)&255;
    if(!(p.id0&(1u<<30)) || !(p.id0&(1u<<27)) || (p.id0&256) || (p.id1>>31) ||
       !banks || banks>128 || !groups || groups>128 || bank<s2 || bank>=banks || pages>128 ||
       ((uint64_t)pages+banks)*4096>bytes || (sid&~((1u<<((p.id0>>9)&15))-1)))return -19;
    if((p.scr0&0x40f)!=0x406 || fault)return -16;
    p.cb=(pages+bank)*4096;
    for(unsigned slot=0;slot<groups;slot++){
        uint32_t smr=0,s2cr=0;
        if(io->read32(io->context,0x800+4*slot,&smr) || io->read32(io->context,0xc00+4*slot,&s2cr))return -5;
        if(smr==0xffffffffu || s2cr==0xffffffffu)return -19;
        if(smr&0x80000000u){
            if(!((smr^sid)&0x7fffu&~(smr>>16)))return -16;
            if(!(s2cr&0x30000) && (s2cr&255)==bank)return -16;
        }else if(((s2cr>>16)&3)!=3 && p.slot==~0u){
            // VALID clear is the architectural non-route condition. Firmware
            // may retain old SID/mask/context fields in an invalid slot.
            // Preserve that snapshot; it is not yet a published stream.
            p.slot=slot;p.initial_smr=smr;p.initial_s2cr=s2cr;
        }
    }
    if(p.slot==~0u)return -28;
    unsigned char asids[256]={0};asids[0]=1;
    for(unsigned i=0;i<banks;i++){
        uint32_t ctl=0,cba=0,cidr=0;uint64_t a=0,b=0;unsigned cb=(pages+i)*4096;
        if(io->read32(io->context,cb,&ctl))return -5;
        if(ctl==0xffffffffu)return -19;
        if(i==bank && (ctl&1))return -16; // M clear, no live route references this bank
        if(!(ctl&1))continue;
        if(io->read32(io->context,0x1800+4*i,&cba))return -5;
        if(cba==0xffffffffu)return -19;
        if(cba&1){
            if(io->read64(io->context,cb+0x20,&a) || io->read64(io->context,cb+0x28,&b))return -5;
            if(a==UINT64_MAX || b==UINT64_MAX)return -19;
            asids[(a>>48)&255]=1;asids[(b>>48)&255]=1;
        }else {if(io->read32(io->context,cb+0x34,&cidr))return -5;if(cidr==0xffffffffu)return -19;asids[cidr&255]=1;}
    }
    for(unsigned a=1;a<256;a++)if(!asids[a]){p.asid=a;break;}
    if(!p.asid)return -28;
    if(io->read32(io->context,p.cb+4,&p.actlr) || io->read32(io->context,p.cb+0x58,&fault))return -5;
    if(p.actlr==0xffffffffu || (fault&0xc00001feu))return -16;
    *out=p;return 0;
}

// Select one additional exact SID slot while holding the same configuration
// lease and keeping masters quiescent. The existing bank/context lease is
// separate; this routine has no write callback and changes no hardware.
struct smmu_stream_slot_plan {uint32_t slot,initial_smr,initial_s2cr;};
static inline int smmu_plan_stream_slot(const struct smmu_lease_io *io,uint32_t bytes,
    uint16_t sid,unsigned excluded_slot,struct smmu_stream_slot_plan *out)
{
    if(!io || !io->read32 || !out)return -22;
    uint32_t id=0,control=0,fault=0;
    if(bytes<0xc04)return -19;
    if(io->read32(io->context,0x20,&id) || io->read32(io->context,0,&control) ||
       io->read32(io->context,0x48,&fault))return -5;
    unsigned groups=id&255,width=(id>>9)&15;
    if(id==0xffffffffu || !(id&(1u<<27)) || !(id&(1u<<30)) || (id&256) ||
       !groups || groups>128 || !width || (sid&~((1u<<width)-1)) ||
       excluded_slot>=groups || 0xc00u+4*groups>bytes)return -19;
    if((control&0x40f)!=0x406 || fault)return -16;
    struct smmu_stream_slot_plan p={0xffffffffu,0,0};
    for(unsigned slot=0;slot<groups;++slot) {
        uint32_t smr=0,s2cr=0;
        if(io->read32(io->context,0x800+4*slot,&smr) ||
           io->read32(io->context,0xc00+4*slot,&s2cr))return -5;
        if(smr==0xffffffffu || s2cr==0xffffffffu)return -19;
        if(smr&0x80000000u) {
            if(!((smr^sid)&0x7fffu&~(smr>>16)))return -16;
        } else if(slot!=excluded_slot && ((s2cr>>16)&3)!=3 && p.slot==0xffffffffu) {
            p.slot=slot;p.initial_smr=smr;p.initial_s2cr=s2cr;
        }
    }
    if(p.slot==0xffffffffu)return -28;
    *out=p;return 0;
}
