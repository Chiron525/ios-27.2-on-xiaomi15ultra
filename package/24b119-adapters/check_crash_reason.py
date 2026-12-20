#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the production SMEM crash-reason code with synthetic firmware bytes."""

import os
from pathlib import Path
import re
import subprocess
import tempfile

source = Path(__file__).with_name('XuanyuanModem.cpp').read_text()
functions = []
for name in ('sanitizeCrashReason', 'captureCrashReason'):
    match = re.search(r'^void ' + name + r'\([^\n]+\)\n\{.*?^\}', source, re.M | re.S)
    if not match:
        raise ValueError(f'Production definition missing: {name}')
    functions.append(match.group())

harness = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

struct QcomSmemPartition {};
struct Modem {
    int smem = 0;
    const volatile uint8_t *local = nullptr, *global = nullptr;
    uint32_t length = 0;
};
static constexpr uint16_t kCrashItem = 421;
static constexpr unsigned QCOM_SMEM_HOST_GLOBAL = 0xfffe;
static bool gCrashCaptured;
static char gCrashReason[192];
static unsigned log_calls;

static const volatile uint8_t *findItem(Modem &m, uint16_t id, uint32_t min,
                                       uint32_t *length, const QcomSmemPartition *global = nullptr)
{
    assert(id == kCrashItem && min == 1);
    *length = m.length;
    return global ? m.global : m.local;
}

static int qcom_smem_partition(int *, unsigned first, unsigned second, QcomSmemPartition *)
{
    assert(first == QCOM_SMEM_HOST_GLOBAL && second == QCOM_SMEM_HOST_GLOBAL);
    return 0;
}

static void kprintf(const char *format, const char *reason)
{
    assert(strcmp(format, "XGPU XBB MPSS crash %s\n") == 0);
    assert(reason == gCrashReason && __atomic_load_n(&gCrashCaptured, __ATOMIC_ACQUIRE));
    ++log_calls;
}

#include "crash_reason_production.inc"

static void expect_capture(Modem modem, const char *expected)
{
    gCrashCaptured = false;
    log_calls = 0;
    captureCrashReason(modem);
    assert(gCrashCaptured && log_calls == 1 && strcmp(gCrashReason, expected) == 0);
    captureCrashReason(modem);
    assert(log_calls == 1 && strcmp(gCrashReason, expected) == 0);
}

int main()
{
    char text[97];
    const uint8_t normal[] = "mpss/assert.c:42(ERR_FATAL)+qmi";
    sanitizeCrashReason(normal, sizeof normal, text);
    assert(strcmp(text, "mpss/assert.c:42(ERR_FATAL)+qmi") == 0);

    const uint8_t mixed[] = {'a', ' ', '\t', '\r', '\n', '=', '"', '\'', 1, 0x1f, 0x7f, 0x80,
                             0xff, 'z', 0, 'x'};
    sanitizeCrashReason(mixed, sizeof mixed, text);
    assert(strcmp(text, "a_______.....z") == 0);
    const uint8_t bounded[] = {'a', 'b'};
    sanitizeCrashReason(bounded, sizeof bounded, text);
    assert(strcmp(text, "ab") == 0);

    uint8_t long_item[110];
    memset(long_item, 'm', sizeof long_item);
    long_item[96] = 'x';
    sanitizeCrashReason(long_item, sizeof long_item, text);
    assert(strlen(text) == 96 && text[96] == '\0');
    for (unsigned i = 0; i < 96; i++) assert(text[i] == 'm');

    const uint8_t empty[] = {0};
    sanitizeCrashReason(empty, sizeof empty, text);
    assert(strcmp(text, "empty") == 0);
    sanitizeCrashReason(empty, 0, text);
    assert(strcmp(text, "empty") == 0);
    sanitizeCrashReason(nullptr, 10, text);
    assert(strcmp(text, "empty") == 0);

    expect_capture({0, bounded, nullptr, sizeof bounded}, "present=1 bytes=2 reason=ab");
    expect_capture({0, nullptr, bounded, sizeof bounded}, "present=1 bytes=2 reason=ab");
    expect_capture({0, empty, nullptr, sizeof empty}, "present=1 bytes=1 reason=empty");
    expect_capture({0, empty, nullptr, 0}, "present=1 bytes=0");
    expect_capture({}, "present=0 bytes=0");
    puts("SMEM crash-reason production checks passed");
}
"""

with tempfile.TemporaryDirectory(prefix='xuanyuan-crash-reason-') as name:
    work = Path(name)
    (work / 'crash_reason_production.inc').write_text('\n\n'.join(functions) + '\n')
    (work / 'test.cpp').write_text(harness)
    binary = work / 'test'
    subprocess.run([
        'clang++', '-std=c++17', '-g', '-Wall', '-Wextra', '-Werror',
        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer',
        str(work / 'test.cpp'), '-o', str(binary),
    ], check=True)
    subprocess.run([str(binary)], check=True, env={
        **os.environ, 'ASAN_OPTIONS': 'detect_leaks=1:halt_on_error=1',
        'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1',
    })
