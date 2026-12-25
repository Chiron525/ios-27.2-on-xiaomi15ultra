// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 15 Ultra (xuanyuan) Synaptics S3910 SPI/GPI touchscreen driver ported for iPadOS 27.0.1 (24A446).
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/processor_info.h>
#include <Sm8750Platform/SpiInspect.h>
#include <Sm8750Platform/SpiClockVote.h>
#include <Sm8750Platform/GpiInspect.h>
#include <Sm8750Platform/SmmuInventory.h>
#include <Sm8750Platform/Rpmh.h>
#include <Sm8750Platform/GpiSpiSequence.h>
#include "TouchCommV1.h"
#include "TouchHidEdge.h"

extern "C" volatile uint32_t xuanyuan_touch_diag[12];
volatile uint32_t xuanyuan_touch_diag[12];
extern "C" bool xuanyuan_touch_hid_ready(void);
extern "C" bool xuanyuan_touch_hid_submit(const struct touch_v1_frame *frame);
extern "C" void xuanyuan_touch_dma_prepare(uint32_t,uint32_t,unsigned,void *);
extern "C" void xuanyuan_touch_fault_irq_probe(unsigned,unsigned);
extern "C" unsigned xuanyuan_touch_fault_irq_hits(unsigned);
struct TouchInspectionMaps {IOMemoryDescriptor *descriptor[4];IOMemoryMap *map[4];bool qupAttached;unsigned qupSlot;bool compactTrace;bool quietSequence;bool desktopActive;};
static int observerRead(void *arg,unsigned space,uint32_t offset,uint32_t *value){
    auto *ctx=static_cast<TouchInspectionMaps *>(arg);
    const uint32_t limits[4]={0x53000,0x1000,0x60000,0x100000};
    if(space>3 || (offset&3) || offset>=limits[space])return -1;
    if(!ctx->map[space]){
        const uint64_t bases[4]={0x100000,0xa80000,0xa00000,0x15000000};
        const uint64_t base=bases[space],length=limits[space];
        kprintf("XTOUCH MAP space=%u physical=%llx length=%llx register-window=1\n",space,base,length);
        ctx->descriptor[space]=IOMemoryDescriptor::withPhysicalAddress(base,length,kIODirectionInOut);
        if(!ctx->descriptor[space])return -1;
        ctx->map[space]=ctx->descriptor[space]->map(kIOMapInhibitCache);
        if(!ctx->map[space])return -1;
    }
    if (!ctx->compactTrace) kprintf("XTOUCH READ space=%u offset=%x\n",space,offset);
    auto pointer=reinterpret_cast<volatile const uint32_t *>(ctx->map[space]->getVirtualAddress()+offset);
    __asm__ volatile("dsb sy":::"memory");*value=*pointer;__asm__ volatile("dsb sy":::"memory");
    return 0;
}
static uint32_t gccRead(void *arg,uint32_t offset){uint32_t value=0xffffffffu;if(observerRead(arg,0,offset,&value))return 0xffffffffu;return value;}
static void gccVoteWrite(void *arg,uint32_t offset,uint32_t value){
    auto *ctx=static_cast<TouchInspectionMaps *>(arg);
    if(offset!=SM8750_GCC_VOTE || !ctx->map[0])panic("XTOUCH invalid vote write");
    auto *pointer=reinterpret_cast<volatile uint32_t *>(ctx->map[0]->getVirtualAddress()+offset);
    kprintf("XTOUCH WRITE vote-offset=%x value=%x\n",offset,value);
    __asm__ volatile("dsb sy":::"memory");*pointer=value;__asm__ volatile("dsb sy":::"memory");
}
static void gccDelay(void *,unsigned us){IODelay(us);}
static int gpiRead(void *arg,uint32_t offset,uint32_t *value){return observerRead(arg,2,offset,value);}


// GPI instance 1 uses live DT <0 280 4>, architectural INTID 312.
// This check drives only the GIC software-pending bit, not a GPI source.
extern "C" IOReturn armcpu_spi_unclaimed_state(uint32_t, uint32_t *);
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask_owned(uint32_t);
extern "C" IOReturn armcpu_spi_pend_owned(uint32_t);
extern "C" IOReturn armcpu_spi_clear_pending_owned(uint32_t);
extern "C" IOReturn armcpu_spi_state_owned(uint32_t, uint32_t *);

static constexpr uint32_t gpiIntid = 312;
static unsigned gpiIrqHits;
static IOReturn gpiIrqMask;

static void gpiDeliveryCallback(void *)
{
    gpiIrqMask = armcpu_spi_mask_owned(gpiIntid);
    __atomic_fetch_add(&gpiIrqHits, 1u, __ATOMIC_RELEASE);
}

static bool gpiSourcesIdle(TouchInspectionMaps *maps, const char *phase, uint32_t &errorLog)
{
    // Instance 1 offsets are vendor logical offsets minus the live EE offset.
    const uint32_t statusOffsets[] = {
        0x17080, 0x17090, 0x17094, 0x170b0, 0x17100, 0x17118
    };
    bool idle = true;
    for (uint32_t at : statusOffsets) {
        uint32_t value = ~0u;
        int rc = observerRead(maps, 2, at, &value);
        if (!maps->compactTrace) kprintf("XGPIIRQ READ phase=%s offset=%x rc=%d value=%x\n", phase, at, rc, value);
        if (rc) return false;
        if (value) idle = false;
    }
    errorLog = ~0u;
    int rc = observerRead(maps, 2, 0x17200, &errorLog);
    if (!maps->compactTrace) kprintf("XGPIIRQ READ phase=%s offset=17200 rc=%d value=%x\n", phase, rc, errorLog);
    // The log word is distinct from the active error IRQ status. Preserve it.
    return idle && !rc && errorLog != ~0u;
}

extern "C" void xuanyuan_touch_fault_irq_route_phase(unsigned);
static bool gpiEventControlProbe(TouchInspectionMaps *, uint32_t, bool, unsigned routeSlot = ~0u, unsigned mode = 0, const void *creditPage = nullptr);
static bool gpiDeliveryProbe(TouchInspectionMaps *maps, unsigned mode)
{
    gpi_inspect_io io = {maps, gpiRead};
    gpi_instance_snapshot rings = {};
    int inspected = gpi_inspect_instance(&io, 1, 0x10000, 0x60000, &rings);
    if (inspected) {
        kprintf("XGPIIRQ REFUSE ring-read rc=%d\n", inspected);
        return false;
    }
    for (unsigned i = 0; i < 3; ++i) {
        if (rings.config[i] || rings.length[i] || rings.base[i][0] || rings.base[i][1]) {
            kprintf("XGPIIRQ REFUSE ring-not-idle kind=%u\n", i);
            return false;
        }
    }

    uint32_t beforeError = 0;
    bool idle = gpiSourcesIdle(maps, "before", beforeError);
    uint32_t state = ~0u;
    IOReturn available = armcpu_spi_unclaimed_state(gpiIntid, &state);
    kprintf("XGPIIRQ PREFLIGHT intid=%u idle=%u gic=%x state=%x mode=%u\n",
        gpiIntid, idle, available, state, mode);
    if (!idle || available || state || mode == 7) return false;

    uint32_t config = 0;
    uint64_t router = 0;
    IOReturn attach = armcpu_spi_attach(gpiIntid, false, gpiDeliveryCallback, nullptr,
        &config, &router);
    kprintf("XGPIIRQ ATTACH rc=%x config=%x router=%llx\n", attach, config, router);
    if (attach) return false;

    // Do not classify an already delivered peripheral interrupt as software.
    unsigned before = __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE);
    state = ~0u;
    IOReturn checked = armcpu_spi_state_owned(gpiIntid, &state);
    IOReturn pending = kIOReturnBusy;
    if (config == 0xa003 && !before && !checked && state == 1) {
        pending = armcpu_spi_pend_owned(gpiIntid);
        for (unsigned attempt = 0; !pending && attempt < 100; ++attempt) {
            if (__atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE)) break;
            IOSleep(1);
        }
    }
    IOReturn masked = armcpu_spi_mask_owned(gpiIntid);
    uint32_t afterError = 0;
    bool afterIdle = gpiSourcesIdle(maps, "after", afterError) && afterError == beforeError;
    IOReturn cleared = kIOReturnBusy;
    if (!pending && !masked && afterIdle)
        cleared = armcpu_spi_clear_pending_owned(gpiIntid);
    state = ~0u;
    checked = armcpu_spi_state_owned(gpiIntid, &state);
    unsigned hits = __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE);
    bool passed = !pending && hits == 1 && !gpiIrqMask && !masked && afterIdle &&
        !cleared && !checked && !state;
    kprintf("XGPU XGPIIRQ DELIVERY passed=%u hits=%u pending=%x mask=%x callback-mask=%x idle=%u clear=%x check=%x state=%x software=1 gpi-writes=0\n",
        passed, hits, pending, masked, hits ? gpiIrqMask : kIOReturnNotReady,
        afterIdle, cleared, checked, state);
    if (passed && mode >= 9) gpiEventControlProbe(maps, beforeError, mode == 10);
    return passed;
}



// Exercise one event-context command at a time. The ring stays unprogrammed
// and the SMMU keeps its existing fail-closed policy for the GPI stream.
extern "C" IOReturn armcpu_spi_unmask_owned(uint32_t);

static bool gpiStreamStillUnmatched(TouchInspectionMaps *maps)
{
    uint32_t id = 0, control = 0, fault = 0;
    if (observerRead(maps, 3, 0x20, &id) || observerRead(maps, 3, 0, &control) ||
        observerRead(maps, 3, 0x48, &fault)) return false;
    if (id == ~0u || !(id & (1u << 27)) || (id & (1u << 8)) ||
        (control & 0x40fu) != 0x406u || fault) return false;
    unsigned slots = id & 0xffu;
    if (!slots || slots > 128) return false;
    for (unsigned slot = 0; slot < slots; ++slot) {
        uint32_t smr = 0;
        if (observerRead(maps, 3, 0x800 + slot * 4, &smr) || smr == ~0u) return false;
        if ((smr & 0x80000000u) && !((smr ^ 0xb6u) & 0x7fffu & ~(smr >> 16))) return false;
    }
    return true;
}

static bool gpiQupRouteAttached(TouchInspectionMaps *maps)
{
    if (!maps->qupAttached) return true;
    uint32_t smr = ~0u, s2cr = ~0u;
    return maps->qupSlot < 127 && !observerRead(maps, 3, 0x800 + 4 * maps->qupSlot, &smr) &&
        !observerRead(maps, 3, 0xc00 + 4 * maps->qupSlot, &s2cr) && smr == 0x800000a3u && s2cr == 5;
}

static bool gpiRouteAttached(TouchInspectionMaps *maps, unsigned slot)
{
    uint32_t smr = ~0u, route = ~0u, control = ~0u, global = ~0u, fsr = ~0u;
    return slot < 127 && gpiQupRouteAttached(maps) &&
        !observerRead(maps, 3, 0x800 + 4 * slot, &smr) && smr == 0x800000b6u &&
        !observerRead(maps, 3, 0xc00 + 4 * slot, &route) && route == 5 &&
        !observerRead(maps, 3, 0, &control) && (control & 0x40f) == 0x406 &&
        !observerRead(maps, 3, 0x48, &global) && !global &&
        !observerRead(maps, 3, 0x85058, &fsr) && !(fsr & 0xc00001feu);
}

// EV0 owns one audited read/write page at 0x10002000 in the route test.
static constexpr uint32_t gpiEventBase = 0x10002000;
static constexpr uint32_t gpiEventLength = 0x800;
static constexpr uint32_t gpiEventConfig = 0x10010002;
static constexpr uint32_t gpiEventCredit = gpiEventBase + gpiEventLength - 16;

static bool gpiRegisterWrite(TouchInspectionMaps *maps, uint32_t at, uint32_t value)
{
    if (!maps->map[2]) return false;
    if (!maps->quietSequence) kprintf("XGPICTL WRITE offset=%x value=%x\n", at, value);
    auto *ptr = reinterpret_cast<volatile uint32_t *>(maps->map[2]->getVirtualAddress() + at);
    __asm__ volatile("dsb sy" ::: "memory");
    *ptr = value;
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}

static bool gpiEvWrite(TouchInspectionMaps *maps, uint32_t at, uint32_t value)
{
    switch (at) {
        case 0x15000: // EV0 config: 16-byte elements, IRQ, GPI event type
            if (value != gpiEventConfig) return false;
            break;
        case 0x15004: // EV0 ring length
            if (value != gpiEventLength) return false;
            break;
        case 0x15008: // EV0 ring base LSB
            if (value != gpiEventBase) return false;
            break;
        case 0x1500c: // EV0 ring base MSB
            if (value) return false;
            break;
        case 0x15020: // EV0 moderation
        case 0x15028: // MSI address low/high
        case 0x1502c:
        case 0x15030: // RP-update address low/high
        case 0x15034:
            if (value) return false;
            break;
        case 0x16000: // Negative TX0 ring-fetch test, one unmapped IOVA
            if (value != 0x10005010u && value != 0x10000010u && value != 0x10000020u && value != 0x10000030u) return false;
            break;
        case 0x16008: // One four-byte read on RX1
            if (value != 0x10001010u) return false;
            break;
        case 0x16104: // EV0 doorbell high, used only after geometry proof
            if (value) return false;
            break;
        case 0x16100: // EV0 initial credit, one vendor-style WP write
            if (value != gpiEventCredit) return false;
            break;
        case 0x17180: // INTSET
            if (value > 1) return false;
            break;
        case 0x17088: // TYPE_IRQ_MSK, one control type or the original profile
            if (value != 0 && value != 1 && value != 2 && value != 8 && value != 0x7f) return false;
            break;
        case 0x1709c: // SRC_EV_CH_IRQ_MSK, event 0 only
            if (value > 1) return false;
            break;
        case 0x170b8: // Event ring interrupt mask
        case 0x170c0: // Exact W1C for event ring 0
            if (value != 1) return false;
            break;
        case 0x17098: // SRC_CH_IRQ_MSK, both supported channels
            if (value > 3) return false;
            break;
        case 0x170a0: // SRC_CH_IRQ_CLR, exact channel W1C
            if (value != 1 && value != 2) return false;
            break;
        case 0x17008: // CH_CMD, TX0/RX1 ALLOCATE/DEALLOCATE or staged START
            if (value > 1 && value != 0x01000000u && value != 0x01000001u && value != 0x0a000000u && value != 0x0a000001u) return false;
            break;
        case 0x170a4: // SRC_EV_CH_IRQ_CLR, exact W1C
            if (value != 1) return false;
            break;
        case 0x17010: // EV_CMD, event 0 ALLOCATE/DEALLOCATE
            if (value != 0 && value != 0x0a000000u) return false;
            break;
        default:
            return false;
    }
    return gpiRegisterWrite(maps, at, value);
}

