// SPDX-License-Identifier: BSD-2-Clause-Patent
// Plan before any SMMU write. Interface register facts: ARM SMMUv2.
struct UfsSmmuPlan {
  unsigned slot = 0xffffffffU, bank = 0, pages = 0;
  uint32_t smr = 0, s2cr = 0;
  bool reuse = false;
  const char *error = nullptr;
};
// ARM IHI 0062D.c sections 1.6 and 3.7: VA64=0 still rejects inputs above
// 32 bits with SCTLR.M=0. With VA64=1 the bypass range is bounded by all
// three hardware widths, not TCR2.PASize (which only limits translation).
static unsigned ufsSmmuAddressBits(unsigned code)
{
  switch (code) {
    case 0: return 32; case 1: return 36; case 2: return 40;
    case 3: return 42; case 4: return 44; case 5: return 48;
    default: return 0;
  }
}
// One attempt with a given context bank (counted from the top). The caller falls back to lower banks when this one is held by another stream.
template <class Read>
static UfsSmmuPlan planUfsSmmuBank(uint16_t stream, uint64_t dma, uint64_t bytes, Read read, unsigned bankFromTop)
{
  UfsSmmuPlan p;
  uint32_t idr0 = read(0x20), idr2 = read(0x28);
  unsigned count = idr0 & 255;
  // This takeover uses legacy valid bits. Extended IDs are safe only while
  // the firmware leaves the legacy stream format selected.
  if (!(idr0 & (1U << 27)) || ((idr0 & (1U << 8)) && (read(0) & (1U << 3)))) {
    p.error = "unsupported legacy SMMU stream format"; return p;
  }
  if (!(idr0 & (1U << 30)) || !(idr2 & (1U << 12))) {
    p.error = "SMMU AArch64 stage 1 unsupported"; return p;
  }
  for (unsigned shift = 0; shift <= 8; shift += 4) {
    unsigned bits = ufsSmmuAddressBits((idr2 >> shift) & 15);
    if (!bits || !bytes || dma >= (1ULL << bits) || bytes > (1ULL << bits) - dma) {
      p.error = "DMA exceeds SMMU address width"; return p;
    }
  }
  uint32_t idr1 = read(0x24);
  unsigned banks = idr1 & 255;
  p.pages = 1U << (((idr1 >> 28) & 7) + 1);
  if ((idr1 >> 31) || !count || p.pages > 128 || banks < 2 || banks > 128) {
    p.error = "unsupported SMMU geometry"; return p;
  }
  if (count > 128) count = 128; // Firmware's reliably accessible groups only.
  if (bankFromTop >= banks - 1) {p.error = "no free context bank"; return p;}
  p.bank = banks - 1 - bankFromTop;
  uint64_t foreignBanks[2] = {};
  for (unsigned i = 0; i < count; ++i) {
    const uint32_t smr = read(0x800 + 4 * i);
    if (!(smr & 0x80000000U)) {
      if (!p.reuse) p.slot = i;
      continue;
    }
    const uint32_t s2cr = read(0xc00 + 4 * i);
    const uint32_t mask = (smr >> 16) & 0x7fff;
    const bool match = ((smr ^ stream) & 0xffff & ~mask) == 0;
    const unsigned mappedBank = s2cr & 255;
    if (match) {
      if (p.reuse || mask || mappedBank >= banks || s2cr != mappedBank) {
        p.slot = i; p.smr = smr; p.s2cr = s2cr;
        p.error = "conflicting UFS stream mapping"; return p;
      }
      // Firmware may have left this stream on any valid bank. Check that
      // bank against the whole stream table, including earlier slots.
      p.reuse = true;
      p.slot = i;
      p.bank = mappedBank;
    } else if (((s2cr >> 16) & 3) == 0 && mappedBank < banks) {
      foreignBanks[mappedBank / 64] |= 1ULL << (mappedBank % 64);
    }
  }
  if (foreignBanks[p.bank / 64] & (1ULL << (p.bank % 64))) {
    p.error = p.reuse ? "UFS firmware context bank shared" : "reserved context bank already used";
    return p;
  }
  // A bank that is already ours (stream 0x60 -> this bank) is repaired to bypass by
  // configureUfsSmmu: the firmware left stage-1 translation on (SCTLR.M=1, hardware
  // 2026-10-23: SCTLR[1]=0x3454599d). Only refuse a bank another stream is actively
  // translating; our own stream's bank is quiesced before we touch it.
  uint32_t sctlr = read((p.pages + p.bank) * 4096);
  if (!p.reuse && (sctlr & 1)) {
    p.error = "reserved context bank not bypass"; return p;
  }
  if (p.slot == 0xffffffffU) p.error = "no free stream-match group";
  return p;
}

