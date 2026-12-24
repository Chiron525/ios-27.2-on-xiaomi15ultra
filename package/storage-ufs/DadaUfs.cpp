// SPDX-License-Identifier: BSD-2-Clause-Patent
// UFS bring-up for the Xiaomi 15 (dada, Qualcomm SM8750). This is the board's own transport, derived
// from the ShengUfs component and reduced to the SM8750 facts: one controller compatible list, the
// SM8750 GCC offsets, and the dedicated "linux" root partition. Default-off: no MMIO is touched unless
// native-ufs-probe=1 or native-ufs-root=1 is present.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
// The block-device half of this driver derives from IOBlockStorageDevice, a class of Apple's separate
// IOStorageFamily project and not of the xnu tree. The base class has to be compiled into the kernel
// for the driver to link, and the kernelcache's own com.apple.iokit.IOStorageFamily kext defines the
// same class name: OSMetaClass refuses the second registration ("class IOBlockStorageDevice is a
// duplicate; kext __kernel__ already has a class by that name"). In probe mode the block half is left
// out entirely, so the driver links without the base class and the prelinked kext stays where it is.
#if !defined(XNU_NATIVE_UFS_PROBE_ONLY) || !(XNU_NATIVE_UFS_PROBE_ONLY)
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#define NATIVE_UFS_BLOCK_DEVICE 1
#endif
#include <libkern/crypto/sha2.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/vm_kern_xnu.h>
#include <mach/mach_vm.h>
#include <sys/param.h>
#include <sys/vnode.h>
#include <sys/vfs_context.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
#include "verified_root.h"
#include "CompressedRoot.h"
#include "CompressedRootSlotsDemand.h"
extern "C" {
extern const struct vr_crypto vr_xnu_crypto;
extern const uint8_t verified_root_key[];
}
#endif

extern "C" volatile uint32_t native_ufs_extra_stream = 0;
extern "C" uint8_t *native_ufs_extra_va = nullptr;
extern "C" volatile uint32_t native_ufs_extra_uncached = 0;
extern "C" volatile uint32_t native_ufs_extra_iova = 0, native_ufs_extra_bytes = 0;
extern "C" volatile uint64_t native_ufs_extra_phys = 0;
extern "C" volatile uint32_t native_ufs_extra_atos[8] = { 0 };
static uintptr_t gWifiExtraSmmu = 0, gWifiExtraCb = 0;
static uint32_t gWifiExtraBank = 0;
extern "C" int native_ufs_extra_fault(uint32_t *out)
{
  if (!gWifiExtraSmmu || !gWifiExtraCb || !out) return 0;
  out[0] = *reinterpret_cast<const volatile uint32_t *>(gWifiExtraSmmu + 0x48);
  out[1] = *reinterpret_cast<const volatile uint32_t *>(gWifiExtraCb + 0x58);
  out[2] = *reinterpret_cast<const volatile uint32_t *>(gWifiExtraCb + 0x60);
  out[3] = *reinterpret_cast<const volatile uint32_t *>(gWifiExtraCb + 0x64);
  out[4] = *reinterpret_cast<const volatile uint32_t *>(gWifiExtraCb + 0x68);
  out[5] = *reinterpret_cast<const volatile uint32_t *>(gWifiExtraCb + 0x00);
  out[6] = gWifiExtraBank;
  return 1;
}
extern "C" int xuanyuan_wifi_vfs_read(const char *path, uint8_t **data_out, uint32_t *size_out)
{
  if (!path || !data_out || !size_out) return 22;
  *data_out = nullptr;
  *size_out = 0;
  vfs_context_t ctx = vfs_context_kernel();
  vnode_t vp = nullptr;
  int error = vnode_open(path, FREAD, 0, 0, &vp, ctx);
  uint8_t *buf = nullptr;
  size_t length = 0;
  if (!error) {
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    error = vnode_getattr(vp, &va, ctx);
    if (!error && (vnode_vtype(vp) != VREG || !va.va_data_size || va.va_data_size > 16u * 1024u * 1024u)) {
      error = 22;
    }
    if (!error) {
      length = static_cast<size_t>(va.va_data_size);
      buf = static_cast<uint8_t *>(IOMallocData(length));
      if (!buf) {
        error = 12;
      } else {
        size_t at = 0;
        while (at < length) {
          size_t chunk = length - at;
          if (chunk > (1u << 20)) chunk = (1u << 20);
          int resid = 0;
          error = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(buf + at), static_cast<int>(chunk),
                          static_cast<off_t>(at), UIO_SYSSPACE, IO_NOAUTH,
                          vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
          if (error || static_cast<size_t>(resid) >= chunk) {
            if (!error) error = 5;
            break;
          }
          at += chunk - static_cast<size_t>(resid);
        }
      }
    }
  }
  if (vp) vnode_close(vp, FREAD, ctx);
  if (error) {
    if (buf) IOFreeData(buf, length);
    return error;
  }
  *data_out = buf;
  *size_out = static_cast<uint32_t>(length);
  return 0;
}
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSIterator.h>
#include <IOKit/IOBSD.h>
#include <kern/thread.h>
#if defined(BH547_UFS_QUEUED_IO)
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#endif
#include <kern/clock.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>

// Console keep-alive during this driver's register waits (see QcomXnuUsbDebug).


// Provided by kernel/QcomUfsDma.c: the UFS DMA buffer carved out of the kernel's
// own static image, because the physically-contiguous allocator never returns on
// this port (see osfmk/kern/startup.c).
extern "C" void *qcom_ufs_dma_take (unsigned long *phys);
extern "C" unsigned long qcom_ufs_dma_size (void);
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include "GccUfs.h"
#include "RootDiagnostics.h"
#include "TransferPoll.h"
#include "SmmuTakeover.h"
#if defined(BH547_TRANSLATED_DMA)
#include "AppsSmmuDmaPort.h"
#endif

static UfsRootDiagnostics gRootDiagnostic;
static bool gRootDiagnosticEnabled;
static void rootDiagnosticFailure (const char *reason);

// xuanyuan: show the failure reason on the diagnostic page (survives without USB).

extern "C" int snprintf (char *, unsigned long, const char *, ...);

extern "C" {
// Optional passive observer; absent in ordinary builds. It may run while a
// window lock is held, so its contract forbids blocking or transport access.
void boot_progress_poll (void) __attribute__((weak));
volatile uint32_t native_ufs_probe_calls = 0;
volatile uint32_t native_ufs_matched = 0;
volatile uint32_t native_ufs_probe_requested = 0;
static unsigned gLastPolls = 0;
static uint32_t gLastRb0 = 0, gLastRb8 = 0;
volatile uint32_t native_ufs_mapped = 0;
volatile uint32_t native_ufs_status = 0;
// Root start: 1 entered, 2 host up, 3 layout found; the last soft-failure reason (a static string), for the boot page.
volatile uint32_t native_ufs_root_step = 0;
const char *volatile native_ufs_root_failure = nullptr;
volatile uint32_t native_ufs_cap = 0;
volatile uint32_t native_ufs_version = 0;
volatile uint32_t native_ufs_hcs = 0;
volatile uint32_t native_ufs_hce = 0;
volatile uint32_t native_ufs_utrl_ready = 0;
volatile uint32_t native_ufs_uic_status = 0;
volatile uint32_t native_ufs_uic_result = 0;
}

class NativeUfs : public IOService {
  OSDeclareDefaultStructors (NativeUfs)
  OSSharedPtr<IOMemoryMap> fMap;
  OSSharedPtr<IOBufferMemoryDescriptor> fCmdDesc;
  void inspect (void);
  void adoptAndRead (unsigned level);
  void dumpFirmwareList (void);
  void inspectSmmu (void);
  void inspectContextBanks (void);
  bool startRoot (IOService *provider);
public:
  static bool waitSet (uintptr_t base, unsigned offset, uint32_t mask, unsigned loops);
  IOService *probe (IOService *provider, SInt32 *score) override;
  bool start (IOService *provider) override;
  void stop (IOService *provider) override;
};

OSDefineMetaClassAndStructors (NativeUfs, IOService)

extern "C" IOService *xuanyuan_ufs_allocate() { return new NativeUfs; }

static uint32_t read32 (uintptr_t base, unsigned offset)
{
  return *reinterpret_cast<volatile uint32_t *> (base + offset);
}

static void write32 (uintptr_t base, unsigned offset, uint32_t value)
{
  *reinterpret_cast<volatile uint32_t *> (base + offset) = value;
}

// A device tree "compatible" property is a list of NUL-terminated strings, and IODTPlatformExpert
// copies it into the nub unchanged, so the provider's property is an OSData of that list. Compare
// whole entries: matching inside an entry would also accept a name that merely starts with one of
// them ("qcom,ufshc2"), and that has to stay a non-match.
static bool listContains (const char *data, size_t length, const char *wanted)
{
  size_t lengthWanted = 0;
  while (wanted[lengthWanted]) {
    lengthWanted++;
  }
  size_t at = 0;
  while (at < length) {
    size_t end = at;
    while (end < length && data[end] != '\0') {
      end++;
    }
    if (end - at == lengthWanted && memcmp (data + at, wanted, lengthWanted) == 0) {
      return true;
    }
    at = end + 1;
  }
  return false;
}

IOService *NativeUfs::probe (IOService *provider, SInt32 *score)
{
  native_ufs_probe_calls = native_ufs_probe_calls + 1;
  if (OSDynamicCast (IOPlatformExpertDevice, provider)) {
    // Second personality (KernelConfigTables: IOMatchCategory NativeUfsRoot): attaches to the
    // root device, which starts before the platform expert publishes IOResources, so the
    // hardware probes run before the original AMFI (whose start panics without a PMGR).
    native_ufs_matched = 1;
    if (score) {
      *score = 500;
    }
    return this;
  }
  OSObject *property = provider->getProperty ("compatible");
  OSData *data = OSDynamicCast (OSData, property);
  OSString *string = OSDynamicCast (OSString, property);
  // The stock dada tree names the controller "qcom,ufshc" alone; the mainline sm8750.dtsi lists the
  // SoC-qualified name first. Accept both: this is an SM8750 board and a later tree may publish
  // either shape. The compare is per entry, not a substring search (see listContains).
  static const char *const accepted[] = { "qcom,ufshc", "qcom,sm8750-ufshc" };
  bool match = false;
  if (data) {
    const char *text = static_cast<const char *> (data->getBytesNoCopy ());
    for (size_t index = 0; text && index < sizeof (accepted) / sizeof (accepted[0]); index++) {
      match = match || listContains (text, data->getLength (), accepted[index]);
    }
  } else if (string) {
    // An OSString property is one name; listContains also handles that shape, because a buffer with no
    // trailing NUL is compared as a single final entry.
    const char *text = string->getCStringNoCopy ();
    for (size_t index = 0; text && index < sizeof (accepted) / sizeof (accepted[0]); index++) {
      match = match || listContains (text, string->getLength (), accepted[index]);
    }
  }
  if (!match) {
    return nullptr;
  }
  native_ufs_matched = 1;
  if (score) {
    *score = 1000;
  }
  return this;
}

bool NativeUfs::waitSet (uintptr_t base, unsigned offset, uint32_t mask, unsigned loops)
{
  for (unsigned index = 0; index < loops; index++) {
    if ((read32 (base, offset) & mask) == mask) {
      return true;
    }
    if ((index & 0xfffu) == 0u) {
      
    }
    IODelay (1);
  }
  return false;
}

