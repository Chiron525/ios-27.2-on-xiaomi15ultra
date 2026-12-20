// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "ArmSmmu4KStreams.h"

namespace XuanyuanAudioSmmu {

constexpr unsigned MaxStreams = 4;
constexpr uint32_t LegacyValid = 1u << 31;
constexpr uint32_t StreamFault = 2u << 16;
constexpr uint32_t ContextFault = 0xc00001feu;
constexpr unsigned TlbPollBudget = 10000;

struct DmaRoute {
    ArmSmmu4KStream stream;
    uint32_t smr;
    uint32_t s2cr;
};

struct DmaPlan {
    uint32_t id0, id1, id2, control;
    unsigned bank, context, asid, count;
    DmaRoute routes[MaxStreams];
};

inline size_t smrOffset(unsigned slot) { return 0x800 + 4u * slot; }
inline size_t s2crOffset(unsigned slot) { return 0xc00 + 4u * slot; }

// A fresh group may adopt existing exact routes for its own requesters. The
// previous banks are left untouched, even if their firmware still uses them.
// Call while holding the APPS SMMU configuration lease, with the masters idle.
inline ArmSmmu4KStatus planDma(const ArmSmmu4KIo &io, unsigned bank,
                             const uint16_t *streams, unsigned count, DmaPlan &out)
{
    if (!io.read32 || !io.read64 || !streams || count == 0 || count > MaxStreams ||
        (count == 2 && streams[0] == streams[1]))
        return ArmSmmu4KArgument;

    auto read32 = [&](size_t reg, uint32_t &value) {
        return !io.read32(io.cookie, reg, &value) && value != UINT32_MAX;
    };

    DmaPlan plan = {};
    uint32_t globalFault;
    if (!read32(0x20, plan.id0) || !read32(0x24, plan.id1) || !read32(0x28, plan.id2) ||
        !read32(0, plan.control) || !read32(0x48, globalFault))
        return ArmSmmu4KIoError;

    const unsigned banks = plan.id1 & 255u;
    const unsigned slots = plan.id0 & 255u;
    const unsigned pages = 1u << (((plan.id1 >> 28) & 7u) + 1u);
    const unsigned sidBits = (plan.id0 >> 9) & 15u;
    if ((plan.id0 & 0x48000100u) != 0x48000000u || !(plan.id2 & (1u << 12)) ||
        (plan.id1 >> 31) || slots == 0 || slots > 128 || sidBits == 0 ||
        banks > pages || bank < ((plan.id1 >> 16) & 255u) || bank >= banks ||
        io.register_bytes < 2u * pages * 4096u)
        return ArmSmmu4KUnsupported;
    if (globalFault || (plan.control & 0x40fu) != 0x406u)
        return ArmSmmu4KFault;

    const uint32_t sidMask = (1u << sidBits) - 1u;
    for (unsigned i = 0; i < count; ++i) {
        if (streams[i] & ~sidMask) return ArmSmmu4KBadRange;
        plan.routes[i].stream = {slots, streams[i]};
    }

    // Scan all slots before choosing any route. Keep only the highest free
    // slots, so the result is independent of where an inherited route occurs.
    DmaRoute free[MaxStreams] = {};
    unsigned available = 0;
    for (unsigned slot = 0; slot < slots; ++slot) {
        uint32_t smr, s2cr;
        if (!read32(smrOffset(slot), smr) || !read32(s2crOffset(slot), s2cr))
            return ArmSmmu4KIoError;
        const unsigned type = (s2cr >> 16) & 3u;
        if (!(smr & LegacyValid)) {
            if (type == 3) continue;
            if (available < MaxStreams) ++available;
            for (unsigned i = available - 1; i > 0; --i) free[i] = free[i - 1];
            free[0] = {{slot, 0}, smr, s2cr};
            continue;
        }
        if ((!type && (s2cr & 255u) == bank) || type == 3) return ArmSmmu4KBusy;
        const uint32_t mask = (smr >> 16) & 0x7fffu;
        for (unsigned i = 0; i < count; ++i) {
            if ((smr ^ streams[i]) & sidMask & ~mask) continue;
            if (smr != (LegacyValid | streams[i]) || plan.routes[i].stream.slot != slots ||
                (type == 0 && s2cr >= banks) || (type != 0 && s2cr != StreamFault))
                return ArmSmmu4KOverlap;
            plan.routes[i] = {{slot, streams[i]}, smr, s2cr};
        }
    }
    unsigned unused = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (plan.routes[i].stream.slot != slots) continue;
        if (unused == available) return ArmSmmu4KCapacity;
        plan.routes[i] = free[unused++];
        plan.routes[i].stream.sid = streams[i];
    }

