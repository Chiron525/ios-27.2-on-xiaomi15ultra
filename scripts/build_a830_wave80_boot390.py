#!/usr/bin/env python3
"""Build the isolated 24B119 Wave 80 A830 archive and its NativeLegacyDisplay adapters."""
import hashlib
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

BASE = Path("/root/work/xuanyuan-24B119")
UNIXNU_CORE = BASE / "UniXNU-upstream"
WORKSPACE = Path(__file__).resolve().parent
ADAPTERS = Path(os.environ.get("XY_ADAPTERS_DIR", WORKSPACE / "adapters-24B119-wave79c"))
TREE = BASE / "out-xuanyuan-unified/xuanyuan/ios-27.2-24B119/xuanyuan_ipados27/tree"
STAGE = Path(os.environ.get("XY_WAVE74_STAGE", BASE / "stage-24B119-wave74"))
V38 = Path("/root/work/xuanyuan-v38-irq-v44")
BOOT364_A830_SRC = BASE / "boot364-isolated/release/a830-24B119-boot364-out/src"
AUDIO_SRC = BASE / "audio-24B119-wave73-src"
EDITED_SRC = BASE / "a830-24B119-wave74-src"
OUT = Path(os.environ.get("XY_WAVE74_A830_OUT", BASE / "boot390-isolated/release/a830-24B119-boot390-out"))
SRC = OUT / "src"

# isolate.sh binds the audio and A830 source directories to their Boot 390 copies.
WAVE80_OVERLAYS = (
    (AUDIO_SRC, (
        "XuanyuanSensors.cpp",
        "XuanyuanAudioAbi.h", "XuanyuanSpeakerAmp.h", "XuanyuanSpeakerAmp.cpp",
        "XuanyuanAudioOutput.h", "XuanyuanAudioOutput.cpp",
    )),
    (EDITED_SRC, (
        "PianoMca.h", "platform/sm8750/PianoMca.c",
        "XuanyuanAdsp.cpp", "XuanyuanAudioService.cpp",
    )),
    (WORKSPACE / "wave80-boot390-src", (
        "NativeAdrenoPublish.h", "NativeAdrenoPublish.cpp", "NativeAdrenoMemory.cpp",
        "XuanyuanCpuFreq.cpp", "A830Dcvs.h", "A830Dcvs.cpp",
    )),
)
GEN = OUT / "xuanyuan-gpu-inputs"
SMMU = V38 / "adreno-host-deps/smmu-legacy-src"
KITS = V38 / "adreno-compile-tree/kits"
SHIM = V38 / "adreno-compile-tree/build/adreno830/include/shim"
INPUTS = Path("/mnt/d/unixnu/.build/host-inputs/xuanyuan/work/v38-resume/xuanyuan-a830-inputs")
RELOC_HELPER = Path("/mnt/d/unixnu/.build/host-inputs/bh227/relocate-data-to-klddata.py")
IOACCEL_ABI = UNIXNU_CORE / "scripts/data/ioaccelerator-base-abi-24B119.json"
ATH12K_ARCHIVE = Path(os.environ.get("XY_ATH12K_ARCHIVE", BASE / "ath12k-24B119/libAth12kWifi.a")).resolve()
ATH12K_INCLUDE = Path(os.environ.get("XY_ATH12K_INCLUDE", BASE / "ath12k-24B119/Ath12kWifi/include")).resolve()
STORAGE_ARCHIVE = Path(os.environ.get("XY_STORAGE_ARCHIVE", BASE / "storage-24B119-runtime/libXuanyuanStorage.a")).resolve()
AWDL_ENABLED = os.environ.get("XY_ENABLE_AWDL") == "1"
QBT_ARCHIVE = os.environ.get("XY_QBT_ARCHIVE")
QBT_INCLUDE = os.environ.get("XY_QBT_INCLUDE")
QBT_MEMBERS = ("qbt_core.o", "qbt_linux.o", "btqca.o", "qbt_transport.o")
QBB_ARCHIVE = os.environ.get("XY_QBB_ARCHIVE")
QBB_INCLUDE = os.environ.get("XY_QBB_INCLUDE")


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(cmd, **kw):
    return subprocess.run([str(x) for x in cmd], capture_output=True, text=True, **kw)


def replace_once(text: str, old: str, new: str, label: str) -> str:
    c = text.count(old)
    if c != 1:
        raise AssertionError(f"{label}: expected 1 match for {old[:80]!r}, found {c}")
    return text.replace(old, new, 1)


def prepare_sources():
    # Boot 364 already includes the earlier patches, including AWDL and Wave 71.
    shutil.copytree(BOOT364_A830_SRC, SRC)
    for source_dir, files in WAVE80_OVERLAYS:
        for relative in files:
            shutil.copy2(source_dir / relative, SRC / relative)
    print(f"Prepared Boot 364 A830 sources with Wave 80 overlays -> {SRC}", flush=True)


def late_treat(obj: Path, out: Path):
    data = bytearray(obj.read_bytes())
    magic, cpu, sub, ftype, ncmds, sizeofcmds, flags, _ = struct.unpack_from("<8I", data, 0)
    pos = 32
    renamed = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, pos)
        if cmd == 0x19:
            nsects = struct.unpack_from("<I", data, pos + 64)[0]
            for k in range(nsects):
                so = pos + 72 + k * 80
                sect = data[so:so + 16].split(b"\x00", 1)[0]
                seg = data[so + 16:so + 32].split(b"\x00", 1)[0]
                if seg == b"__DATA" and sect == b"__mod_init_func":
                    data[so:so + 16] = b"__mod_init_funx" + b"\x00" * (16 - len(b"__mod_init_funx"))
                    renamed.append(sect.decode())
        elif cmd == 0x2:
            symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", data, pos + 8)
            for k in range(nsyms):
                no = symoff + k * 16
                strx, ntype, nsect, ndesc, nvalue = struct.unpack_from("<IBBHQ", data, no)
                name = bytes(data[stroff + strx:data.index(b"\x00", stroff + strx)]).decode("latin1", "replace")
                if name.startswith("__GLOBAL__sub_I_") and not (ntype & 0x01):
                    data[no + 4] = ntype | 0x01
                    renamed.append(name)
        pos += cmdsize
    out.write_bytes(bytes(data))
    return renamed