// Read-only inspection (native-ufs-probe=2): reports what firmware left behind.
// The physical windows are the stock device tree's GCC (0x100000) and UFS host
// (0x1d84000, 0x3000) ranges. The controller is read only if the GCC says its
// GDSC is powered and the AXI/AHB branches are running; nothing is written.
static uintptr_t mapPhys (uint64_t phys, uint64_t length, OSSharedPtr<IOMemoryMap> &keep)
{
  IODeviceMemory *memory = IODeviceMemory::withRange (phys, length);
  if (!memory) {
    return 0;
  }
  keep = OSSharedPtr<IOMemoryMap> (memory->map (kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
  memory->release ();
  return keep ? static_cast<uintptr_t> (keep->getVirtualAddress ()) : 0;
}

void NativeUfs::inspect (void)
{
  OSSharedPtr<IOMemoryMap> gccMap, memPhyMap, hcMap;
  uintptr_t gcc = mapPhys (GCC_BASE + 0x77000, 0x1000, gccMap);
  uintptr_t memPhy = mapPhys (GCC_BASE + 0x9e000, 0x1000, memPhyMap);
  if (!gcc || !memPhy) {
    panic ("NATIVE_UFS inspect: GCC map failed gcc=%p memphy=%p", (void *) gcc, (void *) memPhy);
  }
  uint32_t gdsc = read32 (gcc, GCC_UFS_PHY_GDSCR - 0x77000);
  uint32_t axi = read32 (gcc, GCC_UFS_PHY_AXI_ENABLE - 0x77000);
  uint32_t ahb = read32 (gcc, GCC_UFS_PHY_AHB_ENABLE - 0x77000);
  uint32_t unipro = read32 (gcc, GCC_UFS_PHY_UNIPRO_CORE_ENABLE - 0x77000);
  uint32_t txs = read32 (gcc, GCC_UFS_PHY_TX_SYMBOL0_ENABLE - 0x77000);
  uint32_t rxs = read32 (gcc, GCC_UFS_PHY_RX_SYMBOL0_ENABLE - 0x77000);
  uint32_t aux = read32 (gcc, GCC_UFS_PHY_PHY_AUX_ENABLE - 0x77000);
  uint32_t memGdsc = read32 (memPhy, 0);
  // GDSCR bit31 PWR_ON; CBCR bit31 CLK_OFF.
  bool powered = (gdsc & 0x80000000U) != 0;
  // Hardware 2026-10-17: AXI running, AHB enabled but CLK_OFF (bit31). With bit1 (HW gating)
  // set the branch wakes on access, so enable bits, not CLK_OFF, gate the read-only probe.
  bool busClocks = !(axi & 0x80000000U) && (ahb & 0x1U) && (axi & 0x1U);
  uint32_t cap = 0, ver = 0, hcs = 0, hce = 0, utrlba = 0, is = 0;
  unsigned readHc = 0;
  if (powered && busClocks) {
    uintptr_t hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
    if (hc) {
      cap = read32 (hc, 0x00);
      ver = read32 (hc, 0x08);
      is = read32 (hc, 0x20);
      hcs = read32 (hc, 0x30);
      hce = read32 (hc, 0x34);
      utrlba = read32 (hc, 0x50);
      readHc = 1;
    }
  }
  panic ("NATIVE_UFS inspect\n"
         "gdsc=%08x memphygdsc=%08x\n"
         "axi=%08x ahb=%08x unipro=%08x\n"
         "txsym=%08x rxsym=%08x aux=%08x\n"
         "hc_read=%u cap=%08x ver=%08x\n"
         "is=%08x hcs=%08x hce=%08x utrlba=%08x",
         gdsc, memGdsc, axi, ahb, unipro, txs, rxs, aux, readHc, cap, ver, is, hcs, hce, utrlba);
}

// Adopt the controller the firmware left running (native-ufs-probe=3) and issue
// read-only SCSI commands through one UTP transfer request slot. Nothing is written
// to the storage. The controller is not reset and the link is not restarted; the
// firmware's request list is stopped (refused if a request is outstanding) and replaced
// by ours. Interrupts stay masked and completion is polled.
namespace {
struct UfsResult {
  uint32_t ocs;      // UTRD overall command status; 0xf = never completed
  uint32_t response; // UPIU response byte
  uint32_t scsi;     // SCSI status byte
  uint32_t sense;    // sense key<<16 | ASC<<8 | ASCQ from the response UPIU's autosense data
  uint32_t senseLen; // sense data length reported by the device
  uint32_t seg;      // UPIU data segment length
};

static void be32 (uint8_t *at, uint32_t value)
{
  at[0] = value >> 24; at[1] = value >> 16; at[2] = value >> 8; at[3] = value;
}

static uint32_t getBe32 (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}
}

static void cacheClean (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc cvac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void cacheCleanInvalidate (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

// The region is mapped as device memory: only aligned element-sized stores are allowed
// (bzero's block zeroing faulted on hardware, 2026-10-17).
static void zero32 (void *start, size_t length)
{
  volatile uint32_t *word = static_cast<volatile uint32_t *> (start);
  for (size_t index = 0; index < length / 4; index++) {
    word[index] = 0;
  }
}


// Give the UFS stream a pass-through mapping the way Linux does on this firmware.
// Hardware 2026-10-17: after hand-off apps_smmu has sCR0 = 0x002f0406 (USFCFG=1, unmatched
// streams fault), no stream-match entry for the UFS host (ID 0x60, `iommus = <&apps_smmu 0x60
// 0x0>` in the board DT), a TYPE=BYPASS S2CR reads back as FAULT, and sCR0 writes are ignored.
// Linux (drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c, qcom_smmu_cfg_probe + qcom_smmu_write_s2cr,
// "bypass_quirk") meets exactly this: it reserves the LAST context bank (num_context_banks-1),
// writes SCTLR=0 (stage 1 disabled) and CBAR.TYPE=S1_TRANS_S2_BYPASS there, and maps a bypass
// stream as S2CR TYPE=TRANSLATE with CBNDX = that bank. S2CR is written before SMR
// (arm_smmu_write_sme). ARM IHI 0062D.c table 3-1 additionally requires VA64=1
// for inputs above 32 bits even with SCTLR.M=0. Storage DMA path only; this
// is physical pass-through, not a page-table or Adreno 4 KiB qualification.
extern "C" int sm8750_smmu_configuration_take(uint32_t);
extern "C" int sm8750_smmu_configuration_give(uint32_t);
struct LocalUfsSmmuConfigurationLease {
  LocalUfsSmmuConfigurationLease(){
    unsigned attempts=0;while(sm8750_smmu_configuration_take(0x55465320u)){
      if(++attempts>=50000)panic("NATIVE_UFS SMMU configuration lease busy");IODelay(1);
    }
  }
  ~LocalUfsSmmuConfigurationLease(){if(sm8750_smmu_configuration_give(0x55465320u))panic("NATIVE_UFS SMMU configuration lease lost");}
};
static void smmuBypassStream (uint16_t stream, OSSharedPtr<IOMemoryMap> &keep, uint32_t *report,
                              uint64_t dma, uint64_t bytes)
{
  LocalUfsSmmuConfigurationLease configurationLease;
  uintptr_t smmu = mapPhys (0x15000000ULL, 0xd0000, keep);
  if (!smmu) {
    panic ("NATIVE_UFS smmu: map failed");
  }
  UfsSmmuPlan plan = planUfsSmmu (stream, dma, bytes, [smmu](unsigned offset) { return read32 (smmu, offset); });
  gRootDiagnostic.smmuId1 = read32 (smmu, 0x24);
  gRootDiagnostic.smmuId2 = read32 (smmu, 0x28);
  gRootDiagnostic.smmuSlot = plan.slot;
  if (plan.error) {
    gRootDiagnostic.stage = "SMMU planning";
    gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
    gRootDiagnostic.smr = plan.smr; gRootDiagnostic.s2cr = plan.s2cr;
    rootDiagnosticFailure (plan.error);
    panic ("NATIVE_UFS smmu: %s slot=%u smr=%x s2cr=%x", plan.error, plan.slot, plan.smr, plan.s2cr);
  }
  unsigned bank = plan.bank, index = plan.slot;
  uintptr_t cb = smmu + (plan.pages + bank) * 4096;
  const char *failure = configureUfsSmmu (plan, stream,
    [smmu](unsigned offset) { return read32 (smmu, offset); },
    [smmu](unsigned offset, uint32_t value) {
      write32 (smmu, offset, value);
      __asm__ volatile ("dsb sy" ::: "memory");
    });
  uint32_t smr = read32 (smmu, 0x800 + 4 * index), s2cr = read32 (smmu, 0xc00 + 4 * index);
  uint32_t cbar = read32 (smmu, 0x1000 + 4 * bank), sctlr = read32 (cb, 0x0);
  gRootDiagnostic.smr = smr; gRootDiagnostic.s2cr = s2cr;
  gRootDiagnostic.cbar = cbar; gRootDiagnostic.sctlr = sctlr;
  gRootDiagnostic.smmuId2 = read32 (smmu, 0x28);
  gRootDiagnostic.cba2r = read32 (smmu, 0x1800 + 4 * bank);
  if (failure) {
    gRootDiagnostic.stage = "SMMU readback";
    gRootDiagnostic.result = static_cast<uint32_t> (kIOReturnNotReady);
    rootDiagnosticFailure (failure);
    panic ("NATIVE_UFS smmu: %s idx=%u bank=%u cba2r=%x", failure, index, bank,
           gRootDiagnostic.cba2r);
  }
  report[0] = index | (bank << 16);
  report[1] = cbar;
  report[2] = sctlr;
}

void NativeUfs::adoptAndRead (unsigned level)
{
  OSSharedPtr<IOMemoryMap> hcMap;
  uintptr_t hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
  if (!hc) {
    panic ("NATIVE_UFS adopt: controller map failed");
  }
  // The controller's own request list is the one region its DMA is known to reach
  // (hardware 2026-10-17: a kernel-allocated buffer at 0xf080f000 reset the system when the
  // first command was issued, and nothing below 0xc8000000 is allocatable). The firmware
  // zeroed it; use 16 KiB from UTRLBA as ordinary cached memory (the DT marks the host
  // dma-coherent). Test instrument only: the kernel may also own these pages.
  uint64_t fwList = (uint64_t (read32 (hc, 0x54)) << 32) | read32 (hc, 0x50);
  if (!fwList || (fwList & 0xfff)) {
    panic ("NATIVE_UFS adopt: no usable firmware list base=%llx", fwList);
  }
  IOMemoryDescriptor *region = IOMemoryDescriptor::withPhysicalAddress (fwList, 16384, kIODirectionInOut);
  OSSharedPtr<IOMemoryMap> regionMap;
  if (region) {
    regionMap = OSSharedPtr<IOMemoryMap> (region->map (kIOMapAnywhere), OSNoRetain);
    region->release ();
  }
  if (!regionMap) {
    panic ("NATIVE_UFS adopt: firmware list map failed base=%llx", fwList);
  }
  uint8_t *virt = reinterpret_cast<uint8_t *> (regionMap->getVirtualAddress ());
  uint64_t phys = fwList;
  zero32 (virt, 16384);
  cacheClean (virt, 16384);
  // Layout: [0,4096) request list (slot 0 used), [4096,...) command + response UPIU +
  // PRDT, [8192,16384) data. Offsets follow UfsPassThruHci.c exactly: the controller
  // computes them as dword offsets from the UCD base (RuO = 32/4, RuL = 56/4,
  // PrdtO = (32+56)/4), so a larger reservation is not interchangeable with them.
  const uint32_t ucdOffset = 4096, rspOffset = 32, prdtOffset = 88, dataOffset = 8192;
  uint32_t hcsBefore = read32 (hc, 0x30);
  uint32_t doorbellBefore = read32 (hc, 0x58);
  if (doorbellBefore != 0 || read32 (hc, 0x78) != 0) {
    panic ("NATIVE_UFS adopt: firmware request outstanding doorbell=%08x hcs=%08x", doorbellBefore, hcsBefore);
  }
  OSSharedPtr<IOMemoryMap> smmuMap;
  uint32_t smmuReport[3] = { 0, 0, 0 };
  write32 (hc, 0x24, 0);            // mask interrupts
  // The firmware hands the controller over already running: HCE=1, UTRLRSR=1,
  // UTRLBA=d4bf7000, doorbell clear (probe=6). A stop/reprogram/start cycle does
  // not make it service a request afterwards (probe=4: doorbell stuck at 1, OCS
  // 0xf, empty response UPIU) and the SMMU records no fault for it (gfsr=0; the
  // stale cbfsr/FAR belong to an earlier firmware stream). Leave the run state
  // alone and publish the descriptor into the list the controller already owns.
  // HCE must stay set: dropping and raising it leaves HCS=0x8 (UCRDY only).
  smmuBypassStream (0x60, smmuMap, smmuReport, phys, 16384);
  write32 (hc, 0x20, 0xffffffffU);  // clear stale status
  if (!(read32 (hc, 0x60) & 1)) {
    write32 (hc, 0x60, 1);          // the firmware left it stopped; start it
    if (!NativeUfs::waitSet (hc, 0x30, 0x2, 100000)) {
      panic ("NATIVE_UFS adopt: request list not ready hcs=%08x hce=%08x ba=%08x",
             read32 (hc, 0x30), read32 (hc, 0x34), read32 (hc, 0x50));
    }
  }
  if (level == 3) {
    panic ("NATIVE_UFS adopt: list replaced\n"
           "phys=%llx hcs=%08x->%08x\n"
           "is=%08x db=%08x rsr=%08x ba=%08x bau=%08x ie=%08x",
           phys, hcsBefore, read32 (hc, 0x30), read32 (hc, 0x20), read32 (hc, 0x58),
           read32 (hc, 0x60), read32 (hc, 0x50), read32 (hc, 0x54), read32 (hc, 0x24));
  }

  auto command = [&] (uint8_t lun, const uint8_t *cdb, unsigned cdbLength, bool toHost, uint32_t length) -> UfsResult {
    uint8_t *utrd = virt;
    uint8_t *ucd = virt + ucdOffset;
    zero32 (utrd, 32);
    zero32 (ucd, 1024 + 16);
    zero32 (virt + dataOffset, 8192);
    ucd[0] = 0x01;                  // COMMAND UPIU
    ucd[1] = toHost ? 0x40 : 0x00;  // flags: read
    ucd[2] = lun;
    ucd[3] = 0;                     // task tag
    be32 (ucd + 12, length);        // expected data transfer length
    for (unsigned index = 0; index < cdbLength; index++) {
      ucd[16 + index] = cdb[index];
    }
    uint64_t ucdPhys = phys + ucdOffset;
    uint32_t direction = length ? (toHost ? 2U : 1U) : 0U;
    *reinterpret_cast<uint32_t *> (utrd + 0) = 0x11000000U | (direction << 25);
    *reinterpret_cast<uint32_t *> (utrd + 8) = 0x0fU;     // OCS: not completed
    *reinterpret_cast<uint32_t *> (utrd + 16) = static_cast<uint32_t> (ucdPhys & 0xffffff80U);
    *reinterpret_cast<uint32_t *> (utrd + 20) = static_cast<uint32_t> (ucdPhys >> 32);
    *reinterpret_cast<uint32_t *> (utrd + 24) = 14U | (8U << 16);   // RuL | RuO (dwords)
    uint32_t prdEntries = length ? 1U : 0U;
    *reinterpret_cast<uint32_t *> (utrd + 28) = prdEntries | (22U << 16);   // PrdtL | PrdtO
    if (length) {
      uint64_t dataPhys = phys + dataOffset;
      uint8_t *prd = ucd + prdtOffset;
      *reinterpret_cast<uint32_t *> (prd + 0) = static_cast<uint32_t> (dataPhys);
      *reinterpret_cast<uint32_t *> (prd + 4) = static_cast<uint32_t> (dataPhys >> 32);
      *reinterpret_cast<uint32_t *> (prd + 12) = length - 1;
    }
    cacheClean (virt, 16384);
    write32 (hc, 0x20, 0xffffffffU);
    // EDK2 UfsStartExecCmd: make sure the run-stop bit is set before the
    // doorbell. A stale doorbell bit from a stopped list keeps the slot
    // occupied, so clear it through UTRLCLR first (UFS HCI 5.4.4).
    if (!(read32 (hc, 0x60) & 1)) write32 (hc, 0x60, 1);
    // UTRLCLR (5.4.4): writing 1 to bit n clears doorbell bit n.
    if (read32 (hc, 0x58) & 1) write32 (hc, 0x5c, 1);
    write32 (hc, 0x58, 1);          // ring slot 0
    // Read the descriptor back through a fresh mapping: if the controller saw a
    // different value than we wrote, the write never reached the physical page
    // the controller reads (cache alias) rather than the controller rejecting it.
    __asm__ volatile ("dsb sy" ::: "memory");
    uint32_t rb0 = *reinterpret_cast<volatile uint32_t *> (virt + 0);
    uint32_t rb8 = *reinterpret_cast<volatile uint32_t *> (virt + 8);
    gLastRb0 = rb0; gLastRb8 = rb8;
    UfsResult result = { 0xf, 0xff, 0xff, 0, 0, 0 };
    bool done = false;
    unsigned polls = 0;
    // Original window: 100000 iterations of a 1 us delay. Restored after the
    // wide window proved the device never answers at all, so waiting longer
    // only delays the failure page.
    for (polls = 0; polls < 100000; polls++) {
      if (!(read32 (hc, 0x58) & 1)) {
        done = true;
        break;
      }
      IODelay (1);
    }
    gLastPolls = polls;
    cacheCleanInvalidate (virt, 16384);
    if (!done) {
      return result;
    }
    result.ocs = *reinterpret_cast<volatile uint32_t *> (utrd + 8) & 0xff;
    const uint8_t *rsp = ucd + rspOffset;
    result.response = rsp[6];
    result.scsi = rsp[7];
    // Response UPIU: 12-byte header, residual count, 16 reserved bytes, then the data segment
    // (2-byte sense length + sense data) at offset 32.
    result.seg = (uint32_t (rsp[10]) << 8) | rsp[11];
    result.senseLen = (uint32_t (rsp[32]) << 8) | rsp[33];
    result.sense = ((rsp[36] & 0xfU) << 16) | (uint32_t (rsp[46]) << 8) | rsp[47];
    return result;
  };

  // UIC commands are the one path this driver never exercised. HCS bits[10:8]
  // hold UPMCRS, and the value here is 1, which is the "link is in Hibernate"
  // state: the controller latches the doorbell and never completes, with IS
  // zero and no UIC error, because the UPIU cannot leave the host. DME_GET
  // reads a MIB attribute and DME_HIBERNATE_EXIT (0x18) brings the link back.
  auto uic = [&] (uint8_t opcode, uint16_t mib, uint32_t arg3, uint32_t *out) -> uint32_t {
    write32 (hc, 0x20, 0xffffffffU);          // clear UCCS and any stale status
    if (!NativeUfs::waitSet (hc, 0x30, 0x8, 100000)) {   // HCS.UCRDY must be set before UICCMD
      return 0xfffffffe;
    }
    write32 (hc, 0x94, (uint32_t (mib) << 16));
    write32 (hc, 0x98, 0);
    write32 (hc, 0x9c, arg3);
    write32 (hc, 0x90, opcode);
    if (!NativeUfs::waitSet (hc, 0x20, 0x400, 200000)) { // IS.UCCS
      return 0xfffffffd;
    }
    uint32_t arg2 = read32 (hc, 0x98);
    if (out) *out = read32 (hc, 0x9c);
    return arg2 & 0xff;                       // 0 is success
  };
  // The controller does not start servicing the UTP transfer list until it has
  // completed at least one UIC command after taking over from the firmware.
  // Probe 9 proved it: with no UIC traffic the doorbell sticks at 1 forever and
  // IS stays zero, while the same TEST UNIT READY completed in three polls
  // right after a DME_GET + DME_HIBERNATE_EXIT sequence -- and PA_PWR_MODE read
  // 0x11 (FAST_MODE), so the link was never hibernating. The wake-up was not
  // what helped; touching the UIC path was. Prime it before the first request.
  uint32_t uicPwr = 0, uicPwrStatus = 0, uicLanes = 0, uicLanesStatus = 0, uicExit = 0;
  uicPwrStatus = uic (0x01, 0x1571, 0, &uicPwr);       // DME_GET PA_PWR_MODE
  uicLanesStatus = uic (0x01, 0x1560, 0, &uicLanes);   // DME_GET PA_ActiveTxDataLanes
  uicExit = uic (0x18, 0, 0, nullptr);                 // DME_HIBERNATE_EXIT
  // NOP OUT (kind 0) and Query read requests (kind 1: opcode 0x05 READ FLAG, 0x03 READ ATTRIBUTE).
  // Read-only: no data segment, no state change on the device. Returns the UPIU response byte and
  // the 32-bit value field (attributes) or flag byte via *value; ocs 0xf means no completion.
  auto query = [&] (unsigned kind, uint8_t opcode, uint8_t idn, uint32_t *value, uint32_t *respByte) -> uint32_t {
    uint8_t *utrd = virt;
    uint8_t *ucd = virt + ucdOffset;
    zero32 (utrd, 32);
    zero32 (ucd, 1024 + 16);
    if (kind == 0) {
      ucd[0] = 0x00;                // NOP OUT
    } else {
      ucd[0] = 0x16;                // QUERY REQUEST
      ucd[5] = 0x01;                // query function (header dword 1, byte 1): standard read request
      ucd[12] = opcode;
      ucd[13] = idn;
    }
    ucd[3] = 1;                     // task tag
    uint64_t ucdPhys = phys + ucdOffset;
    *reinterpret_cast<uint32_t *> (utrd + 0) = 0x11000000U;
    *reinterpret_cast<uint32_t *> (utrd + 8) = 0x0fU;
    *reinterpret_cast<uint32_t *> (utrd + 16) = static_cast<uint32_t> (ucdPhys & 0xffffff80U);
    *reinterpret_cast<uint32_t *> (utrd + 20) = static_cast<uint32_t> (ucdPhys >> 32);
    *reinterpret_cast<uint32_t *> (utrd + 24) = 14U | (8U << 16);
    *reinterpret_cast<uint32_t *> (utrd + 28) = 22U << 16;
    cacheClean (virt, 16384);
    write32 (hc, 0x20, 0xffffffffU);
    // UTRIACR (5.4.7) can hold a non-zero aggregation timeout the firmware left:
    // with aggregation enabled the controller may hold completions, and a stale
    // value keeps the doorbell unserviced. Clear it for polled operation.
    write32 (hc, 0x4c, 0);
    if (!(read32 (hc, 0x60) & 1)) write32 (hc, 0x60, 1);
    if (read32 (hc, 0x58) & 1) write32 (hc, 0x5c, 1);
    write32 (hc, 0x58, 1);
    bool done = false;
    for (unsigned loops = 0; loops < 100000; loops++) {
      if (!(read32 (hc, 0x58) & 1)) {
        done = true;
        break;
      }
      IODelay (1);
    }
    cacheCleanInvalidate (virt, 16384);
    if (!done) {
      return 0xf;
    }
    const uint8_t *rsp = ucd + rspOffset;
    *respByte = (uint32_t (rsp[0]) << 8) | rsp[6];     // response type << 8 | query/NOP response
    *value = getBe32 (rsp + 20);
    return *reinterpret_cast<volatile uint32_t *> (utrd + 8) & 0xff;
  };
  // Device state before waking it. Hardware 2026-10-17: NOP OUT answers, fDeviceInit = 0 (done),
  // bCurrentPowerMode = 0x33 (UFS-PowerDown) and every LU returns NOT READY. Linux resumes the
  // device with START STOP UNIT (power condition ACTIVE) to the UFS Device well-known LU 0xD0
  // (ufshcd_set_dev_pwr_mode); no user data is touched.
  uint32_t powerBefore = 0, powerAfter = 0, queryResp = 0, ignoredValue = 0;
  uint32_t wakeStatus = 0xee;
  if (level == 5) {
    // The UIC prime already ran above. Report what it found and whether the
    // first storage command now completes, which is the whole question.
    uint8_t tur5[6] = { 0, 0, 0, 0, 0, 0 };
    UfsResult t5 = command (0, tur5, 6, false, 0);
    panic ("NATIVE_UFS probe5: UIC prime\n"
           "pwr=%08x st=%08x lanes=%08x st=%08x exit=%08x\n"
           "hcs=%08x is=%08x db=%08x rsr=%08x polls=%u\n"
           "ocs=%x resp=%02x scsi=%02x rsp=%08x %08x",
           uicPwr, uicPwrStatus, uicLanes, uicLanesStatus, uicExit,
           read32 (hc, 0x30), read32 (hc, 0x20), read32 (hc, 0x58), read32 (hc, 0x60), gLastPolls,
           t5.ocs, t5.response, t5.scsi,
           getBe32 (virt + ucdOffset + rspOffset), getBe32 (virt + ucdOffset + rspOffset + 4));
  }
  if (level == 9) {
    query (1, 0x03, 0x02, &powerBefore, &queryResp);     // READ ATTRIBUTE bCurrentPowerMode
    uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };          // START STOP UNIT, power condition ACTIVE
    UfsResult w = command (0xd0, ssu, 6, false, 0);
    wakeStatus = (w.ocs << 16) | (w.response << 8) | w.scsi;
    for (unsigned settle = 0; settle < 50; settle++) {
      IODelay (1000);
    }
    query (1, 0x03, 0x02, &powerAfter, &queryResp);
    (void) ignoredValue;
  }
  if (level == 4) {
    // REG_UFS_MEM_CFG (0x300) bit0 is MCQ_MODE_SELECT. Probe 8 measured it as
    // zero, so the firmware left this controller on the legacy UTRL path and
    // MCQ is not the reason the doorbell sticks. Report it so a future firmware
    // that flips the mode is visible immediately, and read MCQCAP at 0x04 for
    // the queue count and config block offset.
    uint32_t memCfg = read32 (hc, 0x300);
    uint32_t mcqCap = read32 (hc, 0x04);
    uint8_t tur0[6] = { 0, 0, 0, 0, 0, 0 };
    UfsResult t = command (0, tur0, 6, false, 0);
    const uint8_t *rsp0 = virt + ucdOffset + rspOffset;
    uint32_t dw0 = *reinterpret_cast<volatile uint32_t *> (virt + 0);
    // The SMMU is the other half of this failure: if the controller read the
    // request list but its DMA was rejected, the global fault register (0x48)
    // and the per-bank FSR/FAR at context bank + 0x58/0x60 say so, while the
    // doorbell stays set. Read them after the attempt.
    uintptr_t smmu = smmuMap ? static_cast<uintptr_t> (smmuMap->getVirtualAddress ()) : 0;
    uint32_t gfsr = 0, cbfsr = 0, farLo = 0, farHi = 0, cbBar = 0, cbSctlr = 0;
    if (smmu) {
      unsigned cbBank = (smmuReport[0] >> 16) & 0xffff;
      unsigned cbPages = 1U << (((read32 (smmu, 0x24) >> 28) & 7) + 1);
      uintptr_t cb = smmu + (cbPages + cbBank) * 4096;
      gfsr = read32 (smmu, 0x48);
      cbfsr = read32 (cb, 0x58);
      farLo = read32 (cb, 0x60);
      farHi = read32 (cb, 0x64);
      cbBar = read32 (smmu, 0x1000 + 4 * cbBank);
      cbSctlr = read32 (cb, 0x0);
    }
    // The real MCQ switch is REG_UFS_MEM_CFG (0x300) bit0, not 0x10: the values
    // dumped in probe 7 at 0x0c/0x10/0x14 were EXT_CONTROLLER_CAPABILITIES and
    // the controller PID/MID, which say nothing about the submission mode.
    // Probe 8 measured the bit as zero, so the legacy path is the live one.
    static char mcq[900];
    int used = snprintf (mcq, sizeof (mcq),
                         "memcfg=%08x sel=%u mcqcap=%08x qcfg=%08x maxq=%u\n",
                         memCfg, memCfg & 1, mcqCap,
                         ((mcqCap >> 16) & 0xff) * 0x200, (mcqCap & 0xff) + 1);
    // The queue config block sits at QCFGPTR*0x200 (0x1C000 on this part), well
    // outside the 0x3000 window we map, so record what the low window shows.
    for (unsigned off = 0x300; off < 0x320 && used < 800; off += 4) {
      used += snprintf (mcq + used, sizeof (mcq) - used, "%03x=%08x ", off, read32 (hc, off));
    }
    panic ("NATIVE_UFS adopt: TEST UNIT READY lun0\n"
           "ocs=%x resp=%02x scsi=%02x\n"
           "phys=%llx hcs=%08x->%08x smmu idx/bank=%08x cbar=%08x\n"
           "is=%08x db=%08x rsr=%08x hce=%08x iacr=%08x polls=%u\n"
           "utrd0=%08x ucd=%08x rb=%08x/%08x\n"
           "smmu gfsr=%08x cbfsr=%08x far=%08x%08x cbar=%08x sctlr=%08x\n"
           "uic pa=%08x dl=%08x net=%08x tr=%08x dme=%08x\n"
           "cap=%08x\n"
           "rsp=%08x %08x\n"
           "%s",
           t.ocs, t.response, t.scsi, phys, hcsBefore, read32 (hc, 0x30), smmuReport[0], smmuReport[1],
           read32 (hc, 0x20), read32 (hc, 0x58), read32 (hc, 0x60), read32 (hc, 0x34),
           read32 (hc, 0x4c), gLastPolls,
           dw0, static_cast<uint32_t> (phys + ucdOffset), gLastRb0, gLastRb8,           gfsr, cbfsr, farHi, farLo, cbBar, cbSctlr,
           read32 (hc, 0x38), read32 (hc, 0x3c), read32 (hc, 0x40), read32 (hc, 0x44),
           read32 (hc, 0x48),
           read32 (hc, 0x00),
           getBe32 (rsp0), getBe32 (rsp0 + 4), mcq);
  }
  uint32_t hcsAfter = 0;
  const unsigned maxLun = 6;
  uint32_t status[maxLun], last[maxLun], blockSize[maxLun], senseOf[maxLun];
  for (unsigned lun = 0; lun < maxLun; lun++) {
    status[lun] = 0xee; last[lun] = 0; blockSize[lun] = 0; senseOf[lun] = 0;
    uint8_t tur[6] = { 0x00, 0, 0, 0, 0, 0 };
    UfsResult r = { 0xf, 0xff, 0xff, 0, 0, 0 };
    for (unsigned attempt = 0; attempt < 3; attempt++) {
      r = command (static_cast<uint8_t> (lun), tur, 6, false, 0);
      if (lun == 0 && attempt == 0 && r.ocs == 0xf) {
        // Never completed: stop here and report instead of waiting out every command.
        const uint8_t *rsp = virt + ucdOffset + rspOffset;
        panic ("NATIVE_UFS adopt: first command did not complete\n"
               "phys=%llx hcs=%08x->%08x\n"
               "is=%08x db=%08x rsr=%08x ba=%08x\n"
               "utrd2=%08x rsp=%08x %08x",
               phys, hcsBefore, read32 (hc, 0x30),
               read32 (hc, 0x20), read32 (hc, 0x58), read32 (hc, 0x60), read32 (hc, 0x50),
               *reinterpret_cast<volatile uint32_t *> (virt + 8), getBe32 (rsp), getBe32 (rsp + 4));
      }
      if (r.ocs == 0 && r.scsi == 0) {
        break;
      }
    }
    uint8_t cap[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    r = command (static_cast<uint8_t> (lun), cap, 10, true, 8);
    status[lun] = (r.ocs << 16) | (r.response << 8) | r.scsi;
    senseOf[lun] = r.sense;
    if (r.ocs == 0 && r.scsi == 0) {
      last[lun] = getBe32 (virt + dataOffset);
      blockSize[lun] = getBe32 (virt + dataOffset + 4);
    }
  }
  if (level == 9) {
    // Read-only GPT survey of LUN 0 (4096-byte blocks): header fields and CRCs for before/after
    // comparison, then every non-empty entry among the first 64. Nothing is written.
    if (blockSize[0] != 4096) {
      panic ("NATIVE_UFS gpt: unexpected LUN0 block size %08x", blockSize[0]);
    }
    uint8_t rd[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    UfsResult h = command (0, rd, 10, true, 4096);
    if (h.ocs != 0 || h.scsi != 0) {
      panic ("NATIVE_UFS gpt: header read failed ocs=%x resp=%x scsi=%x", h.ocs, h.response, h.scsi);
    }
    const uint8_t *hdr = virt + dataOffset;
    auto le32 = [] (const uint8_t *at) -> uint32_t {
      return uint32_t (at[0]) | (uint32_t (at[1]) << 8) | (uint32_t (at[2]) << 16) | (uint32_t (at[3]) << 24);
    };
    auto le64 = [&] (const uint8_t *at) -> uint64_t {
      return uint64_t (le32 (at)) | (uint64_t (le32 (at + 4)) << 32);
    };
    uint32_t sig0 = le32 (hdr), sig1 = le32 (hdr + 4), hdrCrc = le32 (hdr + 16), entCrc = le32 (hdr + 88);
    uint64_t curLba = le64 (hdr + 24), bakLba = le64 (hdr + 32), firstUsable = le64 (hdr + 40), lastUsable = le64 (hdr + 48);
    uint64_t entLba = le64 (hdr + 72);
    uint32_t entCount = le32 (hdr + 80), entSize = le32 (hdr + 84);
    uint32_t guid0 = le32 (hdr + 56), guid1 = le32 (hdr + 60), guid2 = le32 (hdr + 64), guid3 = le32 (hdr + 68);
    if (sig0 != 0x20494645U || sig1 != 0x54524150U || entSize != 128 || entLba > 64) {
      panic ("NATIVE_UFS gpt: unexpected header sig=%08x %08x esz=%u elba=%llx", sig0, sig1, entSize, entLba);
    }
    uint32_t shown = entCount > 64 ? 64 : entCount;
    uint32_t blocks = (shown * 128 + 4095) / 4096;
    uint8_t rd2[10] = { 0x28, 0, 0, 0, 0, uint8_t (entLba), 0, 0, uint8_t (blocks), 0 };
    UfsResult e = command (0, rd2, 10, true, blocks * 4096);
    if (e.ocs != 0 || e.scsi != 0) {
      panic ("NATIVE_UFS gpt: entries read failed ocs=%x scsi=%x", e.ocs, e.scsi);
    }
    const uint8_t *ents = virt + dataOffset;
    static char text[3400];
    int used = snprintf (text, sizeof (text),
                         "NATIVE_UFS gpt LUN0 hdr crc=%08x ents crc=%08x cnt=%u\n"
                         "cur=%llx backup=%llx usable=%llx..%llx elba=%llx\n"
                         "disk guid %08x %08x %08x %08x last=%08x\n",
                         hdrCrc, entCrc, entCount, curLba, bakLba, firstUsable, lastUsable, entLba,
                         guid0, guid1, guid2, guid3, last[0]);
    unsigned column = 0, listed = 0;
    for (uint32_t index = 0; index < shown && used < int (sizeof (text)) - 80; index++) {
      const uint8_t *entry = ents + index * 128;
      bool empty = true;
      for (unsigned b = 0; b < 16; b++) {
        if (entry[b]) { empty = false; break; }
      }
      if (empty) {
        continue;
      }
      char name[14];
      for (unsigned c = 0; c < 13; c++) {
        uint8_t lo = entry[56 + 2 * c], hi = entry[57 + 2 * c];
        name[c] = (hi == 0 && lo >= 32 && lo < 127) ? char (lo) : (lo ? '?' : 0);
        if (!name[c]) { name[c] = 0; break; }
      }
      name[13] = 0;
      used += snprintf (text + used, sizeof (text) - used, "%u:%s %llx-%llx%s", index, name,
                        le64 (entry + 32), le64 (entry + 40), (++column % 3) ? "  " : "\n");
      listed++;
    }
    snprintf (text + used, sizeof (text) - used, "\nlisted=%u", listed);
    panic ("%s", text);
  }
  // INQUIRY of LUN 0: vendor/product bytes 8..23.
  uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 };
  UfsResult inq = command (0, inquiry, 6, true, 36);
  uint32_t inqWord[4] = { 0, 0, 0, 0 };
  for (unsigned index = 0; index < 4; index++) {
    inqWord[index] = getBe32 (virt + dataOffset + 8 + index * 4);
  }
  // LBA 1 of LUN 0 holds the GPT header when the block size is 4096 (or 512).
  uint32_t gptStatus = 0xee, sig0 = 0, sig1 = 0;
  if (blockSize[0] >= 512 && blockSize[0] <= 4096) {
    uint8_t read10[10] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0 };
    UfsResult g = command (0, read10, 10, true, blockSize[0]);
    gptStatus = (g.ocs << 16) | (g.response << 8) | g.scsi;
    if (g.ocs == 0 && g.scsi == 0) {
      sig0 = *reinterpret_cast<uint32_t *> (virt + dataOffset);
      sig1 = *reinterpret_cast<uint32_t *> (virt + dataOffset + 4);
    }
  }
  hcsAfter = read32 (hc, 0x30);
  panic ("NATIVE_UFS adopt+read\n"
         "uic pwr=%08x st=%08x lanes=%08x st=%08x exit=%08x\n"
         "hcs %08x->%08x pwr %08x->%08x ssu=%06x\n"
         "L0 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L1 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L2 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L3 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L4 st=%06x last=%08x bs=%08x sns=%06x\n"
         "L5 st=%06x last=%08x bs=%08x sns=%06x\n"
         "inq st=%06x %08x %08x %08x %08x\n"
         "inq sns=%06x slen=%x seg=%x\n"
         "rsp0 %08x %08x %08x %08x\n"
         "rsp8 %08x %08x %08x %08x\n"
         "gpt st=%06x sig=%08x %08x",
         uicPwr, uicPwrStatus, uicLanes, uicLanesStatus, uicExit,
         hcsBefore, hcsAfter, powerBefore, powerAfter, wakeStatus,
         status[0], last[0], blockSize[0], senseOf[0], status[1], last[1], blockSize[1], senseOf[1],
         status[2], last[2], blockSize[2], senseOf[2], status[3], last[3], blockSize[3], senseOf[3],
         status[4], last[4], blockSize[4], senseOf[4], status[5], last[5], blockSize[5], senseOf[5],
         (inq.ocs << 16) | (inq.response << 8) | inq.scsi, inqWord[0], inqWord[1], inqWord[2], inqWord[3],
         inq.sense, inq.senseLen, inq.seg,
         getBe32 (virt + ucdOffset + rspOffset), getBe32 (virt + ucdOffset + rspOffset + 4),
         getBe32 (virt + ucdOffset + rspOffset + 8), getBe32 (virt + ucdOffset + rspOffset + 12),
         getBe32 (virt + ucdOffset + rspOffset + 32), getBe32 (virt + ucdOffset + rspOffset + 36),
         getBe32 (virt + ucdOffset + rspOffset + 40), getBe32 (virt + ucdOffset + rspOffset + 44),
         gptStatus, sig0, sig1);
}

// Read-only dump of the request list the firmware left (native-ufs-probe=6): shows where
// the firmware placed its descriptors, to compare with an allocation the controller's DMA
// is known to reach. Nothing is written and no register is touched except reads.
static uint32_t dumpWord (const volatile uint32_t *base, unsigned index)
{
  return base[index];
}

void NativeUfs::dumpFirmwareList (void)
{
  OSSharedPtr<IOMemoryMap> hcMap, listMap, ucdMap;
  uintptr_t hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, hcMap);
  if (!hc) {
    panic ("NATIVE_UFS dump: controller map failed");
  }
  uint64_t listPhys = (uint64_t (read32 (hc, 0x54)) << 32) | read32 (hc, 0x50);
  uint32_t db = read32 (hc, 0x58), rsr = read32 (hc, 0x60), hcs = read32 (hc, 0x30);
  IOMemoryDescriptor *listDesc = IOMemoryDescriptor::withPhysicalAddress (listPhys, 4096, kIODirectionIn);
  if (!listDesc) {
    panic ("NATIVE_UFS dump: list descriptor failed phys=%llx", listPhys);
  }
  listMap = OSSharedPtr<IOMemoryMap> (listDesc->map (kIOMapAnywhere), OSNoRetain);
  listDesc->release ();
  if (!listMap) {
    panic ("NATIVE_UFS dump: list map failed phys=%llx", listPhys);
  }
  const volatile uint32_t *utrd = reinterpret_cast<const volatile uint32_t *> (listMap->getVirtualAddress ());
  uint64_t ucdPhys = (uint64_t (dumpWord (utrd, 5)) << 32) | (dumpWord (utrd, 4) & 0xffffff80U);
  uint32_t ucd0 = 0, ucd1 = 0, ucd2 = 0, ucd3 = 0;
  if (ucdPhys) {
    IOMemoryDescriptor *ucdDesc = IOMemoryDescriptor::withPhysicalAddress (ucdPhys, 4096, kIODirectionIn);
    if (ucdDesc) {
      ucdMap = OSSharedPtr<IOMemoryMap> (ucdDesc->map (kIOMapAnywhere), OSNoRetain);
      ucdDesc->release ();
      if (ucdMap) {
        const volatile uint32_t *ucd = reinterpret_cast<const volatile uint32_t *> (ucdMap->getVirtualAddress ());
        ucd0 = dumpWord (ucd, 0); ucd1 = dumpWord (ucd, 1); ucd2 = dumpWord (ucd, 2); ucd3 = dumpWord (ucd, 3);
      }
    }
  }
  panic ("NATIVE_UFS dump: firmware list\n"
         "list=%llx hcs=%08x db=%08x rsr=%08x\n"
         "utrd0 %08x %08x %08x %08x\n"
         "utrd0 %08x %08x %08x %08x\n"
         "utrd1 %08x %08x %08x %08x\n"
         "ucd=%llx %08x %08x %08x %08x",
         listPhys, hcs, db, rsr,
         dumpWord (utrd, 0), dumpWord (utrd, 1), dumpWord (utrd, 2), dumpWord (utrd, 3),
         dumpWord (utrd, 4), dumpWord (utrd, 5), dumpWord (utrd, 6), dumpWord (utrd, 7),
         dumpWord (utrd, 8), dumpWord (utrd, 9), dumpWord (utrd, 10), dumpWord (utrd, 11),
         ucdPhys, ucd0, ucd1, ucd2, ucd3);
}

// Read-only dump of the apps SMMU (apps_smmu@15000000) global register space and the stream
// match entry for the UFS stream ID 0x60 (native-ufs-probe=7). SMMUv2 layout: sCR0 0x0,
// IDR0 0x20, sGFSR 0x48, SMR(n) 0x800+4n, S2CR(n) 0xc00+4n. Nothing is written.
void NativeUfs::inspectSmmu (void)
{
  OSSharedPtr<IOMemoryMap> map;
  uintptr_t smmu = mapPhys (0x15000000ULL, 0x1000, map);
  if (!smmu) {
    panic ("NATIVE_UFS smmu: map failed");
  }
  uint32_t scr0 = read32 (smmu, 0x00), idr0 = read32 (smmu, 0x20), idr1 = read32 (smmu, 0x24);
  uint32_t gfsr = read32 (smmu, 0x48);
  unsigned count = idr0 & 0xff;
  if (count > 128) {
    count = 128;
  }
  unsigned match = 0xffff, valid = 0, typeCount[4] = { 0, 0, 0, 0 };
  uint32_t matchSmr = 0, matchS2cr = 0;
  for (unsigned index = 0; index < count; index++) {
    uint32_t smr = read32 (smmu, 0x800 + 4 * index);
    uint32_t s2cr = read32 (smmu, 0xc00 + 4 * index);
    if (smr & 0x80000000U) {
      valid++;
      typeCount[(s2cr >> 16) & 3]++;
      uint32_t mask = (smr >> 16) & 0x7fff;
      if (match == 0xffff && (((smr ^ 0x60U) & 0x7fffU) & ~mask) == 0) {
        match = index;
        matchSmr = smr;
        matchS2cr = s2cr;
      }
    }
  }
  panic ("NATIVE_UFS smmu\n"
         "scr0=%08x idr0=%08x idr1=%08x gfsr=%08x\n"
         "nsmr=%u valid=%u types t0=%u t1=%u t2=%u\n"
         "sid0x60 match=%x smr=%08x s2cr=%08x",
         scr0, idr0, idr1, gfsr, count, valid, typeCount[0], typeCount[1], typeCount[2],
         match, matchSmr, matchS2cr);
}

// Read-only context-bank survey (native-ufs-probe=8): CBAR/CBA2R in gr1 and SCTLR/TTBR0 in the
// context banks, to find a bank the hypervisor leaves to us. Nothing is written.
void NativeUfs::inspectContextBanks (void)
{
  OSSharedPtr<IOMemoryMap> map;
  uintptr_t smmu = mapPhys (0x15000000ULL, 0xd0000, map);
  if (!smmu) {
    panic ("NATIVE_UFS cb: map failed");
  }
  uint32_t idr1 = read32 (smmu, 0x24);
  unsigned numCb = idr1 & 0xff;
  unsigned globalPages = 1U << (((idr1 >> 28) & 7) + 1);
  if (globalPages > 128 || numCb > 128 || (globalPages + numCb) * 0x1000 > 0xd0000) {
    panic ("NATIVE_UFS cb: unexpected geometry idr1=%08x", idr1);
  }
  unsigned cbarZero = 0, sctlrZero = 0, mSet = 0, bothZero = 0;
  uint32_t firstZero = 0xffff;
  for (unsigned index = 0; index < numCb; index++) {
    uint32_t cbar = read32 (smmu, 0x1000 + 4 * index);
    uint32_t sctlr = read32 (smmu + (globalPages + index) * 0x1000, 0x0);
    cbarZero += cbar == 0;
    sctlrZero += sctlr == 0;
    mSet += (sctlr & 1) != 0;
    if (cbar == 0 && sctlr == 0) {
      bothZero++;
      if (firstZero == 0xffff) {
        firstZero = index;
      }
    }
  }
  uintptr_t cb0 = smmu + globalPages * 0x1000, cb1 = cb0 + 0x1000, cbLast = cb0 + (numCb - 1) * 0x1000;
  panic ("NATIVE_UFS cb survey\n"
         "ncb=%u pages=%u cbar0=%u sctlr0=%u msset=%u both0=%u first0=%x\n"
         "cbar[0]=%08x cbar[1]=%08x cbar[%u]=%08x\n"
         "sctlr[0]=%08x sctlr[1]=%08x sctlr[last]=%08x\n"
         "cba2r[0]=%08x cba2r[1]=%08x",
         numCb, globalPages, cbarZero, sctlrZero, mSet, bothZero, firstZero,
         read32 (smmu, 0x1000), read32 (smmu, 0x1004), numCb - 1, read32 (smmu, 0x1000 + 4 * (numCb - 1)),
         read32 (cb0, 0), read32 (cb1, 0), read32 (cbLast, 0),
         read32 (smmu, 0x1800), read32 (smmu, 0x1804));
}

// ======================================================================================
// Root media: the live controller as a read-only block device.
//
// One shared host (a single UTP request slot, polled; interrupts stay masked) serves every
// block device. The DMA region is ordinary cached, physically contiguous kernel memory with
// explicit cache maintenance around each command. The request list and its
// descriptors use the transport DMA address recorded in gHost.phys.
// Nothing here writes to the storage: only INQUIRY-class and READ(10) commands are built, plus
// the single START STOP UNIT that wakes the device from the power-down the firmware left.
// ======================================================================================
namespace {
#include "RootTransportLayout.h"

struct UfsHost {
  OSSharedPtr<IOMemoryMap> hcMap, smmuMap;
  uintptr_t hc;
  IOBufferMemoryDescriptor *dma;
  uint8_t *virt;
  uint64_t phys; // DMA address used by the shared request-list helpers.
  IOLock *lock;
  bool ready;
  bool poisoned = false;
  uintptr_t smmu = 0, cb = 0;
#if defined(BH547_UFS_QUEUED_IO)
  uint8_t *list = nullptr;
#endif
};
UfsHost gHost = { OSSharedPtr<IOMemoryMap> (), OSSharedPtr<IOMemoryMap> (), 0, nullptr, nullptr, 0, nullptr, false };

constexpr uint32_t kAhitSupported = 1u << 23;
constexpr uint32_t kAhit50Ms = 0x00000c32u; // 50 ticks at the 1 ms scale.
static uint32_t gAhitCap, gAhitHwVer, gAhitCfg, gAhitBefore, gQuiesceCalls;
static uint32_t gUfsIoErrors;

static void countUfsIoError (IOReturn result)
{
  if (result == kIOReturnIOError || result == kIOReturnTimeout)
    __atomic_fetch_add (&gUfsIoErrors, 1u, __ATOMIC_RELAXED);
}

static IOReturn recordTransport (IOReturn result, uint32_t ocs)
{
  countUfsIoError (result);
  gRootDiagnostic.result = static_cast<uint32_t> (result);
  gRootDiagnostic.ocs = ocs;
  static unsigned recheckLogs = 0;
  if (gRootDiagnostic.finalSample && recheckLogs < 8) {
    ++recheckLogs;
    kprintf ("XUFSRECHECK n=%u lba=%llx result=%x ocs=%x polls=%u\n",
      gRootDiagnostic.command, (unsigned long long)gRootDiagnostic.lba,
      static_cast<uint32_t> (result), ocs, gRootDiagnostic.polls);
  }
  if (result != kIOReturnSuccess && gRootDiagnosticEnabled) {
    // Read only the already mapped HC's status/registers used by this driver.
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
    gRootDiagnostic.doorbell = read32 (gHost.hc, 0x58);
    gRootDiagnostic.interrupt = read32 (gHost.hc, 0x20);
    gRootDiagnostic.list = uint64_t (read32 (gHost.hc, 0x50)) |
                          (uint64_t (read32 (gHost.hc, 0x54)) << 32);
    gRootDiagnostic.runStop = read32 (gHost.hc, 0x60);
    gRootDiagnostic.ahit = read32 (gHost.hc, 0x18);
    for (unsigned i = 0; i < 5; ++i) gRootDiagnostic.uic[i] = read32 (gHost.hc, 0x38 + 4 * i);
    if (gHost.smmu && gHost.cb) {
      gRootDiagnostic.gfsr = read32 (gHost.smmu, 0x48);
      gRootDiagnostic.gsyn = read32 (gHost.smmu, 0x54);
      gRootDiagnostic.fsr = read32 (gHost.cb, 0x58);
      gRootDiagnostic.fsyn = read32 (gHost.cb, 0x68);
      gRootDiagnostic.far = uint64_t (read32 (gHost.cb, 0x60)) |
                            (uint64_t (read32 (gHost.cb, 0x64)) << 32);
    }
  }
  return result;
}

static void cacheCivacLines (const void *start, size_t length)
{
  uintptr_t address = reinterpret_cast<uintptr_t> (start) & ~uintptr_t (63);
  uintptr_t end = reinterpret_cast<uintptr_t> (start) + length;
  for (; address < end; address += 64) {
    __asm__ volatile ("dc civac, %0" :: "r" (address) : "memory");
  }
}

static void cacheCivac (const void *start, size_t length)
{
  cacheCivacLines (start, length);
  __asm__ volatile ("dsb sy" ::: "memory");
}

// Device-owned cache lines must not be written back over DMA results. All
// callers use complete 64-byte lines from the dedicated page-aligned buffer.
static void cacheInvalidate (const void *start, size_t length)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  uintptr_t address = reinterpret_cast<uintptr_t> (start);
  for (uintptr_t end = address + length; address < end; address += 64) {
    __asm__ volatile ("dc ivac, %0" :: "r" (address) : "memory");
  }
  __asm__ volatile ("dsb sy" ::: "memory");
}

static void hostWrite (unsigned offset, uint32_t value)
{
  __asm__ volatile ("dsb sy" ::: "memory");
  write32 (gHost.hc, offset, value);
  __asm__ volatile ("dsb sy" ::: "memory");
}

#include "RootQueue.h"

#include "RootCommands.h"

#if defined(BH547_TRANSLATED_DMA)
constexpr unsigned UfsMemoryConfig = 0x300;
constexpr uint32_t UfsMcqMode = 1u;
constexpr unsigned UfsSystemClockCycles = 0xc0;
static IOMemoryMap *mapWifiDmaArena ();

static bool hostStopDma (const char **why)
{
  if (read32 (gHost.hc, UfsMemoryConfig) & UfsMcqMode) {
    *why = "UFS MCQ still enabled";
    return false;
  }
  if (!hostStopQueue (why)) return false;
  // Stop the firmware's separate task-management list before switching SID 0x60.
  hostWrite (0x80, 0);
  if (!hostWaitRegister (0x80, 1, 0) || read32 (gHost.hc, 0x58) || read32 (gHost.hc, 0x78)) {
    *why = "UFS DMA still active";
    return false;
  }
  return true;
}

static bool hostStopController (const char **why)
{
  hostWrite (0x24, 0);
  hostWrite (0x60, 0);
  hostWrite (0x80, 0);
  hostWrite (0x34, 0);
  *why = "UFS HCE stop";
  if (!hostWaitRegister (0x34, 1, 0)) return false;
  *why = "UFS queues did not drain";
  return hostWaitRegister (0x60, 1, 0) && hostWaitRegister (0x80, 1, 0) &&
         !read32 (gHost.hc, 0x58) && !read32 (gHost.hc, 0x78);
}

static bool hostLinkStartup (uint32_t savedSystemClock, const char **why)
{
  *why = "UFS HCE readiness";
  hostWrite (0x34, 1);
  // HCE can report the software-written 1 before initialization clears it.
  IODelay (1000);
  if (!hostWaitRegister (0x34, 1, 1)) return false;

  // HCE reset reloads SYS1CLK_1US. The GCC's UFS rate survives the reset.
  *why = "UFS system-clock timer readback";
  const uint32_t resetSystemClock = read32 (gHost.hc, UfsSystemClockCycles);
  if (resetSystemClock == UINT32_MAX) return false;
  if (resetSystemClock != savedSystemClock)
    hostWrite (UfsSystemClockCycles, savedSystemClock);
  if (read32 (gHost.hc, UfsSystemClockCycles) != savedSystemClock) return false;
  kprintf ("XGPU UFSCLK reset_system_cycles=%u->%u\n", resetSystemClock, savedSystemClock);

  const uint32_t UicComplete = 1u << 10;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {
    *why = "UFS UIC readiness";
    if (!hostWaitRegister (0x30, 8, 8)) return false;
    hostWrite (0x20, UicComplete);
    *why = "UFS stale UIC completion";
    if (read32 (gHost.hc, 0x20) & UicComplete) return false;
    hostWrite (0x94, 0);
    hostWrite (0x98, 0);
    hostWrite (0x9c, 0);
    hostWrite (0x90, 0x16); // DME_LINKSTARTUP.
    *why = "UFS DME_LINKSTARTUP timeout";
    if (!NativeUfs::waitSet (gHost.hc, 0x20, UicComplete, 500000)) return false;
    const uint32_t result = read32 (gHost.hc, 0x98) & 0xff;
    hostWrite (0x20, UicComplete);
    kprintf ("XGPU XDMA ufs link-startup attempt=%u result=%x hcs=%x\n",
             attempt + 1, result, read32 (gHost.hc, 0x30));
    if (!result) {
      *why = "UFS post-link readiness";
      return hostWaitRegister (0x30, 0x0f, 0x0f);
    }
    *why = "UFS DME_LINKSTARTUP response";
  }
  return false;
}

static bool hostFinishDeviceInit (void)
{
  if (hostNop () != kIOReturnSuccess || hostQueryRequest (6, 1, nullptr) != kIOReturnSuccess) return false;
  uint64_t deadline;
  clock_interval_to_deadline (1500, kMillisecondScale, &deadline);
  do {
    uint32_t flag = 1;
    if (hostQueryRead (5, 1, &flag) != kIOReturnSuccess) return false;
    if (!(flag & 1u)) return true;
    IOSleep (1);
  } while (mach_absolute_time () < deadline);
  return false;
}

// Link startup uses the UniPro reset defaults. Restore the firmware's working
// link profile after device initialization, before publishing the root volumes.
enum UfsLinkAttribute { UfsRxGear, UfsRxLanes, UfsRxTermination, UfsTxGear,
                        UfsTxLanes, UfsTxTermination, UfsHsSeries, UfsLinkAttributeCount };
constexpr uint16_t UfsLinkMibs[UfsLinkAttributeCount] = {
  0x1583, 0x1580, 0x1584, 0x1568, 0x1560, 0x1569, 0x156a
};
constexpr uint16_t UfsPowerModeMib = 0x1571;

struct UfsLinkProfile {
  uint32_t attributes[UfsLinkAttributeCount];
  uint32_t mode;
};

static bool hostUicAttribute (uint16_t mib, bool write, uint32_t &value)
{
  constexpr uint32_t UicComplete = 1u << 10;
  constexpr uint32_t PowerModeComplete = 1u << 4;
  const bool changeMode = write && mib == UfsPowerModeMib;
  const uint32_t completion = changeMode ? PowerModeComplete : UicComplete;
  const uint32_t clear = completion | UicComplete;
  if (!hostWaitRegister (0x30, 8, 8)) return false;
  hostWrite (0x20, clear);
  if (read32 (gHost.hc, 0x20) & clear) return false;
  hostWrite (0x94, uint32_t (mib) << 16);
  hostWrite (0x98, 0);
  hostWrite (0x9c, write ? value : 0);
  hostWrite (0x90, write ? 2 : 1); // DME_SET or DME_GET
  if (!NativeUfs::waitSet (gHost.hc, 0x20, completion, 500000) ||
      read32 (gHost.hc, 0x20) == 0xffffffffu) return false;
  const uint32_t result = read32 (gHost.hc, 0x98) & 0xff;
  const uint32_t status = read32 (gHost.hc, 0x30);
  if (!write) value = read32 (gHost.hc, 0x9c);
  hostWrite (0x20, clear);
  return !result && (!changeMode || ((status >> 8) & 7u) == 1u); // UPMCRS.PWR_LOCAL
}

#if defined(BH547_UFS_CLOCK_GATING)
static bool hostEnableUfsClockGating ()
{
  constexpr unsigned Config2 = 0xe0;
  constexpr uint32_t UtpClockGates = 0xff;
  constexpr uint16_t attributes[] = {0xa00b, 0x9004, 0xd002};
  constexpr uint32_t masks[] = {0x3ff, 0x1ff, 1u << 9};
  if (!(read32 (gHost.hc, 0x34) & 1u) || read32 (gHost.hc, 0x58)) return false;
  const uint32_t previous = read32 (gHost.hc, Config2);
  if (previous == UINT32_MAX) return false;
  uint32_t values[3] = {};
  for (unsigned i = 0; i < 3; ++i)
    if (!hostUicAttribute (attributes[i], false, values[i])) return false;
  hostWrite (Config2, previous | UtpClockGates);
  const uint32_t current = read32 (gHost.hc, Config2);
  if ((current & UtpClockGates) != UtpClockGates) return false;
  for (unsigned i = 0; i < 3; ++i) {
    uint32_t expected = values[i] | masks[i];
    if (values[i] != expected && !hostUicAttribute (attributes[i], true, expected)) return false;
    if (!hostUicAttribute (attributes[i], false, values[i]) || (values[i] & masks[i]) != masks[i]) return false;
  }
  kprintf ("XGPU UFSCLK gating=1 cfg2=%x->%x dl=%x pa=%x core=%x\n",
           previous, current, values[0], values[1], values[2]);
  return true;
}
#endif

static bool hostReadLinkProfile (UfsLinkProfile &profile, const char *stage)
{
  if (!hostUicAttribute (UfsPowerModeMib, false, profile.mode)) return false;
  auto &values = profile.attributes;
  for (unsigned i = 0; i < UfsLinkAttributeCount; ++i) {
    if (!hostUicAttribute (UfsLinkMibs[i], false, values[i])) return false;
  }
  kprintf ("XGPU XDMA ufs link-profile stage=%s mode=%x rx=%u/%u/%u tx=%u/%u/%u series=%u\n",
           stage, profile.mode, values[UfsRxGear], values[UfsRxLanes], values[UfsRxTermination],
           values[UfsTxGear], values[UfsTxLanes], values[UfsTxTermination], values[UfsHsSeries]);
  return true;
}

#if defined(BH547_UFS_INTERCONNECT)
#include "UfsInterconnect.h"
#endif

#if defined(BH547_UFS_BENCHMARK) && defined(BH547_UFS_QUEUED_IO)
static void hostRecordBenchmarkProfile ()
{
  unsigned repeats = 0;
  if (!PE_parse_boot_argn ("xub", &repeats, sizeof (repeats)) || !repeats) return;
  UfsLinkProfile link = {};
  const bool profile = hostReadLinkProfile (link, "benchmark");
  uint32_t cycles = 0, unipro = 0;
  const bool known = hostUicAttribute (0x9007, false, cycles) && hostUicAttribute (0xd002, false, unipro);
  OSSharedPtr<IOMemoryMap> gccMap;
  const uintptr_t gcc = mapPhys (GCC_BASE + 0x77000, 4096, gccMap);
  kprintf ("XGPU UFSCLK link=%u vendor_mibs=%u system_cycles=%u unipro=%x cycles40ns=%x axi_rcg=%x unipro_rcg=%x cfg1=%x cfg2=%x\n",
           profile, known, read32 (gHost.hc, UfsSystemClockCycles), unipro, cycles, gcc ? read32 (gcc, 0x38) : 0,
           gcc ? read32 (gcc, 0xa8) : 0, read32 (gHost.hc, 0xdc), read32 (gHost.hc, 0xe0));
}
#endif

static bool hostRestoreLinkProfile (const UfsLinkProfile &original)
{
  UfsLinkProfile current = {};
  if (!hostReadLinkProfile (current, "after-link")) return false;
  if (current.mode == original.mode &&
      !memcmp (current.attributes, original.attributes, sizeof(current.attributes))) return true;

  const auto &target = original.attributes;
  // This board hands over a symmetric FAST or FASTAUTO link, with up to two
  // lanes and HS-G5. Restore the recorded settings within those constraints.
  if ((original.mode != 0x11u && original.mode != 0x44u) ||
      !target[UfsRxGear] || target[UfsRxGear] > 5 || !target[UfsTxGear] || target[UfsTxGear] > 5 ||
      !target[UfsRxLanes] || target[UfsRxLanes] > 2 || !target[UfsTxLanes] || target[UfsTxLanes] > 2 ||
      target[UfsRxTermination] > 1 || target[UfsTxTermination] > 1 ||
      !target[UfsHsSeries] || target[UfsHsSeries] > 2) return false;
  uint32_t connectedRx, connectedTx;
  if (!hostUicAttribute (0x1581, false, connectedRx) || !hostUicAttribute (0x1561, false, connectedTx) ||
      connectedRx < target[UfsRxLanes] || connectedTx < target[UfsTxLanes]) return false;
  for (unsigned i = 0; i < UfsLinkAttributeCount; ++i) {
    uint32_t value = target[i];
    if (!hostUicAttribute (UfsLinkMibs[i], true, value)) return false;
  }
  if (target[UfsTxGear] >= 4) {
    uint32_t initialAdapt = 1;
    if (!hostUicAttribute (0x15d4, true, initialAdapt)) return false; // PA_TXHSADAPTTYPE
  }
  uint32_t mode = original.mode;
  return hostUicAttribute (UfsPowerModeMib, true, mode) && hostReadLinkProfile (current, "restored") &&
         current.mode == mode && !memcmp (current.attributes, original.attributes, sizeof(current.attributes));
}

static bool hostGuardReadProbe (const uint8_t *readBlock, unsigned length)
{
  constexpr size_t bytes = 4096;
  constexpr uint8_t sentinel = 0xa7;
  OSSharedPtr<IOMemoryDescriptor> page (IOMemoryDescriptor::withPhysicalAddress (AppsDmaGuard, bytes,
                                                                                kIODirectionInOut), OSNoRetain);
  OSSharedPtr<IOMemoryMap> mapping (page ? page->map (kIOMapCopybackCache) : nullptr, OSNoRetain);
  if (!mapping || !mapping->getVirtualAddress ()) return false;
  auto *storage = reinterpret_cast<uint8_t *> (mapping->getVirtualAddress ());
  memset (storage, sentinel, bytes);
  cacheCivac (storage, bytes);
  uint32_t scsi;
  const IOReturn result = hostScsiDir (0, readBlock, length, 2, bytes, 250000, &scsi, true);
  const bool fault = xuanyuan_apps_dma_guard_fault (AppsDmaDevice::Ufs);
  cacheInvalidate (storage, bytes);
  bool intact = true;
  for (size_t i = 0; i < bytes; ++i) {
    if (storage[i] != sentinel) { intact = false; break; }
  }
  const bool denied = result != kIOReturnSuccess && fault && intact;
  kprintf ("XGPU XDMA ufs guard-dma denied=%u io=%x intact=%u\n", denied, result, intact);
  return denied;
}

// GPIO215 uses the UFS reset output at offset 0xe3000 of the SM8750
// GPIO tile. The stock Sun TLMM resource starts 1 MiB before this tile.
constexpr uint64_t UfsResetGpioOut = 0x0f100000ULL + 0xe3000ULL;
constexpr uint32_t UfsResetReleased = 1u;
constexpr unsigned UfsResetReadBytes = 4096;
constexpr uint8_t kUfsResetRead[10] = {0x28, 0, 0, 0, 0, 0, 0, 0, 1, 0};

static bool hostReadResetBlock (uint8_t *digest)
{
  uint32_t scsi = 0;
  if (hostScsi (0, kUfsResetRead, sizeof(kUfsResetRead), true, UfsResetReadBytes, 500000, &scsi) != kIOReturnSuccess)
    return false;
  SHA256_CTX sha;
  SHA256_Init (&sha);
  SHA256_Update (&sha, gHost.virt + kDataOffset, UfsResetReadBytes);
  SHA256_Final (digest, &sha);
  return true;
}

static bool hostRestartLink (const UfsLinkProfile &original, uint32_t systemClock, const char **why)
{
  if (!hostLinkStartup (systemClock, why)) return false;
  *why = "UFS MCQ enabled after reset";
  if (read32 (gHost.hc, UfsMemoryConfig) & UfsMcqMode) return false;
  *why = "UFS DMA reattach";
  if (xuanyuan_apps_dma_resume (AppsDmaDevice::Ufs) || !hostStartQueue (why)) return false;
  *why = "UFS device reinitialization";
  if (!hostFinishDeviceInit ()) return false;
#if defined(BH547_UFS_CLOCK_GATING)
  *why = "UFS controller clock gating";
  if (!hostEnableUfsClockGating ()) return false;
#endif
  *why = "UFS link profile after reset";
  return hostRestoreLinkProfile (original);
}

// Reopen the ready transport before recording each checkpoint on UFS itself.
// This proves that queue stop and SMMU detach each recover without a GPIO reset.
static bool hostCheckDmaPause (const char **why, bool park, const uint8_t (&before)[SHA256_DIGEST_LENGTH])
{
  if (!hostStopDma (why)) return false;
  if (park) {
    *why = "UFS DMA park check";
    if (xuanyuan_apps_dma_park (AppsDmaDevice::Ufs)) return false;
    *why = "UFS DMA reattach check";
    if (xuanyuan_apps_dma_resume (AppsDmaDevice::Ufs)) return false;
  }
  if (!hostStartQueue (why)) return false;
  uint8_t after[SHA256_DIGEST_LENGTH];
  *why = park ? "UFS read after SMMU pause" : "UFS read after queue stop";
  return hostReadResetBlock (after) && memcmp (before, after, sizeof(after)) == 0;
}

// Reinitialize the host and its link after toggling RESET_N. The regulators
// and PHY remain powered during this pre-publication test.
static bool hostWarmResetProbe (const char **why, bool guardProbe, uintptr_t pad,
                                uint32_t savedPad, const uint8_t (&before)[SHA256_DIGEST_LENGTH])
{
  UfsLinkProfile original = {};
  *why = "UFS link profile before reset";
  if (!hostReadLinkProfile (original, "before-reset")) return false;
  *why = "UFS system-clock timer before reset";
  const uint32_t systemClock = read32 (gHost.hc, UfsSystemClockCycles);
  if (!systemClock || systemClock > UINT16_MAX) return false;
  const bool guardDenied = !guardProbe || hostGuardReadProbe (kUfsResetRead, sizeof(kUfsResetRead));
  // A guard request can leave an outstanding doorbell. A normal reset first
  // checks that both queues are idle, then stops HCE before touching RESET_N.
  if ((!guardProbe && !hostStopDma (why)) || !hostStopController (why)) return false;
  kprintf ("XGPU XDMA ufs queues-stopped hce=%x hcs=%x\n",
           read32 (gHost.hc, 0x34), read32 (gHost.hc, 0x30));
  *why = "UFS DMA park";
  if (xuanyuan_apps_dma_park (AppsDmaDevice::Ufs)) return false;
  if (!guardDenied) {
    *why = "UFS isolation guard read";
    return false;
  }

  write32 (pad, 0, savedPad & ~UfsResetReleased);
  __asm__ volatile ("dsb sy" ::: "memory");
  const bool asserted = read32 (pad, 0) == (savedPad & ~UfsResetReleased);
  IODelay (20);
  write32 (pad, 0, savedPad);
  __asm__ volatile ("dsb sy" ::: "memory");
  *why = "UFS RESET_N readback";
  if (!asserted || read32 (pad, 0) != savedPad) return false;
  IODelay (20);
  kprintf ("XGPU XDMA ufs reset-n asserted=1 released=1 gpio=215\n");

  if (guardProbe) {
    *why = "UFS guard fault acknowledgement";
    if (xuanyuan_apps_dma_ack_guard_fault (AppsDmaDevice::Ufs)) return false;
    gHost.poisoned = false;
  }
  if (!hostRestartLink (original, systemClock, why)) return false;

  *why = "UFS read after warm reset";
  uint8_t after[SHA256_DIGEST_LENGTH];
  for (unsigned attempt = 0; attempt < 5; ++attempt) {
    if (hostReadResetBlock (after)) {
      if (memcmp (before, after, sizeof(after))) {
        *why = "UFS block changed after warm reset";
        return false;
      }
      kprintf ("XGPU XDMA ufs warm-reset passed=1 lun=0 lba=0 bytes=4096 identical=1 sha256_bytes=%zu\n",
               sizeof(after));
      return true;
    }
    if (gHost.poisoned) return false;
    IOSleep (10);
  }
  return false;
}
#endif

#if defined(BH547_UFS_QUEUED_IO) || (defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK)
extern "C" {
extern unsigned int vm_page_free_count;
extern kern_return_t cpm_allocate (vm_size_t size, ::vm_page **list, ppnum_t max_pnum,
                                   ppnum_t pnum_mask, boolean_t wire, int flags);
extern void vm_page_free_list (::vm_page *list, bool prepare_object);
extern ppnum_t vm_page_get_phys_page (::vm_page *page);
extern vm_map_address_t phystokv_range (uint64_t pa, vm_size_t *max_len);
}
#endif

// Bring the live controller up for reading: map the UFS stream, take over
// the request list, wake the device from UFS-PowerDown and wait for LUN 0 to be ready.
// `why` receives a short reason on failure.
static bool hostBringUp (const char **why)
{
  if (gHost.poisoned) {
    *why = "transport quarantined";
    return false;
  }
  if (gHost.ready) {
    return true;
  }
  gRootDiagnostic.stage = "controller map";
  gHost.hc = mapPhys (UFS_HC_BASE, UFS_HC_SIZE, gHost.hcMap);
  if (!gHost.hc) {
    *why = "controller map";
    return false;
  }
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.cap = read32 (gHost.hc, 0x00);
    gRootDiagnostic.version = read32 (gHost.hc, 0x08);
    gRootDiagnostic.hcs = read32 (gHost.hc, 0x30);
    gRootDiagnostic.hce = read32 (gHost.hc, 0x34);
  }
  gRootDiagnostic.stage = "DMA allocation";
#if defined(BH547_UFS_QUEUED_IO)
  // Slot 0 retains the synchronous commands. The other buffers occupy one
  // wired range owned by bank 81 until the controller has been shut down.
  constexpr uint32_t dmaBytes = UfsDmaBytes;
  constexpr uint64_t allocationMask = UfsDmaAllocationAlignment - 1;
  constexpr uint32_t allocationBytes = dmaBytes + UfsDmaAllocationAlignment - 4096;
  if ((read32 (gHost.hc, 0) & 0x0100001f) != 0x0100001f || page_size != 4096) {
    *why = "queued UFS controller capabilities";
    return false;
  }
  static ::vm_page *queueDmaPages;
  if (!queueDmaPages && (vm_page_free_count < (393216u + allocationBytes / 4096) ||
      cpm_allocate (allocationBytes, &queueDmaPages, (1u << 24) - 1, 0, TRUE, 0) != KERN_SUCCESS)) {
    *why = "queued UFS wired pages";
    return false;
  }
  if (!queueDmaPages) {
    *why = "queued UFS allocation empty";
    return false;
  }
  static IOMemoryMap *queueListMap;
  if (!queueListMap) {
    OSSharedPtr<IOMemoryDescriptor> memory (IOMemoryDescriptor::withPhysicalAddress (
        UfsDmaListPage, 4096, kIODirectionInOut), OSNoRetain);
    if (memory) queueListMap = memory->map (kIOMapWriteCombineCache);
  }
  gHost.list = queueListMap ? reinterpret_cast<uint8_t *> (queueListMap->getVirtualAddress ()) : nullptr;
  if (!gHost.list) {
    vm_page_free_list (queueDmaPages, FALSE);
    queueDmaPages = nullptr;
    *why = "queued UFS request list mapping";
    return false;
  }
  const auto allocationBase = static_cast<uint64_t> (vm_page_get_phys_page (queueDmaPages)) << page_shift;
  const uint64_t preDmaPhys = (allocationBase + allocationMask) & ~allocationMask;
  vm_size_t mapped = dmaBytes;
  void *preDmaVirt = reinterpret_cast<void *> (phystokv_range (preDmaPhys, &mapped));
  if (!preDmaVirt || mapped < dmaBytes) {
    vm_page_free_list (queueDmaPages, FALSE);
    queueDmaPages = nullptr;
    *why = "queued UFS linear DMA range";
    return false;
  }
  const IOByteCount contiguous = mapped;
#elif defined(BH547_UFS_LARGE_IO)
  constexpr uint32_t dmaBytes = kDmaBytes;
  // This aperture sits in the same firmware reservation as the Wi-Fi DMA
  // arena. Its addresses are dedicated even if routing falls back to bypass.
  static IOMemoryMap *wideDmaMap;
  if (!wideDmaMap) {
    OSSharedPtr<IOMemoryDescriptor> memory (IOMemoryDescriptor::withPhysicalAddress (
        UfsDmaIova, kDmaBytes, kIODirectionInOut), OSNoRetain);
    if (memory) wideDmaMap = memory->map (kIOMapCopybackCache);
  }
  const unsigned long preDmaPhys = UfsDmaIova;
  void *preDmaVirt = wideDmaMap ? reinterpret_cast<void *> (wideDmaMap->getVirtualAddress ()) : nullptr;
  const IOByteCount contiguous = kDmaBytes;
#else
  constexpr uint32_t dmaBytes = kDmaBytes;
  unsigned long preDmaPhys = 0;
  void *preDmaVirt = qcom_ufs_dma_take (&preDmaPhys);
  const IOByteCount contiguous = qcom_ufs_dma_size ();
#endif
  gHost.dma = NULL;
  if (!gHost.lock) gHost.lock = IOLockAlloc ();
  if (!preDmaVirt || !preDmaPhys || !gHost.lock) {
    *why = "dma buffer";
    return false;
  }
  gHost.virt = static_cast<uint8_t *> (preDmaVirt);
  gHost.phys = (IOPhysicalAddress) preDmaPhys;
  gRootDiagnostic.dma = gHost.phys;
  gRootDiagnostic.contiguous = contiguous;
  if (!gHost.virt || !gHost.phys || (gHost.phys & 4095) || contiguous < dmaBytes
#if !defined(BH547_TRANSLATED_DMA)
      || (!(read32 (gHost.hc, 0) & 0x01000000) && gHost.phys + kDmaBytes > 0x100000000ULL)
#endif
  ) {
    *why = "DMA address/contiguity";
    return false;
  }
  gRootDiagnostic.stage = "SMMU and request list";
#if defined(BH547_TRANSLATED_DMA)
  if (!hostStopDma (why)) return false;
#else
  if (!hostStopQueue (why)) return false;
#endif
  // A previous attempt may have installed this same request list.
  bzero (gHost.virt, dmaBytes);
  cacheCivac (gHost.virt, dmaBytes);
#if defined(BH547_UFS_QUEUED_IO)
  // pmap can treat firmware-reserved memory as Device memory. Initialize
  // the separate request list with aligned stores, including on that mapping.
  auto *listWords = reinterpret_cast<volatile uint32_t *> (gHost.list);
  for (unsigned index = 0; index < 4096 / sizeof (*listWords); ++index)
    listWords[index] = 0;
  __asm__ volatile ("dsb sy" ::: "memory");
#endif
  uint32_t report[3] = { 0, 0, 0 };
#if defined(BH547_TRANSLATED_DMA)
  gHost.smmu = gHost.smmuMap ? gHost.smmuMap->getVirtualAddress () :
               mapPhys (0x15000000ULL, 0x100000ULL, gHost.smmuMap);
  AppsDmaEndpoint dmaEndpoint = {};
  if (!gHost.smmu || xuanyuan_apps_dma_start (AppsDmaDevice::Ufs, gHost.smmu, preDmaPhys, dmaBytes, &dmaEndpoint)) {
    gHost.poisoned = true;
    *why = "UFS isolated DMA domain";
    return false;
  }
  gHost.phys = dmaEndpoint.iova;
  gHost.cb = gHost.smmu + dmaEndpoint.context;
  report[0] = dmaEndpoint.slots[0] | (dmaEndpoint.bank << 16);
#else
  smmuBypassStream (0x60, gHost.smmuMap, report, gHost.phys, kDmaBytes);
  gHost.smmu = gHost.smmuMap->getVirtualAddress ();
  uint32_t idr1 = read32 (gHost.smmu, 0x24);
  gHost.cb = gHost.smmu + ((1U << (((idr1 >> 28) & 7) + 1)) + (report[0] >> 16)) * 4096;
#endif
#if defined(BH547_UFS_QUEUED_IO)
  hostInitializeQueuedDescriptors ();
#endif
  if (gRootDiagnosticEnabled) {
    gRootDiagnostic.gfsrBefore = read32 (gHost.smmu, 0x48);
    gRootDiagnostic.fsrBefore = read32 (gHost.cb, 0x58);
    gRootDiagnostic.smmuId2 = read32 (gHost.smmu, 0x28);
    gRootDiagnostic.cba2r = read32 (gHost.smmu, 0x1800 + 4 * (report[0] >> 16));
  }
  if (!hostStartQueue (why)) return false;
  // Prime the UIC path: the controller won't service UTP transfer list requests until it
  // completes at least one UIC command after taking over from firmware. Without this, the
  // doorbell sticks at 1, IS stays zero, and NOP OUT never completes (probe=10/root mode
  // failed here while probe=9's adopt path succeeded).
  write32 (gHost.hc, 0x20, 0xffffffffU);
  if (!NativeUfs::waitSet (gHost.hc, 0x30, 0x8, 100000)) { *why = "uic readiness"; return false; }
  write32 (gHost.hc, 0x94, (0x1571U << 16)); write32 (gHost.hc, 0x98, 0); write32 (gHost.hc, 0x9c, 0);
  write32 (gHost.hc, 0x90, 0x01);           // DME_GET PA_PWR_MODE
  if (!NativeUfs::waitSet (gHost.hc, 0x20, 0x400, 200000)) { *why = "uic dme_get pwr"; return false; }
  write32 (gHost.hc, 0x94, (0x1560U << 16)); write32 (gHost.hc, 0x98, 0); write32 (gHost.hc, 0x9c, 0);
  write32 (gHost.hc, 0x90, 0x01);           // DME_GET PA_ActiveTxDataLanes
  if (!NativeUfs::waitSet (gHost.hc, 0x20, 0x400, 200000)) { *why = "uic dme_get lanes"; return false; }
  write32 (gHost.hc, 0x90, 0x18);           // DME_HIBERNATE_EXIT
  if (!NativeUfs::waitSet (gHost.hc, 0x20, 0x400, 200000)) { *why = "uic hibernate exit"; return false; }
  write32 (gHost.hc, 0x20, 0xffffffffU);
  gRootDiagnostic.stage = "NOP OUT";
  // NOP OUT proves the transport before touching the SCSI layer.
  if (hostNop () != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "NOP OUT";
    return false;
  }
  uint32_t power = 0;
  gRootDiagnostic.stage = "power mode query";
  if (hostQueryRead (0x03, 0x02, &power) != kIOReturnSuccess) {
    gHost.ready = false;
    *why = "power mode query";
    return false;
  }
  gRootDiagnostic.power = power;
  if ((power & 0xff) != 0x11) {
    gRootDiagnostic.stage = "device wake";
    // START STOP UNIT, power condition ACTIVE, to the UFS Device well-known LU (as Linux resumes).
    uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0xd0, ssu, 6, false, 0, 500000, &scsi) != kIOReturnSuccess) {
      gHost.ready = false;
      *why = "wake (START STOP UNIT)";
      return false;
    }
    IOSleep (50);
  }
  gRootDiagnostic.stage = "LUN ready";
  for (unsigned attempt = 0; attempt < 20; attempt++) {
    uint8_t tur[6] = { 0, 0, 0, 0, 0, 0 };
    uint32_t scsi = 0;
    if (hostScsi (0, tur, 6, false, 0, 200000, &scsi) == kIOReturnSuccess) {
#if defined(BH547_UFS_CLOCK_GATING)
      if (!hostEnableUfsClockGating ()) {
        *why = "UFS controller clock gating";
        gHost.poisoned = true;
        (void)xuanyuan_apps_dma_quarantine (AppsDmaDevice::Ufs);
        return false;
      }
#endif
      gHost.ready = true;

      gAhitCap = read32 (gHost.hc, 0x00);
      gAhitHwVer = read32 (gHost.hc, 0x100);
      gAhitCfg = read32 (gHost.hc, 0xfc);
      gAhitBefore = read32 (gHost.hc, 0x18);
      uint32_t ahitAfter = gAhitBefore;
      if (gAhitCap & kAhitSupported) {
        hostWrite (0x18, kAhit50Ms);
        ahitAfter = read32 (gHost.hc, 0x18);
      }
      static bool loggedAhit;
      if (!loggedAhit) {
        loggedAhit = true;
        kprintf ("XGPU XUFS AHIT cap=0x%08x ver=0x%08x cfg=0x%08x ahit=0x%x->0x%x\n",
                 gAhitCap, gAhitHwVer, gAhitCfg, gAhitBefore, ahitAfter);
      }
      return true;
    }
    if (gHost.poisoned) break;
    IOSleep (10);
  }
  gHost.ready = false;
  *why = "LUN 0 not ready";
  return false;
}
}