    // ArmSmmu4K uses one eight-bit ASID per normal region. Observe both TTBRs
    // or CONTEXTIDR before taking an ASID, including firmware-owned banks.
    bool usedAsids[256] = {true};
    for (unsigned i = 0; i < banks; ++i) {
        const unsigned cb = (pages + i) * 4096u;
        uint32_t ctl;
        if (!read32(cb, ctl)) return ArmSmmu4KIoError;
        if (!(ctl & 1u)) continue;
        if (i == bank) return ArmSmmu4KBusy;
        uint32_t format;
        if (!read32(0x1800 + 4u * i, format)) return ArmSmmu4KIoError;
        if (format & 1u) {
            uint64_t ttbr[2];
            if (io.read64(io.cookie, cb + 0x20, &ttbr[0]) || io.read64(io.cookie, cb + 0x28, &ttbr[1]) ||
                ttbr[0] == UINT64_MAX || ttbr[1] == UINT64_MAX)
                return ArmSmmu4KIoError;
            usedAsids[(ttbr[0] >> 48) & 255u] = true;
            usedAsids[(ttbr[1] >> 48) & 255u] = true;
        } else {
            uint32_t contextId;
            if (!read32(cb + 0x34, contextId)) return ArmSmmu4KIoError;
            usedAsids[contextId & 255u] = true;
        }
    }
    for (unsigned i = 1; i < 256; ++i) {
        if (!usedAsids[i]) { plan.asid = i; break; }
    }
    if (!plan.asid) return ArmSmmu4KCapacity;

    plan.bank = bank;
    plan.context = (pages + bank) * 4096u;
    plan.count = count;
    uint32_t fault;
    if (!read32(plan.context + 0x58, fault)) return ArmSmmu4KIoError;
    if (fault & ContextFault) return ArmSmmu4KFault;
    out = plan;
    return ArmSmmu4KSuccess;
}

// Check the complete plan again before touching registers. Publish an exact
// match only after its S2CR faults, so an uninitialized bank is unreachable.
inline ArmSmmu4KStatus stageFaultRoutes(const ArmSmmu4KIo &io, const DmaPlan &plan)
{
    if (!io.write32 || !io.barrier || plan.count == 0 || plan.count > MaxStreams)
        return ArmSmmu4KArgument;
    uint16_t sids[MaxStreams] = {};
    for (unsigned i = 0; i < plan.count; ++i) sids[i] = plan.routes[i].stream.sid;
    DmaPlan actual = {};
    auto status = planDma(io, plan.bank, sids, plan.count, actual);
    if (status != ArmSmmu4KSuccess) return status;
    if (plan.id0 != actual.id0 || plan.id1 != actual.id1 || plan.id2 != actual.id2 ||
        plan.control != actual.control || plan.context != actual.context || plan.asid != actual.asid)
        return ArmSmmu4KStateMismatch;
    for (unsigned i = 0; i < plan.count; ++i) {
        const auto &a = actual.routes[i];
        const auto &b = plan.routes[i];
        if (a.stream.slot != b.stream.slot || a.smr != b.smr || a.s2cr != b.s2cr)
            return ArmSmmu4KStateMismatch;
    }

    auto publish = [&](size_t offset, uint32_t target) {
        uint32_t observed;
        return !io.write32(io.cookie, offset, target) && !io.barrier(io.cookie) &&
               !io.read32(io.cookie, offset, &observed) && observed == target;
    };
    bool blocked = true;
    for (unsigned i = 0; i < plan.count; ++i) {
        const auto &s = plan.routes[i].stream;
        if (!publish(s2crOffset(s.slot), StreamFault)) {
            // A failed write may have reached hardware. Try once to block it
            // and still report failure. The caller keeps the masters stopped.
            (void)publish(s2crOffset(s.slot), StreamFault);
            blocked = false;
            continue;
        }
        if (!publish(smrOffset(s.slot), LegacyValid | s.sid)) blocked = false;
    }
    return blocked ? ArmSmmu4KSuccess : ArmSmmu4KIoError;
}

enum class DmaPhase { New, Parked, Active, Quarantined };

struct DmaDomain {
    DmaPlan plan;
    ArmSmmu4KStreamState streams;
    DmaPhase phase;
};