// The UFS stream's context bank: the top bank first. A stream mapping left behind by an earlier run (or by another OS that used the SMMU before a
// warm reset) can still point another stream at that bank; rather than refuse to boot, the next banks down are tried, each held to the same checks
// (no other valid stream maps it, translation off). Any other refusal (a conflicting mapping of our own stream, no free group, unsupported geometry)
// is final and is reported as the first attempt saw it.
template <class Read>
static UfsSmmuPlan planUfsSmmu(uint16_t stream, uint64_t dma, uint64_t bytes, Read read)
{
  enum {kBankAttempts = 8};
  UfsSmmuPlan first = planUfsSmmuBank(stream, dma, bytes, read, 0);
  if (!first.error) return first;
  // "conflicting" is retried too: our own stream may already sit on a lower bank from an earlier run that had to fall back.
  auto retryable = [](const char *e) {
    return !__builtin_strcmp(e, "reserved context bank already used") || !__builtin_strcmp(e, "reserved context bank not bypass") ||
           !__builtin_strcmp(e, "conflicting UFS stream mapping");
  };
  if (!retryable(first.error)) return first;
  for (unsigned attempt = 1; attempt < kBankAttempts; ++attempt) {
    UfsSmmuPlan next = planUfsSmmuBank(stream, dma, bytes, read, attempt);
    if (!next.error) return next;
    if (!retryable(next.error)) break;
  }
  return first;
}

// The caller must first quiesce the UFS queue. The planner refuses other
// streams sharing this bank and enabled translation; no live context is
// disabled here. Write callbacks must complete an MMIO barrier before return.
template <class Read, class Write>
static const char *configureUfsSmmu(const UfsSmmuPlan &p, uint16_t stream, Read read, Write write)
{
  if (p.error) return p.error;
  const unsigned cb = (p.pages + p.bank) * 4096;
  const unsigned smrOffset = 0x800 + 4 * p.slot;
  const unsigned s2crOffset = 0xc00 + 4 * p.slot;
  const unsigned cbarOffset = 0x1000 + 4 * p.bank;
  const unsigned cba2rOffset = 0x1800 + 4 * p.bank;
  const uint32_t oldSmr = read(smrOffset), oldS2cr = read(s2crOffset);
  const uint32_t oldSctlr = read(cb), oldCbar = read(cbarOffset), oldCba2r = read(cba2rOffset);
  const uint32_t exactSmr = 0x80000000U | stream;
  if (p.reuse ? (oldSmr != exactSmr || oldS2cr != p.bank)
              : ((oldSmr & 0x80000000U) || (oldSctlr & 1))) {
    return "SMMU route changed before configuration";
  }

  auto fail = [&](const char *error) {
    // Retire a newly published stream before restoring its unused slot or
    // bank. A failed withdrawal quarantines the slot and context until reset.
    if (!p.reuse && read(smrOffset) != oldSmr) {
      write(smrOffset, oldSmr);
      if (read(smrOffset) != oldSmr) return "SMMU stream withdrawal unverified";
    }
    if (!p.reuse && read(s2crOffset) != oldS2cr) write(s2crOffset, oldS2cr);
    if (!p.reuse && read(s2crOffset) != oldS2cr) return "SMMU stream restore unverified";

    // An inherited enabled context can hold firmware-owned translations.
    // If its attributes changed, leave it quiesced until reset.
    if ((oldSctlr & 1) && (read(cbarOffset) != oldCbar || read(cba2rOffset) != oldCba2r)) {
      return "SMMU inherited context quiesced";
    }
    if (read(cbarOffset) != oldCbar) write(cbarOffset, oldCbar);
    if (read(cba2rOffset) != oldCba2r) write(cba2rOffset, oldCba2r);
    if (read(cbarOffset) != oldCbar || read(cba2rOffset) != oldCba2r) {
      return "SMMU context restore unverified";
    }
    if (read(cb) != oldSctlr) write(cb, oldSctlr);
    return read(cb) == oldSctlr ? error : "SMMU context restore unverified";
  };

  // The caller quiesced this stream before changing its context attributes.
  write(cb, 0);
  if (read(cb) != 0) return fail("SMMU bypass disable readback");
  if (read(cba2rOffset) != 1) write(cba2rOffset, 1);
  write(cbarOffset, 0x10000);
  if (read(cba2rOffset) != 1 || read(cbarOffset) != 0x10000 || read(cb) != 0) {
    return fail("SMMU VA64 bypass readback");
  }
  if (!p.reuse) {
    write(s2crOffset, p.bank);
    if (read(s2crOffset) != p.bank) return fail("SMMU stream context readback");
    write(smrOffset, exactSmr);
  }
  if (read(smrOffset) != exactSmr || read(s2crOffset) != p.bank) {
    return fail("SMMU stream mapping readback");
  }
  return nullptr;
}