extern "C" void xuanyuan_ufs_quiesce (void)
{
  if (!gHost.lock) return;
  IOLockLock (gHost.lock);
  if (!gHost.hc || !gHost.ready) {
    IOLockUnlock (gHost.lock);
    return;
  }
  ++gQuiesceCalls;
#if defined(BH547_UFS_QUEUED_IO)
  // Exclude new reservations while existing reads retire and doorbells drain.
  __atomic_fetch_or (&gUfsReadState, kUfsReadGateClosed, __ATOMIC_ACQ_REL);
#endif
  hostWrite (0x18, 0u);
  uint64_t deadline;
  clock_interval_to_deadline (50, kMillisecondScale, &deadline);
  bool idle;
  do {
    idle = read32 (gHost.hc, 0x58) == 0 && read32 (gHost.hc, 0x78) == 0;
#if defined(BH547_UFS_QUEUED_IO)
    idle = idle && !(__atomic_load_n (&gUfsReadState, __ATOMIC_ACQUIRE) & kUfsReadMask);
#endif
    if (idle) break;
    IODelay (25);
  } while (mach_absolute_time () < deadline);

  constexpr uint32_t kUicComplete = 0x400u;
  const uint32_t hcs = read32 (gHost.hc, 0x30);
  if (idle && hcs != 0xffffffffu && (hcs & 0x8u)) {
    hostWrite (0x20, kUicComplete); // Clear a stale completion before submitting.
    hostWrite (0x90, 0x18u); // DME_HIBERNATE_EXIT
    clock_interval_to_deadline (50, kMillisecondScale, &deadline);
    do {
      const uint32_t status = read32 (gHost.hc, 0x20);
      if (status == 0xffffffffu) break;
      if (status & kUicComplete) {
        hostWrite (0x20, kUicComplete);
        break;
      }
      IODelay (25);
    } while (mach_absolute_time () < deadline);
  }
  hostUnlockExclusive ();
}

