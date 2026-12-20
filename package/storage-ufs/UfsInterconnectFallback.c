// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Sm8750Rpmh.h"

// The storage-only link keeps the inherited votes. The final adapter link
// supplies strong definitions and a single shared lock for apps DRV-2.
__attribute__((weak))
int Sm8750CmdDbCopy(const Sm8750RpmhIo *io, Sm8750CmdDb *db)
{
    (void)io;
    (void)db;
    return Sm8750RpmhUnsupported;
}

__attribute__((weak))
int Sm8750CmdDbBcm(const Sm8750CmdDb *db, const char *name, uint32_t *address, uint32_t *unit,
                   uint16_t *width, uint8_t *vcd)
{
    (void)db;
    (void)name;
    (void)address;
    (void)unit;
    (void)width;
    (void)vcd;
    return Sm8750RpmhUnsupported;
}

__attribute__((weak))
uint32_t Sm8750BcmCommand(int commit, int valid, uint32_t average, uint32_t peak)
{
    (void)commit;
    (void)valid;
    (void)average;
    (void)peak;
    return 0;
}

__attribute__((weak))
int Sm8750RpmhWriteActive(const Sm8750RpmhIo *io, const Sm8750RpmhCmd *commands, unsigned count,
                        uint32_t waitMask, Sm8750RpmhResult *result)
{
    (void)io;
    (void)commands;
    (void)count;
    (void)waitMask;
    (void)result;
    return Sm8750RpmhUnsupported;
}