static bool gpiEvSet(TouchInspectionMaps *maps, uint32_t at, uint32_t value)
{
    uint32_t actual = ~0u;
    return gpiEvWrite(maps, at, value) && !observerRead(maps, 2, at, &actual) && actual == value;
}

struct GpiControlTarget {
    const char *name;
    uint32_t id, context, command, type, source, clear, bit;
};

static constexpr GpiControlTarget gpiEvent = {"ev0", 0, 0x15000, 0x17010, 2, 0x17094, 0x170a4, 1};
static constexpr GpiControlTarget gpiTx = {"tx0", 0, 0x14000, 0x17008, 1, 0x17090, 0x170a0, 1};
static constexpr GpiControlTarget gpiRx = {"rx1", 1, 0x14080, 0x17008, 1, 0x17090, 0x170a0, 2};

enum class GpiControlOp : uint32_t { Allocate = 0, Start = 1, Deallocate = 10 };

static bool gpiControlCommand(TouchInspectionMaps *maps, const GpiControlTarget &target,
    GpiControlOp command, uint32_t originalError, unsigned routeSlot = ~0u)
{
    const bool allocate = command == GpiControlOp::Allocate;
    const bool start = command == GpiControlOp::Start;
    if (start && ((&target != &gpiTx && &target != &gpiRx) || routeSlot == ~0u)) return false;
    uint32_t initialError = ~0u;
    if (routeSlot != ~0u && !gpiRouteAttached(maps, routeSlot)) return false;
    if (!gpiSourcesIdle(maps, "before-command", initialError) || initialError != originalError)
        return false;
    unsigned before = __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE);
    uint32_t gic = ~0u;
    if (armcpu_spi_state_owned(gpiIntid, &gic) || gic ||
        armcpu_spi_unmask_owned(gpiIntid)) return false;
    bool ready = !armcpu_spi_state_owned(gpiIntid, &gic) && gic == 1 &&
        __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE) == before;
    uint32_t opcode = static_cast<uint32_t>(command) << 24;
    bool issued = ready && gpiEvWrite(maps, target.command, opcode | target.id);
    for (unsigned attempt = 0; issued && attempt < 100; ++attempt) {
        if (__atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE) != before) break;
        IOSleep(1);
    }
    IOReturn masked = armcpu_spi_mask_owned(gpiIntid);
    unsigned hits = __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE) - before;
    uint32_t type = ~0u, ch = ~0u, ev = ~0u, ieob = ~0u, global = ~0u, general = ~0u;
    uint32_t config = ~0u, error = ~0u, smmu = ~0u;
    bool read = !observerRead(maps, 2, 0x17080, &type) &&
        !observerRead(maps, 2, 0x17090, &ch) && !observerRead(maps, 2, 0x17094, &ev) &&
        !observerRead(maps, 2, 0x170b0, &ieob) && !observerRead(maps, 2, 0x17100, &global) &&
        !observerRead(maps, 2, 0x17118, &general) && !observerRead(maps, 2, target.context, &config) &&
        !observerRead(maps, 2, 0x17200, &error) && !observerRead(maps, 3, 0x48, &smmu);
    unsigned state = (config >> 20) & 15u;
    bool source = target.source == 0x17094 ? (!ch && ev == target.bit) : (!ev && ch == target.bit);
    bool ack = issued && !masked && hits == 1 && !gpiIrqMask && read &&
        type == target.type && source && !ieob && !global && !general && !smmu &&
        error == originalError && (start ? state == 2 : (allocate ? state == 1 : state <= 1));
    if (start) {
        kprintf("XGPICH START_ACK target=%s issued=%u ack=%u hits=%u type=%x ch=%x ev=%x ieob=%x global=%x general=%x config=%x state=%u error=%x smmu=%x\n",
            target.name, issued, ack, hits, type, ch, ev, ieob, global, general, config, state, error, smmu);
    } else {
        kprintf("XGPICTL ACK target=%s allocate=%u issued=%u ack=%u hits=%u type=%x ch=%x ev=%x ieob=%x global=%x general=%x config=%x state=%u error=%x smmu=%x\n",
            target.name, allocate, issued, ack, hits, type, ch, ev, ieob, global, general, config, state, error, smmu);
    }
    if (!ack || (routeSlot != ~0u && !gpiRouteAttached(maps, routeSlot)) ||
        !gpiEvWrite(maps, target.clear, target.bit)) return false;
    uint32_t newError = ~0u;
    bool quiet = gpiSourcesIdle(maps, "command-ack", newError);
    gic = ~0u;
    bool settled = quiet && newError == originalError &&
        !armcpu_spi_state_owned(gpiIntid, &gic) && !gic;
    if (start) kprintf("XGPICH START_SETTLED target=%s ok=%u gic=%x\n", target.name, settled, gic);
    else kprintf("XGPICTL SETTLED target=%s allocate=%u ok=%u gic=%x\n",
        target.name, allocate, settled, gic);
    // A stale ALLOCATED state may still acknowledge DEALLOCATE, but does
    // not qualify the following channel command in this no-ring test.
    return settled && (allocate || start || state == 0) &&
        (routeSlot == ~0u || gpiRouteAttached(maps, routeSlot));
}

struct GpiEventContext {
    uint32_t words[8];
};

static bool gpiReadEventContext(TouchInspectionMaps *maps, GpiEventContext &out, uint32_t context = 0x15000)
{
    for (unsigned i = 0; i < 8; ++i) {
        if (observerRead(maps, 2, context + 4 * i, &out.words[i]) || out.words[i] == ~0u)
            return false;
    }
    return true;
}

static void gpiLogEventContext(const char *phase, const GpiEventContext &ctx, bool readable)
{
    const auto *w = ctx.words;
    kprintf("XGPIEVBASE CONTEXT phase=%s read=%u config=%x length=%x base=%x:%x rp=%x:%x wp=%x:%x\n",
        phase, readable, w[0], w[1], w[3], w[2], w[5], w[4], w[7], w[6]);
}

static bool gpiSameEventContext(const GpiEventContext &a, const GpiEventContext &b)
{
    for (unsigned i = 0; i < 8; ++i)
        if (a.words[i] != b.words[i]) return false;
    return true;
}

static bool gpiRingSourcesQuiet(TouchInspectionMaps *maps, unsigned slot, uint32_t error, const char *phase)
{
    uint32_t observedError = ~0u, gic = ~0u;
    return gpiRouteAttached(maps, slot) && !armcpu_spi_state_owned(gpiIntid, &gic) && !gic &&
        gpiSourcesIdle(maps, phase, observedError) && observedError == error;
}

static bool gpiEventPublishBase(TouchInspectionMaps *maps, unsigned slot, uint32_t error)
{
    GpiEventContext initial = {}, repeated = {};
    bool read = gpiReadEventContext(maps, initial);
    gpiLogEventContext("allocated", initial, read);
    IOSleep(1);
    bool reread = gpiReadEventContext(maps, repeated);
    gpiLogEventContext("allocated-recheck", repeated, reread);
    // EV ALLOC sets state and can expose stale ring words. Qualify an
    // inactive instance before replacing geometry in downstream order.
    uint32_t tx = ~0u, rx = ~0u;
    bool ready = read && reread && gpiSameEventContext(initial, repeated) &&
        initial.words[0] == 0x10100010u && initial.words[1] <= 0xffffu &&
        !observerRead(maps, 2, 0x14000, &tx) && !tx &&
        !observerRead(maps, 2, 0x14080, &rx) && !rx &&
        gpiRingSourcesQuiet(maps, slot, error, "ring-preflight");
    kprintf("XGPIEVBASE PREFLIGHT ready=%u tx=%x rx=%x credit=0 channel-start=0\n", ready, tx, rx);
    if (!ready) return false;

    struct Register { uint32_t offset, value, mask; };
    const Register registers[] = {
        {0x15000, gpiEventConfig, 0xff01000fu},
        {0x15004, gpiEventLength, ~0u},
        {0x15008, gpiEventBase, ~0u},
        {0x1500c, 0, ~0u},
    };
    for (unsigned i = 0; i < sizeof(registers) / sizeof(registers[0]); ++i) {
        const auto &reg = registers[i];
        xuanyuan_touch_fault_irq_route_phase(9 + i);
        uint32_t readback = ~0u;
        bool written = gpiRingSourcesQuiet(maps, slot, error, "before-ring-register") &&
            gpiEvWrite(maps, reg.offset, reg.value);
        bool verified = written && !observerRead(maps, 2, reg.offset, &readback) &&
            (readback & reg.mask) == reg.value &&
            (i != 0 || ((readback & 0x00fffff0u) == 0x00110010u)) &&
            gpiRingSourcesQuiet(maps, slot, error, "after-ring-register");
        kprintf("XGPIEVBASE STEP phase=%u offset=%x requested=%x actual=%x written=%u verified=%u\n",
            9 + i, reg.offset, reg.value, readback, written, verified);
        if (!verified) return false;
    }

    xuanyuan_touch_fault_irq_route_phase(13);
    GpiEventContext published = {}, final = {};
    bool sawPublished = gpiReadEventContext(maps, published);
    gpiLogEventContext("published", published, sawPublished);
    IOSleep(100);
    bool sawFinal = gpiReadEventContext(maps, final);
    gpiLogEventContext("dwell", final, sawFinal);
    bool settled = sawPublished && sawFinal && gpiSameEventContext(published, final) &&
        final.words[0] == 0x10110012u && final.words[1] == gpiEventLength &&
        final.words[2] == gpiEventBase && !final.words[3] &&
        gpiRingSourcesQuiet(maps, slot, error, "ring-dwell");
    // Pointer registers may remain stale until credit; they are not used to
    // authorize DMA. Log whether they have initialized to the new base.
    bool atBase = !final.words[5] && !final.words[7] &&
        final.words[4] == gpiEventBase && final.words[6] == gpiEventBase;
    kprintf("XGPIEVBASE RESULT config-and-base=1 quiet=%u pointers-at-base=%u credit=0 channel-start=0\n",
        settled, atBase);
    return settled;
}

