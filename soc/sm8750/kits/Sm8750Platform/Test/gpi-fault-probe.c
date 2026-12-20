// SPDX-License-Identifier: BSD-2-Clause-Patent
// Software register peer for GPI/route planning only. This is not hardware
// ownership, DMA completion or SMMU fault evidence.
#include "../GpiFaultProbe.h"
#include "../SmmuFaultRoute.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct fixture {
    uint32_t mem[4096];
    unsigned calls,fail_call,writes;
};

static int event(struct fixture *f)
{
    return ++f->calls==f->fail_call;
}

static int read32(void *cookie,uint32_t at,uint32_t *out)
{
    struct fixture *f=cookie;
    assert(!(at&3) && at<sizeof(f->mem));
    if(event(f))return 1;
    *out=f->mem[at/4];
    return 0;
}

static int write32(void *cookie,uint32_t at,uint32_t value)
{
    struct fixture *f=cookie;
    assert(!(at&3) && at<sizeof(f->mem));
    if(event(f))return 1;
    f->writes++;
    f->mem[at/4]=value;
    return 0;
}

static int barrier(void *cookie)
{
    return event(cookie);
}

static void plan_tests(void)
{
    struct gpi_fault_plan p={0};
    assert(!gpi_fault_plan_build(1,0x10003000,0x10000000,0x10001000,
        0x10002000,0x10005000,GPI_FAULT_WINDOW_BYTES,&p));
    assert(p.instance==1 && p.ch0_ctx==0x14000 && p.ch1_ctx==0x14080);
    assert(p.ev_ctx==0x15000 && p.ch0_db==0x16000 && p.ch1_db==0x16008);
    assert(p.ev_db==0x16100 && p.ch_cmd==0x17008 && p.ev_cmd==0x17010);
    assert(p.type_irq==0x17080 && p.error_log==0x17200 && p.error_clear==0x17210);
    assert(p.ch0_config==((16u<<24)|(1u<<3)|2u));
    assert(p.ch1_config==((16u<<24)|2u));
    assert(p.ev_config==((16u<<24)|(1u<<16)|2u));
    assert(gpi_fault_cmd(1,1)==0x01000001u);
    struct gpi_fault_tre tre={0};
    assert(!gpi_fault_spi_config0(&tre,8,0,0,3,0x2a));
    assert(tre.word[0]==0x03000004u && tre.word[2]==0x0003002au &&
        tre.word[3]==0x00220001u);
    assert(!gpi_fault_spi_go(&tre,1,0,0,0));
    assert(tre.word[0]==1 && tre.word[3]==0x00200001u);
    assert(gpi_fault_spi_go(&tre,2,0,16,0)==0);
    assert(tre.word[3]==0x00200900u);

    assert(gpi_fault_plan_build(0,0x10003000,0x10000000,0x10001000,
        0x10002000,0x10005000,GPI_FAULT_WINDOW_BYTES,&p)==-22);
    assert(gpi_fault_plan_build(1,0x10003001,0x10000000,0x10001000,
        0x10002000,0x10005000,GPI_FAULT_WINDOW_BYTES,&p)==-22);
    assert(gpi_fault_plan_build(1,0x10003000,0x10000000,0x10001000,
        0x10002000,0x10004010,GPI_FAULT_WINDOW_BYTES,&p)==-22);
    assert(gpi_fault_plan_build(1,0x10003000,0x10003000,0x10001000,
        0x10002000,0x10005000,GPI_FAULT_WINDOW_BYTES,&p)==-22);
    assert(gpi_fault_plan_build(1,0x10003000,0x10000000,0x10001000,
        0x10002000,0x10005000,0x40000,&p)==-22);
    printf("PASS: GPI instance-1 register plan, overlap/alignment/window refusals\n");
}

static void route_tests(void)
{
    struct fixture f={0};
    struct smmu_fault_route_io io={&f,read32,write32,barrier};
    const uint32_t id0=0x4c017e7fu;
    const unsigned slot=5;
    const uint16_t sid=0xb6;
    f.mem[(0x800+4*slot)/4]=0;
    f.mem[(0xc00+4*slot)/4]=0x0300006e;
    assert(!smmu_fault_stage_route(&io,id0,slot,sid));
    assert(f.mem[(0xc00+4*slot)/4]==SMMU_FAULT_ROUTE_S2CR);
    assert(f.writes==1);

    f.mem[(0x800+4*slot)/4]=smmu_fault_valid_smr(id0,sid);
    f.mem[(0xc00+4*slot)/4]=5;
    f.mem[0x48/4]=0x40;
    assert(!smmu_fault_quarantine_route(&io,id0,slot,sid,5,0x40));
    assert(f.mem[(0x800+4*slot)/4]==smmu_fault_valid_smr(id0,sid));
    assert(f.mem[(0xc00+4*slot)/4]==SMMU_FAULT_ROUTE_S2CR);

    unsigned baseline=f.writes;
    f.mem[0x48/4]=0x80;
    assert(smmu_fault_quarantine_route(&io,id0,slot,sid,5,0x40)==-5);
    assert(f.writes==baseline);
    f.mem[0x48/4]=0x40;
    f.mem[(0xc00+4*slot)/4]=SMMU_FAULT_ROUTE_S2CR;
    assert(smmu_fault_quarantine_route(&io,id0,slot,sid,5,0x40)==-16);
    assert(f.writes==baseline);

    unsigned failures=0;
    for(unsigned at=1;;at++) {
        f.mem[(0x800+4*slot)/4]=0;
        f.mem[(0xc00+4*slot)/4]=0x0300006e;
        f.calls=0;
        f.fail_call=at;
        int rc=smmu_fault_stage_route(&io,id0,slot,sid);
        if(!rc)break;
        assert(rc==-5);
        failures++;
    }
    f.calls=0;
    for(unsigned at=1;;at++) {
        f.mem[(0x800+4*slot)/4]=smmu_fault_valid_smr(id0,sid);
        f.mem[(0xc00+4*slot)/4]=5;
        f.mem[0x48/4]=0x40;
        f.calls=0;
        f.fail_call=at;
        int rc=smmu_fault_quarantine_route(&io,id0,slot,sid,5,0x40);
        if(!rc)break;
        assert(rc==-5);
        failures++;
    }
    f.fail_call=0;
    assert(smmu_fault_quarantine_route(&io,id0,slot,sid,5,0)==-22);
    printf("PASS: exact SID route staging and post-fault quarantine, %u injected I/O failures\n",
        failures);
}

int main(void)
{
    plan_tests();
    route_tests();
    return 0;
}