extern "C" void xuanyuan_ufs_get_ahit_diag (uint32_t out[8])
{
  if (!out) return;
  auto *lock = gHost.lock;
  if (lock) IOLockLock (lock);
  out[0] = gAhitCap;
  out[1] = gAhitHwVer;
  out[2] = gAhitCfg;
  out[3] = gAhitBefore;
  out[4] = gHost.hc && gHost.ready ? read32 (gHost.hc, 0x18) : 0;
  out[5] = __atomic_load_n (&gUfsIoErrors, __ATOMIC_RELAXED);
  out[6] = gQuiesceCalls;
  const uint64_t lun5Writes = xuanyuan_efs_lun5_write_count ();
  out[7] = lun5Writes > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t> (lun5Writes);
  if (lock) IOLockUnlock (lock);
}

namespace {
static uint32_t be32w (const uint8_t *at)
{
  return (uint32_t (at[0]) << 24) | (uint32_t (at[1]) << 16) | (uint32_t (at[2]) << 8) | at[3];
}

// The GPT partition that carries the root image and its manifest. The sheng transport keeps the root
// in "userdata"; dada has a dedicated partition for it, so the root image never shares a partition
// with anything the phone flashes or formats. One name, one place: the boot argument below only
// chooses whether the root is published, never where it lives.
static const char kRootPartition[] = "linux";

#include "RootLayout.h"
#if defined(BH547_UFS_BENCHMARK)
#include "UfsReadBenchmark.h"
#endif
#ifdef NATIVE_UFS_BLOCK_DEVICE
// The window reader and the publication plan belong to the block-device half: their helpers are static
// functions in a header, so leaving the headers in a build that has no block device makes the
// compiler report them as unused (-Wunused-function, -Wunneeded-internal-declaration).
#include "RootWindowRead.h"
#include "RootPublication.h"
#endif

}