static bool gpiEventPageZero(const void *page, const char *phase, unsigned ringBytes = gpiEventLength)
{
    auto address = reinterpret_cast<uintptr_t>(page);
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    unsigned line = 4u << ((ctr >> 16) & 15);
    if (!address || (address & 4095) || line < 16 || line > 4096) return false;

    // The owned arena was zeroed and cleaned before route publication.
    // Invalidate only so the CPU can observe any nonzero device writes.
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned offset = 0; offset < 4096; offset += line) {
        uintptr_t cacheLine = address + offset;
        __asm__ volatile("dc ivac, %0" :: "r"(cacheLine) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
    auto *words = reinterpret_cast<const volatile uint64_t *>(page);
    unsigned ring = 0, guard = 0;
    for (unsigned i = 0; i < 4096 / sizeof(uint64_t); ++i) {
        if (words[i]) {
            if (i < ringBytes / sizeof(uint64_t)) ++ring;
            else ++guard;
        }
    }
    kprintf("XGPICREDIT PAGE phase=%s ring-nonzero=%u guard-nonzero=%u\n", phase, ring, guard);
    return !ring && !guard;
}

static bool gpiEventIssueCredit(TouchInspectionMaps *maps, unsigned slot, uint32_t error, const void *page)
{
    GpiEventContext before = {}, after = {};
    bool read = gpiReadEventContext(maps, before);
    gpiLogEventContext("before-credit", before, read);
    const auto *w = before.words;
    bool ready = read && w[0] == 0x10110012u && w[1] == gpiEventLength && w[2] == gpiEventBase &&
        !w[3] && w[4] == gpiEventBase && !w[5] && w[6] == gpiEventBase && !w[7] &&
        gpiRingSourcesQuiet(maps, slot, error, "before-credit") && gpiEventPageZero(page, "before");
    kprintf("XGPICREDIT PREFLIGHT ready=%u credit=%x\n", ready, gpiEventCredit);
    if (!ready) return false;

    xuanyuan_touch_fault_irq_route_phase(14);
    bool high = gpiEvWrite(maps, 0x16104, 0) &&
        gpiRingSourcesQuiet(maps, slot, error, "after-credit-high");
    if (!high) return false;
    const uint32_t auxiliary[] = {0x15020, 0x15028, 0x1502c, 0x15030, 0x15034};
    for (unsigned i = 0; i < sizeof(auxiliary) / sizeof(auxiliary[0]); ++i) {
        xuanyuan_touch_fault_irq_route_phase(50 + i);
        bool clear = gpiRingSourcesQuiet(maps, slot, error, "before-event-aux") &&
            gpiEvSet(maps, auxiliary[i], 0) &&
            gpiRingSourcesQuiet(maps, slot, error, "after-event-aux");
        kprintf("XGPICREDIT AUX offset=%x verified=%u\n", auxiliary[i], clear);
        if (!clear) return false;
    }
    xuanyuan_touch_fault_irq_route_phase(15);
    bool issued = gpiEvWrite(maps, 0x16100, gpiEventCredit);
    if (!issued) return false;
    xuanyuan_touch_fault_irq_route_phase(16);
    IOSleep(100);
    bool afterRead = gpiReadEventContext(maps, after);
    gpiLogEventContext("after-credit", after, afterRead);
    const auto *a = after.words;
    bool rpBase = a[4] == gpiEventBase && !a[5];
    bool wpCredit = a[6] == gpiEventCredit && !a[7];
    bool pageZero = gpiEventPageZero(page, "after");
    bool quiet = afterRead && a[0] == w[0] && a[1] == w[1] && a[2] == w[2] && !a[3] &&
        rpBase && !a[7] && (a[6] == gpiEventBase || wpCredit) &&
        pageZero && gpiRingSourcesQuiet(maps, slot, error, "after-credit-low");
    kprintf("XGPICREDIT RESULT issued=1 quiet=%u rp-base=%u wp-credit=%u page-zero=%u channel-start=0 retained=1\n",
        quiet, rpBase, wpCredit, pageZero);
    return quiet;
}

static bool gpiObserveSerialEngine(TouchInspectionMaps *maps, const char *phase)
{
    const uint32_t offsets[] = {0x40, 0x258, 0xe18, 0xe1c, 0x610, 0x640, 0xc40, 0xd40};
    uint32_t status[8] = {};
    bool read = true;
    for (unsigned i = 0; i < 8; ++i) {
        if (observerRead(maps, 1, offsets[i], &status[i]) || status[i] == ~0u) {
            read = false;
            break;
        }
    }
    bool idle = read && !(status[0] & 0x1001u);
    if (!maps->quietSequence || !idle) kprintf("XGPICH SE phase=%s read=%u idle=%u status=%x dma=%x gsi=%x irq=%x m=%x s=%x tx=%x rx=%x\n",
        phase, read, idle, status[0], status[1], status[2], status[3],
        status[4], status[5], status[6], status[7]);
    return idle;
}

static bool gpiProgramChannel(TouchInspectionMaps *maps, unsigned slot, uint32_t error,
    const GpiControlTarget &target, const void *page, bool unmappedTx)
{
    const uint32_t id = target.id;
    const uint32_t offset = target.context;
    const uint32_t ringBase = unmappedTx ? 0x10005000u : 0x10000000u + 0x1000u * id;
    const uint32_t config = 0x10000002u | (id == 0 ? 8u : 0u);
    const uint32_t expectedBefore = 0x10100010u | (id << 8);
    const uint32_t expectedAfter = config | 0x00100010u | (id << 8);
    const uint32_t scratch = 0x10u | (id == 0 ? 0x10000u : 0u);
    const uint32_t ringBytes = 0x400;
    GpiEventContext before = {}, repeat = {}, final = {};

    bool read = gpiReadEventContext(maps, before, offset);
    IOSleep(1);
    bool ready = read && gpiReadEventContext(maps, repeat, offset) && gpiSameEventContext(before, repeat) &&
        before.words[0] == expectedBefore && before.words[1] <= 0xffffu &&
        gpiRingSourcesQuiet(maps, slot, error, "channel-preflight") && gpiEventPageZero(page, target.name, ringBytes);
    kprintf("XGPICH PREFLIGHT target=%s ready=%u config=%x length=%x base=%x:%x\n",
        target.name, ready, before.words[0], before.words[1], before.words[3], before.words[2]);
    if (!ready) return false;

    // The vendor program for an allocated channel. Transfer DB low is
    // deliberately absent, so this cannot enqueue a descriptor.
    struct Register {uint32_t offset, value, readback; bool readable;};
    const Register registers[] = {
        {offset, config, expectedAfter, true},
        {offset + 4, ringBytes, ringBytes, true},
        {offset + 8, ringBase, ringBase, true},
        {offset + 12, 0, 0, true},
        {0x16004u + 8 * id, 0, 0, false},
        {offset + 0x60, scratch, scratch, true},
        {offset + 0x64, 0, 0, true},
        {offset + 0x68, 0, 0, true},
        {offset + 0x6c, 0, 0, true},
        {offset + 0x5c, 1, 1, true},
    };
    for (unsigned i = 0; i < sizeof(registers) / sizeof(registers[0]); ++i) {
        const auto &reg = registers[i];
        xuanyuan_touch_fault_irq_route_phase(20 + 16 * id + i);
        uint32_t observed = ~0u;
        bool verified = gpiRingSourcesQuiet(maps, slot, error, "before-channel-register") &&
            gpiRegisterWrite(maps, reg.offset, reg.value) &&
            (!reg.readable || (!observerRead(maps, 2, reg.offset, &observed) && observed == reg.readback)) &&
            gpiRingSourcesQuiet(maps, slot, error, "after-channel-register");
        kprintf("XGPICH STEP target=%s offset=%x request=%x readback=%x readable=%u verified=%u\n",
            target.name, reg.offset, reg.value, observed, reg.readable, verified);
        if (!verified) return false;
    }
    bool programmed = gpiReadEventContext(maps, final, offset) && final.words[0] == expectedAfter &&
        final.words[1] == ringBytes && final.words[2] == ringBase && !final.words[3] &&
        final.words[4] == ringBase && !final.words[5] && final.words[6] == ringBase && !final.words[7];
    kprintf("XGPICH GEOMETRY target=%s ready=%u config=%x length=%x base=%x:%x rp=%x:%x wp=%x:%x\n",
        target.name, programmed, final.words[0], final.words[1], final.words[3], final.words[2],
        final.words[5], final.words[4], final.words[7], final.words[6]);
    return programmed;
}

static bool gpiIssueNegativeFetch(TouchInspectionMaps *maps, unsigned slot, uint32_t error)
{
    unsigned beforeGlobal = xuanyuan_touch_fault_irq_hits(0);
    unsigned beforeContext = xuanyuan_touch_fault_irq_hits(1);
    bool ready = beforeGlobal == 1 && beforeContext == 1 &&
        gpiRingSourcesQuiet(maps, slot, error, "before-negative-fetch");
    kprintf("XGNEG PREFLIGHT ready=%u global-hits=%u context-hits=%u iova=10005000 doorbell=10005010\n",
        ready, beforeGlobal, beforeContext);
    if (!ready) return false;

    xuanyuan_touch_fault_irq_route_phase(64);
    bool issued = gpiEvWrite(maps, 0x16000, 0x10005010);
    uint32_t fsr = ~0u;
    bool read = issued;
    for (unsigned i = 0; read && i < 100; ++i) {
        read = !observerRead(maps, 3, 0x85058, &fsr);
        if (!read || (fsr & 0xc00001feu)) break;
        IOSleep(1);
    }
    uint32_t global = ~0u, syn0 = ~0u, syn1 = ~0u, low = ~0u, high = ~0u, source = ~0u;
    read = read && !observerRead(maps, 3, 0x48, &global) &&
        !observerRead(maps, 3, 0x85068, &syn0) && !observerRead(maps, 3, 0x8506c, &syn1) &&
        !observerRead(maps, 3, 0x85060, &low) && !observerRead(maps, 3, 0x85064, &high) &&
        !observerRead(maps, 3, 0x1414, &source);
    uint64_t far = (static_cast<uint64_t>(high) << 32) | low;
    unsigned afterGlobal = xuanyuan_touch_fault_irq_hits(0);
    unsigned afterContext = xuanyuan_touch_fault_irq_hits(1);
    bool proved = issued && read && !global && (fsr & 0xc00001feu) == 2 &&
        !(syn0 & 0x10u) && (source & 0xffffu) == 0xb6 &&
        far >= 0x10005000 && far < 0x10005400 &&
        afterGlobal == beforeGlobal && afterContext == beforeContext + 1;
    kprintf("XGNEG RESULT issued=%u read=%u verified=%u global=%x fsr=%x syn0=%x syn1=%x far=%llx sid=%x hits=%u/%u no-tre-readable=1 retain=1\n",
        issued, read, proved, global, fsr, syn0, syn1, far, source & 0xffffu, afterGlobal, afterContext);
    // The route owner performs exact SID quarantine even on a failed probe.
    // No further channel command or completion-status clear is issued here.
    return proved;
}

static bool gpiStartChannels(TouchInspectionMaps *maps, unsigned slot, uint32_t error,
    const uint8_t *event, unsigned mode)
{
    xuanyuan_touch_fault_irq_route_phase(60);
    const uint32_t txBase = mode == 18 ? 0x10005000u : 0x10000000u;
    bool ready = gpiObserveSerialEngine(maps, "before-tx-start") &&
        gpiRingSourcesQuiet(maps, slot, error, "before-tx-start") &&
        gpiEvSet(maps, 0x17098, 1);
    bool started = ready && gpiControlCommand(maps, gpiTx, GpiControlOp::Start, error, slot);
    if (!started) return false;

    xuanyuan_touch_fault_irq_route_phase(61);
    IOSleep(100);
    GpiEventContext tx = {}, rx = {}, ev = {};
    bool read = gpiReadEventContext(maps, tx, gpiTx.context) &&
        gpiReadEventContext(maps, rx, gpiRx.context) && gpiReadEventContext(maps, ev);
    bool rings = read &&
        tx.words[0] == 0x1020001au && tx.words[1] == 0x400 &&
        tx.words[2] == txBase && !tx.words[3] &&
        tx.words[4] == tx.words[2] && !tx.words[5] && tx.words[6] == tx.words[2] && !tx.words[7] &&
        rx.words[0] == 0x10100112u && rx.words[1] == 0x400 &&
        rx.words[2] == 0x10001000 && !rx.words[3] &&
        rx.words[4] == rx.words[2] && !rx.words[5] && rx.words[6] == rx.words[2] && !rx.words[7] &&
        ev.words[0] == 0x10110012u && ev.words[1] == gpiEventLength &&
        ev.words[2] == gpiEventBase && !ev.words[3] &&
        ev.words[4] == gpiEventBase && !ev.words[5] && ev.words[6] == gpiEventCredit && !ev.words[7];
    bool pages = gpiEventPageZero(event - 0x2000, "tx-after-start", 0x400) &&
        gpiEventPageZero(event - 0x1000, "rx-after-start", 0x400) &&
        gpiEventPageZero(event, "ev-after-start");
    bool quiet = rings && pages && gpiRingSourcesQuiet(maps, slot, error, "tx-start-dwell") &&
        gpiObserveSerialEngine(maps, "after-tx-start");
    kprintf("XGPICH START_RESULT tx=%u rx=%u rings=%u pages=%u quiet=%u rx-start=0 transfer-doorbell=0 retain=1\n",
        (tx.words[0] >> 20) & 15u, (rx.words[0] >> 20) & 15u, rings, pages, quiet);
    if (quiet && mode == 18) return gpiIssueNegativeFetch(maps, slot, error);
    if (!quiet || (mode != 17 && mode != 21 && mode != 22 && mode != 24 && mode != 25 && mode != 26 && mode != 27 && mode != 28 && mode != 29 && mode != 30 && mode != 31 && mode != 32)) return quiet;

    xuanyuan_touch_fault_irq_route_phase(62);
    bool rxReady = gpiObserveSerialEngine(maps, "before-rx-start") &&
        gpiRingSourcesQuiet(maps, slot, error, "before-rx-start") &&
        gpiEvSet(maps, 0x17098, 2);
    bool rxStarted = rxReady && gpiControlCommand(maps, gpiRx, GpiControlOp::Start, error, slot);
    if (!rxStarted) return false;

    xuanyuan_touch_fault_irq_route_phase(63);
    IOSleep(100);
    GpiEventContext afterTx = {}, afterRx = {}, afterEv = {};
    rx.words[0] = 0x10200112u;
    bool same = gpiReadEventContext(maps, afterTx, gpiTx.context) &&
        gpiReadEventContext(maps, afterRx, gpiRx.context) && gpiReadEventContext(maps, afterEv) &&
        gpiSameEventContext(tx, afterTx) && gpiSameEventContext(rx, afterRx) &&
        gpiSameEventContext(ev, afterEv);
    bool pageZero = gpiEventPageZero(event - 0x2000, "tx-after-rx-start", 0x400) &&
        gpiEventPageZero(event - 0x1000, "rx-after-rx-start", 0x400) &&
        gpiEventPageZero(event, "ev-after-rx-start");
    bool pairQuiet = same && pageZero &&
        gpiRingSourcesQuiet(maps, slot, error, "rx-start-dwell") &&
        gpiObserveSerialEngine(maps, "after-rx-start");
    kprintf("XGPICH PAIR_RESULT tx=%u rx=%u rings=%u pages=%u quiet=%u transfer-doorbell=0 retain=1\n",
        (afterTx.words[0] >> 20) & 15u, (afterRx.words[0] >> 20) & 15u, same, pageZero, pairQuiet);
    return pairQuiet;
}

static bool gpiPublishChannels(TouchInspectionMaps *maps, unsigned slot, uint32_t error,
    const void *eventPage, unsigned mode)
{
    const auto *event = static_cast<const uint8_t *>(eventPage);
    const void *txPage = event - 0x2000;
    const void *rxPage = event - 0x1000;
    xuanyuan_touch_fault_irq_route_phase(17);
    bool tx = gpiObserveSerialEngine(maps, "before-channel-config") &&
        gpiRingSourcesQuiet(maps, slot, error, "before-channels") &&
        gpiEvSet(maps, 0x17088, 1) && gpiEvSet(maps, 0x17098, 1) &&
        gpiControlCommand(maps, gpiTx, GpiControlOp::Allocate, error, slot) &&
        gpiProgramChannel(maps, slot, error, gpiTx, txPage, mode == 18);
    xuanyuan_touch_fault_irq_route_phase(18);
    bool rx = tx && gpiEvSet(maps, 0x17098, 2) &&
        gpiControlCommand(maps, gpiRx, GpiControlOp::Allocate, error, slot) &&
        gpiProgramChannel(maps, slot, error, gpiRx, rxPage, false);
    xuanyuan_touch_fault_irq_route_phase(46);
    if (rx) IOSleep(100);
    bool quiet = rx && gpiRingSourcesQuiet(maps, slot, error, "channel-dwell") &&
        gpiObserveSerialEngine(maps, "after-channel-config") &&
        gpiEventPageZero(txPage, "tx-after", 0x400) && gpiEventPageZero(rxPage, "rx-after", 0x400) &&
        gpiEventPageZero(eventPage, "event-after-channels");
    kprintf("XGPICH RESULT tx=%u rx=%u quiet=%u channel-start=0 transfer-doorbell=0 retained=1\n", tx, rx, quiet);
    return quiet && (mode < 16 || gpiStartChannels(maps, slot, error, event, mode));
}

static bool gpiIssueNop(TouchInspectionMaps *maps, unsigned slot, uint32_t error, const void *eventPage, bool configureSpi = false)
{
    auto *event = static_cast<const uint8_t *>(eventPage);
    auto *tx = reinterpret_cast<volatile uint32_t *>(const_cast<uint8_t *>(event - 0x2000));
    bool ready = gpiRingSourcesQuiet(maps, slot, error, "nop-preflight") &&
        gpiObserveSerialEngine(maps, "before-nop") &&
        gpiEventPageZero(event - 0x2000, "nop-tx-before", 0x400) &&
        gpiEventPageZero(event, "nop-event-before");
    kprintf("XGPNOP PREFLIGHT ready=%u ring=10000000 doorbell=10000010\n", ready);
    if (!ready) return false;

    // MSM_GPI_TRE_NOP=0x01 in the pinned downstream header. This standalone
    // experiment requests an EOB event and leaves all operand words zero.
    unsigned nopWord = configureSpi ? 4u : 0u;
    uint32_t doorbell = configureSpi ? 0x10000020u : 0x10000010u;
    uint32_t nopIova = configureSpi ? 0x10000010u : 0x10000000u;
    if (configureSpi) {
        tx[0] = 0x03000004;
        tx[1] = 0;
        tx[2] = 2;
        tx[3] = 0x00220001;
        kprintf("XGPCONFIG TRE words=%x/%x/%x/%x no-go=1 no-data=1\n", tx[0], tx[1], tx[2], tx[3]);
    }
    tx[nopWord] = 0;
    tx[nopWord + 1] = 0;
    tx[nopWord + 2] = 0;
    tx[nopWord + 3] = 0x00010100u;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    unsigned line = 4u << ((ctr >> 16) & 15);
    if (line < 16 || line > 4096) return false;
    uintptr_t cacheLine = reinterpret_cast<uintptr_t>(tx) & ~uintptr_t(line - 1);
    __asm__ volatile("dc cvac, %0\n\tdsb sy" :: "r"(cacheLine) : "memory");
    kprintf("XGPNOP TRE words=%x/%x/%x/%x cache-line=%u\n", tx[0], tx[1], tx[2], tx[3], line);

    xuanyuan_touch_fault_irq_route_phase(66);
    bool configured = gpiEvSet(maps, 0x17088, 8) && gpiEvSet(maps, 0x170b8, 1) &&
        gpiRingSourcesQuiet(maps, slot, error, "nop-before-unmask");
    unsigned before = __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE);
    uint32_t gic = ~0u;
    bool unmasked = configured && !armcpu_spi_state_owned(gpiIntid, &gic) && !gic &&
        !armcpu_spi_unmask_owned(gpiIntid) && !armcpu_spi_state_owned(gpiIntid, &gic) && gic == 1 &&
        __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE) == before;
    xuanyuan_touch_fault_irq_route_phase(67);
    bool issued = unmasked && gpiEvWrite(maps, 0x16000, doorbell);
    for (unsigned i = 0; issued && i < 100; ++i) {
        if (__atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE) != before) break;
        IOSleep(1);
    }
    IOReturn masked = armcpu_spi_mask_owned(gpiIntid);
    unsigned hits = __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE) - before;

    // Invalidate the event page without cleaning it back over a device write.
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned offset = 0; offset < 4096; offset += line) {
        uintptr_t at = reinterpret_cast<uintptr_t>(event) + offset;
        __asm__ volatile("dc ivac, %0" :: "r"(at) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
    auto *ere = reinterpret_cast<const volatile uint32_t *>(event);
    uint32_t words[4] = {ere[0], ere[1], ere[2], ere[3]};
    unsigned otherEventWords = 0;
    for (unsigned i = 4; i < 4096 / 4; ++i)
        if (ere[i]) ++otherEventWords;
    kprintf("XGPNOP ERE words=%x/%x/%x/%x other-nonzero=%u\n",
        words[0], words[1], words[2], words[3], otherEventWords);

    uint32_t type = ~0u, ch = ~0u, ev = ~0u, ieob = ~0u, global = ~0u, general = ~0u, currentError = ~0u;
    bool read = !observerRead(maps, 2, 0x17080, &type) &&
        !observerRead(maps, 2, 0x17090, &ch) && !observerRead(maps, 2, 0x17094, &ev) &&
        !observerRead(maps, 2, 0x170b0, &ieob) && !observerRead(maps, 2, 0x17100, &global) &&
        !observerRead(maps, 2, 0x17118, &general) && !observerRead(maps, 2, 0x17200, &currentError);
    GpiEventContext txContext = {}, eventContext = {};
    bool context = gpiReadEventContext(maps, txContext, gpiTx.context) &&
        gpiReadEventContext(maps, eventContext);
    unsigned code = words[2] >> 24;
    unsigned eventType = (words[3] >> 16) & 255u;
    unsigned channel = words[3] >> 24;
    bool eventValid = words[0] == nopIova && !words[1] && !(words[2] & 0xffffffu) &&
        code == 4 && eventType == 0x22 && !channel && !(words[3] & 0xffffu) && !otherEventWords;
    bool pointers = context && txContext.words[0] == 0x1020001a &&
        txContext.words[4] == doorbell && !txContext.words[5] &&
        txContext.words[6] == doorbell && !txContext.words[7] &&
        eventContext.words[4] == 0x10002010 && !eventContext.words[5] &&
        eventContext.words[6] == gpiEventCredit && !eventContext.words[7];
    bool completed = issued && !masked && hits == 1 && !gpiIrqMask && read &&
        type == 8 && !ch && !ev && ieob == 1 && !global && !general && currentError == error &&
        eventValid && pointers && gpiRouteAttached(maps, slot);
    kprintf("XGPNOP OBSERVE issued=%u hits=%u type=%x ch=%x ev=%x ieob=%x global=%x general=%x error=%x event-valid=%u pointers=%u tx-rp=%x:%x ev-rp=%x:%x\n",
        issued, hits, type, ch, ev, ieob, global, general, currentError, eventValid, pointers,
        txContext.words[5], txContext.words[4], eventContext.words[5], eventContext.words[4]);
    bool settled = false;
    if (completed && gpiEvWrite(maps, 0x170c0, 1))
        settled = gpiRingSourcesQuiet(maps, slot, error, "nop-event-cleared");
    if (configureSpi) {
        uint32_t clock = ~0u, select = ~0u;
        bool clocks = !observerRead(maps, 1, 0x48, &clock) && !observerRead(maps, 1, 0x7c, &select);
        kprintf("XGPCONFIG CLOCK read=%u clock=%x select=%x\n", clocks, clock, select);
    }
    kprintf("XGPNOP RESULT completed=%u settled=%u code=%u event-type=%x channel=%u retained=1\n",
        completed, settled, code, eventType, channel);
    return completed && settled;
}

static bool touchCachePage(const void *page, bool clean)
{
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    unsigned line = 4u << ((ctr >> 16) & 15);
    uintptr_t base = reinterpret_cast<uintptr_t>(page);
    if (!base || (base & 4095u) || line < 16 || line > 4096) return false;
    __asm__ volatile("dsb sy" ::: "memory");
    for (unsigned i = 0; i < 4096; i += line) {
        uintptr_t at = base + i;
        if (clean) __asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
        else __asm__ volatile("dc ivac, %0" :: "r"(at) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return true;
}

static bool touchSpiRead4(TouchInspectionMaps *maps, unsigned slot, uint32_t error, const void *eventPage, unsigned readBytes = 4)
{
    if (readBytes != 4 && readBytes != 64) return false;
    const char *probe = readBytes == 4 ? "XSPI4" : "XSPI64";
    auto *event = static_cast<const uint8_t *>(eventPage);
    auto *tx = reinterpret_cast<volatile uint32_t *>(const_cast<uint8_t *>(event - 0x2000));
    auto *rx = reinterpret_cast<volatile uint32_t *>(const_cast<uint8_t *>(event - 0x1000));
    auto *out = reinterpret_cast<volatile uint32_t *>(const_cast<uint8_t *>(event + 0x1000));
    auto *in = reinterpret_cast<volatile uint32_t *>(const_cast<uint8_t *>(event + 0x2000));
    bool ready = gpiRingSourcesQuiet(maps, slot, error, "spi4-preflight") &&
        gpiObserveSerialEngine(maps, "before-spi4") &&
        gpiEventPageZero(event - 0x2000, "spi4-tx-before", 0x400) &&
        gpiEventPageZero(event - 0x1000, "spi4-rx-before", 0x400) &&
        gpiEventPageZero(event, "spi4-event-before");
    if (!ready) return false;

    // Downstream full-duplex SPI sequence. The TX data is only read clocks
    // (0xff); no TouchComm command or firmware payload is transmitted.
    const uint32_t txWords[12] = {
        0x03000004, 0, 2, 0x00220001,
        3, 0, 0, 0x00200801,
        0x10003000, 0, readBytes, 0x00100200,
    };
    const uint32_t rxWords[4] = {0x10004000, 0, readBytes, 0x00100000};
    for (unsigned i = 0; i < 12; ++i) tx[i] = txWords[i];
    for (unsigned i = 0; i < 4; ++i) rx[i] = rxWords[i];
    for (unsigned i = 0; i < readBytes / 4; ++i) {
        out[i] = 0xffffffffu;
        in[i] = 0xa5a5a5a5u;
    }
    bool coherent = touchCachePage(event - 0x2000, true) &&
        touchCachePage(event - 0x1000, true) && touchCachePage(event + 0x1000, true) &&
        touchCachePage(event + 0x2000, true);
    kprintf("%s PREPARED coherent=%u tx=ffffffff rx-canary=a5a5a5a5 bytes=%u clock-select=0 divider=2\n", probe, coherent, readBytes);
    if (!coherent) return false;

    xuanyuan_touch_fault_irq_route_phase(70);
    bool configured = gpiEvSet(maps, 0x17088, 8) && gpiEvSet(maps, 0x170b8, 1) &&
        gpiRingSourcesQuiet(maps, slot, error, "spi4-before-unmask");
    unsigned before = __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE);
    uint32_t gic = ~0u;
    bool unmasked = configured && !armcpu_spi_state_owned(gpiIntid, &gic) && !gic &&
        !armcpu_spi_unmask_owned(gpiIntid) && !armcpu_spi_state_owned(gpiIntid, &gic) && gic == 1 &&
        __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE) == before;
    xuanyuan_touch_fault_irq_route_phase(71);
    bool issued = unmasked && gpiEvWrite(maps, 0x16008, 0x10001010) &&
        gpiEvWrite(maps, 0x16000, 0x10000030);
    uint32_t producer = ~0u;
    bool txDone = false, eventsValid = true;
    unsigned events = 0;
    uint32_t eventWords[16] = {};
    for (unsigned attempt = 0; issued && attempt < 100 && !txDone; ++attempt) {
        if (!gpiRouteAttached(maps, slot) || observerRead(maps, 2, 0x15010, &producer)) break;
        if (producer < gpiEventBase || producer > gpiEventBase + 64 || (producer & 15)) break;
        events = (producer - gpiEventBase) / 16;
        if (events && touchCachePage(event, false)) {
            auto *ere = reinterpret_cast<const volatile uint32_t *>(event);
            for (unsigned i = 0; i < events * 4; ++i) eventWords[i] = ere[i];
            for (unsigned i = 0; i < events; ++i) {
                auto *w = eventWords + 4 * i;
                unsigned type = (w[3] >> 16) & 255u, channel = w[3] >> 24, code = w[2] >> 24;
                if (type != 0x22 || channel > 1 || (code != 2 && code != 4)) eventsValid = false;
                if (type == 0x22 && channel == 0 && code == 2 && w[0] == 0x10000020 &&
                    !w[1] && (w[2] & 0xffffffu) == readBytes) txDone = true;
            }
        }
        if (!txDone) IOSleep(1);
    }
    IOReturn masked = armcpu_spi_mask_owned(gpiIntid);
    unsigned hits = __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE) - before;
    for (unsigned i = 0; i < events; ++i) {
        const auto *w = eventWords + i * 4;
        kprintf("%s ERE index=%u words=%x/%x/%x/%x\n", probe, i, w[0], w[1], w[2], w[3]);
    }
    uint32_t type = ~0u, ch = ~0u, ev = ~0u, ieob = ~0u, global = ~0u, general = ~0u, nowError = ~0u;
    bool read = !observerRead(maps, 2, 0x17080, &type) &&
        !observerRead(maps, 2, 0x17090, &ch) && !observerRead(maps, 2, 0x17094, &ev) &&
        !observerRead(maps, 2, 0x170b0, &ieob) && !observerRead(maps, 2, 0x17100, &global) &&
        !observerRead(maps, 2, 0x17118, &general) && !observerRead(maps, 2, 0x17200, &nowError);
    GpiEventContext afterTx = {}, afterRx = {};
    bool contexts = gpiReadEventContext(maps, afterTx, gpiTx.context) &&
        gpiReadEventContext(maps, afterRx, gpiRx.context);
    bool consumed = contexts && afterTx.words[0] == 0x1020001a && afterRx.words[0] == 0x10200112 &&
        afterTx.words[4] == 0x10000030 && !afterTx.words[5] &&
        afterTx.words[6] == 0x10000030 && !afterTx.words[7] &&
        afterRx.words[4] == 0x10001010 && !afterRx.words[5] &&
        afterRx.words[6] == 0x10001010 && !afterRx.words[7];
    kprintf("%s POINTERS read=%u consumed=%u tx-state=%x rx-state=%x tx-rp=%x:%x tx-wp=%x:%x rx-rp=%x:%x rx-wp=%x:%x\n",
        probe, contexts, consumed, afterTx.words[0], afterRx.words[0],
        afterTx.words[5], afterTx.words[4], afterTx.words[7], afterTx.words[6],
        afterRx.words[5], afterRx.words[4], afterRx.words[7], afterRx.words[6]);
    bool completed = issued && !masked && hits == 1 && !gpiIrqMask && read && txDone && eventsValid && consumed &&
        type == 8 && !ch && !ev && ieob == 1 && !global && !general && nowError == error &&
        gpiRouteAttached(maps, slot) && gpiObserveSerialEngine(maps, "after-spi4");
    bool inputRead = touchCachePage(event + 0x2000, false);
    uint32_t value = inputRead ? in[0] : ~0u;
    unsigned marker = value & 255u, code = (value >> 8) & 255u, bytes = value >> 16;
    bool header = completed && inputRead && marker == 0xa5 && bytes <= 4096;
    kprintf("%s OBSERVE issued=%u hits=%u type=%x ch=%x ev=%x ieob=%x global=%x general=%x error=%x tx-done=%u events=%u producer=%x\n",
        probe, issued, hits, type, ch, ev, ieob, global, general, nowError, txDone, events, producer);
    kprintf("%s RX bytes=%02x/%02x/%02x/%02x marker=%x code=%x payload=%u canary-replaced=%u\n",
        probe, value & 255u, (value >> 8) & 255u, (value >> 16) & 255u, value >> 24,
        marker, code, bytes, inputRead && value != 0xa5a5a5a5u);
    if (inputRead && readBytes == 64) {
        for (unsigned i = 0; i < 16; i += 4)
            kprintf("XTCMBURST WORDS offset=%u data=%08x/%08x/%08x/%08x\n", i * 4,
                in[i], in[i + 1], in[i + 2], in[i + 3]);
    }
    bool settled = completed && gpiEvWrite(maps, 0x170c0, 1) &&
        gpiRingSourcesQuiet(maps, slot, error, "spi4-event-cleared");
    kprintf("%s RESULT transport=%u settled=%u valid-header=%u retained=1\n", probe, completed, settled, header);
    return completed && settled;
}