// Drivers hold the shared configuration lease and keep every master idle.
// The caller publishes and audits its tables and installs the fault handlers
// before permitting this transition. Bind only after all routes are FAULT.
inline ArmSmmu4KStatus activateDma(const ArmSmmu4KIo &io, DmaDomain &domain,
                                 ArmSmmu4KContextConfig &context)
{
    const auto &plan = domain.plan;
    if (plan.count == 0 || plan.count > MaxStreams || domain.phase != DmaPhase::Parked)
        return ArmSmmu4KStateMismatch;
    uint16_t sids[MaxStreams] = {};
    ArmSmmu4KStream routes[MaxStreams] = {};
    for (unsigned i = 0; i < plan.count; ++i) {
        routes[i] = plan.routes[i].stream;
        sids[i] = routes[i].sid;
    }
    // A different driver can claim an ASID while this bank is parked. Choose
    // it again under the same configuration lock before restoring TTBR0.
    DmaPlan fresh = {};
    auto status = planDma(io, plan.bank, sids, plan.count, fresh);
    if (status != ArmSmmu4KSuccess) return status;
    if (fresh.id0 != plan.id0 || fresh.id1 != plan.id1 || fresh.id2 != plan.id2 ||
        fresh.control != plan.control || fresh.context != plan.context)
        return ArmSmmu4KStateMismatch;
    for (unsigned i = 0; i < plan.count; ++i) {
        const auto &r = fresh.routes[i];
        if (r.stream.slot != routes[i].slot || r.smr != (LegacyValid | sids[i]) || r.s2cr != StreamFault)
            return ArmSmmu4KStateMismatch;
    }

    ArmSmmu4KStreamResult observed;
    status = ArmSmmu4KCheckFaultedStreams(&io, routes, plan.count, plan.bank, &observed);
    if (status != ArmSmmu4KSuccess) return status;

    context.id0 = plan.id0;
    context.id2 = plan.id2;
    context.asid = fresh.asid;
    domain.streams = {};
    ArmSmmu4KProgramResult programmed;
    domain.phase = DmaPhase::Quarantined;
    status = ArmSmmu4KProgramDisabledContext(&io, plan.bank, &context, TlbPollBudget, &programmed);
    if (status != ArmSmmu4KSuccess) return status;
    status = ArmSmmu4KAttachStreams(&io, &domain.streams, routes, plan.count, plan.bank, &context, &observed);
    if (status != ArmSmmu4KSuccess) {
        // The stream helper contains affected slots on failure. Keep every
        // allocation and context reference even if disable is confirmed.
        if (ArmSmmu4KCheckFaultedStreams(&io, routes, plan.count, plan.bank, &observed) == ArmSmmu4KSuccess)
            (void)ArmSmmu4KDisableOwnedContext(&io, plan.bank, &context, TlbPollBudget, &programmed);
        return status;
    }
    domain.plan.asid = fresh.asid;
    domain.phase = DmaPhase::Active;
    return ArmSmmu4KSuccess;
}

// Stop new requests on the owned routes. Keep the context and allocations
// intact because an earlier DMA request may still be in flight.
inline ArmSmmu4KStatus quarantineActiveDma(const ArmSmmu4KIo &io, DmaDomain &domain)
{
    if (domain.phase != DmaPhase::Active) return ArmSmmu4KStateMismatch;
    domain.phase = DmaPhase::Quarantined;
    ArmSmmu4KStreamResult faulted;
    auto status = ArmSmmu4KFaultStreams(&io, &domain.streams, &faulted);
    if (status != ArmSmmu4KSuccess) return status;
    return faulted.streams_faulted == domain.plan.count ? ArmSmmu4KSuccess : ArmSmmu4KStateMismatch;
}

// The controller must stop accepting work, drain its queues, and halt DMA
// before calling this. Do not reset or release it if this step fails.
inline ArmSmmu4KStatus parkDma(const ArmSmmu4KIo &io, DmaDomain &domain,
                             const ArmSmmu4KContextConfig &context)
{
    auto status = quarantineActiveDma(io, domain);
    if (status != ArmSmmu4KSuccess) return status;
    ArmSmmu4KProgramResult stopped;
    status = ArmSmmu4KDisableOwnedContext(&io, domain.plan.bank, &context, TlbPollBudget, &stopped);
    if (status != ArmSmmu4KSuccess) return status;
    if (!stopped.disabled_verified || !stopped.tlb_synchronized) return ArmSmmu4KStateMismatch;
    domain.phase = DmaPhase::Parked;
    return ArmSmmu4KSuccess;
}

} // namespace XuanyuanAudioSmmu
