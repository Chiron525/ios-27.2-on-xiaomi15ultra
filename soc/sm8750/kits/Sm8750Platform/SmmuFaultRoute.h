// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fail-closed route transitions for an already planned exact SMMU stream.
// The caller owns the global SMMU configuration lease and every master using
// the stream. No fault clear, bypass, reset or masked match is supported.
#pragma once
#include <stdint.h>

#define SMMU_FAULT_ROUTE_S2CR (2u<<16)

struct smmu_fault_route_io {
    void *context;
    int (*read32)(void *,uint32_t,uint32_t *);
    int (*write32)(void *,uint32_t,uint32_t);
    int (*barrier)(void *);
};

static inline int smmu_fault_route_read(const struct smmu_fault_route_io *io,
    uint32_t at,uint32_t *out)
{
    if(!io || !io->read32 || !io->barrier || !out)return -22;
    if(io->barrier(io->context) || io->read32(io->context,at,out))return -5;
    return io->barrier(io->context)?-5:0;
}

static inline int smmu_fault_route_write(const struct smmu_fault_route_io *io,
    uint32_t at,uint32_t value)
{
    if(!io || !io->write32 || !io->barrier)return -22;
    if(io->barrier(io->context) || io->write32(io->context,at,value))return -5;
    return io->barrier(io->context)?-5:0;
}

static inline uint32_t smmu_fault_valid_smr(uint32_t id0,uint16_t sid)
{
    return ((id0>>8)&1)?sid:(0x80000000u|sid);
}

static inline uint32_t smmu_fault_valid_s2cr(uint32_t id0)
{
    return ((id0>>8)&1)?(1u<<10):0;
}

// Turn a verified invalid slot into an exact local fault before publishing it.
// The caller must have proved that the SID has no live or masked conflict and
// that no live route already references the selected context bank.
static inline int smmu_fault_stage_route(const struct smmu_fault_route_io *io,
    uint32_t id0,unsigned slot,uint16_t sid)
{
    if(!io || !(id0&(1u<<27)) || slot>=127 || (sid&~((1u<<((id0>>9)&15))-1)))
        return -22;
    uint32_t smr=0,s2cr=0;
    if(smmu_fault_route_read(io,0x800u+4u*slot,&smr) ||
       smmu_fault_route_read(io,0xc00u+4u*slot,&s2cr))return -5;
    if(smr&((id0>>8)&1?0u:(1u<<31)))return -16;
    if(((s2cr>>16)&3)==1)return -16;
    uint32_t fault=SMMU_FAULT_ROUTE_S2CR|smmu_fault_valid_s2cr(id0);
    if(s2cr!=fault){
        if(smmu_fault_route_write(io,0xc00u+4u*slot,fault) ||
           smmu_fault_route_read(io,0xc00u+4u*slot,&s2cr) || s2cr!=fault)return -5;
    }
    return 0;
}

// After a real, captured fault, preserve the exact SID match but change its
// route to FAULT. The global fault status may remain latched; it is not cleared.
static inline int smmu_fault_quarantine_route(const struct smmu_fault_route_io *io,
    uint32_t id0,unsigned slot,uint16_t sid,unsigned bank,uint32_t observed_global)
{
    if(!io || !observed_global || !(id0&(1u<<27)) || slot>=127 || bank>255 ||
       (sid&~((1u<<((id0>>9)&15))-1)))return -22;
    uint32_t global=0,smr=0,s2cr=0;
    if(smmu_fault_route_read(io,0x48,&global) || global!=observed_global ||
       smmu_fault_route_read(io,0x800u+4u*slot,&smr) ||
       smmu_fault_route_read(io,0xc00u+4u*slot,&s2cr))return -5;
    uint32_t match=smmu_fault_valid_smr(id0,sid);
    uint32_t attached=bank|smmu_fault_valid_s2cr(id0);
    if(smr!=match || s2cr!=attached)return -16;
    uint32_t fault=SMMU_FAULT_ROUTE_S2CR|smmu_fault_valid_s2cr(id0);
    if(smmu_fault_route_write(io,0xc00u+4u*slot,fault) ||
       smmu_fault_route_read(io,0xc00u+4u*slot,&s2cr) || s2cr!=fault ||
       smmu_fault_route_write(io,0x800u+4u*slot,match) ||
       smmu_fault_route_read(io,0x800u+4u*slot,&smr) || smr!=match ||
       smmu_fault_route_write(io,0xc00u+4u*slot,fault) ||
       smmu_fault_route_read(io,0xc00u+4u*slot,&s2cr) || s2cr!=fault)return -5;
    return 0;
}