struct TouchSpiSequence {
    TouchInspectionMaps *maps;
    unsigned slot;
    uint32_t error;
    const uint8_t *event;
    gpi_spi_cursor cursor;
};

static bool touchSequencePointers(TouchSpiSequence &seq, unsigned txIndex, unsigned rxIndex,
    unsigned eventIndex, unsigned creditIndex, const char *phase)
{
    GpiEventContext tx = {}, rx = {}, ev = {};
    bool read = gpiReadEventContext(seq.maps, tx, gpiTx.context) &&
        gpiReadEventContext(seq.maps, rx, gpiRx.context) && gpiReadEventContext(seq.maps, ev);
    bool exact = read && tx.words[0] == 0x1020001a && rx.words[0] == 0x10200112 &&
        tx.words[1] == 0x400 && tx.words[2] == 0x10000000 && !tx.words[3] &&
        rx.words[1] == 0x400 && rx.words[2] == 0x10001000 && !rx.words[3] &&
        ev.words[0] == 0x10110012 && ev.words[1] == 0x800 && ev.words[2] == gpiEventBase && !ev.words[3] &&
        tx.words[4] == 0x10000000 + txIndex * 16 && !tx.words[5] && tx.words[6] == tx.words[4] && !tx.words[7] &&
        rx.words[4] == 0x10001000 + rxIndex * 16 && !rx.words[5] && rx.words[6] == rx.words[4] && !rx.words[7] &&
        ev.words[4] == gpiEventBase + eventIndex * 16 && !ev.words[5] &&
        ev.words[6] == gpiEventBase + creditIndex * 16 && !ev.words[7];
    if (!seq.maps->quietSequence || !exact) kprintf("XGSEQ POINTERS seq=%u phase=%s read=%u exact=%u tx=%x/%x rx=%x/%x ev=%x/%x\n",
        seq.cursor.completed + 1, phase, read, exact, tx.words[4], tx.words[6], rx.words[4], rx.words[6], ev.words[4], ev.words[6]);
    return exact;
}