// ---- Persistent Data store window (dada-data-persist) ------------------------------------------------------------
// The only part of this driver that ever writes. The consumer (NativeRamBlock's overlay) asks for a window of the given
// size at the END of the root partition. Mode 1 (boot argument dada-data-persist=1) only reads: it proves the window and
// lets the consumer inspect its header. Mode 2 additionally opens the write window. The window must stay inside
// the partition, beyond the flashed root image and its 4 MiB guard, and below the log reserve.
namespace {
struct StoreGeometry {
  bool valid;
  uint64_t first, last, imageBytes, entriesLba;
  uint32_t headerCrc, entriesCrc, entryCount;
};
StoreGeometry gStoreGeometry;
uint64_t gStoreRegionFirst, gStoreRegionBlocks;
uint64_t gStoreRegionFirstBlocks, gStoreRegionSecond;
// The diagnostic log (dada-log=1): always the last 32 MiB of the root partition, so the Data store's place does not depend on logging.
constexpr uint64_t kLogReserveBlocks = 8192;
// The log's export region: the 256 MiB just below the log window, for a board log writer (not part of this port). It is
// part of the log's write window, so the store ends below both.
constexpr uint64_t kExportBlocks = 65536;
uint64_t gLogRegionFirst, gLogRegionBlocks;
// The reserve at the end of the root partition that the Data store stays clear of: the log and its export region sit inside it
// (dada-log=1), the rest is unused. dada-log-reserve=<MiB>, default 1024; 0 gives all the room to Data and is only accepted with the
// log off. The store's place
// depends on it, so an image keeps one value for its whole life (a different value moves the store: the old one is read as blank).
constexpr uint32_t kDefaultReserveMiB = 1024;
static uint64_t reserveBlocks (void)
{
  static int64_t cached = -1;
  if (cached < 0) {
    uint32_t mib = kDefaultReserveMiB;
    if (!PE_parse_boot_argn ("dada-log-reserve", &mib, sizeof (mib)) || mib > 16384) mib = kDefaultReserveMiB;
    cached = static_cast<int64_t> (mib) * 256;   // 4096-byte blocks
  }
  return static_cast<uint64_t> (cached);
}

static unsigned xuanyuanStoreMode (void)
{
  unsigned mode = 0;
  return PE_parse_boot_argn ("xdp", &mode, sizeof (mode)) && mode <= 2 ? mode : 0;
}

static unsigned storeMode (void)
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t value = 0;
    if (!PE_parse_boot_argn ("dada-data-persist", &value, sizeof (value)) || value > 2) value = 0;
    const unsigned split = xuanyuanStoreMode ();
    uint32_t xuanyuan = 0;
    // Proof modes 3 and 4 use the same write window as mode 2.
    if (PE_parse_boot_argn ("xds", &xuanyuan, sizeof (xuanyuan)) && xuanyuan >= 1 && xuanyuan <= 4) {
      value = xuanyuan == 1 ? 1 : 2;
    }
    cached = static_cast<int> (split ? split : value);
  }
  return static_cast<unsigned> (cached);
}

constexpr uint64_t kSplitFirst = 127769595, kSplitFirstBlocks = 97280;
constexpr uint64_t kSplitSecond = 128079867, kSplitSecondBlocks = 33797;
static_assert (kSplitFirst + kSplitFirstBlocks <= kSplitSecond);
static_assert (kSplitFirstBlocks + kSplitSecondBlocks == 131077);

// The host hash checks are repeated at first initialization by checking every
// block here. A nonzero, unrecognized header cannot authorize a write.
static bool verifySplitMedia (unsigned mode)
{
  constexpr size_t bufferBytes = kDataDefault;
  auto *buffer = static_cast<uint8_t *> (IOMallocData (bufferBytes));
  if (!buffer) return false;
  bool ok = hostRead4k (0, kSplitFirst, 1, buffer) == kIOReturnSuccess;
  bool existing = ok && memcmp (buffer, "SHNGDATA", 8) == 0;
  if (ok && !existing) {
    const uint64_t starts[] = { kSplitFirst, kSplitSecond };
    const uint64_t counts[] = { kSplitFirstBlocks, kSplitSecondBlocks };
    for (unsigned extent = 0; ok && extent < 2; ++extent) {
      for (uint64_t offset = 0; ok && offset < counts[extent];) {
        const uint64_t remain = counts[extent] - offset;
        const auto chunk = static_cast<uint32_t> (remain < bufferBytes / 4096 ? remain : bufferBytes / 4096);
        ok = hostRead4k (0, starts[extent] + offset, chunk, buffer) == kIOReturnSuccess;
        if (ok) {
          const auto *words = reinterpret_cast<const uint64_t *> (buffer);
          for (size_t i = 0; i < chunk * 4096U / sizeof (*words); ++i) {
            if (words[i]) { ok = false; break; }
          }
        }
        offset += chunk;
      }
    }
  }
  IOFreeData (buffer, bufferBytes);
  kprintf ("XDP MEDIA mode=%u existing=%u verified=%u\n", mode, existing, ok);
  return ok;
}

static uint64_t storeChunk (uint64_t relative, uint32_t requested, uint32_t &chunk)
{
  const bool second = relative >= gStoreRegionFirstBlocks;
  const uint64_t boundary = second ? gStoreRegionBlocks : gStoreRegionFirstBlocks;
  const uint64_t untilBoundary = boundary - relative;
  chunk = requested < untilBoundary ? requested : static_cast<uint32_t> (untilBoundary);
  if (chunk > kDataDefault / 4096) chunk = static_cast<uint32_t> (kDataDefault / 4096);
  return second ? gStoreRegionSecond + relative - gStoreRegionFirstBlocks : gStoreRegionFirst + relative;
}
}

extern "C" unsigned native_ufs_store_mode (void) { return storeMode (); }

extern "C" unsigned native_ufs_store_gpt_check (void);

// Returns the first absolute 4 KiB LBA, with logical addresses mapped over the selected extents.
extern "C" int native_ufs_store_open (uint64_t blocks, uint64_t *firstLba, const char **why)
{
  const char *reason = "";
  int ok = 0;
  if (!storeMode ()) reason = "off";
  else if (!gStoreGeometry.valid || !gHost.ready) reason = "no root layout";
  else if (gStoreRegionBlocks) reason = "already open";
  else if (const unsigned split = xuanyuanStoreMode ()) {
    if (gStoreGeometry.first != 125477883 || gStoreGeometry.last != 128623610 ||
        gStoreGeometry.imageBytes != 9382658048ULL || reserveBlocks () != 1024 * 256 ||
        blocks != kSplitFirstBlocks + kSplitSecondBlocks || native_ufs_store_gpt_check () != 0)
      reason = "split layout mismatch";
    else if (!verifySplitMedia (split)) reason = "split media occupied or unreadable";
    else if (split == 2 && !hostStoreOpen (kSplitFirst, kSplitFirstBlocks, kSplitSecond, kSplitSecondBlocks))
      reason = "split write windows refused";
    else {
      gStoreRegionFirst = kSplitFirst;
      gStoreRegionFirstBlocks = kSplitFirstBlocks;
      gStoreRegionSecond = kSplitSecond;
      gStoreRegionBlocks = blocks;
      if (firstLba) *firstLba = kSplitFirst;
      ok = 1;
      kprintf ("XDP OPEN mode=%u first=%llu/%llu second=%llu/%llu\n", split,
        kSplitFirst, kSplitFirstBlocks, kSplitSecond, kSplitSecondBlocks);
    }
  }
  else if (native_ufs_store_gpt_check () != 0) reason = "GPT changed";
  else {
    uint64_t partition = gStoreGeometry.last - gStoreGeometry.first + 1;
    uint64_t imageBlocks = (gStoreGeometry.imageBytes + 4095) / 4096;
    const uint64_t reserve = reserveBlocks ();
    if (!blocks || reserve >= partition || blocks > partition - reserve) reason = "size";
    else if (partition - blocks - reserve < imageBlocks + 1024) reason = "overlaps the root image";
    else {
      // The reserve at the end of the partition belongs to the diagnostic log (its last 32 MiB, with the export region below them);
      // the store ends just below it.
      uint64_t first = gStoreGeometry.last + 1 - reserve - blocks;
      if (storeMode () == 2 && !hostStoreOpen (first, blocks)) reason = "window refused";
      else {
        gStoreRegionFirst = first;
        gStoreRegionFirstBlocks = blocks;
        gStoreRegionBlocks = blocks;
        if (firstLba) *firstLba = first;
        ok = 1;
        kprintf ("XGPU XDATA window mode=%u first=%llu blocks=%llu linux=%llu/%llu root=%llu\n",
          storeMode (), first, blocks, gStoreGeometry.first, gStoreGeometry.last, gStoreGeometry.imageBytes);
      }
    }
  }
  if (why) *why = reason;
  return ok;
}

extern "C" int native_ufs_store_read (uint64_t rel, uint32_t blocks, void *dst)
{
  if (!gStoreRegionBlocks || !dst || !blocks || rel >= gStoreRegionBlocks || blocks > gStoreRegionBlocks - rel) return 0;
  while (blocks) {
    uint32_t chunk;
    const uint64_t lba = storeChunk (rel, blocks, chunk);
    if (hostRead4k (0, lba, chunk, dst) != kIOReturnSuccess) return 0;
    dst = static_cast<uint8_t *> (dst) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

extern "C" int native_ufs_store_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (storeMode () != 2 || !gStoreRegionBlocks || !src || !blocks || rel >= gStoreRegionBlocks ||
      blocks > gStoreRegionBlocks - rel) return 0;
  while (blocks) {
    uint32_t chunk;
    const uint64_t lba = storeChunk (rel, blocks, chunk);
    // Forced unit access: the block is on the medium when the command completes, so the overlay needs no cache flush.
    if (hostWrite4k (0, lba, chunk, src, true) != kIOReturnSuccess) return 0;
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

extern "C" int native_ufs_store_sync (void)
{
  return storeMode () == 2 && gStoreRegionBlocks && hostSyncCache () == kIOReturnSuccess;
}

// ---- Diagnostic log window (dada-log=1) ---------------------------------------------------------------------------
// A board log writer gets the last kLogReserveBlocks of the root partition and the kExportBlocks below them, refused
// unless the partition holds them clear of the flashed root image plus a 4 MiB guard. Off without the boot argument.
static unsigned logMode (void)
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t value = 0;
    if (!PE_parse_boot_argn ("dada-log", &value, sizeof (value)) || value > 1) value = 0;
    cached = static_cast<int> (value);
  }
  return static_cast<unsigned> (cached);
}

static const char *logWindowError (uint64_t partition, uint64_t imageBytes)
{
  const uint64_t reserved = reserveBlocks ();
  const uint64_t imageBlocks = imageBytes / 4096 + (imageBytes % 4096 != 0);
  if (reserved < kLogReserveBlocks + kExportBlocks) return "reserve too small for the log";
  if (reserved > partition || partition - reserved < imageBlocks + 1024) return "overlaps the root image";
  return nullptr;
}

#if defined(BH547_TRANSLATED_DMA)
// Offset 8190 in the existing 32 MiB log window, after the last screenshot.
// The last block (8191) remains available to native_ufs_log_probe.
static void ufsResetCheckpoint (const RootLayout &layout, uint32_t phase, const char *stage)
{
  if (!logMode ()) return;
  if (layout.userdataLast < layout.userdataFirst ||
      logWindowError (layout.userdataLast - layout.userdataFirst + 1, layout.imageBytes)) return;

  struct Record {
    char magic[8];
    uint64_t tick;
    uint32_t phase;
    char stage[64];
  };
  constexpr unsigned blockBytes = 4096;
  static_assert (offsetof (Record, stage) == 20 && sizeof(Record) <= blockBytes, "UFS reset record layout");
  auto *block = static_cast<uint8_t *> (IOMallocZero (blockBytes));
  if (!block) return;
  auto *record = reinterpret_cast<Record *> (block);
  memcpy (record->magic, "XURST001", sizeof(record->magic));
  record->tick = mach_absolute_time ();
  record->phase = phase;
  strlcpy (record->stage, stage, sizeof(record->stage));

  // Before the root geometry is published, borrow a one-block interval from
  // the checked diagnostic reserve. The regular log can open after publication.
  const uint64_t lba = layout.userdataLast - 1;
  bool stored = false;
  if (hostLogOpen (lba, 1)) {
    stored = hostWrite4k (0, lba, 1, block, true) == kIOReturnSuccess;
    gLogOpen = false;
    gLogFirst = gLogBlocks = 0;
  }
  IOFree (block, blockBytes);
  kprintf ("XGPU XDMA ufs checkpoint phase=%u stored=%u stage=%s\n", phase, stored, stage);
}
#endif

// Returns 1 with the window's first absolute LBA and size in 4096-byte blocks, 0 on refusal (reason in *why, may be null).
extern "C" int native_ufs_log_open (uint64_t *firstLba, uint64_t *blocks, const char **why)
{
  const char *reason = "";
  int ok = 0;
  if (!logMode ()) reason = "off";
  else if (!gStoreGeometry.valid || !gHost.ready) reason = "no root layout";
  else if (gLogRegionBlocks) reason = "already open";
  else {
    const uint64_t partition = gStoreGeometry.last - gStoreGeometry.first + 1;
    if (const char *windowError = logWindowError (partition, gStoreGeometry.imageBytes)) {
      reason = windowError;
    } else {
      uint64_t first = gStoreGeometry.last + 1 - kLogReserveBlocks;
      // One write window covers the export region and the log: [first - kExportBlocks, first + kLogReserveBlocks).
      if (!hostLogOpen (first - kExportBlocks, kExportBlocks + kLogReserveBlocks)) reason = "window refused";
      else {
        gLogRegionFirst = first;
        gLogRegionBlocks = kLogReserveBlocks;
        if (firstLba) *firstLba = first;
        if (blocks) *blocks = kLogReserveBlocks;
        ok = 1;
      }
    }
  }
  if (why) *why = reason;
  return ok;
}

extern "C" int native_ufs_log_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= gLogRegionBlocks || blocks > gLogRegionBlocks - rel) return 0;
  while (blocks) {
    uint32_t chunk = blocks > kDataDefault / 4096 ? static_cast<uint32_t> (kDataDefault / 4096) : blocks;
    if (hostWrite4k (0, gLogRegionFirst + rel, chunk, src) != kIOReturnSuccess) return 0;
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

extern "C" int native_ufs_panic_write (uint64_t rel, const void *src, size_t len)
{
  if (!gLogRegionBlocks || !gHost.ready || gHost.poisoned || !src || !len || rel >= gLogRegionBlocks)
    return 0;
  if (len > 4096U) len = 4096U;
  bool locked = false;
  for (unsigned attempt = 0; attempt < 20; ++attempt) {
    if (IOLockTryLock (gHost.lock)) {
      locked = true;
      break;
    }
    IODelay (250);
  }
  if (!locked) return 0;
#if defined(BH547_UFS_QUEUED_IO)
  if (!hostTryPanicReadGate ()) {
    IOLockUnlock (gHost.lock);
    return 0;
  }
#endif
  IOReturn status = kIOReturnBusy;
  if (!gHost.poisoned && read32 (gHost.hc, 0x58) == 0 && !(read32 (gHost.hc, 0x20) & kUfsFatalStatus)) {
    const uint64_t lba = gLogRegionFirst + rel;
    if (hostInWindow (lba, 1)) {
      gRootDiagnostic.lba = lba;
      bzero (gHost.virt + kDataOffset, 4096U);
      memcpy (gHost.virt + kDataOffset, src, len);
      uint8_t cdb[10] = { 0x2a, 0x08, uint8_t (lba >> 24), uint8_t (lba >> 16),
                          uint8_t (lba >> 8), uint8_t (lba), 0, 0, 1, 0 };
      uint32_t scsi = 0;
      status = hostScsiDir (0, cdb, 10, 1, 4096U, 500000, &scsi);
    }
  }
  hostUnlockExclusive ();
  return status == kIOReturnSuccess ? 1 : 0;
}

// Bring-up probe: write one diagnostic block at the partition's last LBA, independent of the log window.
extern "C" int native_ufs_log_probe (uint32_t status, const char *why)
{
  uint64_t last = 0;
  if (gStoreGeometry.valid) last = gStoreGeometry.last;
  else {
    RootLayout layout;
    const char *reason = "";
    if (!findRootLayout (&layout, kRootPartition, &reason)) return 0;
    last = layout.userdataLast;
  }
  static uint8_t block[4096];
  for (unsigned i = 0; i < sizeof (block); ++i) block[i] = 0;
  const char magic[8] = {'D', 'A', 'D', 'A', 'P', 'R', 'B', '1'};
  for (unsigned i = 0; i < 8; ++i) block[i] = magic[i];
  block[8] = uint8_t (status); block[9] = uint8_t (status >> 8);
  block[10] = uint8_t (status >> 16); block[11] = uint8_t (status >> 24);
  block[12] = gStoreGeometry.valid ? 1 : 0;
  block[13] = gLogRegionBlocks ? 1 : 0;
  block[14] = gHost.ready ? 1 : 0;
  for (unsigned i = 0; i < 8; ++i) block[16 + i] = uint8_t (last >> (8 * i));
  if (why) { unsigned i = 0; while (i < 64 && why[i]) { block[24 + i] = uint8_t (why[i]); ++i; } }
  return hostWrite4k (0, last, 1, block) == kIOReturnSuccess;
}

// The export region below the log window: its size in blocks once the log is open, else 0; writes at a block offset inside it.
extern "C" uint64_t native_ufs_export_blocks (void) { return gLogRegionBlocks ? kExportBlocks : 0; }

extern "C" int native_ufs_export_write (uint64_t rel, uint32_t blocks, const void *src)
{
  if (!gLogRegionBlocks || !src || !blocks || rel >= kExportBlocks || blocks > kExportBlocks - rel) return 0;
  const uint64_t base = gLogRegionFirst - kExportBlocks;
  while (blocks) {
    uint32_t chunk = blocks > kDataDefault / 4096 ? static_cast<uint32_t> (kDataDefault / 4096) : blocks;
    if (hostWrite4k (0, base + rel, chunk, src) != kIOReturnSuccess) return 0;
    src = static_cast<const uint8_t *> (src) + chunk * 4096ULL;
    rel += chunk;
    blocks -= chunk;
  }
  return 1;
}

extern "C" int native_ufs_log_sync (void)
{
  return gLogRegionBlocks && hostSyncCache () == kIOReturnSuccess;
}

// Re-read the GPT header and entry array and compare their CRCs with what was recorded at root start. 0 = unchanged.
extern "C" unsigned native_ufs_store_gpt_check (void)
{
  if (!gStoreGeometry.valid || !gHost.ready) return 1;
  static uint8_t block[4096];
  if (hostRead4k (0, 1, 1, block) != kIOReturnSuccess) return 2;
  uint32_t headerBytes = le32 (block + 12);
  if (headerBytes < 92 || headerBytes > 4096 || rootCrc32 (block, headerBytes, true) != le32 (block + 16) ||
      le32 (block + 16) != gStoreGeometry.headerCrc) return 3;
  uint32_t blocks = (gStoreGeometry.entryCount * 128 + 4095) / 4096;
  static uint8_t entries[4096 * 4];
  if (blocks > 4 || hostRead4k (0, gStoreGeometry.entriesLba, blocks, entries) != kIOReturnSuccess) return 4;
  return rootCrc32 (entries, gStoreGeometry.entryCount * 128) == gStoreGeometry.entriesCrc ? 0 : 5;
}

#ifdef NATIVE_UFS_BLOCK_DEVICE
// One read-only window of the root image as a block device: 512-byte sectors on top of 4096-byte
// UFS blocks, so the unchanged dmg disk images (GPT with 512-byte sectors) parse as they do on
// the virtio path.
class NativeUfsBlock : public IOBlockStorageDevice {
  OSDeclareDefaultStructors (NativeUfsBlock)
  uint64_t absolute = 0;      // byte offset of the window on LUN 0
  uint64_t bytes = 0;
  char label[32] = {};
  uint8_t *bounce = nullptr;
  IOLock *windowLock = nullptr;
  bool online = false;
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  struct vr_view verified = {};
  vm_offset_t verifiedStorage = 0;
  vm_size_t verifiedStorageBytes = 0;
  uint8_t *compressedIndex = nullptr;
  size_t compressedIndexBytes = 0;
  cr_volume compressed = {};
  cr_cache *compressedCache = nullptr;
  cr_slot_usage *compressedUsage = nullptr;
  unsigned compressedCacheSlots = 1;
  unsigned compressedReadMax = kDataDefault;
  uint64_t compressedNextReport = 0;
  uint64_t volumeReadTicks = 0;
  uint8_t *compressedSlabCur = nullptr;
  unsigned compressedSlabRem = 0;
  bool compressedSlabLogged = false;
  bool configureVerification ();
  static void *allocCompressedChunk (void *context);
  void *allocCompressedInput ();
  static int readCompressedTransport (void *context, uint64_t offset, void *out, size_t length);
#endif
public:
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  bool authenticatesVolume (const char *uuid, uint8_t *manifestDigest = nullptr) const;
  bool signedVolumeUuid (char out[37]) const;
#endif
  const char *windowLabel () const { return label; }
  bool configure (const char *name, uint64_t absoluteOffset, uint64_t size);
  bool start (IOService *provider) override;
  void free () override;
  IOReturn doEjectMedia () override { return kIOReturnUnsupported; }
  IOReturn doFormatMedia (UInt64) override { return kIOReturnNotWritable; }
  UInt32 doGetFormatCapacities (UInt64 *, UInt32) const override { return 0; }
  char *getVendorString () override { return const_cast<char *> ("Native"); }
  char *getProductString () override { return label; }
  char *getRevisionString () override { return const_cast<char *> ("1.0"); }
  char *getAdditionalDeviceInfoString () override { return const_cast<char *> ("UFS LUN 0 root window, read-only"); }
  IOReturn reportBlockSize (UInt64 *value) override { *value = 512; return kIOReturnSuccess; }
  IOReturn reportEjectability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportMaxValidBlock (UInt64 *value) override { *value = bytes / 512 - 1; return kIOReturnSuccess; }
  IOReturn reportMediaState (bool *present, bool *changed) override {
    *present = online; if (changed) *changed = false; return kIOReturnSuccess;
  }
  IOReturn reportRemovability (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn reportWriteProtection (bool *value) override { *value = true; return kIOReturnSuccess; }
  IOReturn doSynchronizeCache () override { return online ? kIOReturnSuccess : kIOReturnNotReady; }
  IOReturn doSynchronize (UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache (); }
  IOReturn getWriteCacheState (bool *value) override { *value = false; return kIOReturnSuccess; }
  IOReturn setWriteCacheState (bool) override { return kIOReturnUnsupported; }
  IOReturn doAsyncReadWrite (IOMemoryDescriptor *, UInt64, UInt64, IOStorageAttributes *, IOStorageCompletion *) override;
};
OSDefineMetaClassAndStructors (NativeUfsBlock, IOBlockStorageDevice)
#endif // NATIVE_UFS_BLOCK_DEVICE

extern "C" {
volatile uint32_t native_ufs_blocks_published = 0;
volatile uint64_t native_ufs_block_reads = 0;
volatile uint64_t native_ufs_block_failures = 0;
}

static char gRootDiagnosticText[2500];
static char gRootMediaText[1000];
// Passive diagnostic reader: cached software values only. It must remain safe
// when called from an IRQ while the transport is busy: no locks, allocations,
// MMIO reads, queue resets, or changes to the command/trust state. Fields can
// represent adjacent updates; this is explicitly not an atomic HW snapshot.
extern "C" void native_ufs_progress_text (char *out, size_t size)
{
  UfsRootDiagnostics sample = gRootDiagnostic;
  sample.published = native_ufs_blocks_published;
  sample.reads = native_ufs_block_reads;
  sample.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics (out, size, sample, "cached values; not a new HW fault sample", "UFS CACHED SNAPSHOT");
}

static void rootDiagnosticFailure (const char *reason)
{
  // Kept even when the panic diagnostic is off, so the boot page can say why nothing was published.
  native_ufs_root_failure = reason;
  {
    kprintf ("UFSFAIL=%s\n", reason ? reason : "?");
  }
  if (!gRootDiagnosticEnabled) return;
  gRootDiagnostic.published = native_ufs_blocks_published;
  gRootDiagnostic.reads = native_ufs_block_reads;
  gRootDiagnostic.failures = native_ufs_block_failures;
  formatUfsRootDiagnostics (gRootDiagnosticText, sizeof (gRootDiagnosticText), gRootDiagnostic, reason);
  const auto &timing = gRootDiagnostic.transfer;
  if (timing.timeoutUs) {
    mach_timebase_info_data_t timebase;
    clock_timebase_info (&timebase);
    kprintf ("XUFSTIME n=%u lba=%llx us=%u timebase=%u/%u start=%llx deadline=%llx first=%llx last=%llx latch=%llx clear=%llx max=%llx stage=%u\n",
      gRootDiagnostic.command, (unsigned long long)gRootDiagnostic.lba, timing.timeoutUs,
      timebase.numer, timebase.denom, (unsigned long long)timing.start, (unsigned long long)timing.deadline,
      (unsigned long long)timing.first, (unsigned long long)timing.last, (unsigned long long)timing.latch,
      (unsigned long long)timing.clear, (unsigned long long)timing.maxGap, timing.maxStage);
    kprintf ("XUFSEND is-before=%x is-after-ack=%x cnr-before=%x cnr-after=%x db=%x is=%x ocs-word=%x rsp=%x\n",
      timing.isBefore, timing.isAfterAck, timing.cnrBefore, timing.cnrAfter, timing.finalDb,
      timing.finalIs, timing.finalOcsWord, timing.finalResponse);
  }
  strlcat (gRootDiagnosticText, gRootMediaText, sizeof (gRootDiagnosticText));
  panic ("%s", gRootDiagnosticText);
}

#ifdef NATIVE_UFS_BLOCK_DEVICE
bool NativeUfsBlock::configure (const char *name, uint64_t absoluteOffset, uint64_t size)
{
  if (!name || !ufsWindowGeometry (absoluteOffset, size)) {
    return false;
  }
  strlcpy (label, name, sizeof (label));
  absolute = absoluteOffset;
  bytes = size;
  windowLock = IOLockAlloc ();
  if (!windowLock) return false;
  bounce = static_cast<uint8_t *> (IOMalloc (kDataDefault));
  if (!bounce) {
    return false;
  }
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  // Reads are served only after each 4096-byte integrity block verifies against the owner-signed
  // policy; without a matching policy the device is never published.
  return configureVerification ();
#else
  return true;
#endif
}

// The read timer is not part of verified block mode: every transport read is timed, whether or not the
// window is authenticated. Both symbols therefore stay outside the guard below -- the read path uses them
// unconditionally, and keeping them inside made a plain (unverified) NativeUfs build fail with
// "use of undeclared identifier 'timerTicks'".
volatile uint64_t native_ufs_read_ticks = 0;
static inline uint64_t timerTicks (void) {uint64_t v; __asm__ volatile ("isb\n\tmrs %0, cntpct_el0" : "=r" (v)); return v;}
#include "Sm8750CpuBoost.h"

#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
volatile uint64_t native_ufs_verified_blocks = 0;
// Time spent hashing/verifying, in generic-timer ticks (diagnostic only).
volatile uint64_t native_ufs_verify_ticks = 0;
volatile uint32_t native_ufs_integrity_failures = 0;
extern "C" volatile uint32_t xuanyuan_ufs_live_diag[4] = {0, 0, 0, 0};

void *NativeUfsBlock::allocCompressedChunk (void *context)
{
  auto *self = static_cast<NativeUfsBlock *> (context);
  if (!self) {
    return nullptr;
  }
  if (self->compressedSlabRem == 0) {
    // Keep >= 2.0 GiB (524,288 * 4 KiB pages) free for iOS 27.2 + xpool=2048 + userspace + PosterBoard.
    if (vm_page_free_count < 524288u) {
      return nullptr;
    }
    struct vm_page *pages = nullptr;
    vm_size_t slabBytes = 16u * CR_CHUNK_BYTES;
    if (cpm_allocate (slabBytes, &pages, 0, 0, TRUE, 0) != KERN_SUCCESS || !pages) {
      pages = nullptr;
      slabBytes = CR_CHUNK_BYTES;
      if (cpm_allocate (slabBytes, &pages, 0, 0, TRUE, 0) != KERN_SUCCESS || !pages) {
        return nullptr;
      }
    }
    const uint64_t pa = static_cast<uint64_t> (vm_page_get_phys_page (pages)) << page_shift;
    vm_size_t maxLen = slabBytes;
    const vm_map_address_t va = phystokv_range (pa, &maxLen);
    const unsigned chunks = static_cast<unsigned> (maxLen / CR_CHUNK_BYTES);
    if (!va || chunks == 0) {
      return nullptr;
    }
    self->compressedSlabCur = reinterpret_cast<uint8_t *> (va);
    self->compressedSlabRem = chunks;
    if (!self->compressedSlabLogged) {
      self->compressedSlabLogged = true;
      kprintf ("XGPU UFS SLAB %.20s pa=0x%llx va=0x%llx chunks=%u free=%u\n",
               self->label, static_cast<unsigned long long> (pa),
               static_cast<unsigned long long> (va), chunks, vm_page_free_count);
    }
  }
  uint8_t *chunk = self->compressedSlabCur;
  self->compressedSlabCur += CR_CHUNK_BYTES;
  --self->compressedSlabRem;
  return chunk;
}

void *NativeUfsBlock::allocCompressedInput ()
{
#if defined(BH547_UFS_DIRECT_IO)
  static_assert (CR_CHUNK_BYTES == kDataMax);
  if (auto *input = hostAcquireDirectReadBuffer ()) return input;
#endif
  return allocCompressedChunk (this);
}

int NativeUfsBlock::readCompressedTransport (void *context, uint64_t offset, void *out, size_t length)
{
  auto *window = static_cast<NativeUfsBlock *> (context);
  if ((offset | length) & (CR_SECTOR_BYTES - 1)) return -1;
  uint64_t lba = (window->absolute + offset) / CR_SECTOR_BYTES;
  auto *bytes = static_cast<uint8_t *> (out);
#if defined(BH547_UFS_QUEUED_IO)
  const size_t batchMax = gUfsBatchReadBlocks * CR_SECTOR_BYTES;
  const size_t limit = window->compressedReadMax < batchMax ? window->compressedReadMax : batchMax;
  if (length > limit) {
    const uint64_t start = timerTicks ();
    const IOReturn status = hostReadQueuedExtent (lba, bytes, length, limit);
    const uint64_t elapsed = timerTicks () - start;
    __atomic_fetch_add (&native_ufs_read_ticks, elapsed, __ATOMIC_RELAXED);
    __atomic_fetch_add (&window->volumeReadTicks, elapsed, __ATOMIC_RELAXED);
    if (status != kIOReturnBusy) return status == kIOReturnSuccess ? 0 : -1;
    // A completed BUSY response permits retry through the ordinary READ path.
  }
#endif
  while (length) {
    const size_t take = length > window->compressedReadMax
        ? window->compressedReadMax : length;
    const uint32_t blocks = static_cast<uint32_t> (take / CR_SECTOR_BYTES);
    const uint64_t start = timerTicks ();
    const IOReturn status = hostRead4k (0, lba, blocks, bytes);
    const uint64_t elapsed = timerTicks () - start;
    __atomic_fetch_add (&native_ufs_read_ticks, elapsed, __ATOMIC_RELAXED);
    __atomic_fetch_add (&window->volumeReadTicks, elapsed, __ATOMIC_RELAXED);
    if (status != kIOReturnSuccess) return -1;
    lba += blocks;
    bytes += take;
    length -= take;
  }
  return 0;
}

bool NativeUfsBlock::configureVerification ()
{
  unsigned bulk = 0;
  if (PE_parse_boot_argn ("xy-ufs-bulk", &bulk, sizeof (bulk)) && bulk == 1)
    compressedReadMax = kDataMax;
  kprintf ("XGPU UFS root read max=%u\n", compressedReadMax);
  const uint64_t initStart = timerTicks ();
  gRootDiagnostic.stage = "compressed window header";
  if (bytes < CR_SECTOR_BYTES * 2 ||
      readCompressedTransport (this, 0, bounce, CR_SECTOR_BYTES) ||
      memcmp (bounce, "XNUCMP01", 8) != 0) {
    return false;
  }
  const uint64_t image = le64 (bounce + 16);
  const uint64_t payload = le64 (bounce + 24);
  const uint64_t chunks = le64 (bounce + 40);
  const uint64_t blocks = image / CR_SECTOR_BYTES;
  if (!image || (image % CR_SECTOR_BYTES) || !chunks ||
      chunks != (image - 1) / CR_CHUNK_BYTES + 1 ||
      (payload % CR_SECTOR_BYTES) || payload >= bytes ||
      blocks > (128 * 1024 * 1024 - VR_HEADER_BYTES - VR_SIGNATURE_BYTES) / 32 ||
      chunks > 16384) {
    return false;
  }
  const uint64_t manifestBytes = VR_HEADER_BYTES + VR_SIGNATURE_BYTES + blocks * 32;
  verifiedStorageBytes = round_page (manifestBytes);
  const uint64_t manifestTransfer = (manifestBytes + CR_SECTOR_BYTES - 1) & ~uint64_t (CR_SECTOR_BYTES - 1);
  const uint64_t indexBytes = chunks * CR_ENTRY_BYTES;
  compressedIndexBytes = (indexBytes + CR_SECTOR_BYTES - 1) & ~uint64_t (CR_SECTOR_BYTES - 1);
  if (manifestTransfer > bytes - payload || CR_SECTOR_BYTES + compressedIndexBytes > payload) {
    return false;
  }
  gRootDiagnostic.stage = "compressed window signed policy";
  if (kmem_alloc (kernel_map, &verifiedStorage, verifiedStorageBytes,
                  static_cast<kma_flags_t> (KMA_KOBJECT | KMA_DATA), VM_KERN_MEMORY_SECURITY) != KERN_SUCCESS) {
    verifiedStorage = 0;
    return false;
  }
  auto *manifest = reinterpret_cast<uint8_t *> (verifiedStorage);
  if (readCompressedTransport (this, payload, manifest, manifestTransfer) ||
      vr_open (manifest, manifestBytes, verified_root_key, 1, &vr_xnu_crypto, &verified) != VR_OK ||
      mach_vm_protect (kernel_map, verifiedStorage, verifiedStorageBytes, TRUE, VM_PROT_READ) != KERN_SUCCESS) {
    return false;
  }
  const uint64_t manifestMs = (timerTicks () - initStart) / 19200ull;
  kprintf ("XGPU UFS INIT %.20s manifest_ms=%llu\n", label, manifestMs);
  compressedCache = static_cast<cr_cache *> (IOMallocZero (CR_DECODED_CACHE_CAPACITY * sizeof (cr_cache)));
  compressedUsage = static_cast<cr_slot_usage *> (IOMallocZero (sizeof (cr_slot_usage)));
  if (!compressedCache || !compressedUsage) {
    return false;
  }
  memset (compressedUsage->chunk_to_slot, 0xff, sizeof (compressedUsage->chunk_to_slot));
  for (unsigned w = 0; w < CR_MAX_WORKERS; ++w) {
    compressedUsage->workers[w].chunk = ~uint64_t (0);
  }
  compressedUsage->allocated_slots = 1;
  compressedIndex = static_cast<uint8_t *> (IOMalloc (compressedIndexBytes));
  compressedCache[0].input = allocCompressedInput ();
  compressedCache[0].decoded = allocCompressedChunk (this);
  if (!compressedIndex || !compressedCache[0].input || !compressedCache[0].decoded ||
      readCompressedTransport (this, CR_SECTOR_BYTES, compressedIndex, compressedIndexBytes) ||
      cr_open (&compressed, bounce, compressedIndex, indexBytes, payload, &verified)) {
    return false;
  }
  unsigned slots = 1;
  const unsigned maxForVolume = (strcmp (label, "SystemOS") == 0) ? 1536u : 512u;
  if (PE_parse_boot_argn ("xy-ufs-cache", &slots, sizeof (slots)) && slots > 1) {
    compressedCacheSlots = (slots <= maxForVolume) ? slots : maxForVolume;
  }
  unsigned demand = 0;
  (void)PE_parse_boot_argn ("xy-ufs-demand", &demand, sizeof (demand));
  compressedUsage->verify_on_read = demand == 1;
  kprintf ("XGPU UFS cache=%u requested=%u verify-on-read=%u\n",
           compressedCacheSlots, slots, compressedUsage->verify_on_read);
  bytes = verified.image_bytes;
  return true;
}

bool NativeUfsBlock::authenticatesVolume (const char *uuid, uint8_t *manifestDigest) const
{
  if (!uuid || !online || !verifiedStorage || !verified.hashes) {
    return false;
  }
  static const char hex[] = "0123456789ABCDEF";
  char expected[37];
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      expected[at++] = '-';
    }
    expected[at++] = hex[verified.volume_uuid[i] >> 4];
    expected[at++] = hex[verified.volume_uuid[i] & 15];
  }
  expected[at] = 0;
  if (strcmp (uuid, expected)) {
    return false;
  }
  if (manifestDigest) {
    // Hash only the authenticated envelope, excluding allocation padding and the key.
    const uint64_t envelope = VR_HEADER_BYTES + VR_SIGNATURE_BYTES + verified.block_count * 32;
    SHA384_CTX context;
    SHA384_Init (&context);
    SHA384_Update (&context, reinterpret_cast<const void *> (verifiedStorage), envelope);
    SHA384_Final (manifestDigest, &context);
  }
  return true;
}

