/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void source_storage_base_init() __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
extern "C" void source_storage_ufs_init() __asm__("__GLOBAL__sub_I_DadaUfs.cpp");
extern "C" void source_storage_ram_init() __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");
extern "C" IOService *xuanyuan_ufs_allocate();

static const OSMetaClass *storage_parent;
static bool started;

extern "C" const OSMetaClass *native_source_storage_parent()
{
    return storage_parent;
}

static void start_data_disk(IOService *provider)
{
    IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    const bool has_seed = map && (map->getProperty("PackedRAMDisk") || map->getProperty("RAMDisk"));
    OSSafeReleaseNULL(map);
    if (!has_seed) {
        return;
    }
    IOService *data = OSDynamicCast(IOService, OSMetaClass::allocClassWithName("NativeRamBlock"));
    if (!data || !data->init() || !data->attach(provider) || !data->start(provider)) {
        panic("XuanyuanStorage: Data ram disk failed to start");
    }
    printf("XuanyuanStorage: Data ram disk started\n");
}

extern "C" void native_source_storage_start()
{
    unsigned enabled = 0;
    if (started || !PE_parse_boot_argn("native-source-storage", &enabled, sizeof enabled) || enabled != 1) {
        return;
    }
    started = true;
    if (OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily") != kOSReturnSuccess) {
        panic("XuanyuanStorage: IOStorageFamily load failed");
    }
    const OSSymbol *base = OSSymbol::withCString("IOBlockStorageDevice");
    storage_parent = base ? OSMetaClass::getMetaClassWithName(base) : nullptr;
    OSSafeReleaseNULL(base);
    if (!storage_parent || storage_parent->getClassSize() != sizeof(IOBlockStorageDevice)) {
        panic("XuanyuanStorage: IOBlockStorageDevice class size differs from source");
    }
    if (OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs") != kOSReturnSuccess) {
        panic("XuanyuanStorage: APFS load failed");
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        panic("XuanyuanStorage: cannot begin class registration");
    }
    source_storage_base_init();
    source_storage_ufs_init();
    source_storage_ram_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        panic("XuanyuanStorage: class registration failed");
    }
    OSDictionary *matching = IOService::serviceMatching("IOPlatformExpertDevice");
    IOService *provider = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(matching);
    IOService *driver = provider ? xuanyuan_ufs_allocate() : nullptr;
    if (!driver || !driver->init() || !driver->attach(provider) || !driver->start(provider)) {
        panic("XuanyuanStorage: compressed UFS media failed to start");
    }
    printf("XuanyuanStorage: compressed UFS media started\n");
    start_data_disk(provider);
}