static bool touchSequenceTransfer(TouchSpiSequence &seq, const uint8_t *writeData,
    unsigned bytes, uint8_t *readData)
{
    struct TraceScope {
        TouchInspectionMaps *maps;
        bool original;
        TraceScope(TouchInspectionMaps *p, unsigned completed) : maps(p), original(p->compactTrace)
        {
            maps->compactTrace = true;
            maps->quietSequence = maps->desktopActive && completed >= 32;
        }
        ~TraceScope() { maps->compactTrace = original; maps->quietSequence = false; }
    } trace(seq.maps, seq.cursor.completed);
    const bool logTransfer = !seq.maps->quietSequence;
    gpi_spi_step step = {};
    unsigned number = seq.cursor.completed + 1;
    if (gpi_spi_plan(&seq.cursor, bytes, &step) || !readData) return false;
    unsigned oldCredit = (seq.cursor.event + 127) & 127u;
    bool ready = gpiRingSourcesQuiet(seq.maps, seq.slot, seq.error, "seq-preflight") &&
        gpiObserveSerialEngine(seq.maps, "seq-preflight") &&
        touchSequencePointers(seq, seq.cursor.tx, seq.cursor.rx, seq.cursor.event, oldCredit, "before");
    if (logTransfer || !ready) kprintf("XGSEQ PREP seq=%u ready=%u bytes=%u write=%u tx=%u/%u/%u rx=%u event=%u credit=%u\n",
        number, ready, bytes, !!writeData, step.tx[0], step.tx[1], step.tx[2], step.rx, step.event[0], step.credit);
    if (!ready) { seq.cursor.poisoned = 1; return false; }
    auto *tx = reinterpret_cast<volatile uint32_t *>(const_cast<uint8_t *>(seq.event - 0x2000));
    auto *rx = reinterpret_cast<volatile uint32_t *>(const_cast<uint8_t *>(seq.event - 0x1000));
    auto *out = reinterpret_cast<volatile uint8_t *>(const_cast<uint8_t *>(seq.event + 0x1000));
    auto *in = reinterpret_cast<volatile uint8_t *>(const_cast<uint8_t *>(seq.event + 0x2000));
    const uint32_t words[12] = {0x03000004, 0, 2, 0x00220001,
        3, 0, 0, 0x00200801, 0x10003000, 0, bytes, 0x00100200};
    for (unsigned tre = 0; tre < 3; ++tre)
        for (unsigned w = 0; w < 4; ++w) tx[step.tx[tre] * 4 + w] = words[tre * 4 + w];
    const uint32_t rxWords[4] = {0x10004000, 0, bytes, 0x00100000};
    for (unsigned w = 0; w < 4; ++w) rx[step.rx * 4 + w] = rxWords[w];
    for (unsigned i = 0; i < bytes; ++i) { out[i] = writeData ? writeData[i] : 0xff; in[i] = 0xa5; }
    bool coherent = touchCachePage(seq.event - 0x2000, true) && touchCachePage(seq.event - 0x1000, true) &&
        touchCachePage(seq.event + 0x1000, true) && touchCachePage(seq.event + 0x2000, true);
    bool configured = coherent && gpiEvSet(seq.maps, 0x17088, 8) && gpiEvSet(seq.maps, 0x170b8, 1) &&
        gpiRingSourcesQuiet(seq.maps, seq.slot, seq.error, "seq-before-unmask");
    unsigned before = __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE);
    uint32_t gic = ~0u;
    bool unmasked = configured && !armcpu_spi_state_owned(gpiIntid, &gic) && !gic &&
        !armcpu_spi_unmask_owned(gpiIntid) && !armcpu_spi_state_owned(gpiIntid, &gic) && gic == 1 &&
        __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE) == before;
    xuanyuan_touch_fault_irq_route_phase(80 + number);
    // Only the current pure plan can publish these two owned ring positions.
    bool issued = unmasked && gpiRegisterWrite(seq.maps, 0x16008, 0x10001000 + step.next_rx * 16) &&
        gpiRegisterWrite(seq.maps, 0x16000, 0x10000000 + step.next_tx * 16);
    unsigned seen = 0, taken = 0;
    bool eventsValid = true;
    uint32_t producer = ~0u;
    for (unsigned attempt = 0; issued && attempt < 100; ++attempt) {
        if (!gpiRouteAttached(seq.maps, seq.slot) || observerRead(seq.maps, 2, 0x15010, &producer) ||
            producer < gpiEventBase || producer >= gpiEventBase + gpiEventLength || (producer & 15)) {
            eventsValid = false; break;
        }
        unsigned available = (((producer - gpiEventBase) / 16) + 128 - seq.cursor.event) & 127u;
        if (available > 2 || available < taken) { eventsValid = false; break; }
        if (available > taken) {
            if (!touchCachePage(seq.event, false)) { eventsValid = false; break; }
            auto *event = reinterpret_cast<const volatile uint32_t *>(seq.event);
            while (taken < available) {
                unsigned index = step.event[taken];
                uint32_t ere[4] = {event[index * 4], event[index * 4 + 1], event[index * 4 + 2], event[index * 4 + 3]};
                int valid = gpi_spi_take_event(&step, 0x10000000, 0x10001000, ere, &seen);
                if (logTransfer || valid) kprintf("XGSEQ ERE seq=%u index=%u words=%x/%x/%x/%x rc=%d seen=%u\n",
                    number, index, ere[0], ere[1], ere[2], ere[3], valid, seen);
                ++taken;
                if (valid) { eventsValid = false; break; }
            }
        }
        if (!eventsValid || (seen == 3 && __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE) != before)) break;
        IOSleep(1);
    }
    IOReturn masked = armcpu_spi_mask_owned(gpiIntid);
    unsigned hits = __atomic_load_n(&gpiIrqHits, __ATOMIC_ACQUIRE) - before;
    uint32_t type = ~0u, ch = ~0u, ev = ~0u, ieob = ~0u, global = ~0u, general = ~0u, error = ~0u;
    bool read = !observerRead(seq.maps, 2, 0x17080, &type) && !observerRead(seq.maps, 2, 0x17090, &ch) &&
        !observerRead(seq.maps, 2, 0x17094, &ev) && !observerRead(seq.maps, 2, 0x170b0, &ieob) &&
        !observerRead(seq.maps, 2, 0x17100, &global) && !observerRead(seq.maps, 2, 0x17118, &general) &&
        !observerRead(seq.maps, 2, 0x17200, &error);
    bool consumed = touchSequencePointers(seq, step.next_tx, step.next_rx, step.next_event, oldCredit, "complete");
    bool completed = issued && !masked && hits == 1 && !gpiIrqMask && eventsValid && seen == 3 && taken == 2 &&
        read && type == 8 && !ch && !ev && ieob == 1 && !global && !general && error == seq.error && consumed &&
        gpiRouteAttached(seq.maps, seq.slot) && gpiObserveSerialEngine(seq.maps, "seq-complete");
    if (logTransfer || !completed) kprintf("XGSEQ COMPLETE seq=%u issued=%u completed=%u hits=%u seen=%u events=%u type=%x ch=%x ev=%x ieob=%x global=%x general=%x error=%x\n",
        number, issued, completed, hits, seen, taken, type, ch, ev, ieob, global, general, error);
    bool settled = completed && gpiEvWrite(seq.maps, 0x170c0, 1) &&
        gpiRingSourcesQuiet(seq.maps, seq.slot, seq.error, "seq-cleared") &&
        gpiRegisterWrite(seq.maps, 0x16100, gpiEventBase + step.credit * 16) &&
        touchSequencePointers(seq, step.next_tx, step.next_rx, step.next_event, step.credit, "credited") &&
        gpiRingSourcesQuiet(seq.maps, seq.slot, seq.error, "seq-credited");
    bool received = settled && touchCachePage(seq.event + 0x2000, false);
    if (received) for (unsigned i = 0; i < bytes; ++i) readData[i] = in[i];
    int committed = gpi_spi_commit(&seq.cursor, &step, seen, settled && received);
    if (logTransfer || committed) kprintf("XGSEQ RESULT seq=%u completed=%u settled=%u credit=%u commit=%d poisoned=%u retained=1\n",
        number, completed, settled, step.credit, committed, seq.cursor.poisoned);
    return !committed;
}