bool NativeUfsBlock::signedVolumeUuid (char out[37]) const
{
  if (!verifiedStorage || !verified.hashes) {
    return false;
  }
  static const char hex[] = "0123456789ABCDEF";
  unsigned at = 0;
  for (unsigned i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      out[at++] = '-';
    }
    out[at++] = hex[verified.volume_uuid[i] >> 4];
    out[at++] = hex[verified.volume_uuid[i] & 15];
  }
  out[at] = 0;
  return true;
}

// Called from the root authorization query in NativeVirtioBlock: -1 when `provider` is not a
// UFS window, otherwise 1 if its signed volume UUID equals `uuid`, else 0.
extern "C" int native_ufs_block_authenticates (IOService *provider, const char *uuid, uint8_t *digest)
{
  NativeUfsBlock *block = OSDynamicCast (NativeUfsBlock, provider);
  if (!block) {
    return -1;
  }
  return block->authenticatesVolume (uuid, digest) ? 1 : 0;
}
#endif

bool NativeUfsBlock::start (IOService *provider)
{
  if (!bounce || !windowLock || !IOBlockStorageDevice::start (provider)) {
    return false;
  }
  // These windows are backed by UFS flash. IOStorageFamily reads the
  // medium type before it attaches the block driver and publishes IOMedia.
  OSDictionary *characteristics = OSDictionary::withCapacity (1);
  OSString *medium = OSString::withCString (kIOPropertyMediumTypeSolidStateKey);
  const bool declared = characteristics && medium &&
      characteristics->setObject (kIOPropertyMediumTypeKey, medium) &&
      setProperty (kIOPropertyDeviceCharacteristicsKey, characteristics);
  OSSafeReleaseNULL (medium);
  OSSafeReleaseNULL (characteristics);
  kprintf ("XGPU UFS media %.20s solid-state=%u\n", label, declared);
  online = true;
  registerService ();
  return true;
}

