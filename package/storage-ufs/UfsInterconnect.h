// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Sm8750Rpmh.h"

static bool hostVoteUfsInterconnect ()
{
  UfsLinkProfile profile = {};
  if (read32 (gHost.hc, 0x58) || !hostReadLinkProfile (profile, "interconnect") || profile.mode != 0x11 ||
      profile.attributes[UfsRxGear] != 5 || profile.attributes[UfsTxGear] != 5 ||
      profile.attributes[UfsRxLanes] != 2 || profile.attributes[UfsTxLanes] != 2 ||
      profile.attributes[UfsHsSeries] != 2)
    return false;

  OSSharedPtr<IOMemoryMap> commandDbMap, controllerMap;
  const uintptr_t commandDb = mapPhys (0x81c60000, Sm8750CmdDbBytes, commandDbMap);
  const uintptr_t controller = mapPhys (0x16520000, 0x10000, controllerMap);
  if (!commandDb || !controller) return false;

  const auto read = [] (void *cookie, uint32_t offset) {
    return read32 (reinterpret_cast<uintptr_t> (cookie), offset);
  };
  const Sm8750RpmhIo dbIo = {reinterpret_cast<void *> (commandDb), read, nullptr, nullptr};
  const Sm8750RpmhIo drv2 = {reinterpret_cast<void *> (controller), read,
    [] (void *cookie, uint32_t offset, uint32_t value) {
      write32 (reinterpret_cast<uintptr_t> (cookie), offset, value);
    },
    [] (void *, unsigned us) { IODelay (us); }};

  auto *db = static_cast<Sm8750CmdDb *> (IOMalloc (sizeof (Sm8750CmdDb)));
  if (!db) return false;
  int status = Sm8750CmdDbCopy (&dbIo, db);
  // Mainline's UFS-to-DDR requests on this board, ordered by virtual clock
  // domain. The last resource in each domain commits the accumulated votes.
  constexpr uint16_t full = Sm8750RpmhBcmVoteMask;
  constexpr struct {
    const char *name;
    uint32_t address, unit;
    uint16_t width, average, peak;
    uint8_t vcd;
  } votes[] = {
#if defined(BH547_UFS_INTERCONNECT_DDR)
    {"MC0", 0x50000, 4800000, 16, full, full, 0},
    {"SH1", 0x50008, 4800000, 64, 0, 1, 1},
    {"SH0", 0x50004, 4800000, 64, full, full, 1},
#endif
    {"SN2", 0x50018, 530000, 16, full, full, 3},
    {"SN0", 0x50010, 530000, 16, full, full, 3},
#if defined(BH547_UFS_INTERCONNECT_DDR)
    {"ACV", 0x50068, 1, 0, 0, 1, 13},
#endif
  };
  constexpr unsigned count = sizeof (votes) / sizeof (votes[0]);
  static_assert (count <= Sm8750RpmhMaxCommands);
  Sm8750RpmhCmd commands[count] = {};
  uint32_t waitMask = 0;
  for (unsigned i = 0; i < count && status == Sm8750RpmhOk; ++i) {
    const auto &vote = votes[i];
    uint32_t address, unit;
    uint16_t width;
    uint8_t vcd;
    status = Sm8750CmdDbBcm (db, vote.name, &address, &unit, &width, &vcd);
    if (status == Sm8750RpmhOk && (address != vote.address || unit != vote.unit ||
                                  width != vote.width || vcd != vote.vcd))
      status = Sm8750RpmhCorrupt;
    if (status == Sm8750RpmhOk) {
      const bool commit = i + 1 == count || vote.vcd != votes[i + 1].vcd;
      if (commit) waitMask |= 1u << i;
      commands[i] = {address, Sm8750BcmCommand (commit, true, vote.average, vote.peak)};
    }
  }
  IOFree (db, sizeof (Sm8750CmdDb));
  if (status != Sm8750RpmhOk) {
    kprintf ("XGPU UFSICC command-db rc=%d\n", status);
    return false;
  }

  Sm8750RpmhResult result = {};
  status = Sm8750RpmhWriteActive (&drv2, commands, count, waitMask, &result);
#if defined(BH547_UFS_INTERCONNECT_DDR)
  constexpr unsigned sn2 = 3, sn0 = 4;
  kprintf ("XGPU UFSICC ddr rc=%d mc0=%x sh1=%x sh0=%x acv=%x wait=%x\n",
           status, commands[0].data, commands[1].data, commands[2].data, commands[5].data, waitMask);
#else
  constexpr unsigned sn2 = 0, sn0 = 1;
#endif
  kprintf ("XGPU UFSICC rc=%d sn2=%x/%x sn0=%x/%x tcs=%u step=%u status=%x cmd=%x/%x\n",
           status, commands[sn2].addr, commands[sn2].data, commands[sn0].addr, commands[sn0].data,
           result.tcs, result.step, result.status, result.command[sn2], result.command[sn0]);
  return status == Sm8750RpmhOk;
}