static uint16_t touchLe16(const uint8_t *p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
static uint32_t touchLe32(const uint8_t *p) { return uint32_t(touchLe16(p)) | (uint32_t(touchLe16(p + 2)) << 16); }
static bool touchSequenceReadProbe(TouchInspectionMaps *maps, unsigned slot, uint32_t error, const void *eventPage)
{
    TouchSpiSequence seq = {maps, slot, error, static_cast<const uint8_t *>(eventPage), {}};
    uint8_t packet[64] = {};
    bool ok = true;
    for (unsigned i = 0; i < 3 && ok; ++i) {
        if (i) IOSleep(10);
        ok = touchSequenceTransfer(seq, nullptr, sizeof(packet), packet);
        bool header = ok && packet[0] == 0xa5 && touchLe16(packet + 2) <= sizeof(packet) - 5;
        bool padding = header && packet[4 + touchLe16(packet + 2)] == 0x5a;
        bool identity = padding && packet[1] == 0x10 && touchLe16(packet + 2) == 28 &&
            packet[4] == 1 && packet[5] == 1 && !memcmp(packet + 6, "S3910VA0A0-15.20", 16) &&
            touchLe32(packet + 22) == 4499810;
        kprintf("XTCMSEQ FRAME seq=%u transport=%u header=%u padding=%u code=%x payload=%u first=%x identity=%u\n",
            seq.cursor.completed, ok, header, padding, packet[1], touchLe16(packet + 2), touchLe32(packet), identity);
        // The first reset report must reproduce the immutable v63 identity.
        if (!i && !identity) ok = false;
        if (ok && !header) ok = false;
    }
    kprintf("XTCMSEQ RESULT completed=%u ok=%u poisoned=%u sensor-command=0 retained=1\n", seq.cursor.completed, ok, seq.cursor.poisoned);
    return ok && seq.cursor.completed == 3;
}


struct TouchTcmSession {
    TouchSpiSequence sequence;
    uint8_t *wire;
    struct touch_v1_header header;
    bool stockFraming;
};

static bool touchTcmReceive(TouchTcmSession &tcm, const char *phase)
{
    tcm.header = {};
    if (!touchSequenceTransfer(tcm.sequence, nullptr, 4, tcm.wire)) return false;
    struct touch_v1_header header = {};
    int decoded = touch_v1_header(tcm.wire, 4, &header);
    const bool logMessage = !tcm.sequence.maps->desktopActive || tcm.sequence.cursor.completed <= 32;
    if (logMessage || decoded || header.code == 0x10) kprintf("XTCMAPP HEADER seq=%u phase=%s first=%x rc=%d code=%x payload=%u\n",
        tcm.sequence.cursor.completed, phase, touchLe32(tcm.wire), decoded, header.code, header.length);
    if (decoded) return false;
    if (header.length) {
        IODelay(100);
        unsigned wireBytes = header.length + (tcm.stockFraming ? 3 : 7);
        if (!touchSequenceTransfer(tcm.sequence, nullptr, wireBytes, tcm.wire)) return false;
        int body = tcm.stockFraming ? touch_v1_body_exact(&header, tcm.wire, wireBytes) :
            touch_v1_body(&header, tcm.wire, wireBytes);
        if (tcm.stockFraming) {
            if (logMessage || body) kprintf("XTCMAPP BODY seq=%u phase=%s rc=%d marker=%x continued=%x payload=%u pad=%x bytes=%u\n",
                tcm.sequence.cursor.completed, phase, body, tcm.wire[0], tcm.wire[1], header.length,
                tcm.wire[header.length + 2], wireBytes);
        } else {
            kprintf("XTCMAPP BODY seq=%u phase=%s rc=%d marker=%x continued=%x payload=%u pad=%x tail=%x\n",
                tcm.sequence.cursor.completed, phase, body, tcm.wire[0], tcm.wire[1], header.length,
                tcm.wire[header.length + 2], touchLe32(tcm.wire + header.length + 3));
        }
        if (body) return false;
    }
    tcm.header = header;
    return true;
}

static bool touchTcmQuery(TouchTcmSession &tcm, uint8_t command, int report = -1,
                          bool powerObservation = false)
{
    // App/format reads, the measured charger-status read, and report toggles.
    bool query = (command == 0x20 || command == 0x25) && report == -1;
    bool toggle = (command == 5 || command == 6) && (report == 0x11 || report == 0xc0);
    bool getCharger = tcm.stockFraming && command == 0x23 && report == 0x07;
    const bool getPower = powerObservation && tcm.stockFraming && command == 0x23 &&
        (report == 0x09 || report == 0xf2);
    if (!query && !toggle && !getCharger && !getPower) return false;
    tcm.header = {};
    unsigned length = query ? 3 : 4;
    const uint8_t tx[4] = {command, uint8_t(query ? 0 : 1), 0, uint8_t(query ? 0 : report)};
    bool sent = touchSequenceTransfer(tcm.sequence, tx, length, tcm.wire);
    kprintf("XTCMAPP QUERY seq=%u command=%x sent=%u tx=%x/%x/0/%x bytes=%u\n",
        tcm.sequence.cursor.completed, command, sent, command, tx[1], tx[3], length);
    if (!sent) return false;
    for (unsigned attempt = 0; attempt < 12; ++attempt) {
        IOSleep(10);
        if (!touchTcmReceive(tcm, "query-reply")) return false;
        unsigned code = tcm.header.code;
        kprintf("XTCMAPP REPLY command=%x attempt=%u code=%x payload=%u\n", command, attempt, code, tcm.header.length);
        if (code == 1) return true;
        if (code == 0x10 || code == 0xfe || (code < 0x10 && code != 0 && code != 4 && code != 7)) return false;
        // Drain complete asynchronous reports before the pending response.
    }
    return false;
}


static bool touchReadPower(TouchTcmSession &tcm, const char *phase)
{
    // 0x09 is Xiaomi's gesture-mode field. HakiOS also queries 0xf2 for
    // current scan mode, so log firmware refusals independently.
    const uint8_t fields[] = {0x09, 0xf2};
    for (uint8_t id : fields) {
        const bool reply = touchTcmQuery(tcm, 0x23, id, true);
        const bool valid = reply && tcm.header.length == 2;
        const bool refused = !reply && tcm.header.length == 0 &&
            (tcm.header.code == 0x09 || tcm.header.code == 0x0e || tcm.header.code == 0x0f);
        kprintf("XTCMPOWER phase=%s id=%02x code=%02x length=%u value=%04x valid=%u refused=%u\n",
            phase, id, tcm.header.code, tcm.header.length, valid ? touchLe16(tcm.wire + 2) : 0xffffu,
            valid, refused);
        if (!valid && !refused)
            return false;
    }
    return true;
}

static void touchObserveAttention(const volatile uint32_t *pin, const char *phase)
{
    __asm__ volatile("dsb sy" ::: "memory");
    const uint32_t config = pin[0], io = pin[1], interrupt = pin[2], status = pin[3];
    __asm__ volatile("dsb sy" ::: "memory");
    kprintf("XTCMATTN phase=%s config=%08x io=%08x interrupt=%08x status=%08x\n",
        phase, config, io, interrupt, status);
}

static bool wantDesktopHidReady() { return xuanyuan_touch_hid_ready(); }

static bool touchCollectContacts(TouchTcmSession &tcm)
{
    auto *descriptor = IOMemoryDescriptor::withPhysicalAddress(0x0f1a2000,0x1000,kIODirectionIn);
    auto *map = descriptor ? descriptor->map(kIOMapInhibitCache) : nullptr;
    if (!map) { if(descriptor)descriptor->release();return false; }
    auto *pin = reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress()+4);
    bool framingVerified = true;
    if (tcm.stockFraming) {
        framingVerified = touchTcmQuery(tcm,0x23,0x07) && tcm.header.length == 2;
        unsigned charger = framingVerified ? touchLe16(tcm.wire+2) : ~0u;
        kprintf("XTCMMODE BASELINE charger-read=%u value=%x payload=%u\n",
            framingVerified,charger,tcm.header.length);
    }
    // Xiaomi's S3910 driver selects processed reports by disabling C0, then enabling 11.
    bool stoppedRaw = framingVerified && touchTcmQuery(tcm,6,0xc0) && tcm.header.length == 0;
    const bool desktop = tcm.sequence.maps->desktopActive;
    touchObserveAttention(pin - 1, "baseline");
    const bool powerReady = stoppedRaw && touchReadPower(tcm, "before-enable");
    xuanyuan_touch_diag[0] = 11;
    const bool hidReady = wantDesktopHidReady();
    xuanyuan_touch_diag[5] = hidReady ? 1u : 0u;
    const bool enabled = stoppedRaw && powerReady && hidReady &&
        touchTcmQuery(tcm,5,0x11) && tcm.header.length == 0;
    if (enabled) xuanyuan_touch_diag[0] = 12;
    if (enabled)
        touchObserveAttention(pin - 1, "enabled");
    kprintf("XGPU XTCMCONTACT ENABLE raw-disabled=%u touch-enabled=%u format=stock128 firmware-writes=0 hid=%u\n",
        stoppedRaw,enabled,hidReady);
    unsigned hidReports = 0;
    unsigned frames=0,points=0,downs=0,moves=0,ups=0,others=0;
    unsigned samples=0,asserted=0,idle=0,raw=0;
    struct touch_v1_frame previous = {};
    bool healthy=enabled;
    constexpr unsigned durationMs = 0x7FFFFFFFu;
    constexpr unsigned pollMs = 4;
    constexpr unsigned transferLimit = 0x7FFFFFFFu;
    constexpr unsigned transferStop = transferLimit - 1;
    const unsigned firstTransfer = tcm.sequence.cursor.completed;
    constexpr unsigned highIdleIntervalMs = 16;
    uint64_t nextHeartbeatMs = 30000;
    uint64_t nextHighReadMs = 0;
    unsigned highReads = 0, highIdle = 0, highFrames = 0, highErrors = 0;
    if (enabled)
        kprintf("XTCMCONTACT POLL PLAN window-ms=%u idle-interval-ms=%u active-interval-ms=%u max-reads=%u max-transfers=%u\n",
            durationMs, highIdleIntervalMs, pollMs, transferLimit, transferLimit);
    uint64_t started=0;clock_get_uptime(&started);
    if (desktop && enabled)
        kprintf("XGPU XTCMCONTACT DESKTOP ACTIVE chip=S3910 hid=1\n");
    kprintf("XTCMCONTACT READY milliseconds=%u max-x=1439 max-y=3199 hid=%u\n",durationMs,hidReady);
    for (;healthy;) {
        uint64_t now=0,elapsed=0;clock_get_uptime(&now);absolutetime_to_nanoseconds(now-started,&elapsed);
        if (tcm.stockFraming && (tcm.sequence.cursor.completed - firstTransfer) >= transferStop) break;
        ++samples;
        __asm__ volatile("dsb sy":::"memory");uint32_t io=*pin;__asm__ volatile("dsb sy":::"memory");
        if(io==~0u){healthy=false;break;}
        const bool attentionHigh = io & 1u;
        const uint64_t elapsedMs = elapsed / 1000000;
        if (elapsedMs >= nextHeartbeatMs) {
            kprintf("XGPU XTCMCONTACT HEARTBEAT elapsed-ms=%llu frames=%u down=%u up=%u hid-reports=%u reads=%u errors=%u\n",
                (unsigned long long)elapsedMs, frames, downs, ups, hidReports, highReads, highErrors);
            nextHeartbeatMs = elapsedMs + 30000;
        }
        if (attentionHigh) {
            if (elapsedMs < nextHighReadMs) {
                IOSleep(pollMs);
                continue;
            }
            ++highReads;
            nextHighReadMs = elapsedMs + highIdleIntervalMs;
            if (highReads <= 4) kprintf("XTCMCONTACT POLL READ seq=%u elapsed-ms=%llu attn=1\n",
                tcm.sequence.cursor.completed + 1, (unsigned long long)elapsedMs);
        } else {
            ++asserted;
        }
        if (!touchTcmReceive(tcm, attentionHigh ? "touch-poll" : "touch-attention") ||
            tcm.header.code == 0x10) {
            ++highErrors;
            xuanyuan_touch_diag[11] = highErrors;
            healthy = false;
            break;
        }
        if(tcm.header.code!=0x11) {
            ++others;
            if(tcm.header.code==0 || tcm.header.code==4) {
                ++idle;
                if (attentionHigh)
                    ++highIdle;
            }
            if(tcm.header.code==0xc0)++raw;
            IOSleep(1);
            continue;
        }
        struct touch_v1_frame frame = {};
        int decoded=touch_v1_decode_xuanyuan(tcm.wire+2,tcm.header.length,1439,3199,&frame);
        const bool transition = frame.active_mask != previous.active_mask;
        const bool logFrame = frames < 24 || transition;
        if (logFrame || decoded) kprintf("XTCMCONTACT FRAME number=%u seq=%u rc=%d payload=%u objects=%u contacts=%u mask=%x gesture=%x\n",
            frames+1,tcm.sequence.cursor.completed,decoded,tcm.header.length,frame.objects,frame.contacts,frame.active_mask,frame.gesture);
        if (decoded) {
            ++highErrors;
            xuanyuan_touch_diag[11] = highErrors;
            healthy = false;
            break;
        }
        if (attentionHigh) {
            ++highFrames;
            nextHighReadMs = elapsedMs + pollMs;
        }
        ++frames;points+=frame.contacts;xuanyuan_touch_diag[7]=frames;
        for(unsigned i=0;i<10;++i) {
            const auto &old=previous.contact[i];const auto &point=frame.contact[i];
            if(point.active&&!old.active){
                ++downs;xuanyuan_touch_diag[8]=downs;
                static unsigned edgeLogs = 0;
                if (point.y >= 3050 && edgeLogs < 8) {
                    ++edgeLogs;
                    kprintf("XGPU XTCMCONTACT EDGE n=%u id=%u x=%u y=%u\n", edgeLogs, i, point.x, point.y);
                }
            }
            if(!point.active&&old.active){++ups;xuanyuan_touch_diag[9]=ups;}
            if(point.active && logFrame)kprintf("XTCMCONTACT POINT frame=%u id=%u x=%u y=%u pressure=%u widths=%u/%u class=%u\n",
                frames,i,point.x,point.y,point.pressure,point.width_x,point.width_y,point.classification);
        }
        const bool delivered = hidReady && xuanyuan_touch_hid_submit(&frame);
        if (delivered) {++hidReports;xuanyuan_touch_diag[10]=hidReports;}
        if (previous.active_mask && !frame.active_mask)
            kprintf("XTCMCONTACT DESKTOP LIFT last-frame=%u elapsed-ms=%llu hid-reports=%u\n",
                frames, (unsigned long long)elapsedMs, hidReports);
        previous=frame;
        IOSleep(1);
    }
    kprintf("XTCMCONTACT POLL RESULT reads=%u idle=%u frames=%u errors=%u\n",
        highReads, highIdle, highFrames, highErrors);
    kprintf("XTCMCONTACT ATTN samples=%u asserted=%u idle=%u raw=%u transfers=%u\n",
        samples,asserted,idle,raw,tcm.sequence.cursor.completed-firstTransfer);
    bool disabled=healthy && touchTcmQuery(tcm,6,0x11) && tcm.header.length == 0;
    xuanyuan_touch_diag[0] = 13;
    kprintf("XGPU XTCMCONTACT RESULT healthy=%u disabled=%u frames=%u points=%u down=%u move=%u up=%u other=%u final-mask=%x transfers=%u hid=%u\n",
        healthy,disabled,frames,points,downs,moves,ups,others,previous.active_mask,tcm.sequence.cursor.completed,hidReports != 0);
    map->release();descriptor->release();
    return healthy&&disabled;
}
static bool touchApplicationInfoProbe(TouchInspectionMaps *maps, unsigned slot, uint32_t error, const void *eventPage, bool readReportConfig = false, unsigned repeatConfig = 0, bool collectContacts = false, bool stockFraming = false)
{
    auto *wire = static_cast<uint8_t *>(IOMalloc(4096));
    if (!wire) return false;
    bzero(wire,4096);
    xuanyuan_touch_diag[0] = 9;
    TouchTcmSession tcm = {{maps,slot,error,static_cast<const uint8_t *>(eventPage),{}},wire,{},stockFraming};
    bool received = touchTcmReceive(tcm, "reset-identify");
    const uint8_t *data = wire + 2;
    bool identity = received && tcm.header.code == 0x10 && tcm.header.length == 28 && data[0] == 1 && data[1] == 1 &&
        !memcmp(data + 2,"S3910VA0A0-15.20",16) && touchLe32(data + 18) == 4499810 && touchLe16(data + 22) == 1024;
    kprintf("XGPU XTCMAPP ID verified=%u version=%u mode=%u build=%u max-write=%u\n",
        identity, received ? data[0] : 0, received ? data[1] : 0, received ? touchLe32(data + 18) : 0, received ? touchLe16(data + 22) : 0);
    bool response = identity && touchTcmQuery(tcm, 0x20);
    struct touch_v1_app_info app = {};
    bool sized = response && !touch_v1_parse_app(data,tcm.header.length,&app);
    char config[17] = {};
    if (sized) memcpy(config,app.config,16);
    bool configKnown = !memcmp(config,"O1SC0020        ",16) ||
        !memcmp(config,"O1CT0016        ",16);
    bool match = sized && !app.status && app.max_x == 1439 && app.max_y == 3199 && app.objects == 10 &&
        configKnown && app.rows == 17 && app.cols == 38;
    xuanyuan_touch_diag[6] = match ? 1u : 0u;
    if (match) xuanyuan_touch_diag[0] = 10;
    kprintf("XGPU XTCMAPP INFO received=%u payload=%u status=%x version=%u max-x=%u max-y=%u objects=%u rows=%u cols=%u config=%s match=%u\n",
        response, tcm.header.length, sized ? app.status : ~0u, app.version, app.max_x, app.max_y, app.objects,
        app.rows, app.cols, sized ? config : "unavailable", match);
    if (sized) {
        kprintf("XTCMAPP CONFIG static=%u dynamic=%u app-block=%u app-size=%u report-config-max=%u report-payload-max=%u buttons=%u hybrid=%u force=%u has-hybrid=%u has-force=%u\n",
            app.static_size,app.dynamic_size,app.app_block,app.app_size,app.report_config_max,app.report_payload_max,
            app.buttons,app.hybrid,app.force,app.has_hybrid,app.has_force);
        for (unsigned offset = 0; offset < tcm.header.length; offset += 8) {
            unsigned count = tcm.header.length - offset;
            if (count > 8) count = 8;
            uint32_t words[2] = {};
            for (unsigned i = 0; i < count; ++i) words[i / 4] |= uint32_t(data[offset + i]) << (8 * (i % 4));
            kprintf("XTCMAPP PAYLOAD offset=%u bytes=%u words=%08x/%08x\n",offset,count,words[0],words[1]);
        }
    }
    bool reportConfig = !readReportConfig;
    if (match && readReportConfig) {
        bool queried = touchTcmQuery(tcm, 0x25);
        reportConfig = queried && tcm.header.length && tcm.header.length <= app.report_config_max &&
            app.report_config_max <= 4089;
        kprintf("XTCMRPTCFG RESULT queried=%u payload=%u capacity=%u within-capacity=%u command=25 report-writes=0\n",
            queried,tcm.header.length,app.report_config_max,reportConfig);
        if (reportConfig) {
            for (unsigned offset = 0; offset < tcm.header.length; offset += 8) {
                unsigned count = tcm.header.length - offset;
                if (count > 8) count = 8;
                uint32_t words[2] = {};
                for (unsigned i = 0; i < count; ++i) words[i / 4] |= uint32_t(data[offset + i]) << (8 * (i % 4));
                kprintf("XTCMRPTCFG PAYLOAD offset=%u bytes=%u words=%08x/%08x\n",offset,count,words[0],words[1]);
            }
        }
    }
    bool repeated = repeatConfig == 0;
    if (match && reportConfig && repeatConfig) {
        uint8_t saved[128] = {};
        unsigned configLength = tcm.header.length;
        repeated = configLength && configLength <= sizeof(saved) && repeatConfig <= 24;
        if (repeated) memcpy(saved,data,configLength);
        unsigned passed = 0;
        for (unsigned i = 0; repeated && i < repeatConfig; ++i) {
            IOSleep(1);
            repeated = touchTcmQuery(tcm,0x25) && tcm.header.length == configLength &&
                !memcmp(saved,data,configLength);
            kprintf("XTCMREPEAT CONFIG attempt=%u equal=%u transfers=%u\n",i+1,repeated,tcm.sequence.cursor.completed);
            if (repeated) ++passed;
        }
        kprintf("XTCMREPEAT RESULT requested=%u passed=%u healthy=%u transfers=%u tx=%u rx=%u event=%u\n",
            repeatConfig,passed,repeated,tcm.sequence.cursor.completed,tcm.sequence.cursor.tx,tcm.sequence.cursor.rx,tcm.sequence.cursor.event);
    }
    bool contact = !collectContacts;
    if (collectContacts && match && reportConfig && repeated) {
        bool known = !touch_v1_xuanyuan_format(data,tcm.header.length);
        kprintf("XGPU XTCMCONTACT FORMAT verified=%u bytes=%u\n",known,tcm.header.length);
        contact = known && touchCollectContacts(tcm);
    }
    kprintf("XTCMAPP RESULT transfers=%u identity=%u response=%u baseline-match=%u poisoned=%u retained=1\n",
        tcm.sequence.cursor.completed, identity, response, match, tcm.sequence.cursor.poisoned);
    IOFree(wire,4096);
    return match && reportConfig && repeated && contact && !tcm.sequence.cursor.poisoned;
}