IOReturn NativeUfsBlock::doAsyncReadWrite (IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                           IOStorageAttributes *, IOStorageCompletion *completion)
{
  if (!buffer || !completion || !completion->action || !count || block >= bytes / 512 ||
      count > bytes / 512 - block || buffer->getLength () < count * 512) {
    return kIOReturnBadArgument;
  }
  if (buffer->getDirection () != kIODirectionIn) {
    return kIOReturnNotWritable;
  }
  if (!online) {
    return kIOReturnNotReady;
  }
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  IOReturn result = kIOReturnSuccess;
  uint64_t done = 0;
  if (compressedCacheSlots <= 1) {
    IOLockLock (windowLock);
    while (done < count * 512) {
      const uint64_t remaining = count * 512 - done;
      const size_t take = remaining > kDataDefault ? kDataDefault : static_cast<size_t> (remaining);
      if (cr_read_cached (&compressed, &verified, &vr_xnu_crypto, readCompressedTransport, this,
                          block * 512 + done, bounce, take, compressedCache, compressedCacheSlots,
                          compressedUsage, allocCompressedChunk)) {
        result = kIOReturnNotPrivileged;
        break;
      }
      if (buffer->writeBytes (done, bounce, take) != take) {
        result = kIOReturnIOError;
        break;
      }
      done += take;
    }
    IOLockUnlock (windowLock);
  } else {
    while (done < count * 512) {
      const uint64_t curOff = block * 512 + done;
      const uint64_t chunk = curOff / CR_CHUNK_BYTES;
      const size_t inChunkOff = static_cast<size_t> (curOff % CR_CHUNK_BYTES);
      const size_t avail = CR_CHUNK_BYTES - inChunkOff;
      const uint64_t remaining = count * 512 - done;
      const size_t take = remaining < avail ? static_cast<size_t> (remaining) : avail;

      for (;;) {
        IOLockLock (windowLock);
        int16_t mapped = -1;
        if (chunk < CR_MAX_CHUNKS) {
          mapped = compressedUsage->chunk_to_slot[chunk];
        }
        if (mapped >= 0 && static_cast<unsigned> (mapped) < compressedUsage->allocated_slots &&
            compressedCache[mapped].volume == &compressed &&
            compressedCache[mapped].policy == &verified &&
            compressedCache[mapped].crypto == &vr_xnu_crypto &&
            compressedCache[mapped].chunk == chunk) {
          ++compressedUsage->hits;
          compressedUsage->ref[mapped] = 1;
          ++compressedUsage->pin[mapped];
          const void *src = compressedCache[mapped].decoded;
          cr_verified_map *vmap = compressedUsage->verify_on_read ? &compressedUsage->verified[mapped] : nullptr;
          IOLockUnlock (windowLock);

          uint64_t vfyTicks = 0;
          if (vmap && cr_verify_range_atomic (&compressed, &verified, &vr_xnu_crypto, chunk,
                                              src, inChunkOff, take, vmap, &vfyTicks)) {
            result = kIOReturnNotPrivileged;
          }
          if (vfyTicks) {
            __atomic_fetch_add (&compressedUsage->verify_ticks, vfyTicks, __ATOMIC_RELAXED);
          }
          if (result == kIOReturnSuccess &&
              buffer->writeBytes (done, static_cast<const uint8_t *> (src) + inChunkOff, take) != take) {
            result = kIOReturnIOError;
          }

          IOLockLock (windowLock);
          --compressedUsage->pin[mapped];
          if (compressedUsage->pin_waiters > 0) {
            IOLockWakeup (windowLock, &compressedUsage->pin_waiters, false);
          }
          IOLockUnlock (windowLock);
          break;
        }

        bool inflight = false;
        for (unsigned w = 0; w < CR_MAX_WORKERS; ++w) {
          if (compressedUsage->workers[w].busy && compressedUsage->workers[w].chunk == chunk) {
            inflight = true;
            break;
          }
        }
        if (inflight) {
          ++compressedUsage->inflight_waits;
          ++compressedUsage->inflight_waiters;
          IOLockSleep (windowLock, &compressedUsage->inflight_waiters, THREAD_UNINT);
          --compressedUsage->inflight_waiters;
          IOLockUnlock (windowLock);
          continue;
        }

        unsigned freeW = CR_MAX_WORKERS;
        for (unsigned w = 0; w < CR_MAX_WORKERS; ++w) {
          if (!compressedUsage->workers[w].busy) {
            freeW = w;
            break;
          }
        }
        if (freeW == CR_MAX_WORKERS) {
          ++compressedUsage->worker_waiters;
          IOLockSleep (windowLock, &compressedUsage->worker_waiters, THREAD_UNINT);
          --compressedUsage->worker_waiters;
          IOLockUnlock (windowLock);
          continue;
        }

        if (!compressedUsage->workers[freeW].input) {
          compressedUsage->workers[freeW].input = allocCompressedInput ();
        }
        if (!compressedUsage->workers[freeW].decoded) {
          compressedUsage->workers[freeW].decoded = allocCompressedChunk (this);
        }
        if (!compressedUsage->workers[freeW].input || !compressedUsage->workers[freeW].decoded) {
          ++compressedUsage->alloc_failures;
          if (label[0] == 'S' && strcmp(label, "SystemOS") == 0) {
            __atomic_store_n(&xuanyuan_ufs_live_diag[0], compressedUsage->allocated_slots, __ATOMIC_RELAXED);
            __atomic_store_n(&xuanyuan_ufs_live_diag[1], static_cast<uint32_t>(compressedUsage->alloc_failures),
                             __ATOMIC_RELAXED);
            __atomic_store_n(&xuanyuan_ufs_live_diag[2], static_cast<uint32_t>(compressedUsage->misses),
                             __ATOMIC_RELAXED);
            __atomic_store_n(&xuanyuan_ufs_live_diag[3],
                             static_cast<uint32_t>(__atomic_load_n(&compressedUsage->inflate_ticks, __ATOMIC_RELAXED) / 19200ull),
                             __ATOMIC_RELAXED);
          }
          IOLockUnlock (windowLock);
          result = kIOReturnNoMemory;
          break;
        }

        compressedUsage->workers[freeW].busy = 1;
        compressedUsage->workers[freeW].chunk = chunk;
        ++compressedUsage->misses;
        ++compressedUsage->active_workers;
        if (compressedUsage->active_workers > compressedUsage->max_parallel) {
          compressedUsage->max_parallel = compressedUsage->active_workers;
        }
        void *inBuf = compressedUsage->workers[freeW].input;
        void *decBuf = compressedUsage->workers[freeW].decoded;
        void *zs = compressedUsage->workers[freeW].zstream;
        const unsigned vOnRead = compressedUsage->verify_on_read;
        IOLockUnlock (windowLock);

        uint64_t infTicks = 0, vfyTicks = 0;
        int rc = cr_decode_chunk_raw (&compressed, &verified, &vr_xnu_crypto,
                                      readCompressedTransport, this, chunk,
                                      inBuf, decBuf, &zs, &infTicks, &vfyTicks, vOnRead);
        cr_verified_map localVmap = {};
        if (rc == 0 && vOnRead) {
          rc = cr_verify_range_atomic (&compressed, &verified, &vr_xnu_crypto,
                                       chunk, decBuf, inChunkOff, take, &localVmap, &vfyTicks);
        }
        bool ioErr = false;
        if (rc == 0 &&
            buffer->writeBytes (done, static_cast<const uint8_t *> (decBuf) + inChunkOff, take) != take) {
          ioErr = true;
        }

        IOLockLock (windowLock);
        compressedUsage->workers[freeW].zstream = zs;
        --compressedUsage->active_workers;
        if (infTicks) {
          __atomic_fetch_add (&compressedUsage->inflate_ticks, infTicks, __ATOMIC_RELAXED);
        }
        if (vfyTicks) {
          __atomic_fetch_add (&compressedUsage->verify_ticks, vfyTicks, __ATOMIC_RELAXED);
        }

        if (rc == 0) {
          unsigned best = 0;
          bool placed = false;
          if (compressedCache[0].volume == nullptr && compressedUsage->pin[0] == 0) {
            void *oldDec = compressedCache[0].decoded;
            compressedCache[0].decoded = decBuf;
            compressedUsage->workers[freeW].decoded = oldDec;
            best = 0;
            placed = true;
          } else if (compressedUsage->allocated_slots < compressedCacheSlots) {
            void *repl = allocCompressedChunk (this);
            if (repl) {
              best = compressedUsage->allocated_slots++;
              compressedCache[best].input = compressedCache[0].input;
              compressedCache[best].decoded = decBuf;
              compressedUsage->workers[freeW].decoded = repl;
              compressedCache[best].volume = nullptr;
              placed = true;
            } else {
              ++compressedUsage->alloc_failures;
            }
          }
          if (!placed) {
            for (;;) {
              const unsigned total = compressedUsage->allocated_slots;
              const unsigned maxScan = total * 2u + 1u;
              bool found = false;
              for (unsigned s = 0; s < maxScan; ++s) {
                unsigned h = compressedUsage->clock_hand;
                if (h >= total) {
                  h = 0;
                }
                compressedUsage->clock_hand = (h + 1u < total) ? (h + 1u) : 0u;
                if (compressedUsage->pin[h] == 0 &&
                    (compressedCache[h].volume == nullptr || compressedUsage->ref[h] == 0)) {
                  best = h;
                  found = true;
                  break;
                }
                if (compressedUsage->pin[h] == 0) {
                  compressedUsage->ref[h] = 0;
                }
              }
              if (found) {
                break;
              }
              ++compressedUsage->pin_waiters;
              IOLockSleep (windowLock, &compressedUsage->pin_waiters, THREAD_UNINT);
              --compressedUsage->pin_waiters;
            }
            if (compressedCache[best].volume != nullptr && compressedCache[best].chunk < CR_MAX_CHUNKS &&
                compressedUsage->chunk_to_slot[compressedCache[best].chunk] == static_cast<int16_t> (best)) {
              compressedUsage->chunk_to_slot[compressedCache[best].chunk] = -1;
            }
            void *oldDec = compressedCache[best].decoded;
            compressedCache[best].decoded = decBuf;
            compressedUsage->workers[freeW].decoded = oldDec;
          }
          compressedCache[best].volume = &compressed;
          compressedCache[best].policy = &verified;
          compressedCache[best].crypto = &vr_xnu_crypto;
          compressedCache[best].chunk = chunk;
          compressedUsage->verified[best] = localVmap;
          compressedUsage->ref[best] = 1;
          if (chunk < CR_MAX_CHUNKS) {
            compressedUsage->chunk_to_slot[chunk] = static_cast<int16_t> (best);
          }
        }
        if (label[0] == 'S' && strcmp(label, "SystemOS") == 0) {
          __atomic_store_n(&xuanyuan_ufs_live_diag[0], compressedUsage->allocated_slots, __ATOMIC_RELAXED);
          __atomic_store_n(&xuanyuan_ufs_live_diag[1], static_cast<uint32_t>(compressedUsage->alloc_failures),
                           __ATOMIC_RELAXED);
          __atomic_store_n(&xuanyuan_ufs_live_diag[2], static_cast<uint32_t>(compressedUsage->misses),
                           __ATOMIC_RELAXED);
          __atomic_store_n(&xuanyuan_ufs_live_diag[3],
                           static_cast<uint32_t>(__atomic_load_n(&compressedUsage->inflate_ticks, __ATOMIC_RELAXED) / 19200ull),
                           __ATOMIC_RELAXED);
        }

        compressedUsage->workers[freeW].busy = 0;
        compressedUsage->workers[freeW].chunk = ~uint64_t (0);
        if (compressedUsage->inflight_waiters > 0) {
          IOLockWakeup (windowLock, &compressedUsage->inflight_waiters, false);
        }
        if (compressedUsage->worker_waiters > 0) {
          IOLockWakeup (windowLock, &compressedUsage->worker_waiters, false);
        }
        IOLockUnlock (windowLock);

        if (rc != 0) {
          result = kIOReturnNotPrivileged;
        } else if (ioErr) {
          result = kIOReturnIOError;
        }
        break;
      }

      if (result != kIOReturnSuccess) {
        break;
      }
      done += take;
    }
  }

  IOLockLock (windowLock);
  const uint64_t now = timerTicks ();
  const bool reportUsage = compressedCacheSlots > 1 && now >= compressedNextReport;
  uint64_t hits = 0, misses = 0, afail = 0, rdms = 0, infms = 0, vfyms = 0, par = 0, wcnt = 0;
  uint32_t allocSlots = 0;
  if (reportUsage) {
    compressedNextReport = now + 15 * 19200000ull;
    hits = compressedUsage->hits;
    misses = compressedUsage->misses;
    afail = compressedUsage->alloc_failures;
    allocSlots = compressedUsage->allocated_slots;
    rdms = __atomic_load_n (&volumeReadTicks, __ATOMIC_RELAXED) / 19200ull;
    infms = __atomic_load_n (&compressedUsage->inflate_ticks, __ATOMIC_RELAXED) / 19200ull;
    vfyms = __atomic_load_n (&compressedUsage->verify_ticks, __ATOMIC_RELAXED) / 19200ull;
    par = compressedUsage->max_parallel;
    wcnt = compressedUsage->inflight_waits;
    if (label[0] == 'S' && strcmp(label, "SystemOS") == 0) {
      __atomic_store_n(&xuanyuan_ufs_live_diag[0], compressedUsage->allocated_slots, __ATOMIC_RELAXED);
      __atomic_store_n(&xuanyuan_ufs_live_diag[1], static_cast<uint32_t>(compressedUsage->alloc_failures),
                       __ATOMIC_RELAXED);
      __atomic_store_n(&xuanyuan_ufs_live_diag[2], static_cast<uint32_t>(compressedUsage->misses),
                       __ATOMIC_RELAXED);
      __atomic_store_n(&xuanyuan_ufs_live_diag[3],
                       static_cast<uint32_t>(__atomic_load_n(&compressedUsage->inflate_ticks, __ATOMIC_RELAXED) / 19200ull),
                       __ATOMIC_RELAXED);
    }
  }
  IOLockUnlock (windowLock);
  if (reportUsage) {
    kprintf ("XGPU UFS CACHE %.20s slots=%u alloc=%u afail=%llu hits=%llu misses=%llu rdms=%llu infms=%llu vfyms=%llu par=%llu w=%llu\n",
             label, compressedCacheSlots, allocSlots, afail, hits, misses, rdms, infms, vfyms, par, wcnt);
  }
#else
  struct Operations {
    IOLock *mutex;
    IOMemoryDescriptor *buffer;
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    const vr_view *view;
#endif
    void lock () { IOLockLock (mutex); }
    void unlock () { IOLockUnlock (mutex); }
    IOReturn read (uint64_t lba, uint32_t blocks, void *out) {
      uint64_t t0 = timerTicks ();
      IOReturn r = hostRead4k (0, lba, blocks, out);
      __atomic_fetch_add (&native_ufs_read_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      return r;
    }
    IOReturn verify (uint64_t index, const void *data, size_t length) {
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      uint64_t t0 = timerTicks ();
      int status = vr_verify_block (view, index, data, length, &vr_xnu_crypto);
      __atomic_fetch_add (&native_ufs_verify_ticks, timerTicks () - t0, __ATOMIC_RELAXED);
      if (status != VR_OK) {
        gRootDiagnostic.stage = "read block integrity";
        gRootDiagnostic.verify = static_cast<uint32_t> (status);
        __atomic_fetch_add (&native_ufs_integrity_failures, 1, __ATOMIC_RELAXED);
        return kIOReturnNotPrivileged;
      }
      __atomic_fetch_add (&native_ufs_verified_blocks, 1, __ATOMIC_RELAXED);
      if (boot_progress_poll) boot_progress_poll ();
#else
      (void) index; (void) data; (void) length;
#endif
      return kIOReturnSuccess;
    }
    uint64_t copy (uint64_t offset, const void *data, uint64_t length) {
      uint64_t copied = buffer->writeBytes (offset, data, length);
      if (copied == length) __atomic_fetch_add (&native_ufs_block_reads, 1, __ATOMIC_RELAXED);
      return copied;
    }
  } operations = { windowLock, buffer
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
    , &verified
#endif
  };
  UfsWindowResult outcome = ufsReadWindow (operations, absolute, bytes, block, count, bounce);
  IOReturn result = outcome.status;
  uint64_t done = outcome.done;
#endif
  if (result != kIOReturnSuccess) {
    __atomic_fetch_add (&native_ufs_block_failures, 1, __ATOMIC_RELAXED);
    gRootDiagnostic.result = static_cast<uint32_t> (result);
    rootDiagnosticFailure ("root window read failed");
  }
  completion->action (completion->target, completion->parameter, result, done);
  return kIOReturnSuccess;
}

void NativeUfsBlock::free ()
{
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
  if (compressedIndex) IOFree (compressedIndex, compressedIndexBytes);
  if (compressedCache) {
#if defined(BH547_UFS_DIRECT_IO)
    hostReleaseDirectReadBuffer (compressedCache[0].input);
#endif
    IOFree (compressedCache, CR_DECODED_CACHE_CAPACITY * sizeof (cr_cache));
    compressedCache = nullptr;
  }
  if (compressedUsage) {
    cr_inflate_free (compressedUsage->zstream);
    for (unsigned w = 0; w < CR_MAX_WORKERS; ++w) {
      cr_inflate_free (compressedUsage->workers[w].zstream);
#if defined(BH547_UFS_DIRECT_IO)
      hostReleaseDirectReadBuffer (compressedUsage->workers[w].input);
#endif
    }
    IOFree (compressedUsage, sizeof (cr_slot_usage));
    compressedUsage = nullptr;
  }
  if (verifiedStorage) {
    kmem_free (kernel_map, verifiedStorage, verifiedStorageBytes);
    verifiedStorage = 0;
  }
#endif
  if (bounce) {
    IOFree (bounce, kDataDefault);
    bounce = nullptr;
  }
  if (windowLock) {
    IOLockFree (windowLock);
    windowLock = nullptr;
  }
  IOBlockStorageDevice::free ();
}

// Ordered publication of the root windows. The original owner-trust code resolves the SystemOS
// volume by UUID immediately after the root is mounted, so SystemOS must already have published its
// volume media by then; the OS window (whose volume is the root being waited for) goes last.
static NativeUfsBlock *gPendingDevice[4];
static unsigned gPending;
static bool gPendingAttached[4];
static char gPendingUuid[4][37];
static UfsRootPlan gPublicationPlan;
static NativeUfs *gPendingProvider;

#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
static bool mediaWithUuidExists (const char *uuid, NativeUfsBlock *window)
{
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSDictionary *properties = OSDictionary::withCapacity (1);
  OSString *wanted = OSString::withCString (uuid);
  bool found = false;
  if (matching && properties && wanted && properties->setObject ("UUID", wanted) &&
      matching->setObject ("IOPropertyMatch", properties)) {
    OSIterator *iterator = IOService::getMatchingServices (matching);
    if (iterator) {
      for (unsigned matches = 0; matches < 64 && !found; ++matches) {
        IORegistryEntry *media = OSDynamicCast (IORegistryEntry, iterator->getNextObject ());
        if (!media) break;
        IORegistryIterator *parents = IORegistryIterator::iterateOver (
          media, gIOServicePlane, kIORegistryIterateRecursively | kIORegistryIterateParents);
        if (parents) {
          found = ufsMediaHasAncestor (*parents, window);
          parents->release ();
        }
      }
      iterator->release ();
    }
  }
  OSSafeReleaseNULL (wanted);
  OSSafeReleaseNULL (properties);
  OSSafeReleaseNULL (matching);
  return found;
}
#endif // NATIVE_VERIFIED_BLOCK

// Ready when any medium's provider chain reaches this window, ignoring the UUID. This is the unsigned
// publication's readiness test: the UUIDs the verified path matches on come from signed policies, and a
// build without owner trust has none. The window's own IOMedia is proof that IOBlockStorageDriver,
// IOGUIDPartitionScheme and APFS have picked the device up.
#if !defined(NATIVE_VERIFIED_BLOCK) || !NATIVE_VERIFIED_BLOCK
static bool mediaUnderWindow (NativeUfsBlock *window)
{
  bool found = false;
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  if (matching) {
    OSIterator *iterator = IOService::getMatchingServices (matching);
    if (iterator) {
      for (unsigned seen = 0; seen < 64 && !found; ++seen) {
        IORegistryEntry *media = OSDynamicCast (IORegistryEntry, iterator->getNextObject ());
        if (!media) break;
        IORegistryIterator *parents = IORegistryIterator::iterateOver (
          media, gIOServicePlane, kIORegistryIterateRecursively | kIORegistryIterateParents);
        if (parents) {
          found = ufsMediaHasAncestor (*parents, window);
          parents->release ();
        }
      }
      iterator->release ();
    }
    matching->release ();
  }
  return found;
}
#endif // !NATIVE_VERIFIED_BLOCK

static void captureMissingMedia (const char *uuid)
{
  int used = snprintf (gRootMediaText, sizeof (gRootMediaText), uuid[0] ? "Waiting for signed UUID %s\n" : "Media not ready\n", uuid);
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSIterator *iterator = matching ? IOService::getMatchingServices (matching) : nullptr;
  unsigned count = 0;
  while (iterator && used < int (sizeof (gRootMediaText)) - 180 && count++ < 8) {
    IOService *media = OSDynamicCast (IOService, iterator->getNextObject ());
    if (!media) break;
    OSString *id = OSDynamicCast (OSString, media->getProperty ("UUID"));
    OSString *bsd = OSDynamicCast (OSString, media->getProperty (kIOBSDNameKey));
    OSNumber *size = OSDynamicCast (OSNumber, media->getProperty ("Size"));
    used += snprintf (gRootMediaText + used, sizeof (gRootMediaText) - used,
                      "media %.24s bytes=%llx uuid=%.36s\n",
                      bsd ? bsd->getCStringNoCopy () : "-", size ? size->unsigned64BitValue () : 0ULL,
                      id ? id->getCStringNoCopy () : "-");
  }
  OSSafeReleaseNULL (iterator);
  OSSafeReleaseNULL (matching);
}

#if !defined(NATIVE_VERIFIED_BLOCK) || !NATIVE_VERIFIED_BLOCK
// Offline owner cache mount (XNU_OWNER_CACHE_MOUNT) needs the transport to name the SystemOS volume
// device and to state whether a device is authorized. This build carries no signature policy, so the
// bring-up verdict authorizes the published windows and the lookup matches the IOMedia by the APFS
// volume UUID the kernel passes (8846FE78-... in the selected image). The kernel then mounts that
// volume and hands launchd DYLD_SHARED_CACHE_DIR pointing at its dyld cache.
extern "C" int native_verified_block_root_authorized (dev_t device)
{
  return device != NODEV;
}

static int cacheMediaCandidate (IOService *media, const char *uuid, bool by_size,
    dev_t *device, char *path, size_t size)
{
  if (by_size) {
    OSNumber *bytes = OSDynamicCast (OSNumber, media->getProperty ("Size"));
    if (!bytes || bytes->unsigned64BitValue () != 3303014400ULL) return 0;
  } else {
    OSString *identity = OSDynamicCast (OSString, media->getProperty ("UUID"));
    if (!identity || !uuid || strcmp (identity->getCStringNoCopy (), uuid)) return 0;
  }
  OSString *name = OSDynamicCast (OSString, media->getProperty (kIOBSDNameKey));
  if (!name || !name->getLength () || name->getLength () >= size - 6 ||
      name->getLength () >= 56) return 0;
  char candidatePath[64];
  snprintf (candidatePath, sizeof (candidatePath), "/dev/%s", name->getCStringNoCopy ());
  dev_t candidate = NODEV;
  vnode_t vp = NULLVP;
  if (vnode_lookup (candidatePath, 0, &vp, vfs_context_current ()) == 0) {
    candidate = vnode_specrdev (vp);
    vnode_put (vp);
  }
  if (candidate == NODEV) {
    OSNumber *major = OSDynamicCast (OSNumber, media->getProperty (kIOBSDMajorKey));
    OSNumber *minor = OSDynamicCast (OSNumber, media->getProperty (kIOBSDMinorKey));
    if (major && minor && major->unsigned64BitValue () <= 255 && minor->unsigned64BitValue () <= 0xffffff) {
      candidate = static_cast<dev_t> (makedev (major->unsigned32BitValue (), minor->unsigned32BitValue ()));
    }
  }
  if (candidate == NODEV) return 0;
  *device = candidate;
  strlcpy (path, candidatePath, size);
  return 1;
}

extern "C" int native_verified_block_volume_device (const char *uuid, dev_t *device, char *path, size_t size)
{
  if (!device || !path || size < 6) return 0;
  *device = NODEV;
  path[0] = 0;
  for (unsigned pass = 0; pass < 2; pass++) {
    if (pass == 0 && (!uuid || strlen (uuid) != 36)) continue;
    OSDictionary *matching = IOService::serviceMatching ("IOMedia");
    OSDictionary *properties = OSDictionary::withCapacity (1);
    bool ready = false;
    if (matching && properties) {
      if (pass == 0) {
        OSString *wanted = OSString::withCString (uuid);
        ready = wanted && properties->setObject ("UUID", wanted) &&
                matching->setObject ("IOPropertyMatch", properties);
        OSSafeReleaseNULL (wanted);
      } else {
        OSNumber *wantedSize = OSNumber::withNumber (3303014400ULL, 64);
        ready = wantedSize && properties->setObject ("Size", wantedSize) &&
                matching->setObject ("IOPropertyMatch", properties);
        OSSafeReleaseNULL (wantedSize);
      }
    }
    OSSafeReleaseNULL (properties);
    OSIterator *iterator = ready ? IOService::getMatchingServices (matching) : nullptr;
    if (matching) matching->release ();
    if (!iterator) continue;
    unsigned seen = 0;
    while (OSObject *object = iterator->getNextObject ()) {
      IOService *media = OSDynamicCast (IOService, object);
      if (!media || ++seen > 32) continue;
      if (cacheMediaCandidate (media, uuid, pass == 1, device, path, size)) {
        iterator->release ();
        return 1;
      }
    }
    iterator->release ();
  }
  return 0;
}
#endif

// Used only for objects that were never started/published. Started objects
// retain their owner references even on a later failure; clients can have I/O.
static void discardPendingWindow (unsigned index)
{
  NativeUfsBlock *device = gPendingDevice[index];
  if (!device) return;
  if (gPendingAttached[index]) device->detach (gPendingProvider);
  gPendingAttached[index] = false;
  gPendingDevice[index] = nullptr;
  device->release ();
}

static void publishThread (void *, wait_result_t)
{
  struct Operations {
    bool start (unsigned index) {
      NativeUfsBlock *device = gPendingDevice[index];
      gRootDiagnostic.stage = "root window service start";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Start);
      gRootDiagnostic.publicationWindow = index;
      if (!device->start (gPendingProvider)) return false;
      native_ufs_blocks_published = native_ufs_blocks_published + 1;
      IOLog ("NativeUfs: published %s\n", device->windowLabel ());
      return true;
    }
    bool wait (unsigned index) {
      NativeUfsBlock *device = gPendingDevice[index];
      const char *uuid = gPendingUuid[index];
      // 300 x 100 ms is what the verified path waits for a signed volume to appear. APFS needs the same
      // order of magnitude on its own, and the windows are already started at this point.
      const unsigned gateTicks = 3000;
      gRootDiagnostic.stage = "media publication";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Media);
      gRootDiagnostic.publicationWindow = index;
      bool ready = false;
      // Diagnostic mode affects reporting only, never the dependency gate.
      for (unsigned tick = 0; tick <= gateTicks; ++tick) {
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
        ready = mediaWithUuidExists (uuid, device);
#else
        // No signed policy names a volume UUID, so readiness is the window's own media existing.
        ready = mediaUnderWindow (device);
#endif
        if (ready || tick == gateTicks) break;
        IOSleep (10);
      }
      if (uuid[0]) {
        IOLog ("NativeUfs: %s volume %s %s\n", device->windowLabel (), uuid, ready ? "ready" : "not ready");
      } else {
        IOLog ("NativeUfs: %s media %s\n", device->windowLabel (), ready ? "ready" : "not ready");
      }
      if (!ready && uuid[0]) {
        captureMissingMedia (uuid);
      } else if (!ready) {
        // Unsigned publication: say which media did appear, so a boot log shows how far the stack got.
        gRootMediaText[0] = 0;
        captureMissingMedia (uuid);
      }
      return ready;
    }
    void discard (unsigned index) { discardPendingWindow (index); }
  } operations;
  UfsRootPublicationResult result = ufsPublishRootWindows (operations, gPublicationPlan);
  if (result.phase != UfsRootPhase::Complete) {
    gRootDiagnostic.result = result.phase == UfsRootPhase::Start ? kIOReturnIOError : kIOReturnTimeout;
    // A failed media wait dereferences the window it stopped on, so the label is only read when the
    // window is still there. Start failures have already released theirs.
    const char *label = result.phase == UfsRootPhase::Start ? "" :
      (gPendingDevice[result.index] ? gPendingDevice[result.index]->windowLabel () : "");
    const char *reason = result.phase == UfsRootPhase::Start ? "root window service start failed" :
      (!strcmp (label, "SystemOS") ? "SystemOS volume not found" : "root window volume not found");
    IOLog ("NativeUfs: root publisher stopped at window %u; published=%u\n", result.index, result.published);
    // Start failures have already released their unpublished object; do not
    // dereference it here. The media-failure object is deliberately retained.
    rootDiagnosticFailure (reason);
  }
  gPendingProvider->release ();  // Balanced with successful thread dispatch.
}
#endif // NATIVE_UFS_BLOCK_DEVICE

// Memory snapshot (native-ufs-probe=13): root mode as usual, then, after a delay, the kernel's own
// page counters on the panic screen. Observation only.
extern "C" {
extern unsigned int vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
  vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count;
extern uint32_t vm_page_pages;
extern unsigned int memorystatus_available_pages;
extern int nprocs;
}

static void statsThread (void *argument, wait_result_t)
{
  unsigned delay = static_cast<unsigned> (reinterpret_cast<uintptr_t> (argument));
  IOSleep (delay * 1000);
  panic ("NATIVE_UFS memory snapshot after %u s\n"
         "pages total=%u free=%u active=%u inactive=%u wired=%u spec=%u purgeable=%u\n"
         "available=%u max_mem=%llx procs=%d blocks=%llu\n",
         delay, vm_page_pages, vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
         vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count,
         memorystatus_available_pages, max_mem, nprocs, native_ufs_block_reads);
}

// Storage discovery report (native-ufs-probe=12): a separate thread waits for the original
// IOStorageFamily to publish IOMedia for the root windows, then shows what exists on the screen.
// It must not run inside the matching thread that is starting NativeUfs.
static char gMediaReport[3000];

static void mediaReportThread (void *, wait_result_t)
{
  unsigned count = 0;
  for (unsigned tick = 0; tick < 200; tick++) {      // up to 20 s
    OSDictionary *matching = IOService::serviceMatching ("IOMedia");
    OSIterator *iterator = matching ? IOService::getMatchingServices (matching) : nullptr;
    count = 0;
    if (iterator) {
      while (iterator->getNextObject ()) {
        count++;
      }
      iterator->release ();
    }
    if (matching) {
      matching->release ();
    }
    if (count >= 4) {
      break;
    }
    IOSleep (100);
  }
  IOSleep (500);
  int used = snprintf (gMediaReport, sizeof (gMediaReport),
                       "NATIVE_UFS media report: published=%u reads=%llu failures=%llu media=%u\n",
                       native_ufs_blocks_published, native_ufs_block_reads, native_ufs_block_failures, count);
  OSDictionary *matching = IOService::serviceMatching ("IOMedia");
  OSIterator *iterator = matching ? IOService::getMatchingServices (matching) : nullptr;
  while (iterator && used < int (sizeof (gMediaReport)) - 200) {
    IOService *media = OSDynamicCast (IOService, iterator->getNextObject ());
    if (!media) {
      break;
    }
    OSString *uuid = OSDynamicCast (OSString, media->getProperty ("UUID"));
    OSString *bsd = OSDynamicCast (OSString, media->getProperty (kIOBSDNameKey));
    OSString *content = OSDynamicCast (OSString, media->getProperty ("Content"));
    OSNumber *size = OSDynamicCast (OSNumber, media->getProperty ("Size"));
    used += snprintf (gMediaReport + used, sizeof (gMediaReport) - used, "%s %s size=%llx uuid=%s\n",
                      bsd ? bsd->getCStringNoCopy () : "-", content ? content->getCStringNoCopy () : "-",
                      size ? size->unsigned64BitValue () : 0ULL, uuid ? uuid->getCStringNoCopy () : "-");
  }
  if (iterator) {
    iterator->release ();
  }
  if (matching) {
    matching->release ();
  }
  panic ("%s", gMediaReport);
}