def patch_native_legacy_display(text: str) -> str:
    # This source persists between builds. Apply all changes in memory before
    # writing it back, so an anchor mismatch cannot leave a partial patch.
    def patch(marker, old, new):
        nonlocal text
        if marker not in text:
            text = replace_once(text, old, new, f"NativeLegacyDisplay.cpp:{marker}")

    diag_marker = "// [24B119-W48-LIVE-DIAG]"
    diag_old = 'extern "C" volatile uint32_t xuanyuan_gpu_live_diag[4] = {0, 0, 0, 0};'
    diag_current = 'extern "C" volatile uint32_t xuanyuan_gpu_live_diag[16] = {};'
    patch(diag_marker, diag_current if diag_current in text else diag_old,
          diag_marker + "\n" + diag_current)

    decl_marker = "// [24B119-W48-LATE-DECL]"
    wake_decl = 'extern "C" void xuanyuan_cpufreq_wake(void) __attribute__((weak));'
    late_decl = 'extern "C" void adreno830_dcvs_late_frame(uint32_t late_us) __attribute__((weak));'
    patch(decl_marker, wake_decl, wake_decl + "\n" + decl_marker + "\n" + late_decl)

    work_marker = "// [24B119-W48-WORKSTEAL]"
    if work_marker not in text:
        # Leave the existing heap ownership and copy routines byte-for-byte intact.
        header_start = "struct XyCopyWorker {\n"
        header_end = "static XyPhysSeg *xyPhysSegs = nullptr;\n"
        impl_start = "static void xyCopyWorkerEntry(void *context, wait_result_t)\n"
        impl_end = "    flushTicks += mainFlush;\n}\n"
        header_pos = text.index(header_start)
        heap_pos = text.index(header_end, header_pos)
        impl_pos = text.index(impl_start, heap_pos)
        impl_stop = text.index(impl_end, impl_pos) + len(impl_end)
        text = replace_once(text, text[impl_pos:impl_stop], r'''static void xyStealCopyTiles(const XyPhysSeg *segs, uint32_t count,
    bool useStnp, uint64_t &flushTicks)
{
    for (;;) {
        const uint32_t begin = __atomic_fetch_add(&gCopyJob.cursor, kXyCopyTileSegs, __ATOMIC_RELAXED);
        if (begin >= count)
            return;
        const uint32_t end = count - begin < kXyCopyTileSegs ? count : begin + kXyCopyTileSegs;
        xyCopyPhysRange(segs, begin, end, useStnp, flushTicks);
    }
}

static void xyCopyWorkerEntry(void *, wait_result_t)
{
    uint32_t seenEpoch = 0;
    for (;;) {
        IOLockLock(gCopyJob.wakeLock);
        uint64_t st = __atomic_load_n(&gCopyJob.state, __ATOMIC_ACQUIRE);
        while (static_cast<uint32_t>(st >> 32) == seenEpoch) {
            IOLockSleep(gCopyJob.wakeLock, const_cast<uint64_t *>(&gCopyJob.state), THREAD_UNINT);
            st = __atomic_load_n(&gCopyJob.state, __ATOMIC_ACQUIRE);
        }
        IOLockUnlock(gCopyJob.wakeLock);

        const uint32_t epoch = static_cast<uint32_t>(st >> 32);
        seenEpoch = epoch;
        bool entered = false;
        while (static_cast<uint32_t>(st >> 32) == epoch && !(st & kXyCopyClosing)) {
            // A delayed worker can race a later job's publication before its
            // CAS rejects the old epoch. Both pre-entry reads must be atomic.
            if (__atomic_load_n(&gCopyJob.cursor, __ATOMIC_RELAXED) >=
                __atomic_load_n(&gCopyJob.count, __ATOMIC_RELAXED))
                break;
            if (__atomic_compare_exchange_n(&gCopyJob.state, &st, st + 1ull, false,
                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                entered = true;
                break;
            }
        }
        if (!entered)
            continue;

        const XyPhysSeg *segs = gCopyJob.segs;
        const uint32_t count = __atomic_load_n(&gCopyJob.count, __ATOMIC_RELAXED);
        const bool useStnp = gCopyJob.useStnp;
        uint64_t localFlush = 0;
        xyStealCopyTiles(segs, count, useStnp, localFlush);
        // Drain WC stores before the caller completes the descriptor or flips.
        __asm__ volatile("dsb sy" ::: "memory");
        uint64_t maxFlush = __atomic_load_n(&gCopyJob.maxWorkerFlush, __ATOMIC_RELAXED);
        while (localFlush > maxFlush &&
            !__atomic_compare_exchange_n(&gCopyJob.maxWorkerFlush, &maxFlush, localFlush,
                false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }

        const uint64_t prev = __atomic_fetch_sub(&gCopyJob.state, 1ull, __ATOMIC_SEQ_CST);
        if ((prev & kXyCopyInFlight) == 1ull &&
            __atomic_load_n(&gCopyJob.mainWaiting, __ATOMIC_SEQ_CST)) {
            IOLockLock(gCopyJob.doneLock);
            // XNU keys waiters by event address, independently of the IOLock.
            IOLockWakeup(gCopyJob.doneLock, const_cast<uint32_t *>(&gCopyJob.mainWaiting), true);
            IOLockUnlock(gCopyJob.doneLock);
        }
    }
}

static unsigned xyStartCopyWorkers()
{
    // Only the physical-segment heap owner can start workers or publish jobs.
    static bool initTried = false;
    static unsigned active = 0;
    if (initTried)
        return active;
    initTried = true;
    gCopyJob.wakeLock = IOLockAlloc();
    gCopyJob.doneLock = IOLockAlloc();
    if (!gCopyJob.wakeLock || !gCopyJob.doneLock) {
        if (gCopyJob.wakeLock)
            IOLockFree(gCopyJob.wakeLock);
        if (gCopyJob.doneLock)
            IOLockFree(gCopyJob.doneLock);
        return 0;
    }
    for (unsigned i = 0; i < kXyCopyWorkers; ++i) {
        thread_t thread = THREAD_NULL;
        if (kernel_thread_start_priority(&xyCopyWorkerEntry, nullptr, 95u, &thread) == KERN_SUCCESS) {
            ++active;
            thread_deallocate(thread);
        }
    }
    return active;
}

static void xyRunParallelCopy(const XyPhysSeg *segs, uint32_t count,
    bool useStnp, uint64_t &flushTicks)
{
    if (count < 16u || !xyStartCopyWorkers()) {
        xyCopyPhysRange(segs, 0u, count, useStnp, flushTicks);
        return;
    }

    gCopyJob.segs = segs;
    __atomic_store_n(&gCopyJob.count, count, __ATOMIC_RELAXED);
    gCopyJob.useStnp = useStnp;
    __atomic_store_n(&gCopyJob.cursor, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&gCopyJob.maxWorkerFlush, 0ull, __ATOMIC_RELAXED);
    IOLockLock(gCopyJob.wakeLock);
    const uint32_t nextEp = static_cast<uint32_t>(
        __atomic_load_n(&gCopyJob.state, __ATOMIC_RELAXED) >> 32) + 1u;
    __atomic_store_n(&gCopyJob.state, static_cast<uint64_t>(nextEp) << 32, __ATOMIC_RELEASE);
    IOLockWakeup(gCopyJob.wakeLock, const_cast<uint64_t *>(&gCopyJob.state), false);
    IOLockUnlock(gCopyJob.wakeLock);

    uint64_t mainFlush = 0;
    xyStealCopyTiles(segs, count, useStnp, mainFlush);
    uint64_t st = __atomic_fetch_or(&gCopyJob.state, kXyCopyClosing, __ATOMIC_ACQ_REL) | kXyCopyClosing;
    if (st & kXyCopyInFlight) {
        uint64_t start, frequency;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
        __asm__ volatile("mrs %0, cntpct_el0" : "=r"(start));
        const uint64_t spinLimit = frequency / 5000u;
        while ((st = __atomic_load_n(&gCopyJob.state, __ATOMIC_ACQUIRE)) & kXyCopyInFlight) {
            uint64_t now;
            __asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
            if (now - start >= spinLimit)
                break;
            __asm__ volatile("yield");
        }
        if (st & kXyCopyInFlight) {
            IOLockLock(gCopyJob.doneLock);
            // Pair SC operations with the last worker so either we observe
            // completion here or that worker observes the waiter and wakes it.
            __atomic_store_n(&gCopyJob.mainWaiting, 1u, __ATOMIC_SEQ_CST);
            while (__atomic_load_n(&gCopyJob.state, __ATOMIC_SEQ_CST) & kXyCopyInFlight)
                IOLockSleep(gCopyJob.doneLock, const_cast<uint32_t *>(&gCopyJob.mainWaiting), THREAD_UNINT);
            __atomic_store_n(&gCopyJob.mainWaiting, 0u, __ATOMIC_RELAXED);
            IOLockUnlock(gCopyJob.doneLock);
        }
    }
    const uint64_t workerFlush = __atomic_load_n(&gCopyJob.maxWorkerFlush, __ATOMIC_ACQUIRE);
    if (workerFlush > mainFlush)
        mainFlush = workerFlush;
    flushTicks += mainFlush;
}
''', "NativeLegacyDisplay.cpp:copy worker implementation")
        patch(work_marker, text[header_pos:heap_pos], work_marker + r'''
static constexpr uint32_t kXyCopyTileSegs = 24u;
static constexpr uint64_t kXyCopyClosing = 1ull << 31;
static constexpr uint64_t kXyCopyInFlight = kXyCopyClosing - 1ull;

struct XyCopyJob {
    IOLock *wakeLock;
    IOLock *doneLock;
    const XyPhysSeg *segs;
    uint32_t count;
    bool useStnp;
    volatile uint32_t cursor;
    // Upper 32 bits: epoch. Bit 31: closed to entry. Lower 31 bits: workers.
    volatile uint64_t state;
    volatile uint32_t mainWaiting;
    volatile uint64_t maxWorkerFlush;
};

static XyCopyJob gCopyJob;
''')
        text = replace_once(
            text, "static_assert(sizeof(xyCopyWorkers) + sizeof(xyKickWorker) + sizeof(xyPhysSegs) +",
            "static_assert(sizeof(gCopyJob) + sizeof(xyKickWorker) + sizeof(xyPhysSegs) +",
            "NativeLegacyDisplay.cpp:copy worker static storage budget",
        )

    copy57_marker = "// [24B119-W57-COPY]"
    old_workers = "static constexpr unsigned kXyCopyWorkers = 3u;"
    new_workers = "static constexpr unsigned kXyCopyWorkers = 5u;"
    old_tiles = "static constexpr uint32_t kXyCopyTileSegs = 24u;"
    new_tiles = "static constexpr uint32_t kXyCopyTileSegs = 12u;"
    marked_tiles = copy57_marker + "\n" + new_tiles
    if copy57_marker not in text:
        text = replace_once(text, old_workers, new_workers, "NativeLegacyDisplay.cpp:W57 copy workers")
        text = replace_once(text, old_tiles, marked_tiles, "NativeLegacyDisplay.cpp:W57 copy tile size")
    if (text.count(copy57_marker) != 1 or text.count(marked_tiles) != 1
            or text.count(new_workers) != 1 or text.count(new_tiles) != 1
            or old_workers in text or old_tiles in text):
        raise AssertionError("NativeLegacyDisplay.cpp: incomplete or duplicate W57 copy tuning")

    anim_marker = "// [24B119-W48-ANIM-EXT]"
    anim_old = '''            if (drrHz >= 120u && dtUs > 0ull && dtUs <= 45000ull) {
                if (xyAnimStreak < 16u)
                    ++xyAnimStreak;
                if (xyAnimStreak >= 2u) {
                    __atomic_store_n(&xyAnimActiveUntilMs, nowMs + 120ull, __ATOMIC_RELAXED);'''
    patch(anim_marker, anim_old, "            " + anim_marker + "\n" +
          anim_old.replace("<= 45000ull", "<= 100000ull").replace("nowMs + 120ull", "nowMs + 160ull"))

    latch_marker = "// [24B119-W48-LATCH-WAKE]"
    patch(latch_marker, '''                // Stage 1: wake 600 us before the predicted latch.
                nanoseconds_to_absolutetime(600000ull, &leadAbs);
                nanoseconds_to_absolutetime(150000ull, &pollAbs);
                if (rem > leadAbs + pollAbs && rem < period) {
                    const uint64_t sleepAbs = rem - leadAbs < period - leadAbs ?
                        rem - leadAbs : period - leadAbs;
                    const uint64_t sleepUs = flipTimeUs(sleepAbs);
                    const unsigned delayUs = sleepUs < 200u ? 200u :
                        sleepUs > 7400u ? 7400u : static_cast<unsigned>(sleepUs);
                    flipCoarseWake = true;
                    deferPresentationUS(delayUs);''', f'''                {latch_marker}
                // Stage 1: wake 750 us before the predicted latch.
                nanoseconds_to_absolutetime(750000ull, &leadAbs);
                nanoseconds_to_absolutetime(150000ull, &pollAbs);
                if (rem > leadAbs + pollAbs && rem < period) {{
                    const uint64_t deadline = now + rem - leadAbs;
                    flipCoarseWake = true;
                    __atomic_store_n(&deferredKickPending, true, __ATOMIC_RELEASE);
                    deferredKickTimer->wakeAtTime(kIOTimeOptionsWithLeeway, deadline, 0);''')

    poll_marker = "// [24B119-W48-FENCE-POLL]"
    poll_branch = '''        if (fenceWakeRegistered && producerCaptured && state == 1) {
            xuanyuan_a830_arm_fence_watch(producerTarget, producerGeneration);
'''
    patch(poll_marker, poll_branch + "            deferPresentationUS(1000u);",
          poll_branch + "            " + poll_marker + "\n            deferPresentationUS(4000u);")

    hook_marker = "// [24B119-W48-LATE-HOOK]"
    patch(hook_marker, '''        xyAnimCur.t_done_us = xyAnimNowUs();
        if (!blank) drrNoteActivity(false);''', '''        // [24B119-W48-LATE-HOOK]
        const uint64_t prevDoneUs = drrLastSwapUs;
        const uint64_t doneUs = xyAnimNowUs();
        xyAnimCur.t_done_us = doneUs;
        if (!blank) {
            if (shown && (!drrEnabled || drrHz >= 120u) && prevDoneUs && doneUs > prevDoneUs) {
                const uint64_t dtUs = doneUs - prevDoneUs;
                const uint64_t fncUs = (xyAnimCur.t_fence_us > xyAnimCur.t_kick_us) ?
                    (xyAnimCur.t_fence_us - xyAnimCur.t_kick_us) : 0ull;
                if (dtUs > 11500ull && dtUs < 100000ull && fncUs >= 3000ull && adreno830_dcvs_late_frame)
                    adreno830_dcvs_late_frame(static_cast<uint32_t>(dtUs - 8333ull));
            }
            drrNoteActivity(false);
        }''')

    wl_decl_marker = "// [24B119-W49-WL-DECL]"
    if wl_decl_marker in text:
        wl_decl_w49 = (
            wl_decl_marker + "\n"
            'extern "C" void sched_set_kernel_thread_priority(thread_t thread, int new_priority) __attribute__((weak));\n'
        )
        text = replace_once(text, wl_decl_w49, "", "NativeLegacyDisplay.cpp:remove W49 workloop priority declaration")

    wl_prio_w49_marker = "// [24B119-W49-WL-PRIO]"
    wl_prio_marker = "// [24B119-W50-WL-PRIO]"
    wl_install = '''            const IOReturn status = loop->addEventSource(timer);
            if (status != kIOReturnSuccess)
                return status;
            display->deferredKickTimer = timer;
'''
    wl_prio_w49 = f'''            {wl_prio_w49_marker}
            if (sched_set_kernel_thread_priority) {{
                if (IOThread wlThread = loop->getThread())
                    sched_set_kernel_thread_priority(wlThread, 95);
            }}
'''
    wl_prio_w50 = f"            {wl_prio_marker} Keep the workloop's default priority.\n"
    if wl_prio_w49_marker in text:
        patch(wl_prio_marker, wl_prio_w49, wl_prio_w50)
    else:
        patch(wl_prio_marker, wl_install, wl_install + wl_prio_w50)

    kick_prio_w49_marker = "// [24B119-W49-KICK-PRIO]"
    kick_prio_marker = "// [24B119-W50-KICK-PRIO]"
    kick_start = "        if (kernel_thread_start_priority(&xyKickWorkerEntry, &worker, 92u, &thread) != KERN_SUCCESS) {"
    kick_w49 = "        " + kick_prio_w49_marker + "\n" + kick_start.replace("92u", "95u")
    kick_anchor = kick_w49 if kick_prio_w49_marker in text else kick_start
    patch(kick_prio_marker, kick_anchor, "        " + kick_prio_marker + "\n" + kick_start)

    late_thresh_w49_marker = "// [24B119-W49-LATE-THRESH]"
    late_thresh_marker = "// [24B119-W50-LATE-THRESH]"
    late_check = "                if (dtUs > 11500ull && dtUs < 100000ull && fncUs >= 3000ull && adreno830_dcvs_late_frame)"
    late_w49 = "                " + late_thresh_w49_marker + "\n" + late_check.replace("3000ull", "3500ull")
    late_anchor = late_w49 if late_thresh_w49_marker in text else late_check
    patch(late_thresh_marker, late_anchor, "                " + late_thresh_marker + "\n" + late_check)
    return text


