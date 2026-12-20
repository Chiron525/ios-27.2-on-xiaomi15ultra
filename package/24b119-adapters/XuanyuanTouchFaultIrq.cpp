// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board policy from the complete live Android DT: apps SMMU global SPI65,
// bank5 SPI102. GIC architectural INTID = SPI + 32. No SMMU register writes.
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
extern "C" IOReturn armcpu_spi_attach(uint32_t,bool,void (*)(void *),void *,uint32_t *,uint64_t *);
extern "C" IOReturn armcpu_spi_share(uint32_t,void (*)(void *),void *);
extern "C" IOReturn armcpu_spi_mask_owned(uint32_t);
extern "C" IOReturn armcpu_spi_pend_owned(uint32_t);
extern "C" IOReturn armcpu_spi_unmask_owned(uint32_t);
extern "C" IOReturn armcpu_spi_clear_pending_owned(uint32_t);
extern "C" IOReturn armcpu_spi_state_owned(uint32_t,uint32_t *);
struct FaultProbe {
    IOMemoryDescriptor *descriptor;IOMemoryMap *map;
    uint32_t intid,offset;volatile uint32_t hits,global,context,syndrome,mask;
    volatile uint64_t address;
    volatile uint32_t phase, syndrome1, source;
};
// Exact fault bits from pinned arm-smmu.h and ArmSmmu4KProgram.c.
static constexpr uint32_t contextFaultMask=0xc00001feu;
static FaultProbe probes[2]={};
static unsigned routePhase;
static uint32_t load32(FaultProbe *p,unsigned offset){
    __asm__ volatile("dsb sy":::"memory");
    uint32_t value=*reinterpret_cast<volatile uint32_t *>(p->map->getVirtualAddress()+offset);
    __asm__ volatile("dsb sy":::"memory");return value;
}
static void faultInterrupt(void *cookie){
    auto *p=static_cast<FaultProbe *>(cookie);
    // Contain a level fault before reading. No log, allocation or fault clear.
    p->mask=armcpu_spi_mask_owned(p->intid);
    p->global=load32(p,0x48);p->context=load32(p,p->offset+0x58);
    p->syndrome=load32(p,p->offset+0x68);
    p->phase=__atomic_load_n(&routePhase,__ATOMIC_ACQUIRE);
    if(p->phase && (p->context&contextFaultMask)) {
        p->syndrome1=load32(p,p->offset+0x6c);
        // Live layout: 4 KiB global page, GR1 CBFRSYNRA(5) at 0x414.
        p->source=load32(p,0x1414);
    }
    __asm__ volatile("dsb sy":::"memory");
    p->address=*reinterpret_cast<volatile uint64_t *>(p->map->getVirtualAddress()+p->offset+0x60);
    __asm__ volatile("dsb sy":::"memory");
    __atomic_fetch_add(&p->hits,1u,__ATOMIC_RELEASE);
}
extern "C" void xuanyuan_touch_fault_irq_probe(unsigned bank,unsigned cbOffset){
    static bool attempted=false;
    if(attempted || bank!=5 || cbOffset!=0x80000)return;attempted=true;
    for(unsigned i=0;i<2;i++){
        auto *p=&probes[i];p->intid=i?134:97;p->offset=cbOffset+4096*bank;
        p->descriptor=IOMemoryDescriptor::withPhysicalAddress(0x15000000,0x100000,kIODirectionInOut);
        if(p->descriptor)p->map=p->descriptor->map(kIOMapInhibitCache);
        if(!p->map){kprintf("XGIRQ MAP failed index=%u\n",i);return;}
        if(load32(p,p->offset)&1 || load32(p,0x48) || (load32(p,p->offset+0x58)&contextFaultMask)){
            kprintf("XGIRQ PRECHECK refused index=%u bank=%u\n",i,bank);return;
        }
        uint32_t readback=0;uint64_t router=0;
        // The storage and PCIe domains share this global summary. Keep
        // the context interrupt exclusive and retain the delivery self-test.
        IOReturn attach=i ? armcpu_spi_attach(p->intid,false,faultInterrupt,p,&readback,&router) :
                            armcpu_spi_share(p->intid,faultInterrupt,p);
        kprintf("XGIRQ ATTACH index=%u intid=%u rc=%x readback=%x router=%llx\n",i,p->intid,attach,readback,router);
        // Mapping/context remain retained after any registration, including a
        // failed readback. The callback may already have been published.
        if(attach || (i && readback!=0xa003)){if(!attach)armcpu_spi_mask_owned(p->intid);return;}
        uint32_t before=__atomic_load_n(&p->hits,__ATOMIC_ACQUIRE);
        IOReturn pending=before?kIOReturnBusy:armcpu_spi_pend_owned(p->intid);
        for(unsigned retry=0;!pending && retry<100 && !__atomic_load_n(&p->hits,__ATOMIC_ACQUIRE);retry++)IOSleep(1);
        IOReturn mask=armcpu_spi_mask_owned(p->intid);
        uint32_t hits=__atomic_load_n(&p->hits,__ATOMIC_ACQUIRE);
        kprintf("XGIRQ DELIVERY index=%u pending=%x before=%u hits=%u mask=%x handler-mask=%x global=%x context=%x syndrome=%x address=%llx software-pend=1 no-fault-injected=1 retained=1\n",
            i,pending,before,hits,mask,p->mask,p->global,p->context,p->syndrome,p->address);
        if(pending || hits!=1 || mask || p->mask || p->global || (p->context&contextFaultMask))return;
        // The software pending bit of a level SPI is not a peripheral fault.
        // Clean that test-only state while masked and source status is zero.
        uint32_t state=~0u;IOReturn clear=armcpu_spi_clear_pending_owned(p->intid);
        IOReturn observed=armcpu_spi_state_owned(p->intid,&state);
        kprintf("XGIRQ SELFTEST_CLEAN index=%u clear=%x observe=%x state=%x enabled-pending-active=bits012\n",i,clear,observed,state);
        if(clear || observed || state)return;
        if(!i && armcpu_spi_unmask_owned(p->intid))return;
    }
}