static bool gpiRingsStillUnprogrammed(TouchInspectionMaps *maps)
{
    gpi_inspect_io io = {maps, gpiRead};
    gpi_instance_snapshot rings = {};
    if (gpi_inspect_instance(&io, 1, 0x10000, 0x60000, &rings)) return false;
    kprintf("XGPICTL RINGS config=%x/%x/%x length=%x/%x/%x base=%x:%x/%x:%x/%x:%x\n",
        rings.config[0], rings.config[1], rings.config[2], rings.length[0], rings.length[1],
        rings.length[2], rings.base[0][1], rings.base[0][0], rings.base[1][1], rings.base[1][0],
        rings.base[2][1], rings.base[2][0]);
    for (unsigned i = 0; i < 3; ++i) {
        // ALLOC may set hardware default fields in the config, but no ring
        // address or length should exist before and after this experiment.
        if (rings.config[i] || rings.length[i] || rings.base[i][0] || rings.base[i][1])
            return false;
    }
    return true;
}

static bool gpiEventControlProbe(TouchInspectionMaps *maps, uint32_t error, bool testChannels,
    unsigned routeSlot, unsigned mode, const void *creditPage)
{
    uint32_t oldIntset = ~0u, oldType = ~0u, oldEvent = ~0u, oldChannel = ~0u;
    bool unmatched = routeSlot == ~0u && gpiStreamStillUnmatched(maps);
    bool attached = routeSlot != ~0u && gpiRouteAttached(maps, routeSlot);
    bool available = (unmatched || attached) && !observerRead(maps, 2, 0x17180, &oldIntset) &&
        !observerRead(maps, 2, 0x17088, &oldType) && !observerRead(maps, 2, 0x1709c, &oldEvent) &&
        (!testChannels || (!observerRead(maps, 2, 0x17098, &oldChannel) && oldChannel <= 3)) &&
        oldIntset <= 1 && ((oldType == 0 && oldEvent == 0) ||
                           (oldType == 0x7f && oldEvent == 1));
    kprintf("XGPICTL PREFLIGHT unmatched=%u available=%u channels=%u intset=%x type-mask=%x ev-mask=%x ch-mask=%x\n",
        unmatched, available, testChannels, oldIntset, oldType, oldEvent, oldChannel);
    if (routeSlot != ~0u) kprintf("XGPICTL ATTACHED preflight=%u slot=%u\n", attached, routeSlot);
    if (!available) return false;
    if (attached) xuanyuan_touch_fault_irq_route_phase(5);
    uint32_t gic = ~0u, currentError = ~0u;
    bool idle = !armcpu_spi_state_owned(gpiIntid, &gic) && !gic &&
        gpiSourcesIdle(maps, "before-config", currentError) && currentError == error;
    bool configured = idle && gpiEvSet(maps, 0x17088, 2) &&
        gpiEvSet(maps, 0x1709c, 1) && gpiEvSet(maps, 0x17180, 1);
    if (attached) xuanyuan_touch_fault_irq_route_phase(6);
    bool allocated = configured && gpiControlCommand(maps, gpiEvent, GpiControlOp::Allocate, error, routeSlot);
    bool tx = false, rx = false;
    if (allocated && testChannels && gpiEvSet(maps, 0x17088, 1) && gpiEvSet(maps, 0x17098, 1)) {
        tx = gpiControlCommand(maps, gpiTx, GpiControlOp::Allocate, error) &&
            gpiControlCommand(maps, gpiTx, GpiControlOp::Deallocate, error);
        if (tx && gpiEvSet(maps, 0x17098, 2))
            rx = gpiControlCommand(maps, gpiRx, GpiControlOp::Allocate, error) &&
                gpiControlCommand(maps, gpiRx, GpiControlOp::Deallocate, error);
    }
    bool ready = allocated && (!testChannels || (tx && rx && gpiEvSet(maps, 0x17088, 2)));
    if (ready && mode >= 13) ready = attached && !testChannels && gpiEventPublishBase(maps, routeSlot, error);
    if (creditPage) {
        // Once credit is attempted, keep the context/ring intact and let
        // the route owner close SID b6 before the watchdog resets hardware.
        bool credit = ready && gpiEventIssueCredit(maps, routeSlot, error, creditPage);
        bool verified = credit && (mode < 15 || gpiPublishChannels(maps, routeSlot, error, creditPage, mode));
        if (verified && (mode == 19 || mode == 22)) verified = gpiIssueNop(maps, routeSlot, error, creditPage, mode == 22);
        if (verified && mode == 27) verified = touchSequenceReadProbe(maps, routeSlot, error, creditPage);
        if (verified && (mode >= 28 && mode <= 32)) verified = touchApplicationInfoProbe(maps, routeSlot, error, creditPage, mode >= 29, mode == 30 ? 24 : 0, mode >= 31, mode == 32);
        if (verified && (mode == 21 || mode == 24 || mode == 25 || mode == 26))
            verified = touchSpiRead4(maps, routeSlot, error, creditPage, mode == 26 ? 64 : 4);
        armcpu_spi_mask_owned(gpiIntid);
        return verified;
    }
    if (attached) xuanyuan_touch_fault_irq_route_phase(7);
    bool deallocated = ready && gpiControlCommand(maps, gpiEvent, GpiControlOp::Deallocate, error, routeSlot);
    bool empty = deallocated && gpiRingsStillUnprogrammed(maps);
    if (attached) xuanyuan_touch_fault_irq_route_phase(8);
    bool restored = empty && (!attached || gpiRouteAttached(maps, routeSlot)) &&
        gpiEvSet(maps, 0x17180, oldIntset) &&
        (!testChannels || gpiEvSet(maps, 0x17098, oldChannel)) &&
        gpiEvSet(maps, 0x1709c, oldEvent) && gpiEvSet(maps, 0x17088, oldType);
    armcpu_spi_mask_owned(gpiIntid);
    kprintf("XGPICTL RESULT configured=%u ev-alloc=%u tx-cycle=%u rx-cycle=%u ev-dealloc=%u rings-empty=%u masks-restored=%u dma-started=0\n",
        configured, allocated, tx, rx, deallocated, empty, restored);
    return restored;
}

extern "C" bool xuanyuan_touch_event_observe_attached(void *cookie, unsigned slot, unsigned mode, const void *creditPage, unsigned qupSlot)
{
    auto *maps = static_cast<TouchInspectionMaps *>(cookie);
    if (mode >= 23) {
        if (qupSlot >= 127 || qupSlot == slot) return false;
        maps->qupSlot=qupSlot;maps->qupAttached=true;
    }
    uint32_t error = ~0u;
    return gpiSourcesIdle(maps, "before-attached-event", error) &&
        gpiEventControlProbe(maps, error, false, slot, mode, creditPage);
}

static uint32_t touchCmdDbRead(void *ctx, uint32_t at)
{
    if ((at & 3) || at >= 0x20000) return ~0u;
    auto *words = static_cast<const volatile uint32_t *>(ctx);
    return words[at / 4];
}

static void touchRailResource(const peripheral_io &db, const char *rail, unsigned millivolts,
    const char *const *keys, unsigned count)
{
    unsigned hits = 0;
    uint32_t resource = 0;
    bool consistent = true;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t address = 0;
        int result = rpmh_vrm_address(&db, 0x20000, keys[i], &address);
        kprintf("XTOUCHRAIL LOOKUP rail=%s key=%s rc=%d address=%x\n", rail, keys[i], result, address);
        if (!result) {
            if (hits && resource != address) consistent = false;
            resource = address;
            ++hits;
        }
    }
    kprintf("XTOUCHRAIL RESOURCE rail=%s matches=%u unique=%u address=%x dt-mv=%u votes=0\n",
        rail, hits, !!hits && consistent, resource, millivolts);
}

static void touchPeerPrerequisites(TouchInspectionMaps *maps)
{
    const uint32_t offsets[] = {0x20, 0x24, 0x28, 0x644, 0xe30, 0x278};
    uint32_t values[6] = {};
    bool read = true;
    for (unsigned i = 0; i < 6; ++i)
        if (observerRead(maps, 1, offsets[i], &values[i])) read = false;
    kprintf("XTOUCHPEER SE read=%u force=%x output=%x cgc=%x cfg644=%x e30=%x delay=%x writes=0\n",
        read, values[0], values[1], values[2], values[3], values[4], values[5]);

    uint32_t id = 0, global = ~0u;
    unsigned matches = 0;
    bool routes = !observerRead(maps, 3, 0x20, &id) && (id & (1u << 27)) &&
        !(id & (1u << 8)) && (id & 0xffu) && (id & 0xffu) <= 127 &&
        !observerRead(maps, 3, 0x48, &global);
    for (unsigned slot = 0; routes && slot < (id & 0xffu); ++slot) {
        uint32_t smr = ~0u, s2cr = ~0u;
        if (observerRead(maps, 3, 0x800 + 4 * slot, &smr) || smr == ~0u) {
            routes = false;
        } else if ((smr & 0x80000000u) && !((smr ^ 0xa3u) & 0x7fffu & ~(smr >> 16))) {
            routes = !observerRead(maps, 3, 0xc00 + 4 * slot, &s2cr) && s2cr != ~0u;
            kprintf("XTOUCHPEER QUP_ROUTE slot=%u smr=%x s2cr=%x\n", slot, smr, s2cr);
            ++matches;
        }
    }
    kprintf("XTOUCHPEER QUP sid=a3 scanned=%u matches=%u global=%x writes=0\n", routes, matches, global);

    // Stock xuanyuan DT maps this reserved command DB. Lookup only.
    auto *descriptor = IOMemoryDescriptor::withPhysicalAddress(0x81c60000, 0x20000, kIODirectionIn);
    auto *map = descriptor ? descriptor->map(kIOMapInhibitCache) : nullptr;
    if (map) {
        peripheral_io db = {reinterpret_cast<void *>(map->getVirtualAddress()), touchCmdDbRead, nullptr, nullptr};
        const char *iovdd[] = {"ldob12", "ldoB12", "L12B", "L12B_E0", "L12B_E1"};
        const char *avdd[] = {"ldob14", "ldoB14", "L14B", "L14B_E0", "L14B_E1"};
        touchRailResource(db, "iovdd", 1800, iovdd, sizeof(iovdd) / sizeof(iovdd[0]));
        touchRailResource(db, "avdd", 3200, avdd, sizeof(avdd) / sizeof(avdd[0]));
        map->release();
    } else {
        kprintf("XTOUCHRAIL MAP unavailable votes=0\n");
    }
    if (descriptor) descriptor->release();
}