bool NativeUfs::start (IOService *provider)
{
  unsigned probe = 0, rootMode = 0;
  PE_parse_boot_argn ("native-ufs-probe", &probe, sizeof (probe));
  PE_parse_boot_argn ("native-ufs-root", &rootMode, sizeof (rootMode));
  native_ufs_probe_requested = probe != 0;
  // Default: match for observability only, never touch the controller. Hardware work runs once,
  // from the root-device personality; the ufshc nub match stays observation-only.
  if ((!probe && !rootMode) || !OSDynamicCast (IOPlatformExpertDevice, provider)) {
    return false;
  }
  unsigned diagnostic = 0;
  PE_parse_boot_argn ("native-ufs-diagnostics", &diagnostic, sizeof (diagnostic));
  gRootDiagnosticEnabled = diagnostic == 1;
  unsigned trace = 0;
  PE_parse_boot_argn ("native-ufs-transfer-trace", &trace, sizeof (trace));
  gRootDiagnostic.traceReads = gRootDiagnosticEnabled && trace == 1;
  unsigned recheck = 0;
  PE_parse_boot_argn ("native-ufs-completion-recheck", &recheck, sizeof (recheck));
  gRootDiagnostic.recheckReads = recheck == 1;
  if (probe == 2) {
    inspect ();
  }
  if (probe == 8) {
    inspectContextBanks ();
  }
  if (probe == 7) {
    inspectSmmu ();
  }
  if (probe == 6) {
    dumpFirmwareList ();
  }
  if ((probe >= 3 && probe <= 5) || probe == 9) {
    adoptAndRead (probe);
  }
  if (probe == 10) {
    // Read-only check before anything is flashed: LUN 0 GPT -> "linux" -> its first block.
    const char *why = "";
    if (!hostBringUp (&why)) {
      panic ("NATIVE_UFS root check: bring-up failed: %s", why);
    }
    RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
    if (!layout || !findRootLayout (layout, kRootPartition, &why)) {
      panic ("NATIVE_UFS root check: %s", why);
    }
    panic ("NATIVE_UFS root check\n"
           "partition first=%llx last=%llx\n"
           "block0 magic %08x %08x ext4magic=%04x ext4blocks=%u\n"
           "manifest status=%u windows=%u",
           layout->userdataFirst, layout->userdataLast, layout->magic0, layout->magic1,
           layout->ext4Magic, layout->ext4Blocks, layout->manifestStatus, layout->windows);
  }
  if (probe == 11) {
    // After the root image is flashed: manifest, then each window's own GPT (sector 1 of the
    // attached dmg disk image carries "EFI PART"). Read-only.
    const char *why = "";
    if (!hostBringUp (&why)) {
      panic ("NATIVE_UFS root windows: bring-up failed: %s", why);
    }
    RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
    if (!layout || !findRootLayout (layout, kRootPartition, &why)) {
      panic ("NATIVE_UFS root windows: %s", why);
    }
    uint32_t sig[4][2] = {};
    uint32_t seen[4] = {};
    for (uint32_t index = 0; index < layout->windows && index < 4; index++) {
      uint64_t absolute = layout->userdataFirst * 4096ULL + layout->window[index].offset;
      if (hostRead4k (0, absolute / 4096, 1, gScratch) == kIOReturnSuccess) {
        seen[index] = 1;
        sig[index][0] = le32 (gScratch + 512);
        sig[index][1] = le32 (gScratch + 516);
      }
    }
    panic ("NATIVE_UFS root windows\n"
           "partition first=%llx last=%llx manifest status=%u windows=%u\n"
           "w0 %s off=%llx size=%llx gpt=%08x %08x read=%u\n"
           "w1 %s off=%llx size=%llx gpt=%08x %08x read=%u\n"
           "w0 sha %08x %08x %08x %08x\n"
           "w1 sha %08x %08x %08x %08x",
           layout->userdataFirst, layout->userdataLast, layout->manifestStatus, layout->windows,
           layout->window[0].name, layout->window[0].offset, layout->window[0].size, sig[0][0], sig[0][1], seen[0],
           layout->window[1].name, layout->window[1].offset, layout->window[1].size, sig[1][0], sig[1][1], seen[1],
           be32w (layout->window[0].sha256), be32w (layout->window[0].sha256 + 4), be32w (layout->window[0].sha256 + 8), be32w (layout->window[0].sha256 + 12),
           be32w (layout->window[1].sha256), be32w (layout->window[1].sha256 + 4), be32w (layout->window[1].sha256 + 8), be32w (layout->window[1].sha256 + 12));
  }
  if (probe == 14) {
    // Immediate memory snapshot at root-device start, before the userspace that triggers jetsam.
    panic ("NATIVE_UFS early memory snapshot\n"
           "pages total=%u free=%u active=%u inactive=%u wired=%u spec=%u purgeable=%u\n"
           "available=%u max_mem=%llx procs=%d",
           vm_page_pages, vm_page_free_count, vm_page_active_count, vm_page_inactive_count,
           vm_page_wire_count, vm_page_speculative_count, vm_page_purgeable_count,
           memorystatus_available_pages, max_mem, nprocs);
  }
  if (probe == 13) {
    unsigned delay = 12;
    PE_parse_boot_argn ("native-ufs-stats-delay", &delay, sizeof (delay));
    if (!startRoot (provider)) {
      panic ("NATIVE_UFS memory snapshot: root start failed");
    }
    thread_t thread = nullptr;
    if (kernel_thread_start (statsThread, reinterpret_cast<void *> (static_cast<uintptr_t> (delay)), &thread) != KERN_SUCCESS) {
      panic ("NATIVE_UFS memory snapshot: cannot start the thread");
    }
    thread_deallocate (thread);
    return true;
  }
  if (probe == 12) {
    bool published = startRoot (provider);
    if (!published) {
      panic ("NATIVE_UFS media report: root start failed (blocks=%u)", native_ufs_blocks_published);
    }
    thread_t thread = nullptr;
    if (kernel_thread_start (mediaReportThread, nullptr, &thread) != KERN_SUCCESS) {
      panic ("NATIVE_UFS media report: cannot start the report thread");
    }
    thread_deallocate (thread);
    return true;
  }
  if (rootMode && !probe) {
    return startRoot (provider);
  }
  return false;
}

#ifdef NATIVE_UFS_BLOCK_DEVICE
// Boot the root image's windows as block devices. Soft-fails (logs, publishes nothing).
bool NativeUfs::startRoot (IOService *provider)
{
  xuanyuanCpuBoost ();
  const char *why = "";
  native_ufs_root_step = 1;
  if (!hostBringUp (&why)) {
    rootDiagnosticFailure (why);
    IOLog ("NativeUfs: root bring-up failed: %s\n", why);
    return false;
  }
  native_ufs_root_step = 2;
  RootLayout *layout = static_cast<RootLayout *> (IOMalloc (sizeof (RootLayout)));
  if (!layout || !findRootLayout (layout, kRootPartition, &why)) {
    rootDiagnosticFailure (layout ? why : "root layout allocation failed");
    IOLog ("NativeUfs: root layout failed: %s\n", why);
    if (layout) IOFree (layout, sizeof (RootLayout));
    return false;
  }
  native_ufs_root_step = 3;
  if (layout->manifestStatus != 0) {
    rootDiagnosticFailure ("root manifest rejected");
    IOLog ("NativeUfs: no valid root manifest in %s (status %u, magic %08x %08x)\n",
           kRootPartition, layout->manifestStatus, layout->magic0, layout->magic1);
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  const char *names[4] = {};
  for (unsigned i = 0; i < layout->windows; ++i) names[i] = layout->window[i].name;
  if (!ufsBuildRootPlan (names, layout->windows, gPublicationPlan)) {
    rootDiagnosticFailure ("root windows require distinct OS and SystemOS");
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
#if defined(BH547_TRANSLATED_DMA)
  uint32_t warmReset = 0;
  const bool explicitReset = PE_parse_boot_argn ("xdr", &warmReset, sizeof(warmReset));
#if defined(BH547_UFS_REINITIALIZE)
  if (!explicitReset) warmReset = 1;
  kprintf ("XGPU UFSSTART reinitialize=%u\n", (warmReset & 1u) != 0);
#endif
  if (warmReset & 1u) {
    const auto checkpoint = [layout, explicitReset] (uint32_t phase, const char *message) {
      if (explicitReset) ufsResetCheckpoint (*layout, phase, message);
    };
    checkpoint (1, "root layout verified; beginning UFS reset");
    uint8_t before[SHA256_DIGEST_LENGTH];
    why = "UFS read before warm reset";
    IOLockLock (gHost.lock);
    const bool readReady = !gHost.poisoned && hostReadResetBlock (before);
    IOLockUnlock (gHost.lock);
    if (readReady) {
      checkpoint (4, "read-only block verified before mapping GPIO215");
      why = "UFS reset register";
    }
    OSSharedPtr<IOMemoryMap> padMap;
    const uint64_t pageMask = PAGE_SIZE - 1;
    const uintptr_t tlmmPage = readReady && !gHost.poisoned
        ? mapPhys (UfsResetGpioOut & ~pageMask, PAGE_SIZE, padMap) : 0;
    const uintptr_t pad = tlmmPage ? tlmmPage + (UfsResetGpioOut & pageMask) : 0;
    const uint32_t savedPad = pad ? read32 (pad, 0) : 0xffffffffu;
    bool padReady = savedPad != 0xffffffffu && (savedPad & UfsResetReleased);
    if (padReady) checkpoint (5, "GPIO215 verified before stopping UFS queues");

    const bool guardProbe = (warmReset & 4u) != 0;
    if (padReady && explicitReset && !guardProbe && logMode ()) {
      for (uint32_t phase = 6; phase <= 7; ++phase) {
        const bool park = phase == 7;
        IOLockLock (gHost.lock);
        const bool checked = !gHost.poisoned && hostCheckDmaPause (&why, park, before);
        gHost.poisoned = !checked;
        gHost.ready = checked;
        if (!checked) (void)xuanyuan_apps_dma_quarantine (AppsDmaDevice::Ufs);
        IOLockUnlock (gHost.lock);
        if (!checked) {
          rootDiagnosticFailure (why);
          IOFree (layout, sizeof (RootLayout));
          return false;
        }
        checkpoint (phase, park ? "UFS SMMU parked and rebound, 4 KiB verified" :
                                  "UFS queues stopped and reopened, 4 KiB verified");
      }
      if (!gHost.poisoned) {
        // Test write access while RESET_N remains high and the log is usable.
        why = "UFS GPIO215 released-state readback";
        write32 (pad, 0, savedPad);
        __asm__ volatile ("dsb sy" ::: "memory");
        padReady = read32 (pad, 0) == savedPad;
        if (padReady) checkpoint (8, "GPIO215 released-state write and readback verified");
      }
    }
    IOLockLock (gHost.lock);
    const bool changed = padReady && !gHost.poisoned;
    if (changed) kprintf ("XGPU XDMA ufs before-reset read=1 lun=0 lba=0 bytes=4096\n");
    if (changed && (gAhitCap & kAhitSupported)) hostWrite (0x18, 0u);
    const bool passed = changed && hostWarmResetProbe (&why, guardProbe, pad, savedPad, before);
    if (passed && (gAhitCap & kAhitSupported)) hostWrite (0x18, kAhit50Ms);
    gHost.poisoned = gHost.poisoned || (!passed && changed);
    gHost.ready = !gHost.poisoned;
    if (gHost.poisoned) (void)xuanyuan_apps_dma_quarantine (AppsDmaDevice::Ufs);
    IOLockUnlock (gHost.lock);
    if (!passed) {
      if (!*why) why = "UFS checkpoint I/O";
      kprintf ("XGPU XDMA ufs warm-reset passed=0 quarantined=%u stage=%s\n", gHost.poisoned, why);
      if (gHost.poisoned) {
        rootDiagnosticFailure (why);
        IOFree (layout, sizeof (RootLayout));
        return false;
      }
    }
    checkpoint (passed ? 2 : 3, passed ? "UFS reset completed" : why);
    if (gHost.poisoned) {
      gHost.ready = false;
      rootDiagnosticFailure ("UFS checkpoint I/O");
      IOFree (layout, sizeof (RootLayout));
      return false;
    }
  }
#endif
#if defined(BH547_UFS_QUEUED_IO)
#if defined(BH547_UFS_INTERCONNECT)
  if (!hostVoteUfsInterconnect ()) kprintf ("XGPU UFSICC inherited=1\n");
#endif
#if defined(BH547_UFS_BENCHMARK)
  hostRecordBenchmarkProfile ();
#endif
  hostEnableQueuedInterrupt ();
  constexpr uint32_t probeOffset = (16u * 1024u * 1024u) / 4096u;
  if (layout->imageBytes / 4096 >= probeOffset + 2 * kUfsCoherencyBlocks)
    hostQualifyQueuedDataCoherence (layout->userdataFirst + probeOffset);
#endif
#if defined(BH547_UFS_BENCHMARK)
  ufsBenchReadOnly (*layout);
#endif
  gStoreGeometry = { true, layout->userdataFirst, layout->userdataLast, layout->imageBytes, layout->gptEntriesLba,
                     layout->gptHeaderCrc, layout->gptEntriesCrc, layout->gptEntryCount };
#if defined(BH547_TRANSLATED_DMA)
  uint32_t wifiMode = 0;
  if (PE_parse_boot_argn ("xwf", &wifiMode, sizeof(wifiMode)) && wifiMode >= 3) {
    IOMemoryMap *arena = mapWifiDmaArena ();
    kprintf ("XGPU XDMA wifi arena-early mapped=%u\n", arena != nullptr);
  }
#endif
  if (!IOService::start (provider)) {
    rootDiagnosticFailure ("root IOService start failed");
    IOFree (layout, sizeof (RootLayout));
    return false;
  }
  // Prepare all windows or publish none. Diagnostics never decide policy.
  gPending = 0;
  gPendingProvider = this;
  struct Operations {
    NativeUfs *owner;
    RootLayout *layout;
    bool prepare (unsigned index) {
      gRootDiagnostic.stage = "root window allocation/configuration";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Prepare);
      gRootDiagnostic.publicationWindow = index;
      gRootDiagnostic.windowBytes = layout->window[index].size;
      NativeUfsBlock *device = OSTypeAlloc (NativeUfsBlock);
      gPendingDevice[index] = device;
      gPendingAttached[index] = false;
      gPendingUuid[index][0] = 0;
      uint64_t absolute = layout->userdataFirst * 4096ULL + layout->window[index].offset;
      if (!device || !device->init (static_cast<OSDictionary *> (nullptr)) ||
          !device->configure (layout->window[index].name, absolute, layout->window[index].size)) return false;
      gRootDiagnostic.stage = "root window attachment";
      if (!device->attach (owner)) return false;
      gPendingAttached[index] = true;
      ++gPending;
      gRootDiagnostic.prepared = gPending;
      return true;
    }
    bool validate () {
      gRootDiagnostic.stage = "signed window identities";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Identity);
#if defined(NATIVE_VERIFIED_BLOCK) && NATIVE_VERIFIED_BLOCK
      for (unsigned i = 0; i < gPending; ++i) {
        gRootDiagnostic.publicationWindow = i;
        if (!gPendingDevice[i]->signedVolumeUuid (gPendingUuid[i])) return false;
        for (unsigned j = 0; j < i; ++j) if (!strcmp (gPendingUuid[i], gPendingUuid[j])) return false;
      }
      return true;
#else
      // No owner trust is compiled in, so there is no signed policy to derive a volume UUID from, and
      // gPendingUuid stays empty. What this build can still check is what startRoot() itself arranged:
      // every window the plan named was prepared and attached. Readiness of the media each window
      // produces is decided by wait(), after start(); the root volume is then chosen by the kernel's
      // own /chosen/root-matching UUID, exactly as it is on the verified path.
      gRootDiagnostic.stage = "unsigned window set";
      for (unsigned i = 0; i < gPending; ++i) {
        if (!gPendingDevice[i] || !gPendingAttached[i]) return false;
        gPendingUuid[i][0] = 0;
      }
      return gPending == layout->windows;
#endif
    }
    bool schedule () {
      gRootDiagnostic.stage = "root publisher thread";
      gRootDiagnostic.publicationPhase = static_cast<unsigned> (UfsRootPhase::Schedule);
      gRootDiagnostic.publicationWindow = 0xffffffff;
      thread_t thread = nullptr;
      owner->retain ();
      if (kernel_thread_start (publishThread, nullptr, &thread) != KERN_SUCCESS) {
        owner->release ();
        return false;
      }
      thread_deallocate (thread);
      return true;
    }
    void discard (unsigned index) { discardPendingWindow (index); }
  } operations = { this, layout };
  UfsRootPublicationResult result = ufsPrepareRootWindows (operations, layout->windows);
  IOFree (layout, sizeof (RootLayout));
  if (result.phase != UfsRootPhase::Complete) {
    gPending = 0;
    gRootDiagnostic.result = result.phase == UfsRootPhase::Identity ? kIOReturnNotPrivileged :
      result.phase == UfsRootPhase::Schedule ? kIOReturnNoResources : kIOReturnError;
    IOLog ("NativeUfs: root preparation failed phase=%u window=%u; nothing published\n",
           static_cast<unsigned> (result.phase), result.index);
    IOService::stop (provider);
    rootDiagnosticFailure (result.phase == UfsRootPhase::Schedule ? "root publisher thread creation failed" :
                          result.phase == UfsRootPhase::Identity ? "signed window identities rejected" :
                          "root window preparation failed");
    return false;
  }
  return true;
}
#else // !NATIVE_UFS_BLOCK_DEVICE
// Probe-only build: the driver has no block device, so there is nothing to boot the root image as.
bool NativeUfs::startRoot (IOService *)
{
  panic ("NATIVE_UFS: this build has no block device (probe only)");
  return false;
}
#endif // NATIVE_UFS_BLOCK_DEVICE

void NativeUfs::stop (IOService *provider)
{
  fCmdDesc.reset ();
  fMap.reset ();
  IOService::stop (provider);
}


namespace {
// The 120 MiB aperture is already excluded from the XNU allocator by EFI.
// Reserve its CPU mapping before userspace starts. This does not attach DMA.
IOMemoryMap *mapWifiDmaArena()
{
  static IOMemoryDescriptor *arena = nullptr;
  static IOMemoryMap *arenaMap = nullptr;
  if (!arena) arena = IOMemoryDescriptor::withPhysicalAddress(AppsDmaReservedBase, WifiDmaBytes, kIODirectionInOut);
  if (arena && !arenaMap) arenaMap = arena->map(kIOMapCopybackCache);
  return arenaMap;
}
}

// PCIe owns the order of endpoint reset and bus mastering. This entry runs
// with BME confirmed clear, before MHI can read its first descriptor.
extern "C" int native_ufs_wifi_dma_prepare(uint32_t command)
{
  if (command == 0xffffffffu || (command & 4u)) return 4;
  static OSSharedPtr<IOMemoryMap> smmuMap;
  constexpr uint64_t arenaPhysical = AppsDmaReservedBase;
  constexpr uint32_t arenaBytes = WifiDmaBytes;
  if (native_ufs_extra_va) return xuanyuan_apps_dma_faulted(AppsDmaDevice::Wifi) ? 5 : 0;
  uintptr_t smmu = gHost.smmu;
  if (!smmu) smmu = smmuMap ? smmuMap->getVirtualAddress() : mapPhys(0x15000000ULL, 0x100000ULL, smmuMap);
  if (!smmu) {
    kprintf("XGPU XDMA wifi cpu-map failed region=apps-smmu\n");
    return 12;
  }
  IOMemoryMap *arenaMap = mapWifiDmaArena();
  if (!arenaMap || !arenaMap->getVirtualAddress()) {
    kprintf("XGPU XDMA wifi cpu-map failed region=arena\n");
    return 12;
  }

  AppsDmaEndpoint endpoint = {};
  const int status = xuanyuan_apps_dma_start(AppsDmaDevice::Wifi, smmu, arenaPhysical, arenaBytes, &endpoint);
  if (status) return status;
  gWifiExtraSmmu = smmu;
  gWifiExtraCb = smmu + endpoint.context;
  gWifiExtraBank = endpoint.bank;
  native_ufs_extra_iova = static_cast<uint32_t>(endpoint.iova);
  native_ufs_extra_phys = arenaPhysical;
  native_ufs_extra_bytes = arenaBytes;
  native_ufs_extra_uncached = 0;
  native_ufs_extra_stream = 0x80000000u | endpoint.slots[0] | (endpoint.bank << 16);
  __asm__ volatile("dsb sy" ::: "memory");
  native_ufs_extra_va = reinterpret_cast<uint8_t *>(arenaMap->getVirtualAddress());
  kprintf("XGPU XDMA wifi routes sid=1401 slot=%u sid=1400 slot=%u bank=%u bme=0\n",
          endpoint.slots[0], endpoint.slots[1], endpoint.bank);
  return 0;
}

extern "C" void native_ufs_wifi_dma_observe(void)
{
  if (!native_ufs_extra_va) return;
  AppsDmaEndpoint endpoint = {};
  const int status = xuanyuan_apps_dma_start(AppsDmaDevice::Wifi, gWifiExtraSmmu,
                                           AppsDmaReservedBase, WifiDmaBytes, &endpoint);
  if (status) {
    kprintf("XGPU XDMA wifi observe rc=%d\n", status);
    return;
  }
  // The initial attach snapshots hardware only after the PCI command admitted BME=0.
  kprintf("XGPU XDMA wifi routes sid=1401 slot=%u sid=1400 slot=%u bank=%u bme=0 observed=1\n",
          endpoint.slots[0], endpoint.slots[1], endpoint.bank);
}

extern "C" int native_ufs_wifi_dma_failed(void)
{
  return xuanyuan_apps_dma_faulted(AppsDmaDevice::Wifi);
}

extern "C" int native_ufs_wifi_dma_park(void)
{
  return xuanyuan_apps_dma_park(AppsDmaDevice::Wifi);
}

extern "C" int native_ufs_wifi_dma_resume(void)
{
  return xuanyuan_apps_dma_resume(AppsDmaDevice::Wifi);
}

extern "C" int native_ufs_wifi_dma_quarantine(void)
{
  return xuanyuan_apps_dma_quarantine(AppsDmaDevice::Wifi);
}

extern "C" uint32_t native_ufs_wifi_dma_guard(void)
{
  return static_cast<uint32_t>(AppsDmaGuard);
}

extern "C" int native_ufs_wifi_dma_guard_fault(void)
{
  return xuanyuan_apps_dma_guard_fault(AppsDmaDevice::Wifi);
}

extern "C" int native_ufs_wifi_dma_ack_fault(void)
{
  return xuanyuan_apps_dma_ack_guard_fault(AppsDmaDevice::Wifi);
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Appended to DadaUfs.cpp so the ADSP loader can read the original modem FAT
// through the same UFS transport as the root and Data volumes.

namespace {
constexpr uint32_t kAdspFirmwareLun = 4;
constexpr uint64_t kAdspFirmwareFirst = 4998;
constexpr uint64_t kAdspFirmwareLast = 56709;
constexpr uint64_t kAdspFirmwareBlocks = kAdspFirmwareLast - kAdspFirmwareFirst + 1;
constexpr uint32_t kAdspGptBlockSize = 4096;
constexpr uint32_t kAdspGptMaxBlocks = 4;
constexpr uint32_t kAdspGptEntrySize = 128;
static bool gAdspFirmwareRegionChecked;

bool adspFirmwareRegionMatches(uint8_t *buffer)
{
    if (hostRead4k(kAdspFirmwareLun, 1, 1, buffer) != kIOReturnSuccess ||
            memcmp(buffer, "EFI PART", 8)) return false;

    const uint32_t headerBytes = le32(buffer + 12);
    if (le32(buffer + 8) != 0x00010000 || headerBytes < 92 || headerBytes > kAdspGptBlockSize ||
            rootCrc32(buffer, headerBytes, true) != le32(buffer + 16) || le64(buffer + 24) != 1)
        return false;

    const uint64_t firstUsable = le64(buffer + 40);
    const uint64_t lastUsable = le64(buffer + 48);
    const uint64_t entriesLba = le64(buffer + 72);
    const uint32_t entries = le32(buffer + 80);
    const uint32_t entrySize = le32(buffer + 84);
    const uint32_t entriesCrc = le32(buffer + 88);
    if (!entries || entries > kAdspGptMaxBlocks * kAdspGptBlockSize / kAdspGptEntrySize ||
            entrySize != kAdspGptEntrySize || entriesLba != 2 ||
            firstUsable > kAdspFirmwareFirst || lastUsable < kAdspFirmwareLast)
        return false;

    const uint32_t tableBytes = entries * entrySize;
    const uint32_t blocks = (tableBytes + kAdspGptBlockSize - 1) / kAdspGptBlockSize;
    if (entriesLba + blocks > firstUsable ||
            hostRead4k(kAdspFirmwareLun, entriesLba, blocks, buffer) != kIOReturnSuccess ||
            rootCrc32(buffer, tableBytes) != entriesCrc)
        return false;

    // GPT labels are UTF-16LE, including the terminating code unit.
    constexpr uint8_t name[] = {'m', 0, 'o', 0, 'd', 0, 'e', 0, 'm', 0, '_', 0, 'a', 0, 0, 0};
    unsigned matches = 0;
    for (unsigned i = 0; i < entries; ++i) {
        const uint8_t *entry = buffer + i * entrySize;
        if (memcmp(entry + 56, name, sizeof(name))) continue;
        if (!rootEntryUsed(entry) ||
                le64(entry + 32) != kAdspFirmwareFirst || le64(entry + 40) != kAdspFirmwareLast)
            return false;
        ++matches;
    }
    return matches == 1;
}
} // namespace

extern "C" int xuanyuan_adsp_firmware_open(uint64_t *blocks)
{
    if (!blocks || !gHost.ready) return 0;
    constexpr uint32_t bytes = kAdspGptMaxBlocks * kAdspGptBlockSize;
    auto *buffer = static_cast<uint8_t *>(IOMallocZero(bytes));
    if (!buffer) return 0;
    const bool matches = adspFirmwareRegionMatches(buffer);
    IOFree(buffer, bytes);
    __atomic_store_n(&gAdspFirmwareRegionChecked, matches, __ATOMIC_RELEASE);
    if (!matches) return 0;
    *blocks = kAdspFirmwareBlocks;
    return 1;
}

extern "C" int xuanyuan_adsp_firmware_read(uint64_t relative, uint32_t blocks, void *destination)
{
    if (!gHost.ready || !__atomic_load_n(&gAdspFirmwareRegionChecked, __ATOMIC_ACQUIRE) ||
            !destination || !blocks || blocks > 64 || relative >= kAdspFirmwareBlocks ||
            blocks > kAdspFirmwareBlocks - relative)
        return 0;
    return hostRead4k(kAdspFirmwareLun, kAdspFirmwareFirst + relative, blocks, destination) == kIOReturnSuccess;
}

#include "XuanyuanModemStorage.inc"

extern "C" int xuanyuan_ipa_window_read(uint64_t relative, uint32_t blocks, void *destination)
{
    constexpr uint64_t kIpaWindowFirst = 123717627ULL;
    constexpr uint64_t kIpaWindowBlocks = 262144ULL;
    if (!gHost.ready || !destination || !blocks || blocks > 64 ||
            relative >= kIpaWindowBlocks || blocks > kIpaWindowBlocks - relative)
        return 0;
    return hostRead4k(0, kIpaWindowFirst + relative, blocks, destination) == kIOReturnSuccess;
}