def build_cxx(source: Path, output: Path, recipe: dict, includes: list[Path]):
    cmd = []
    it = iter(recipe["arguments"])
    for arg in it:
        if arg == recipe["file"]:
            cmd.append(str(source))
        elif arg in ("-o", "-MF", "-MT", "-MJ"):
            val = next(it)
            if arg == "-o":
                cmd.extend([arg, str(output)])
        elif arg == "-Xclang":
            val = next(it)
            if not val.startswith("-W"):
                cmd.extend([arg, val])
        elif not arg.startswith("-W"):
            cmd.append(arg)
    cmd += [
        "-Wno-unused-parameter", "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion", "-Wno-unnecessary-virtual-specifier",
        "-Wno-c99-designator", "-Wno-missing-designated-field-initializers",
        "-Wno-deprecated-volatile", "-Wno-error",
    ]
    for d in includes:
        cmd.extend(["-I", str(d)])
    cmd.append("-Os")
    if source.name == "XuanyuanSensors.cpp":
        cmd.append("-Oz")
    cmd.append("-mgeneral-regs-only")
    if AWDL_ENABLED and source.name == "WifiNet.cpp":
        cmd.append("-DXY_AWDL_ENABLED=1")
    return run(cmd, cwd=recipe["directory"])

def main():
    for name, path, valid in (
        ("XY_ATH12K_ARCHIVE", ATH12K_ARCHIVE, ATH12K_ARCHIVE.is_file),
        ("XY_ATH12K_INCLUDE", ATH12K_INCLUDE, ATH12K_INCLUDE.is_dir),
        ("XY_STORAGE_ARCHIVE", STORAGE_ARCHIVE, STORAGE_ARCHIVE.is_file),
    ):
        if name in os.environ and not valid():
            raise SystemExit(f"{name}: unusable path {path}")

    qbt_archive = Path(QBT_ARCHIVE).resolve() if QBT_ARCHIVE else None
    qbt_include = Path(QBT_INCLUDE).resolve() if QBT_INCLUDE else None
    if qbt_archive is not None and not qbt_archive.is_file():
        raise SystemExit(f"XY_QBT_ARCHIVE: unusable path {qbt_archive}")
    if qbt_include is not None and not qbt_include.is_dir():
        raise SystemExit(f"XY_QBT_INCLUDE: unusable path {qbt_include}")
    qbt_enabled = qbt_archive is not None and qbt_include is not None
    if qbt_enabled:
        qbt_members = subprocess.check_output(["llvm-ar", "t", str(qbt_archive)], text=True).splitlines()
        if any(qbt_members.count(member) != 1 for member in QBT_MEMBERS):
            raise SystemExit(f"XY_QBT_ARCHIVE: expected one of each {', '.join(QBT_MEMBERS)} in {qbt_archive}")

    if bool(QBB_ARCHIVE) != bool(QBB_INCLUDE):
        raise SystemExit("XY_QBB_ARCHIVE and XY_QBB_INCLUDE must be set together")
    qbb_archive = Path(QBB_ARCHIVE).resolve() if QBB_ARCHIVE else None
    qbb_include = Path(QBB_INCLUDE).resolve() if QBB_INCLUDE else None
    qbb_members = []
    if qbb_archive:
        if not qbb_archive.is_file() or not (qbb_include / "QcomBaseband.h").is_file():
            raise SystemExit("Missing XY_QBB_ARCHIVE or QcomBaseband.h under XY_QBB_INCLUDE")
        qbb_members = subprocess.check_output(["llvm-ar", "t", qbb_archive], text=True).splitlines()
        if not qbb_members or len(qbb_members) != len(set(qbb_members)) or any(
            Path(member).name != member or not member.endswith(".o") for member in qbb_members
        ):
            raise SystemExit(f"Invalid QcomBaseband members: {qbb_members}")
        symbols = subprocess.check_output(["llvm-nm", "--defined-only", qbb_archive], text=True)
        if not re.search(r"\bT _coachz_baseband_configure$", symbols, re.M):
            raise SystemExit(f"QcomBaseband configure symbol missing from {qbb_archive}")

    # Use only the compiler recipe from the unified build tree.
    recipe_path = TREE / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
    recipe = json.loads(recipe_path.read_text().strip().rstrip(","))
    if (Path(recipe["directory"]).resolve() != recipe_path.parent.resolve()
            or not Path(recipe["file"]).resolve().is_relative_to(TREE.resolve())
            or "--target=arm64e-apple-ios27.2" not in recipe["arguments"]):
        raise SystemExit(f"Invalid 24B119 compiler recipe: {recipe_path}")

    if not BOOT364_A830_SRC.is_dir():
        raise FileNotFoundError(BOOT364_A830_SRC)
    for source_dir, files in WAVE80_OVERLAYS:
        for relative in files:
            if not (source_dir / relative).is_file():
                raise FileNotFoundError(source_dir / relative)
    # Match the Boot 390 wrapper's refusal to reuse an existing output.
    OUT.mkdir(parents=True)
    GEN.mkdir(parents=True)
    prepare_sources()

    # 1. Board GPU firmware inputs
    r = run([sys.executable, str(INPUTS / "prepare-xuanyuan-gpu-inputs.py"), "--out", str(GEN)], cwd=str(INPUTS))
    if r.returncode != 0:
        sys.exit("prepare inputs failed: " + (r.stdout + r.stderr)[-1500:])

    # 2. Load 24B119 compiler recipe
    compiler = recipe["arguments"][0]
    target_arg = next(a for a in recipe["arguments"] if a.startswith("--target="))
    print(f"Compiler: {compiler} ({target_arg})", flush=True)
    includes = [SRC, SRC / "platform/sm8750", SMMU, KITS / "AdrenoPM4", KITS / "Sm8750Platform", SHIM, GEN]
    if ATH12K_INCLUDE.is_dir():
        includes.append(ATH12K_INCLUDE)

    C_SKIP = {
        "-std=gnu++2b", "-fno-rtti", "-fno-c++-static-destructors", "-fc++-static-destructors=none",
        "-fno-use-cxa-atexit", "-fencode-extended-block-signature", "-fblocks",
        "-fno-implicit-modules", "-fskip-odr-check-in-gmf", "-fsized-deallocation",
        "-fno-exceptions", "-fvisibility-inlines-hidden-static-local-var",
    }

    def build_c(source: Path, output: Path):
        cmd = []
        it = iter(recipe["arguments"])
        for arg in it:
            if arg == recipe["file"]:
                cmd.extend(["-x", "c", str(source)])
            elif arg in ("-o", "-MF", "-MT", "-MJ"):
                val = next(it)
                if arg == "-o":
                    cmd.extend([arg, str(output)])
            elif arg == "-Xclang":
                val = next(it)
                if not val.startswith("-W"):
                    cmd.extend([arg, val])
            elif arg in C_SKIP:
                continue
            elif not arg.startswith("-W"):
                cmd.append(arg)
        cmd += ["-Wno-unused-parameter", "-Wno-deprecated-enum-enum-conversion"]
        for d in includes:
            cmd.extend(["-I", str(d)])
        cmd.append("-Os")
        cmd.append("-mgeneral-regs-only")
        return run(cmd, cwd=recipe["directory"])

    host_only = {"NativeAdrenoClient.cpp", "NativeAdrenoBoard.cpp"}
    driver_objs, kit_objs, failures, late_objs = [], [], [], []
    for source in sorted(SRC.glob("*.cpp")):
        if source.name in host_only:
            continue
        obj = OUT / (source.stem + ".o")
        r = build_cxx(source, obj, recipe, includes)
        if r.returncode != 0:
            failures.append((source.name, [l for l in (r.stdout + r.stderr).splitlines() if "error:" in l][:3]))
        else:
            driver_objs.append(obj)

    storage_members = set()
    if STORAGE_ARCHIVE.is_file():
        storage_members.update(subprocess.check_output(["llvm-ar", "t", str(STORAGE_ARCHIVE)], text=True).splitlines())
    for src_dir in (SMMU, KITS / "AdrenoPM4", SRC / "platform/sm8750"):
        for source in sorted(src_dir.glob("*.c")):
            if source.stem.startswith("test_") or (source.stem + ".o") in storage_members:
                continue
            obj = OUT / (source.stem + ".kit.o")
            r = build_c(source, obj)
            if r.returncode != 0:
                failures.append((source.name, [l for l in (r.stdout + r.stderr).splitlines() if "error:" in l][:3]))
            else:
                kit_objs.append(obj)

    fw_obj = OUT / "XuanyuanGpuFirmware.o"
    r = run([compiler, "-c", target_arg, str(GEN / "XuanyuanGpuFirmware.S"), "-o", str(fw_obj)])
    if r.returncode == 0:
        kit_objs.append(fw_obj)
    else:
        failures.append(("XuanyuanGpuFirmware.S", [r.stderr[-300:]]))

    print(f"Compiled objects: driver={len(driver_objs)} kit={len(kit_objs)} failures={len(failures)}", flush=True)
    for name, errs in failures:
        print("  FAIL", name, errs)
    if failures:
        sys.exit(1)

    # 3. Relocate __DATA -> __KLDDATA + late-treat __mod_init_func
    spec = importlib.util.spec_from_file_location("relocate_data", str(RELOC_HELPER))
    reloc = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(reloc)
    moved = 0
    skip_reloc = {"Sm8750Rpmh", "Sm8750GpuPower"}
    for obj in driver_objs + kit_objs:
        if obj.stem.split(".")[0] in skip_reloc:
            continue
        moved += reloc.relocate(obj)
    print(f"Relocated __DATA -> __KLDDATA sections: {moved}", flush=True)

    for obj in driver_objs:
        awdl_glue = AWDL_ENABLED and obj.name == "XuanyuanWifiAwdl.o"
        if awdl_glue or b"__mod_init_func" in obj.read_bytes():
            late = OUT / (obj.stem + ".late.o")
            changed = late_treat(obj, late)
            if awdl_glue and changed:
                raise SystemExit(f"Unexpected static initializer in {obj}: {changed}")
            late_objs.append(late)
            print(f"  late: {obj.name} -> {changed}", flush=True)
        else:
            late_objs.append(obj)

    # 4. 24B119 IOAcceleratorES bindings
    fixture = json.loads(IOACCEL_ABI.read_text())
    slide = int(fixture["collection_slide"], 16)
    mangled = "__ZN15IOAcceleratorES"
    bindings = {
        f"{mangled}C2EPK11OSMetaClass": int(fixture["protected_compatible_constructor_aliases"][0], 16) + slide,
        f"{mangled}D2Ev": int(fixture["nondeleting_destructor"], 16) + slide,
        f"{mangled}10gMetaClassE": int(fixture["metaclass"], 16) + slide,
    }
    text, addresses = ".text\n.p2align 2\n", ""
    for name, addr in sorted(bindings.items()):
        if name.endswith("gMetaClassE"):
            addresses += f".globl {name}\n.set {name}, {addr:#x}\n"
        else:
            addresses += f".globl {name}.original\n.set {name}.original, {addr:#x}\n"
            text += f".globl {name}\n{name}:\n bti c\n b {name}.original\n"
    (OUT / "original-stubs.S").write_text(text)
    (OUT / "original-addresses.S").write_text(addresses)
    binding_objs = []
    for asm, obj in ((OUT / "original-stubs.S", OUT / "original-stubs.o"),
                     (OUT / "original-addresses.S", OUT / "original-addresses.o")):
        r = run([compiler, "-c", target_arg, str(asm), "-o", str(obj)])
        if r.returncode != 0:
            sys.exit("binding assembly failed: " + (r.stdout + r.stderr)[-800:])
        binding_objs.append(obj)

    # 5. Archive libAdreno830.late.a + merge relocated libAth12kWifi.a (Phase 2C)
    archive = OUT / "libAdreno830.late.a"
    members = late_objs + kit_objs + binding_objs
    subprocess.run(["llvm-ar", "rcs", str(archive)] + [str(m) for m in members], check=True)
    if ATH12K_ARCHIVE.is_file():
        ath_objs_dir = OUT / "ath12k-objs"
        if ath_objs_dir.exists():
            shutil.rmtree(ath_objs_dir)
        ath_objs_dir.mkdir()
        subprocess.run(["llvm-ar", "x", str(ATH12K_ARCHIVE)], cwd=str(ath_objs_dir), check=True)
        ath_objs = sorted(ath_objs_dir.glob("*.o"))
        subprocess.run(
            [sys.executable, "/mnt/d/unixnu/.build/host-inputs/work-bh547/relocate-ath12k-data.py"] + [str(o) for o in ath_objs],
            check=True,
        )
        subprocess.run(["llvm-ar", "rcs", str(archive)] + [str(o) for o in ath_objs], check=True)
        print(f"Merged {len(ath_objs)} relocated ath12k objects into {archive}", flush=True)
    if qbt_enabled:
        qbt_objs_dir = OUT / "qbt-objs"
        if qbt_objs_dir.exists():
            shutil.rmtree(qbt_objs_dir)
        qbt_objs_dir.mkdir()
        subprocess.run(["llvm-ar", "x", str(qbt_archive), *QBT_MEMBERS], cwd=qbt_objs_dir, check=True)
        qbt_objs = [qbt_objs_dir / name for name in QBT_MEMBERS]
        # Relocate __DATA,{__data,__bss,__common,__const} to __KLDDATA so native __DATA fits prelink;
        # __BOOTDATA,__init_entry_set sysctl startup registrations remain untouched.
        subprocess.run(
            [sys.executable, "/mnt/d/unixnu/.build/host-inputs/work-bh547/relocate-ath12k-data.py"] + [str(o) for o in qbt_objs],
            check=True,
        )
        subprocess.run(["llvm-ar", "rcs", archive, *qbt_objs], check=True)
        print("Merged 4 relocated QcaBluetooth objects into libAdreno830.late.a", flush=True)
    if qbb_archive:
        archive_members = set(subprocess.check_output(["llvm-ar", "t", archive], text=True).splitlines())
        if archive_members.intersection(qbb_members):
            raise SystemExit("QcomBaseband object name collides with an existing A830 archive member")
        qbb_dir = OUT / "qbb-objs"
        qbb_dir.mkdir()
        subprocess.run(["llvm-ar", "x", qbb_archive, *qbb_members], cwd=qbb_dir, check=True)
        qbb_objects = [qbb_dir / member for member in qbb_members]
        subprocess.run(
            [sys.executable, "/mnt/d/unixnu/.build/host-inputs/work-bh547/relocate-ath12k-data.py", *qbb_objects],
            check=True,
        )
        bridge = qbb_dir / "coachz_baseband.o"
        if not bridge.is_file():
            raise SystemExit("QcomBaseband archive lacks coachz_baseband.o")
        late_bridge = qbb_dir / "coachz_baseband.late.o"
        changed = late_treat(bridge, late_bridge)
        if not {"__mod_init_func", "__GLOBAL__sub_I_coachz_baseband.cpp"}.issubset(changed):
            raise SystemExit("QcomBaseband class initializer was not prepared for late registration")
        qbb_objects[qbb_objects.index(bridge)] = late_bridge
        subprocess.run(["llvm-ar", "rcs", archive, *qbb_objects], check=True)
        print(f"Merged {len(qbb_objects)} relocated QcomBaseband objects into {archive.name}", flush=True)
    print(f"Archive: {archive} ({len(members)} base objects, {archive.stat().st_size} bytes, sha256={sha(archive)[:16]}...)", flush=True)

    # Apply board power defaults and resize the telemetry backing array before compiling adapters.
    probe = ADAPTERS / "A830Probe.cpp"
    probe_text = probe.read_text()
    working_wifi_include = '#include "nw_control_endpoint.h"'
    patched_probe = probe_text
    if working_wifi_include not in patched_probe:
        patched_probe = replace_once(
            patched_probe,
            '#include "/root/work/xuanyuan-24B119/ath12k-24B119/Ath12kWifi/include/nw_control_endpoint.h"',
            working_wifi_include,
            "A830Probe.cpp:use configured ath12k include directory",
        )
    thermal_v1 = "        // [24B119-THERMAL-V1]\n"
    thermal_target = "        b.knobs.ttarget = 90;\n"
    if thermal_v1 not in patched_probe:
        patched_probe = replace_once(
            patched_probe,
            "        b.knobs.ttarget = 95;\n",
            f"{thermal_v1}{thermal_target}"
            "        b.llcc[0] = {0x24800000ull, 0x200000u};\n"
            "        b.llcc[1] = {0x25800000ull, 0x200000u};\n"
            "        b.llcc[2] = {0x24c00000ull, 0x200000u};\n"
            "        b.llcc[3] = {0x25c00000ull, 0x200000u};\n"
            "        b.llcc[4] = {0x26800000ull, 0x200000u};\n"
            "        b.llcc[5] = {0x26c00000ull, 0x200000u};\n"
            "        unsigned llccEn = 1;\n"
            '        PE_parse_boot_argn("xy-gpu-llcc", &llccEn, sizeof(llccEn));\n'
            "        b.knobs.llcc = llccEn ? 1u : 0u;\n"
            "        unsigned ifpcEn = 1;\n"
            '        PE_parse_boot_argn("xy-gpu-ifpc", &ifpcEn, sizeof(ifpcEn));\n'
            "        b.knobs.ifpc = ifpcEn ? 1u : 0u;\n",
            "A830Probe.cpp:dcvs_defaults",
        )
    elif thermal_v1 + thermal_target not in patched_probe:
        patched_probe, count = re.subn(
            re.escape(thermal_v1) + r"        b\.knobs\.ttarget = \d+u?;\n",
            thermal_v1 + thermal_target,
            patched_probe,
        )
        if count != 1:
            raise AssertionError(f"A830Probe.cpp: expected one marked thermal target, found {count}")

    power_defaults = ""
    if not re.search(r"(?m)^[ \t]+b\.knobs\.ddr_boot[ \t]*=", patched_probe):
        power_defaults += "        b.knobs.ddr_boot = 11u;\n"
    patched_probe, count = re.subn(
        r"(?m)^([ \t]+)b\.knobs\.ddr_floor[ \t]*=[ \t]*[^;\n]+;",
        r"\g<1>b.knobs.ddr_floor = 2u;",
        patched_probe,
    )
    if count == 0:
        power_defaults += "        b.knobs.ddr_floor = 2u;\n"
    elif count != 1:
        raise AssertionError(f"A830Probe.cpp: expected one DDR floor default, found {count}")

    slumber_default = re.compile(r"(?m)^([ \t]+)b\.knobs\.slumber[ \t]*=[ \t]*\d+u?;")
    patched_probe, slumber_defaults = slumber_default.subn(r"\g<1>b.knobs.slumber = 2u;", patched_probe)
    if slumber_defaults > 1:
        raise AssertionError(f"A830Probe.cpp: multiple slumber defaults ({slumber_defaults})")
    if 'PE_parse_boot_argn("xy-gpu-slumber"' in patched_probe:
        patched_probe, count = re.subn(
            r"(?m)^([ \t]+)((?:unsigned|uint32_t)[ \t]+slumberMode)[ \t]*=[ \t]*[^;\n]+;",
            lambda match: (
                (match[1] + "b.knobs.slumber = 2u;\n" if slumber_defaults == 0 else "")
                + match[1] + match[2] + " = 2u;"
            ),
            patched_probe,
        )
        if count != 1:
            raise AssertionError(f"A830Probe.cpp: expected one slumberMode initializer, found {count}")
    else:
        slumber_override = (
            "        unsigned slumberMode = 2u;\n"
            '        if (PE_parse_boot_argn("xy-gpu-slumber", &slumberMode, sizeof(slumberMode)) && slumberMode <= 2u)\n'
            "            b.knobs.slumber = slumberMode;\n"
        )
        if slumber_defaults == 0:
            power_defaults += "        b.knobs.slumber = 2u;\n" + slumber_override
        else:
            patched_probe = slumber_default.sub(lambda match: match[0] + "\n" + slumber_override.rstrip("\n"), patched_probe)
    if power_defaults:
        patched_probe = replace_once(
            patched_probe,
            thermal_v1 + thermal_target,
            thermal_v1 + thermal_target + power_defaults,
            "A830Probe.cpp:power_defaults",
        )

    patched_probe, count = re.subn(
        r'(?m)^        kprintf\("XGPU DCVS REQUEST [^"\n]*",\n'
        r"            b\.tsens_tm\.phys,[^;\n]*(?:\n            [^;\n]*)*\);\n",
        lambda _: (
            '        kprintf("XGPU DCVS REQUEST gpu-tsens=%llx bytes=%llx governor=%u perf-level=%u max-mhz=%u llcc=%u ifpc=%u ttarget=%u slumber=%u ddr_floor=%u\\n",\n'
            "            b.tsens_tm.phys, b.tsens_tm.bytes, b.knobs.dcvs, b.knobs.perf, b.knobs.dcvs_max_mhz,\n"
            "            unsigned(b.knobs.llcc), unsigned(b.knobs.ifpc), unsigned(b.knobs.ttarget),\n"
            "            unsigned(b.knobs.slumber), unsigned(b.knobs.ddr_floor));\n"
        ),
        patched_probe,
    )
    if count != 1:
        raise AssertionError(f"A830Probe.cpp: expected one DCVS request log, found {count}")

    wifi_diag_marker = "// [24B119-WIFI-NO-FWDIAG]"
    if wifi_diag_marker not in patched_probe:
        patched_probe = replace_once(
            patched_probe,
            "                if (nowMs >= nextDiagAt) {\n"
            "                    nextDiagAt = nowMs + 200u;\n"
            "                    wifiLogDiagChunk(nextDiagPacket, nextDiagOffset);\n"
            "                }\n",
            f"                {wifi_diag_marker} Suppress 5 Hz FW_DIAG hex spam so xylog KMSG retains runtime wifi-net/ath12k logs.\n"
            "                if (false && nowMs >= nextDiagAt) {\n"
            "                    nextDiagAt = nowMs + 200u;\n"
            "                    wifiLogDiagChunk(nextDiagPacket, nextDiagOffset);\n"
            "                }\n",
            "A830Probe.cpp:periodic firmware diagnostic dump",
        )

    wifi_ring_marker = "// [24B119-WIFI-DIAG-RING]"
    if wifi_ring_marker not in patched_probe:
        wifi_ring = wifi_ring_marker + "\n" + r'''static char gWifiDiagRing[65536] __attribute__((section("__KLDDATA,__wifidiag")));
static uint64_t gWifiDiagHead;
static uint32_t gWifiDiagLock;

extern "C" void xuanyuan_wifi_diag_append(const char *tag, const char *line) {
    if (!line || !*line) return;
    char tmp[256];
    const int written = snprintf(tmp, sizeof(tmp), "+%ums %s %.220s\n",
                                 uint32_t(wifiNowMs() - gWifiStartMs), tag, line);
    if (written <= 0) return;
    const uint32_t length = written < int(sizeof(tmp)) ? uint32_t(written) : sizeof(tmp) - 1u;

    while (__atomic_exchange_n(&gWifiDiagLock, 1u, __ATOMIC_ACQUIRE)) {}
    for (uint32_t i = 0; i < length; ++i) {
        gWifiDiagRing[gWifiDiagHead % 65536u] = tmp[i];
        ++gWifiDiagHead;
    }
    __atomic_store_n(&gWifiDiagLock, 0u, __ATOMIC_RELEASE);
}

extern "C" uint32_t xuanyuan_wifi_diag_snapshot(char *dst, uint32_t cap) {
    if (!dst || cap == 0) return 0;
    while (__atomic_exchange_n(&gWifiDiagLock, 1u, __ATOMIC_ACQUIRE)) {}
    const uint64_t total = gWifiDiagHead;
    const uint64_t avail = total < 65536u ? total : 65536u;
    const uint32_t take = avail < (cap - 1u) ? uint32_t(avail) : (cap - 1u);
    const uint64_t start = total - take;
    for (uint32_t i = 0; i < take; ++i) {
        dst[i] = gWifiDiagRing[(start + i) % 65536u];
    }
    dst[take] = '\0';
    __atomic_store_n(&gWifiDiagLock, 0u, __ATOMIC_RELEASE);
    return take;
}

'''
        patched_probe, wifi_logger_matches = re.subn(
            r"(?m)^(?:static[ \t]+)?void[ \t]+wifiPlatLog\([^;{}]*\)[ \t\r\n]*\{",
            lambda match: wifi_ring + match[0],
            patched_probe,
        )
        if wifi_logger_matches != 1:
            raise AssertionError(f"A830Probe.cpp: expected 1 wifiPlatLog definition, found {wifi_logger_matches}")

        noisy_filter = (
            '        wifiHasSubstr(line, "rx ce pipe ") ||\n'
            '        wifiHasSubstr(line, "WMI chan scan list chan[") ||\n'
            '        wifiHasSubstr(line, "mac channel [")) {\n'
            "        return;\n"
            "    }\n"
        )
        important_log = "    const bool imp = (level <= 4) ||"
        patched_probe = replace_once(
            patched_probe,
            noisy_filter + important_log,
            noisy_filter + '    xuanyuan_wifi_diag_append("ATH", line);\n' + important_log,
            "A830Probe.cpp:ath12k log capture",
        )

    if "static char gWifiDiagRing[65536];" in patched_probe:
        patched_probe = replace_once(
            patched_probe,
            "static char gWifiDiagRing[65536];",
            'static char gWifiDiagRing[65536] __attribute__((section("__KLDDATA,__wifidiag")));',
            "A830Probe.cpp:move gWifiDiagRing to __KLDDATA",
        )

    nld = UNIXNU_CORE / "drivers/GopFramebuffer/NativeLegacyDisplay.cpp"
    nld_text = nld.read_text()
    patched_nld = patch_native_legacy_display(nld_text)
    if patched_nld != nld_text:
        raise SystemExit(f"Wave 71b requires the prepared 24B119 adapter at {nld}")
    if patched_probe != probe_text:
        raise SystemExit(f"Wave 73 requires the prepared 24B119 adapter at {probe}")

    # 6. Rebuild 24B119 libNativeLegacyDisplay.late.a WITH A830 GPU adapters!
    env = os.environ.copy()
    env["UNIXNU_A830_LATE_ARCHIVE"] = str(archive)
    env["UNIXNU_A830_RELOCATE_HELPER"] = str(RELOC_HELPER)
    # The adapter objects are kernel code, including the new blanking and battery telemetry.
    override = env.get("CCC_OVERRIDE_OPTIONS") or "#"
    env["CCC_OVERRIDE_OPTIONS"] = f"{override} +-mgeneral-regs-only"
    env.pop("UNIXNU_A830_MERGE_ARMCPU", None)
    inc_dirs = [
        SRC,
        SRC / "platform/sm8750",
        SMMU,
        KITS / "AdrenoPM4",
        KITS / "Sm8750Platform",
        SHIM,
        GEN,
        ADAPTERS,
        KITS,
    ]
    if ATH12K_INCLUDE.is_dir():
        inc_dirs.append(ATH12K_INCLUDE)
    env["UNIXNU_A830_INCLUDE_COUNT"] = str(len(inc_dirs))
    for i, d in enumerate(inc_dirs):
        env[f"UNIXNU_A830_INCLUDE_{i}"] = str(d)

    cmd = [
        "python3",
        str(ADAPTERS / "build-adapters.py"),
        "--tree", str(TREE),
        "--core", str(UNIXNU_CORE),
        "--cache", str(BASE / "ipsw-24B119/kernelcache.decompressed"),
        "--native", str(STAGE / "kernel.storage-runtime-native.macho"),
    ]
    if qbt_enabled:
        cmd.extend(["--qbt-include", str(qbt_include)])
    if qbb_include:
        cmd.extend(["--qbb-include", str(qbb_include)])
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, env=env, check=True)
    print("PHASE 2A ADAPTER ARCHIVE READY!", flush=True)


if __name__ == "__main__":
    main()