static int smmuRead(void *arg,uint32_t offset,uint32_t *value){return observerRead(arg,3,offset,value);}
static void inspectGpiAndStream(TouchInspectionMaps *maps,unsigned mode){
    gpi_inspect_io io={maps,gpiRead};
    for(unsigned i=0;i<=4;i++){
        gpi_instance_snapshot out={};int result=gpi_inspect_instance(&io,i,0x10000,0x60000,&out);
        kprintf("XGPI instance=%u rc=%d cfg=%x/%x/%x length=%x/%x/%x txbase=%x:%x rxbase=%x:%x evbase=%x:%x\n",
            i,result,out.config[0],out.config[1],out.config[2],out.length[0],out.length[1],out.length[2],
            out.base[0][1],out.base[0][0],out.base[1][1],out.base[1][0],out.base[2][1],out.base[2][0]);
        if(result)return;
        if(mode>=6)for(unsigned k=0;k<3;k++)if(out.config[k] || out.length[k] || out.base[k][0] || out.base[k][1]){
            kprintf("XGCTX GPI busy instance=%u kind=%u no-write=1\n",i,k);return;
        }
    }
    if (mode >= 11) {
        if (mode >= 16) touchPeerPrerequisites(maps);
        uint32_t error = 0, gic = ~0u, id0 = 0, id2 = 0;
        IOReturn gicStatus = mode >= 12 ? armcpu_spi_state_owned(gpiIntid, &gic) :
            armcpu_spi_unclaimed_state(gpiIntid, &gic);
        bool idle = gpiSourcesIdle(maps, "before-route", error) && !gicStatus && !gic &&
            gpiStreamStillUnmatched(maps) && !observerRead(maps, 3, 0x20, &id0) &&
            !observerRead(maps, 3, 0x28, &id2) && id2 != ~0u;
        kprintf("XGPU XGROUTE PREFLIGHT idle=%u gic=%x id0=%x id2=%x\n", idle, gic, id0, id2);
        if (idle) xuanyuan_touch_dma_prepare(id0, id2, mode, mode >= 12 ? maps : nullptr);
        return;
    }
    smmu_inventory_io smmu={maps,smmuRead};smmu_inventory inventory={};
    int rc=smmu_inventory_read(&smmu,0x100000,0xb6,&inventory);
    kprintf("XGPI INVENTORY rc=%d id0=%x id1=%x id2=%x scr0=%x fault=%x groups=%u banks=%u page=%u cb=%x matches=%u active=%u fault-slots=%u slot=%u disabled-unreferenced=%u bank=%u no-lease=1\n",
        rc,inventory.id0,inventory.id1,inventory.id2,inventory.scr0,inventory.fault,inventory.groups,inventory.banks,
        inventory.page_bytes,inventory.cb_offset,inventory.matching,inventory.active_routes,inventory.fault_slots,
        inventory.first_fault_slot,inventory.disabled_unreferenced,inventory.first_bank);
    if(mode>=5 && !rc && inventory.disabled_unreferenced && !inventory.matching)xuanyuan_touch_fault_irq_probe(inventory.first_bank,inventory.cb_offset);
    if(mode>=4 && !rc)xuanyuan_touch_dma_prepare(inventory.id0,inventory.id2,mode,nullptr);
    kprintf("XGPI STREAM matches=%u no-dma-started=1 context-test-mode=%u\n",inventory.matching,mode);

}
static void touchSe0Diagnostic(TouchInspectionMaps *maps)
{
    const uint32_t gccOffsets[] = {0x18004, 0x18014, 0x18018, 0x18028,
        0x18030, 0x18034, 0x18038, 0x1803c, 0x18040, 0x18044, 0x18048, 0x1804c};
    for (uint32_t at : gccOffsets) {
        uint32_t value = ~0u;
        int result = observerRead(maps, 0, at, &value);
        kprintf("XSE0 CLOCK offset=%x rc=%d value=%x\n", at, result, value);
    }
    const uint32_t seOffsets[] = {0x48, 0x7c, 0x278};
    for (uint32_t at : seOffsets) {
        uint32_t value = ~0u;
        int result = observerRead(maps, 1, at, &value);
        kprintf("XSE0 SERIAL offset=%x rc=%d value=%x\n", at, result, value);
    }
    const uint64_t physical[] = {0x0f120000, 0x0f1a1000};
    const unsigned bytes[] = {0x4000, 0x2000};
    const unsigned firstPin[] = {32, 161};
    for (unsigned group = 0; group < 2; ++group) {
        auto *descriptor = IOMemoryDescriptor::withPhysicalAddress(physical[group], bytes[group], kIODirectionIn);
        auto *map = descriptor ? descriptor->map(kIOMapInhibitCache) : nullptr;
        if (map) {
            for (unsigned offset = 0; offset < bytes[group]; offset += 0x1000) {
                auto *pin = reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress() + offset);
                __asm__ volatile("dsb sy" ::: "memory");
                kprintf("XSE0 PIN gpio=%u config=%x io=%x\n", firstPin[group] + offset/0x1000, pin[0], pin[1]);
            }
            map->release();
        } else {
            kprintf("XSE0 PIN_MAP group=%u unavailable=1\n", group);
        }
        if (descriptor) descriptor->release();
    }
    kprintf("XSE0 RESULT engine=0 gpio-writes=0 spi-commands=0\n");
}

class TouchRegisters {
    IOMemoryDescriptor *descriptor = nullptr;
    IOMemoryMap *mapping = nullptr;
    uint32_t bytes;
public:
    TouchRegisters(uint64_t physical, uint32_t size) : bytes(size) {
        descriptor = IOMemoryDescriptor::withPhysicalAddress(physical, size, kIODirectionInOut);
        if (descriptor) mapping = descriptor->map(kIOMapInhibitCache);
    }
    ~TouchRegisters() {
        if (mapping) mapping->release();
        if (descriptor) descriptor->release();
    }
    bool valid() const { return mapping != nullptr; }
    uint32_t read(uint32_t at) const {
        if (!mapping || (at & 3) || at >= bytes) return ~0u;
        auto *word = reinterpret_cast<const volatile uint32_t *>(mapping->getVirtualAddress() + at);
        __asm__ volatile("dsb sy" ::: "memory");
        uint32_t value = *word;
        __asm__ volatile("dsb sy" ::: "memory");
        return value;
    }
    void write(uint32_t at, uint32_t value) {
        if (!mapping || (at & 3) || at >= bytes) return;
        auto *word = reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress() + at);
        __asm__ volatile("dsb sy" ::: "memory");
        *word = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    bool set(uint32_t at, uint32_t value, uint32_t mask = ~0u) {
        write(at, value);
        uint32_t actual = read(at);
        kprintf("XTOUCHSET offset=%x requested=%x actual=%x mask=%x\n", at, value, actual, mask);
        return actual != ~0u && (actual & mask) == (value & mask);
    }
};

static uint32_t touchRegionRead(void *cookie, uint32_t at) {
    return static_cast<TouchRegisters *>(cookie)->read(at);
}
static void touchRegionWrite(void *cookie, uint32_t at, uint32_t value) {
    static_cast<TouchRegisters *>(cookie)->write(at, value);
}

static bool touchSpiPrepare(TouchInspectionMaps *maps, bool appsOwner = false)
{
    uint32_t dfs = ~0u, level0 = ~0u;
    bool clock = !observerRead(maps, 0, 0x18028, &dfs) && (dfs & 1) &&
        !observerRead(maps, 0, 0x18030, &level0) && level0 == 1;
    if (!clock || !gpiObserveSerialEngine(maps, "board-preflight")) return false;
    TouchRegisters db(0x81c60000, 0x20000);
    TouchRegisters rsc(0x16520000, 0x10000);
    TouchRegisters pins(0x0f120000, 0x4000);
    TouchRegisters reset(0x0f1a1000, 0x2000);
    TouchRegisters se(0x00a80000, 0x1000);
    if (!db.valid() || !rsc.valid() || !pins.valid() || !reset.valid() || !se.valid()) return false;

    peripheral_io dbIo = {&db, touchRegionRead, nullptr, nullptr};
    peripheral_io rscIo = {&rsc, touchRegionRead, touchRegionWrite, gccDelay};
    const char *rails[] = {"ldob12", "ldob14"};
    const uint32_t expected[] = {0x40b00, 0x41800};
    const unsigned mv[] = {1800, 3200};
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t address = 0;
        int found = rpmh_vrm_address(&dbIo, 0x20000, rails[i], &address);
        if (found || address != expected[i]) return false;
        rpmh_result result = {};
        int status = sm8750_rpmh_vrm_enable(&rscIo, address, mv[i], &result);
        kprintf("XGPU XTOUCHPOWER rail=%s address=%x mv=%u rc=%d hw=%x tcs=%u status=%x ack=%x/%x/%x\n",
            rails[i], address, mv[i], status, result.hardware, result.tcs, result.status,
            result.command[0], result.command[1], result.command[2]);
        if (status) return false;
    }
    IOSleep(50);
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t at = i * 0x1000, old = pins.read(at);
        if (old == ~0u || (old & 0x3cu) || (!appsOwner && (old & 0x1000u)) ||
            (appsOwner && !(old & 0x800u))) return false;
        // Stock default pinctrl explicitly requires qcom,apps. Pinned
        // pinctrl-msm.c maps that to EGPIO_ENABLE bit12 with owner value1.
        // Preserve hardware/reserved bits; select SE0 function1 and 6mA.
        uint32_t config = (old & ~0x3ffu) | 0x85u | (appsOwner ? 0x1000u : 0u);
        if (!pins.set(at, config)) return false;
        kprintf("XTOUCHPIN gpio=%u config=%x\n", 32 + i, config);
        if (appsOwner) kprintf("XTOUCHOWNER gpio=%u before=%u after=%u egpio-present=1\n",
            32 + i, !!(old & 0x1000u), !!(pins.read(at) & 0x1000u));
    }

    // Qualified downstream GENI initialization, with existing GPI mode adopted.
    const uint32_t active = se.read(0x40);
    if (active == ~0u || (active & 0x1001u)) return false;
    bool defaults = se.set(0x28, se.read(0x28) | 0x7f) &&
        se.set(0xe30, se.read(0xe30) | 15) && se.set(0x24, 0x7f);
    if (!defaults) return false;
    // Pinned qcom-geni-se.c geni_se_io_init() writes FORCE_DEFAULT once;
    // it does not require the trigger to retain 1. v58 read back 0 here.
    se.write(0x20, 1);
    IODelay(1);
    uint32_t force = se.read(0x20), status = se.read(0x40);
    bool forceIdle = force != ~0u && status != ~0u && !(status & 0x1001u) &&
        se.read(0x24) == 0x7f && (se.read(0x28) & 0x7f) == 0x7f;
    kprintf("XGPU XTOUCHFORCE issued=1 readback=%x status=%x idle=%u retained-bit-required=0\n", force, status, forceIdle);
    bool serial = forceIdle && se.set(0xe1c, 0) &&
        se.set(0x644, se.read(0x644) & ~1u) &&
        se.set(0x258, se.read(0x258) | 1u) && se.set(0xe18, se.read(0xe18) | 15u);
    kprintf("XGPU XTOUCHSERIAL prepared=%u source=TCXO max-hz=9600000\n", serial);
    if (!serial) return false;

    uint32_t resetCtl = reset.read(0), attentionCtl = reset.read(0x1000);
    if (resetCtl == ~0u || attentionCtl == ~0u || (resetCtl & 0x103cu) || (attentionCtl & 0x103cu))
        return false;
    bool gpio = reset.set(0x1000, attentionCtl & ~0x3ffu) &&
        reset.set(4, 0, 2) && reset.set(0, (resetCtl & ~0x3ffu) | 0x200u);
    if (!gpio) return false;
    IOSleep(10);
    if (!reset.set(4, 2, 2)) return false;
    IOSleep(200);
    kprintf("XGPU XTOUCHRESET ready=1 reset=%x attention=%x active-ms=10 wait-ms=200\n",
        reset.read(4), reset.read(0x1004));
    return true;
}

static void touchInspectRun(unsigned enabled){
    TouchInspectionMaps maps={};sm8750_spi_snapshot snap={};
    maps.desktopActive = true;
    maps.compactTrace = true;
    maps.quietSequence = true;
    sm8750_spi_observer io={&maps,observerRead};
    kprintf("XTOUCH BEGIN mode=%u reset-probe=%u spi-probe=%u\n",enabled,enabled>=21,enabled==21 || enabled>=24);
    if(enabled>=2){
        peripheral_io gcc={&maps,gccRead,gccVoteWrite,gccDelay};uint32_t before=0,after=0;
        int vote=enabled>=20 ? sm8750_spi_clock_vote_engine(&gcc,0,&before,&after) :
            sm8750_spi_clock_vote(&gcc,&before,&after);
        xuanyuan_touch_diag[1] = (uint32_t)vote;
        xuanyuan_touch_diag[0] = 4;
        kprintf("XGPU XTOUCH VOTE rc=%d before=%x after=%x\n",vote,before,after);
        if(vote){for(unsigned i=0;i<4;i++){if(maps.map[i])maps.map[i]->release();if(maps.descriptor[i])maps.descriptor[i]->release();}return;}
        IODelay(1000);
    }
    int result=enabled>=20 ? sm8750_spi_inspect_engine(&io,0,&snap) :
        sm8750_spi_inspect(&io,&snap);
    xuanyuan_touch_diag[2] = (uint32_t)result;
    xuanyuan_touch_diag[0] = 5;
    kprintf("XGPU XTOUCH RESULT rc=%d votes=%x branches=%x/%x/%x/%x/%x se-reads=%u status=%x disable=%x fw=%x hw=%x\n",
        result,snap.vote,snap.branch[0],snap.branch[1],snap.branch[2],snap.branch[3],snap.branch[4],
        snap.se_reads,snap.status,snap.if_disable,snap.firmware,snap.hw);
    if (result == 0 && enabled >= 21) {
        const bool prep = touchSpiPrepare(&maps, enabled>=25);
        xuanyuan_touch_diag[3] = prep ? 1u : 0u;
        xuanyuan_touch_diag[0] = 6;
        if (!prep) {
            kprintf("XGPU XSPI4 BOARD refused=1\n");
            result = -1;
        }
    }
    if (result == 0 && enabled == 20) {
        touchPeerPrerequisites(&maps);
        touchSe0Diagnostic(&maps);
    }
    else if (result == 0 && enabled >= 7 && enabled <= 10) gpiDeliveryProbe(&maps, enabled);
    else if (result == 0 && enabled >= 3) {
        const bool gok = enabled < 12 || gpiDeliveryProbe(&maps, 8);
        xuanyuan_touch_diag[4] = gok ? 1u : 0u;
        xuanyuan_touch_diag[0] = 7;
        if (gok) { xuanyuan_touch_diag[0] = 8; inspectGpiAndStream(&maps, enabled); }
    }
    for(unsigned i=0;i<4;i++){if(maps.map[i])maps.map[i]->release();if(maps.descriptor[i])maps.descriptor[i]->release();}
}

static void xuanyuan_touch_s3910_worker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "xuanyuan-touch-s3910");
    xuanyuan_touch_diag[0] = 2;
    bool hidReady = false;
    for (unsigned attempt = 0; attempt < 480; ++attempt) {
        if (xuanyuan_touch_hid_ready()) {
            hidReady = true;
            break;
        }
        IOSleep(500);
    }
    kprintf("XGPU XTOUCH S3910 worker begin hid-ready=%u\n", hidReady ? 1u : 0u);
    if (hidReady) {
        xuanyuan_touch_diag[0] = 3;
        xuanyuan_touch_diag[5] = 1;
        touchInspectRun(32);
    } else {
        kprintf("XGPU XTOUCH S3910 refused=hid-not-ready\n");
    }
    (void)thread_terminate(current_thread());
}

extern "C" void xuanyuan_touch_s3910_start(void)
{
    unsigned enabled = 0;
    if (!((PE_parse_boot_argn("xt", &enabled, sizeof(enabled)) && enabled == 1) ||
          (PE_parse_boot_argn("xuanyuan-touch", &enabled, sizeof(enabled)) && enabled == 1)))
        return;
    static bool attempted = false;
    if (__atomic_exchange_n(&attempted, true, __ATOMIC_ACQ_REL))
        return;
    thread_t worker = THREAD_NULL;
    xuanyuan_touch_diag[0] = 1;
    if (kernel_thread_start(xuanyuan_touch_s3910_worker, nullptr, &worker) == KERN_SUCCESS) {
        thread_deallocate(worker);
        kprintf("XGPU XTOUCH S3910 armed\n");
    } else {
        kprintf("XGPU XTOUCH S3910 worker-start=0\n");
    }
}
