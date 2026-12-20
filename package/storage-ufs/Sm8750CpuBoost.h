// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// SM8750 Oryon CPU frequency booster via CPUCP SCMI (qcom,cpucp-v2 + arm,scmi-shmem).
// Verified DT/iomem on Xiaomi 15 Ultra (xuanyuan):
//   scmi-shmem@0        = 0x17b4e000 (size 0x200)
//   qcom,cpucp tx_base  = 0x17830000 (size 0x300), channel 0 doorbell at +0x104
//   SCMI proto 0x13     = Perf v4.0 (0x40000) using level_index (0..15)
//     Domain 0 (cpu0..5): 384.0 MHz .. 3,532.8 MHz (idx 13 = 3,072.0 MHz)
//     Domain 1 (cpu6..7): 1,017.6 MHz .. 4,320.0 MHz (idx 13 = 4,089.6 MHz)

static uint64_t cpuBenchLoopUs (uint32_t iters)
{
  uint64_t acc = 0;
  uint32_t cnt = iters;
  const uint64_t t0 = timerTicks ();
  __asm__ volatile (
    "1:\n\t"
    "add %0, %0, #1\n\t"
    "subs %w1, %w1, #1\n\t"
    "b.ne 1b\n\t"
    : "+r" (acc), "+r" (cnt)
    :
    : "cc"
  );
  (void) acc;
  return ((timerTicks () - t0) * 1000000ull) / 19200000ull;
}