extern "C" bool xuanyuan_touch_fault_irq_healthy(void){
    bool healthy=true;
    for(unsigned i=0;i<2;i++){
        auto *p=&probes[i];if(!p->map)return false;
        uint32_t hits=__atomic_load_n(&p->hits,__ATOMIC_ACQUIRE),global=load32(p,0x48),context=load32(p,p->offset+0x58),state=~0u;
        armcpu_spi_state_owned(p->intid,&state);
        kprintf("XGIRQ HEALTH index=%u hits=%u mask=%x global=%x context=%x gic-state=%x\n",i,hits,p->mask,global,context,state);
        if(hits!=1 || p->mask || global || (context&contextFaultMask) || (state&6) || (!i && !(state&1)))healthy=false;
    }
    return healthy;
}
extern "C" bool xuanyuan_touch_fault_irq_arm(void){
    if(!xuanyuan_touch_fault_irq_healthy())return false;
    for(unsigned i=1;i<2;i++){
        IOReturn result=armcpu_spi_unmask_owned(probes[i].intid);
        kprintf("XGIRQ ARM index=%u rc=%x\n",i,result);if(result)return false;
    }
    return xuanyuan_touch_fault_irq_healthy();
}
extern "C" void xuanyuan_touch_fault_irq_mask(void){
    for(unsigned i=1;i<2;i++)if(probes[i].map)armcpu_spi_mask_owned(probes[i].intid);
}

extern "C" void xuanyuan_touch_fault_irq_route_phase(unsigned phase)
{
    __atomic_store_n(&routePhase, phase, __ATOMIC_RELEASE);
}

extern "C" void xuanyuan_touch_fault_irq_route_report(void)
{
    for (const auto &p : probes) {
        unsigned hits = __atomic_load_n(&p.hits, __ATOMIC_ACQUIRE);
        if (hits <= 1) continue;
        bool sourceValid = p.phase && (p.context & contextFaultMask);
        kprintf("XGROUTE IRQ intid=%u hits=%u phase=%u mask=%x global=%x fsr=%x syn0=%x syn1=%x far=%llx frsynra=%x sid-valid=%u sid=%x\n",
            p.intid, hits, p.phase, p.mask, p.global, p.context, p.syndrome, p.syndrome1,
            p.address, p.source, sourceValid, sourceValid ? (p.source & 0xffffu) : 0);
    }
}

extern "C" unsigned xuanyuan_touch_fault_irq_hits(unsigned index)
{
    if (index > 1) return ~0u;
    return __atomic_load_n(&probes[index].hits, __ATOMIC_ACQUIRE);
}