static bool scmiRingAndWait (volatile uint32_t *shmem, uintptr_t txBase, int dbMode,
                             uint32_t protoId, uint32_t msgId, uint32_t token,
                             const uint32_t *req, unsigned reqWords,
                             uint32_t *resp, unsigned maxRespWords, unsigned *outRespWords)
{
  for (unsigned i = 0; i < maxRespWords; ++i) {
    resp[i] = 0;
  }
  if (outRespWords) {
    *outRespWords = 0;
  }

  const uint64_t waitDeadline = timerTicks () + 5ull * 19200ull;
  while ((shmem[1] & 1u) == 0u && timerTicks () < waitDeadline) {
    __asm__ volatile ("yield" ::: "memory");
  }

  const uint32_t hdr = (msgId & 0xFFu) | ((protoId & 0xFFu) << 10) | ((token & 0x3FFu) << 18);
  shmem[0] = 0;
  shmem[2] = 0;
  shmem[3] = 0;
  shmem[4] = 0;
  shmem[5] = static_cast<uint32_t> (4u * (1u + reqWords));
  shmem[6] = hdr;
  for (unsigned i = 0; i < reqWords; ++i) {
    shmem[7 + i] = req[i];
  }
  __asm__ volatile ("dsb sy" ::: "memory");
  shmem[1] = 0;
  __asm__ volatile ("dsb sy" ::: "memory");

  if (dbMode == 0) {
    *reinterpret_cast<volatile uint32_t *> (txBase + 0x104) = hdr;
  } else if (dbMode == 1) {
    *reinterpret_cast<volatile uint64_t *> (txBase + 0x100) = static_cast<uint64_t> (hdr);
  } else if (dbMode == 2) {
    *reinterpret_cast<volatile uint32_t *> (txBase + 0x100) = 1u;
  } else {
    *reinterpret_cast<volatile uint32_t *> (txBase + 0x104) = 1u;
  }
  __asm__ volatile ("dsb sy" ::: "memory");

  const uint64_t deadline = timerTicks () + 15ull * 19200ull;
  while ((shmem[1] & 1u) == 0u) {
    if (timerTicks () >= deadline) {
      return false;
    }
    __asm__ volatile ("yield" ::: "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");

  const uint32_t respLen = shmem[5];
  unsigned words = (respLen >= 4u) ? (respLen / 4u - 1u) : 0u;
  if (words > maxRespWords) {
    words = maxRespWords;
  }
  for (unsigned i = 0; i < words; ++i) {
    resp[i] = shmem[7 + i];
  }
  if (outRespWords) {
    *outRespWords = words;
  }
  return words > 0;
}

static void xuanyuanCpuBoost ()
{
  struct ScmiOpp {
    uint32_t perfVal;
    uint32_t levelIndex;
  };

  unsigned mode = 1;
  (void) PE_parse_boot_argn ("xcb", &mode, sizeof (mode));

  const uint64_t beforeUs = cpuBenchLoopUs (20000000u);

  OSSharedPtr<IOMemoryMap> shmemMap, txMap;
  const uintptr_t shmemVa = mapPhys (0x17b4e000ull, 0x1000ull, shmemMap);
  const uintptr_t txVa = mapPhys (0x17830000ull, 0x1000ull, txMap);
  if (!shmemVa || !txVa) {
    kprintf ("XGPU CPU SCMI map failed shmem=%p tx=%p\n", (void *) shmemVa, (void *) txVa);
    return;
  }

  auto *shmem = reinterpret_cast<volatile uint32_t *> (shmemVa);
  const uint32_t initStat = shmem[1];
  uint32_t resp[64] = {};
  unsigned respWords = 0;
  uint32_t token = 1;
  int dbMode = -1;

  for (int m = 0; m < 4; ++m) {
    if (scmiRingAndWait (shmem, txVa, m, 0x10u, 0x00u, token++, nullptr, 0, resp, 64, &respWords) &&
        respWords >= 2 && resp[0] == 0u) {
      dbMode = m;
      break;
    }
  }
  if (dbMode < 0) {
    kprintf ("XGPU CPU SCMI FAIL init=0x%x stat=0x%x\n", initStat, shmem[1]);
    return;
  }
  kprintf ("XGPU CPU SCMI base=0x%x db=%d init=0x%x\n", resp[1], dbMode, initStat);

  if (!scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x00u, token++, nullptr, 0, resp, 64, &respWords) ||
      respWords < 2 || resp[0] != 0u) {
    kprintf ("XGPU CPU PERF ver failed rc=%d\n", respWords ? static_cast<int> (resp[0]) : -1);
    return;
  }
  const uint32_t perfVer = resp[1];
  const unsigned entryWords = (perfVer >= 0x40000u) ? 5u : 3u;

  if (!scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x01u, token++, nullptr, 0, resp, 64, &respWords) ||
      respWords < 2 || resp[0] != 0u) {
    kprintf ("XGPU CPU PERF attr failed rc=%d\n", respWords ? static_cast<int> (resp[0]) : -1);
    return;
  }
  const unsigned numDomains = resp[1] & 0xFFFFu;
  kprintf ("XGPU CPU PERF ver=0x%x domains=%u mode=%u\n", perfVer, numDomains, mode);

  const unsigned domLimit = (numDomains < 2u) ? numDomains : 2u;
  for (unsigned d = 0; d < domLimit; ++d) {
    uint32_t req1[1] = { d };
    uint32_t domAttr = 0, limMax = 0, curBefore = 0, curAfter = 0;
    int limRc = -99;

    if (scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x03u, token++, req1, 1, resp, 64, &respWords) &&
        respWords >= 2 && resp[0] == 0u) {
      domAttr = resp[1];
    }
    if (scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x06u, token++, req1, 1, resp, 64, &respWords) &&
        respWords >= 1) {
      limRc = static_cast<int> (resp[0]);
      if (limRc == 0 && respWords >= 3) {
        limMax = resp[1];
      }
    }
    if (scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x08u, token++, req1, 1, resp, 64, &respWords) &&
        respWords >= 2 && resp[0] == 0u) {
      curBefore = resp[1];
    }

    ScmiOpp levels[64] = {};
    unsigned count = 0;
    uint32_t levelIndex = 0;
    for (unsigned page = 0; page < 16u && count < 64u; ++page) {
      uint32_t req2[2] = { d, levelIndex };
      if (!scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x04u, token++, req2, 2, resp, 64, &respWords) ||
          respWords < 2 || resp[0] != 0u) {
        break;
      }
      const unsigned numReturned = resp[1] & 0xFFFu;
      const unsigned numRemaining = (resp[1] >> 16) & 0xFFFFu;
      if (numReturned == 0u) {
        break;
      }
      for (unsigned i = 0; i < numReturned && count < 64u; ++i) {
        const unsigned wordIdx = 2u + i * entryWords;
        if (wordIdx >= respWords) {
          break;
        }
        levels[count].perfVal = resp[wordIdx];
        levels[count].levelIndex = (perfVer >= 0x40000u && (wordIdx + 4u) < respWords)
                                       ? resp[wordIdx + 4u]
                                       : count;
        ++count;
      }
      levelIndex += numReturned;
      if (numRemaining == 0u) {
        break;
      }
    }

    for (unsigned i = 1; i < count; ++i) {
      const ScmiOpp key = levels[i];
      unsigned j = i;
      while (j > 0 && levels[j - 1].perfVal > key.perfVal) {
        levels[j] = levels[j - 1];
        --j;
      }
      levels[j] = key;
    }

    uint64_t fcSetPa = 0, fcGetPa = 0, fcSetDb = 0, fcDbSet = 0, fcDbPreserve = 0;
    uint32_t fcSetAttr = 0, fcSetSz = 0, fcGetSz = 0;
    bool fcHasDb = false;
    uint32_t fcReq[2] = { d, 0x07u };
    if (scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x0bu, token++, fcReq, 2, resp, 64, &respWords) &&
        respWords >= 6 && resp[0] == 0u) {
      fcSetAttr = resp[1];
      fcHasDb = (fcSetAttr & 1u) != 0u;
      fcSetPa = (static_cast<uint64_t> (resp[4]) << 32) | resp[3];
      fcSetSz = resp[5];
      if (fcHasDb && respWords >= 8) {
        fcSetDb = (static_cast<uint64_t> (resp[7]) << 32) | resp[6];
        if (respWords >= 12) {
          fcDbSet = (static_cast<uint64_t> (resp[9]) << 32) | resp[8];
          fcDbPreserve = (static_cast<uint64_t> (resp[11]) << 32) | resp[10];
        }
      }
    }
    fcReq[1] = 0x08u;
    if (scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x0bu, token++, fcReq, 2, resp, 64, &respWords) &&
        respWords >= 6 && resp[0] == 0u) {
      fcGetPa = (static_cast<uint64_t> (resp[4]) << 32) | resp[3];
      fcGetSz = resp[5];
    }

    const bool useIndex = (perfVer >= 0x40000u && ((domAttr >> 25) & 1u) != 0u) ||
                          (count > 0u && curBefore < levels[0].perfVal);
    uint32_t targetArg = 0, targetKhz = 0;
    int setRc = -99;
    if (mode >= 1u && count > 0u) {
      const uint32_t maxBootKhz = (d == 0u) ? 2400000u : 2649600u;
      unsigned tgtIdx = 0u;
      if (mode == 1u) {
        for (unsigned i = 0; i < count; ++i) {
          if (levels[i].perfVal <= maxBootKhz) {
            tgtIdx = i;
          }
        }
      } else {
        tgtIdx = count - 1u;
      }
      targetArg = useIndex ? levels[tgtIdx].levelIndex : levels[tgtIdx].perfVal;
      targetKhz = levels[tgtIdx].perfVal;
      const uint32_t maxArg = useIndex ? levels[count - 1u].levelIndex : levels[count - 1u].perfVal;
      const uint32_t minArg = useIndex ? levels[0].levelIndex : levels[0].perfVal;

      if (limRc == 0 && limMax > 0u && limMax < targetArg) {
        uint32_t reqLim[3] = { d, maxArg, minArg };
        (void) scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x05u, token++, reqLim, 3, resp, 64, &respWords);
      }
      uint32_t reqSet[2] = { d, targetArg };
      if (scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x07u, token++, reqSet, 2, resp, 64, &respWords) &&
          respWords >= 1) {
        setRc = static_cast<int> (resp[0]);
      }

      const uint64_t settle = timerTicks () + 5ull * 19200ull;
      while (timerTicks () < settle) {
        __asm__ volatile ("yield" ::: "memory");
      }

      if (scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x08u, token++, req1, 1, resp, 64, &respWords) &&
          respWords >= 2 && resp[0] == 0u) {
        curAfter = resp[1];
      }

      if ((setRc != 0 || curAfter != targetArg) && fcSetPa != 0 && fcSetSz == 4u && !fcHasDb) {
        OSSharedPtr<IOMemoryMap> fcMap;
        const uintptr_t fcVa = mapPhys (fcSetPa & ~0xFFFull, 0x1000ull, fcMap);
        if (fcVa) {
          *reinterpret_cast<volatile uint32_t *> (fcVa + (fcSetPa & 0xFFFull)) = targetArg;
          __asm__ volatile ("dsb sy" ::: "memory");
          const uint64_t settle2 = timerTicks () + 5ull * 19200ull;
          while (timerTicks () < settle2) {
            __asm__ volatile ("yield" ::: "memory");
          }
          if (scmiRingAndWait (shmem, txVa, dbMode, 0x13u, 0x08u, token++, req1, 1, resp, 64, &respWords) &&
              respWords >= 2 && resp[0] == 0u) {
            curAfter = resp[1];
          }
        }
      }
    } else {
      curAfter = curBefore;
    }

    uint32_t fcGetVal = 0;
    if (fcGetPa != 0 && fcGetSz == 4u) {
      OSSharedPtr<IOMemoryMap> fcGetMap;
      const uintptr_t fcGetVa = mapPhys (fcGetPa & ~0xFFFull, 0x1000ull, fcGetMap);
      if (fcGetVa) {
        fcGetVal = *reinterpret_cast<volatile uint32_t *> (fcGetVa + (fcGetPa & 0xFFFull));
      }
    }

    kprintf ("XGPU CPU D%u attr=0x%x idx=%u cnt=%u cur=%u->%u tgt=%u(%u) set=%d fcv=%u\n",
             d, domAttr, useIndex ? 1u : 0u, count, curBefore, curAfter, targetArg, targetKhz,
             setRc, fcGetVal);
    kprintf ("XGPU CPU D%u FC attr=0x%x set=0x%llx/%u db=0x%llx m=0x%llx/0x%llx get=0x%llx\n",
             d, fcSetAttr, static_cast<unsigned long long> (fcSetPa), fcSetSz,
             static_cast<unsigned long long> (fcSetDb),
             static_cast<unsigned long long> (fcDbSet),
             static_cast<unsigned long long> (fcDbPreserve),
             static_cast<unsigned long long> (fcGetPa));
  }

  const uint64_t afterUs = cpuBenchLoopUs (20000000u);
  kprintf ("XGPU CPU BENCH before_us=%llu after_us=%llu\n",
           static_cast<unsigned long long> (beforeUs),
           static_cast<unsigned long long> (afterUs));
}
