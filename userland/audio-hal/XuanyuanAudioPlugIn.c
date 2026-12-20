// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "XuanyuanCoreAudioAbi.h"
#include "XuanyuanAudioAbi.h"

#include <TargetConditionals.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

_Static_assert(XUANYUAN_AUDIO_PROBE_OFFSET + sizeof(XuanyuanAudioProbe) <= 4096, "probe fits");

enum {
    kPlugIn = kAudioObjectPlugInObject,
    kSpeaker = 2, kSpeakerOut = 3, kSpeakerIn = 4, kSpeakerVol = 5, kSpeakerSrc = 6,
    kHawking = 7, kHawkingIn = 8,
    kActuator = 9, kActuatorOut = 10,
    kCodec = 11, kCodecIn = 12, kCodecSrc = 13,
    kReceiver = 14, kReceiverOut = 15, kReceiverIn = 16, kReceiverVol = 17,
};
_Static_assert(kReceiverVol < 32, "HAL objects fit in the probe mask");

enum {
    kAppleEmbeddedAudioDevicePropertyInputEnableDevice = 'iend',
    kAppleEmbeddedAudioDevicePropertyMicCapabilities = 'MCCs',
    kAudioServerPlugInCustomPropertyDataTypeNone = 0,
    kAudioServerPlugInCustomPropertyDataTypeCFPropertyList = 'plst',
    kAudioDevicePropertyVoiceProcessingSupported = 'pvpr',
    kAudioDevicePropertyDataSource = 'ssrc',
    kAudioDevicePropertyDataSources = 'ssc#',
    kVirtualAudioDevicePropertyDataSources = 'ssa#',
    kAudioSelectorControlClassID = 'slct',
    kAudioDataSourceControlClassID = 'dsrc',
    kAudioSelectorControlPropertyCurrentItem = 'scci',
    kAudioSelectorControlPropertyAvailableItems = 'scai',
    kAudioSelectorControlPropertyItemName = 'scin',
    kCodecChannels = 4,
    kOutputChannels = XUANYUAN_AUDIO_OUT_CHANNELS,
    RECEIVER_VOLUME_ELEMENT = 3,
};

typedef struct {
    AudioObjectPropertySelector mSelector;
    UInt32 mPropertyDataType;
    UInt32 mQualifierDataType;
} XuanyuanCustomPropertyInfo;

typedef struct {
    AudioObjectID id;
    CFStringRef name;
    AudioObjectID output, input, volume, source;
    UInt32 outChannels, inChannels;
    atomic_uint running;
    _Atomic UInt64 zeroOrigin, zeroSeed, outputOriginFrame;
} HALDevice;

static HALDevice gDevices[] = {
    {.id = kSpeaker, .name = CFSTR("Speaker"), .output = kSpeakerOut, .input = kSpeakerIn,
     .volume = kSpeakerVol, .source = kSpeakerSrc, .outChannels = kOutputChannels, .inChannels = 2},
    {.id = kHawking, .name = CFSTR("Hawking"), .input = kHawkingIn, .inChannels = 1},
    {.id = kActuator, .name = CFSTR("Actuator"), .output = kActuatorOut, .outChannels = 1},
    {.id = kCodec, .name = CFSTR("Codec"), .input = kCodecIn, .source = kCodecSrc, .inChannels = kCodecChannels},
    {.id = kReceiver, .name = CFSTR("Receiver"), .output = kReceiverOut, .input = kReceiverIn,
     .volume = kReceiverVol, .outChannels = kOutputChannels, .inChannels = 2},
};

static const AudioObjectID kDeviceIDs[] = {kSpeaker, kHawking, kActuator, kCodec, kReceiver};

typedef struct {
    Float32 minDb;
    _Atomic Float32 scalar, gain;
} HALVolume;

static HALVolume gSpeakerVol = {.minDb = -48.0f, .scalar = 1.0f, .gain = 1.0f};
static HALVolume gReceiverVol = {.minDb = -36.0f, .scalar = 1.0f, .gain = 1.0f};
static const UInt32 kSpeakerSources[] = {'spkr', 'earp'};
static const UInt32 kCodecSources[] = {'imic', 'smic', 'fmic', 'lmic'};
_Static_assert(sizeof(kCodecSources) / sizeof(kCodecSources[0]) <= kCodecChannels, "codec sources fit input channels");

typedef struct {
    UInt32 items[8];
    UInt32 count;
} HALSourceSelection;

static HALSourceSelection gSpeakerSel = {.items = {'spkr'}, .count = 1};
static HALSourceSelection gCodecSel = {.items = {'imic'}, .count = 1};
static atomic_bool gStreamInactive[kReceiverVol + 1];

#define kPlugInBundleID "org.unixnu.xuanyuan.audio"
static const Float64 kRate = XUANYUAN_AUDIO_RATE;
static const UInt32 kZeroPeriod = 1920u;
static const uint64_t kInCushion = 960u;

static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint gRefs = 1;
static io_connect_t gConnect;
static _Atomic(XuanyuanAudioControl *) gControl;
static int16_t *gOut;
static int16_t *gIn;
static const int16_t *gRef;
static mach_vm_size_t gRefSize;
static int16_t *gHaptic;
static mach_vm_size_t gHapticSize;
static UInt32 gHapticUsers; // Protected by gLock.
static atomic_bool gHapticIoRunning, gHapticWriterActive;
static atomic_uint gOutUsers;
static UInt32 gSpeakerUsers, gReceiverUsers, gMicUsers;
static int gLastRequestedRoute = -1;
static atomic_bool gRefReaderActive;
static struct {
    bool primed;
    uint64_t readPos;
    uint32_t seq;
} gRefReaders[2]; // Each reference stream advances its own cursor.
static atomic_uint gCodecInputEnable = 0u;
static atomic_bool gCodecIoRunning;
static volatile UInt32 gPendingVirtualStarts; // Hawking low 16 bits, Actuator high 16 bits.
static atomic_bool gCodecReaderActive;
static uint64_t gInReadPos;
static uint32_t gInSeq;
static bool gInPrimed;
static Float64 gHostTicksPerFrame;
static void setHostClock(void);

static HALDevice *deviceForObject(AudioObjectID o)
{
    if (o <= kPlugIn || o > kReceiverVol) return NULL;
    for (size_t i = 0; i < sizeof(gDevices) / sizeof(gDevices[0]); ++i) {
        HALDevice *dev = &gDevices[i];
        if (o == dev->id || o == dev->output || o == dev->input || o == dev->volume || o == dev->source)
            return dev;
    }
    return NULL;
}

static HALDevice *deviceByID(AudioObjectID o)
{
    HALDevice *dev = deviceForObject(o);
    return dev && dev->id == o ? dev : NULL;
}

static atomic_uint gVaReboundMask; /* bits 0..1: MGCopyAnswer/WithError, bit 6: imgFound, bit 7: protFail */

static CFTypeRef (*gRealMGCopyAnswer)(CFStringRef, void *);
static CFTypeRef (*gRealMGCopyAnswerWithError)(CFStringRef, void *, int *);
static Boolean (*gRealMGGetBoolAnswer)(CFStringRef);
static int32_t (*gRealMGGetSInt32Answer)(CFStringRef, int32_t);
static int32_t (*gRealMGGetProductType)(void);
static Boolean (*gRealMGIsQuestionValid)(CFStringRef);
static _Atomic UInt32 gMgAidCalls = 0;
static _Atomic UInt32 gMgMicCalls = 0;
static _Atomic UInt32 gMgAidRaw = 0xffffu;
static _Atomic UInt32 gMgVirtCalls = 0;
static _Atomic UInt32 gMgVirtRaw = 0xfu;
static _Atomic UInt32 gMgS32Calls = 0;
static _Atomic UInt32 gMgValidCalls = 0;
static _Atomic UInt32 gMgDcnRaw = 0xffu;
static _Atomic UInt32 gMgProdType = 0u;
static _Atomic UInt32 gMgPtCalls = 0u;
static _Atomic uintptr_t gVaSlide;

static volatile uint32_t *gVaFilterPtr = NULL;
static volatile uint8_t *gVaGuardPtr = NULL;
static atomic_uint gTelemThreadStarted = 0u;
static _Atomic UInt32 gMeExclaveStatus = 0u;

enum {
    kMeExclaveStatusShift = 16,
    kMeExclaveStatusMask = 0xfu << kMeExclaveStatusShift,
};

static CFTypeRef mgPatch(CFStringRef key, CFTypeRef res, int *err)
{
    if (!key) return res;
    if (CFEqual(key, CFSTR("AudioExclaveMicInputCapability")) ||
        CFEqual(key, CFSTR("ExclaveCapability")) ||
        CFEqual(key, CFSTR("DeviceSupportsAOP"))) {
        if (res) CFRelease(res);
        if (err) *err = 0;
        return CFRetain(kCFBooleanFalse);
    }
    if (CFEqual(key, CFSTR("IsVirtualDevice"))) {
        atomic_fetch_add(&gMgVirtCalls, 1u);
        const UInt32 raw = !res ? 2u : (CFGetTypeID(res) == CFBooleanGetTypeID() ? (CFBooleanGetValue((CFBooleanRef)res) ? 1u : 0u) : 3u);
        atomic_store(&gMgVirtRaw, raw);
        if (res) CFRelease(res);
        if (err) *err = 0;
        return CFRetain(kCFBooleanFalse);
    }
    if (CFEqual(key, CFSTR("AcousticID"))) {
        atomic_fetch_add(&gMgAidCalls, 1u);
        int32_t cur = 0;
        if (!res) {
            atomic_store(&gMgAidRaw, 0xfff0u);
        } else if (CFGetTypeID(res) != CFNumberGetTypeID() ||
                   !CFNumberGetValue((CFNumberRef)res, kCFNumberSInt32Type, &cur)) {
            atomic_store(&gMgAidRaw, 0xfff1u);
        } else {
            atomic_store(&gMgAidRaw, (UInt32)cur);
        }
        if (!res || cur != 8028) {
            if (res) CFRelease(res);
            if (err) *err = 0;
            const int32_t v = 8028;
            return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
        }
        return res;
    }
    if (CFEqual(key, CFSTR("MicrophoneCount"))) {
        atomic_fetch_add(&gMgMicCalls, 1u);
        int32_t cur = 0;
        if (!res || CFGetTypeID(res) != CFNumberGetTypeID() ||
            !CFNumberGetValue((CFNumberRef)res, kCFNumberSInt32Type, &cur) || cur == 0) {
            if (res) CFRelease(res);
            if (err) *err = 0;
            const int32_t v = 4;
            return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
        }
    }
    return res;
}

static CFTypeRef hookMGCopyAnswer(CFStringRef key, void *arg1)
{
    CFTypeRef res = gRealMGCopyAnswer ? gRealMGCopyAnswer(key, arg1) : NULL;
    return mgPatch(key, res, NULL);
}

static CFTypeRef hookMGCopyAnswerWithError(CFStringRef key, void *arg1, int *err)
{
    CFTypeRef res = gRealMGCopyAnswerWithError ? gRealMGCopyAnswerWithError(key, arg1, err) : NULL;
    return mgPatch(key, res, err);
}

static Boolean hookMGGetBoolAnswer(CFStringRef key)
{
    if (key && (CFEqual(key, CFSTR("AudioExclaveMicInputCapability")) ||
                CFEqual(key, CFSTR("ExclaveCapability")) ||
                CFEqual(key, CFSTR("DeviceSupportsAOP"))))
        return 0;
    Boolean res = gRealMGGetBoolAnswer ? gRealMGGetBoolAnswer(key) : 0;
    if (key && CFEqual(key, CFSTR("IsVirtualDevice"))) {
        atomic_fetch_add(&gMgVirtCalls, 1u);
        atomic_store(&gMgVirtRaw, res ? 1u : 0u);
        return 0;
    }
    return res;
}

static Boolean hookMGIsQuestionValid(CFStringRef key)
{
    Boolean res = gRealMGIsQuestionValid ? gRealMGIsQuestionValid(key) : 0;
    if (key && (CFEqual(key, CFSTR("AcousticID")) ||
                CFEqual(key, CFSTR("MicrophoneCount")) ||
                CFEqual(key, CFSTR("IsVirtualDevice")) ||
                CFEqual(key, CFSTR("AudioExclaveMicInputCapability")) ||
                CFEqual(key, CFSTR("ExclaveCapability")) ||
                CFEqual(key, CFSTR("DeviceSupportsAOP")))) {
        atomic_fetch_add(&gMgValidCalls, 1u);
        return 1;
    }
    return res;
}

static int32_t hookMGGetSInt32Answer(CFStringRef key, int32_t def)
{
    int32_t res = gRealMGGetSInt32Answer ? gRealMGGetSInt32Answer(key, def) : def;
    if (key) {
        if (CFEqual(key, CFSTR("AcousticID"))) {
            atomic_fetch_add(&gMgS32Calls, 1u);
            atomic_store(&gMgAidRaw, (UInt32)(res & 0xffff));
            return 8028;
        }
        if (CFEqual(key, CFSTR("MicrophoneCount"))) {
            atomic_fetch_add(&gMgMicCalls, 1u);
            if (res <= 0) return 4;
        }
        if (CFEqual(key, CFSTR("DeviceClassNumber"))) {
            atomic_store(&gMgDcnRaw, (UInt32)(res & 0xff));
        }
    }
    return res;
}

static int32_t hookMGGetProductType(void)
{
    atomic_fetch_add(&gMgPtCalls, 1u);
    int32_t raw = gRealMGGetProductType ? gRealMGGetProductType() : -1;
    atomic_store(&gMgProdType, (UInt32)raw);
    if (raw == -1 || raw == 0) {
        return (int32_t)0x157bce2fu; /* true V64sAP iPhone19,7 MGGetProductType */
    }
    return raw;
}

static void rebindVa(const struct mach_header_64 *h, intptr_t slide)
{
    const struct load_command *lc = (const void *)(h + 1);
    const struct segment_command_64 *linkedit = NULL;
    const struct symtab_command *symtab = NULL;
    const struct dysymtab_command *dysymtab = NULL;
    for (uint32_t i = 0; i < h->ncmds; ++i, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
        if (lc->cmd == LC_SEGMENT_64 && !strcmp(((const struct segment_command_64 *)lc)->segname, SEG_LINKEDIT)) {
            linkedit = (const void *)lc;
        } else if (lc->cmd == LC_SYMTAB) {
            symtab = (const void *)lc;
        } else if (lc->cmd == LC_DYSYMTAB) {
            dysymtab = (const void *)lc;
        }
    }
    if (!linkedit || !symtab || !dysymtab) return;
    const uintptr_t base = (uintptr_t)slide + linkedit->vmaddr - linkedit->fileoff;
    const struct nlist_64 *syms = (const void *)(base + symtab->symoff);
    const char *strs = (const char *)(base + symtab->stroff);
    const uint32_t *indirect = (const void *)(base + dysymtab->indirectsymoff);
    static const char *const names[] = {
        "_MGCopyAnswer",
        "_MGCopyAnswerWithError",
        "_MGGetBoolAnswer",
        "_MGGetSInt32Answer",
        "_MGGetProductType",
        "_MGIsQuestionValid",
    };
    void *const hooks[] = {
        (void *)hookMGCopyAnswer,
        (void *)hookMGCopyAnswerWithError,
        (void *)hookMGGetBoolAnswer,
        (void *)hookMGGetSInt32Answer,
        (void *)hookMGGetProductType,
        (void *)hookMGIsQuestionValid,
    };
    void **const reals[] = {
        (void **)&gRealMGCopyAnswer,
        (void **)&gRealMGCopyAnswerWithError,
        (void **)&gRealMGGetBoolAnswer,
        (void **)&gRealMGGetSInt32Answer,
        (void **)&gRealMGGetProductType,
        (void **)&gRealMGIsQuestionValid,
    };
    const size_t ps = (size_t)getpagesize();
    lc = (const void *)(h + 1);
    for (uint32_t i = 0; i < h->ncmds; ++i, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
        if (lc->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *seg = (const void *)lc;
        const struct section_64 *sect = (const void *)(seg + 1);
        for (uint32_t s = 0; s < seg->nsects; ++s, ++sect) {
            const uint32_t type = sect->flags & SECTION_TYPE;
            if (type != S_NON_LAZY_SYMBOL_POINTERS && type != S_LAZY_SYMBOL_POINTERS) continue;
            const Boolean isAuthGot = strcmp(sect->sectname, "__auth_got") == 0;
            void **slots = (void **)((uintptr_t)slide + sect->addr);
            for (uint64_t k = 0; k < sect->size / sizeof(void *); ++k) {
                const uint32_t index = indirect[sect->reserved1 + k];
                if (index & (INDIRECT_SYMBOL_ABS | INDIRECT_SYMBOL_LOCAL)) continue;
                const char *name = strs + syms[index].n_un.n_strx;
                for (unsigned n = 0; n < 6; ++n) {
                    if (strcmp(name, names[n])) continue;
#if __has_feature(ptrauth_calls)
                    void *signedHook = isAuthGot
                                           ? ptrauth_auth_and_resign(hooks[n], ptrauth_key_function_pointer, 0,
                                                                     ptrauth_key_asia, &slots[k])
                                           : hooks[n];
#else
                    void *signedHook = hooks[n];
#endif
                    if (slots[k] == signedHook) continue;
                    const uintptr_t page = (uintptr_t)&slots[k] & ~(uintptr_t)(ps - 1);
                    if (mprotect((void *)page, ps, PROT_READ | PROT_WRITE) &&
                        vm_protect(mach_task_self(), page, (vm_size_t)ps, false,
                                   VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) {
                        atomic_fetch_or(&gVaReboundMask, 1u << 7);
                        continue;
                    }
                    if (!*reals[n]) {
#if __has_feature(ptrauth_calls)
                        *reals[n] = isAuthGot
                                        ? ptrauth_auth_and_resign(slots[k], ptrauth_key_asia, &slots[k],
                                                                  ptrauth_key_function_pointer, 0)
                                        : slots[k];
#else
                        *reals[n] = slots[k];
#endif
                    }
                    slots[k] = signedHook;
                    atomic_fetch_or(&gVaReboundMask, 1u << n);
                }
            }
        }
    }
}

static XuanyuanAudioProbe *probePtr(void);
static void publishVaTelemetry(XuanyuanAudioProbe *p);

static void patchMediaExperienceExclaves(const struct mach_header_64 *h, intptr_t slide)
{
    const struct segment_command_64 *textSeg = NULL, *dataSeg = NULL, *dataDirtySeg = NULL;
    const uint8_t *cmd = (const void *)(h + 1);
    uint32_t remaining = h->sizeofcmds;
    for (uint32_t i = 0; i < h->ncmds; ++i) {
        if (remaining < sizeof(struct load_command)) return;
        const struct load_command *lc = (const void *)cmd;
        const uint32_t size = lc->cmdsize;
        if (size < sizeof(*lc) || size > remaining || size % 8 != 0) return;
        if (lc->cmd == LC_SEGMENT_64) {
            const struct segment_command_64 *seg = (const void *)lc;
            if (size < sizeof(*seg)) return;
            if (!strncmp(seg->segname, SEG_TEXT, sizeof(seg->segname))) textSeg = seg;
            else if (!strncmp(seg->segname, SEG_DATA, sizeof(seg->segname))) dataSeg = seg;
            else if (!strncmp(seg->segname, "__DATA_DIRTY", sizeof(seg->segname))) dataDirtySeg = seg;
        }
        cmd += size;
        remaining -= size;
    }

    if (!textSeg || !dataSeg || !dataDirtySeg ||
        textSeg->vmaddr != 0x1ae27a000ULL ||
        (uintptr_t)h != (uintptr_t)(textSeg->vmaddr + (uintptr_t)slide) ||
        dataSeg->vmaddr > 0x1ec398750ULL ||
        dataSeg->vmsize > UINT64_MAX - dataSeg->vmaddr ||
        0x1ec39876aULL - dataSeg->vmaddr > dataSeg->vmsize ||
        dataDirtySeg->vmaddr > 0x1ee3ef2c0ULL ||
        dataDirtySeg->vmsize > UINT64_MAX - dataDirtySeg->vmaddr ||
        0x1ee3ef428ULL - dataDirtySeg->vmaddr > dataDirtySeg->vmsize ||
        (uintptr_t)h > UINTPTR_MAX - (0x1ee3ef428ULL - textSeg->vmaddr))
        return;

    volatile int64_t *exclaveCapOnce = (volatile int64_t *)(0x1ec398760ULL + (uintptr_t)slide);
    volatile uint8_t *exclaveCapVal = (volatile uint8_t *)(0x1ec398769ULL + (uintptr_t)slide);
    volatile int64_t *exclaveMicOnce = (volatile int64_t *)(0x1ec398750ULL + (uintptr_t)slide);
    volatile uint8_t *exclaveMicVal = (volatile uint8_t *)(0x1ec398758ULL + (uintptr_t)slide);
    volatile int64_t *mxExclavesOnce = (volatile int64_t *)(0x1ee3ef420ULL + (uintptr_t)slide);
    volatile uintptr_t *mxExclavesInst = (volatile uintptr_t *)(0x1ee3ef2c0ULL + (uintptr_t)slide);

    const UInt32 status = 0x1u |
        ((__atomic_load_n(exclaveCapVal, __ATOMIC_RELAXED) ||
          __atomic_load_n(exclaveMicVal, __ATOMIC_RELAXED)) ? 0x2u : 0u) |
        (__atomic_load_n(exclaveMicOnce, __ATOMIC_RELAXED) == -1 ? 0x4u : 0u) |
        (__atomic_load_n(mxExclavesInst, __ATOMIC_RELAXED) != 0 ? 0x8u : 0u);

    __atomic_store_n(exclaveCapVal, (uint8_t)0, __ATOMIC_RELEASE);
    __atomic_store_n(exclaveCapOnce, (int64_t)-1, __ATOMIC_RELEASE);
    __atomic_store_n(exclaveMicVal, (uint8_t)0, __ATOMIC_RELEASE);
    __atomic_store_n(exclaveMicOnce, (int64_t)-1, __ATOMIC_RELEASE);
    __atomic_store_n(mxExclavesInst, (uintptr_t)0, __ATOMIC_RELEASE);
    __atomic_store_n(mxExclavesOnce, (int64_t)-1, __ATOMIC_RELEASE);
    atomic_store(&gMeExclaveStatus, status);
}

static void vaImageAdded(const struct mach_header *h, intptr_t slide)
{
    Dl_info info;
    if (h->magic != MH_MAGIC_64 || !dladdr(h, &info) || !info.dli_fname)
        return;
    if (strstr(info.dli_fname, "VirtualAudio.plugin/")) {
        atomic_fetch_or(&gVaReboundMask, 1u << 6);
        gVaFilterPtr = (volatile uint32_t *)((uintptr_t)slide + 0x76ad08u);
        gVaGuardPtr = (volatile uint8_t *)((uintptr_t)slide + 0x76ad28u);
        atomic_store(&gVaSlide, (uintptr_t)slide);
        rebindVa((const struct mach_header_64 *)h, slide);
        publishVaTelemetry(probePtr());
    } else if (strstr(info.dli_fname, "MediaExperience.framework/MediaExperience")) {
        patchMediaExperienceExclaves((const struct mach_header_64 *)h, slide);
        publishVaTelemetry(probePtr());
    }
}

__attribute__((constructor)) static void watchAudioServer(void)
{
    _dyld_register_func_for_add_image(vaImageAdded);
}

static XuanyuanAudioProbe *probePtr(void)
{
    return gControl ? (XuanyuanAudioProbe *)((uint8_t *)gControl + XUANYUAN_AUDIO_PROBE_OFFSET) : NULL;
}

static void updateVaSoundOutBits(XuanyuanAudioProbe *p, UInt32 mask, UInt32 value)
{
    UInt32 current = __atomic_load_n(&p->hal_sout_id, __ATOMIC_RELAXED);
    UInt32 next;
    do {
        next = (current & ~mask) | (value & mask);
    } while (!__atomic_compare_exchange_n(&p->hal_sout_id, &current, next, false,
                                          __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

static void publishVaTelemetry(XuanyuanAudioProbe *p)
{
    if (!p) return;
    updateVaSoundOutBits(p, kMeExclaveStatusMask, atomic_load(&gMeExclaveStatus) << kMeExclaveStatusShift);
    const uintptr_t slide = atomic_load(&gVaSlide);
    if (slide) {
        const UInt32 productType = *(volatile uint32_t *)(slide + 0x76ae20u);
        const UInt32 muse = *(volatile uint8_t *)(slide + 0x76bfd0u);
        const UInt32 capability = *(volatile uint8_t *)(slide + 0x76c4d0u);
        const UInt32 disableInputProcessing = *(volatile uint8_t *)(slide + 0x76b8beu) ? 1u : 0u;
        const UInt32 disableOutputProcessing = *(volatile uint8_t *)(slide + 0x76b8c0u) ? 1u : 0u;
        const UInt32 exclaveMicInputCapability = *(volatile uint8_t *)(slide + 0x76c5d0u) ? 1u : 0u;
        const UInt32 exclaveMicInputInitialized = *(volatile uint8_t *)(slide + 0x76c5d8u) ? 1u : 0u;
        __atomic_store_n(&p->hal_dout_id, productType, __ATOMIC_RELAXED);
        updateVaSoundOutBits(p, 0x00f0ffffu, muse | (capability << 8) |
                             (disableInputProcessing << 20) | (disableOutputProcessing << 21) |
                             (exclaveMicInputCapability << 22) | (exclaveMicInputInitialized << 23));
    }
    if (p->start_calls) return;
    if (!atomic_load(&gMgProdType)) {
        int32_t (*fn)(void) = (int32_t (*)(void))dlsym(RTLD_DEFAULT, "MGGetProductType");
        if (fn) atomic_store(&gMgProdType, (UInt32)fn());
    }
    const UInt32 mask = atomic_load(&gVaReboundMask) & 0xffu;
    const UInt32 vc = atomic_load(&gMgVirtCalls) & 0xfu;
    const UInt32 vr = atomic_load(&gMgVirtRaw) & 0xfu;
    const UInt32 ar = atomic_load(&gMgAidRaw) & 0xffffu;
    const UInt32 raw_flt = gVaFilterPtr ? ((*gVaFilterPtr) & 0x7fu) : 0x7fu;
    const UInt32 grd = (gVaGuardPtr && *gVaGuardPtr) ? 0x80u : 0u;
    const UInt32 flt = grd | raw_flt;
    p->hal_devs[0] = (mask << 24) | (vc << 20) | (vr << 16) | ar;
    p->hal_devs[1] = atomic_load(&gMgProdType);
    p->hal_devs[2] = ((atomic_load(&gMgPtCalls) & 0xffu) << 24) |
                     ((atomic_load(&gMgS32Calls) & 0xffu) << 16) |
                     ((atomic_load(&gMgValidCalls) & 0xffu) << 8) |
                     (atomic_load(&gMgDcnRaw) & 0xffu);
    p->hal_devs[3] = (flt << 24) |
                     ((atomic_load(&gMgMicCalls) & 0xffu) << 16) |
                     (p->get_calls & 0xffffu);
}

static void *vaTelemetryThread(void *arg)
{
    (void)arg;
    for (;;) {
        XuanyuanAudioProbe *p = probePtr();
        if (p) {
            publishVaTelemetry(p);
            if (p->start_calls) break;
        }
        sleep(2);
    }
    return NULL;
}

static void noteErr(UInt32 sel, OSStatus r)
{
    XuanyuanAudioProbe *p = probePtr();
    if (!r || !p) return;
    UInt32 n = p->err_count;
    for (UInt32 i = 0; i < n && i < 8; ++i) {
        if (p->err_sel[i] == sel && p->err_rc[i] == (int32_t)r) return;
    }
    if (n < 8) {
        p->err_sel[n] = sel;
        p->err_rc[n] = (int32_t)r;
    }
    p->err_count = n + 1;
}

static void disconnectService(void *control, void *out, void *in, void *ref, void *haptic)
{
    if (haptic) IOConnectUnmapMemory64(gConnect, XuanyuanAudioMemoryHaptic, mach_task_self(), (uintptr_t)haptic);
    if (ref) IOConnectUnmapMemory64(gConnect, XuanyuanAudioMemoryRef, mach_task_self(), (uintptr_t)ref);
    if (in) IOConnectUnmapMemory64(gConnect, XuanyuanAudioMemoryInput, mach_task_self(), (uintptr_t)in);
    if (out) IOConnectUnmapMemory64(gConnect, XuanyuanAudioMemoryOutput, mach_task_self(), (uintptr_t)out);
    if (control) IOConnectUnmapMemory64(gConnect, XuanyuanAudioMemoryControl, mach_task_self(), (uintptr_t)control);
    IOServiceClose(gConnect);
    gConnect = 0;
    gLastRequestedRoute = -1;
}

static int mapType(uint32_t type, void **out, mach_vm_size_t *mappedSize)
{
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    const IOOptionBits options = kIOMapAnywhere | (type == XuanyuanAudioMemoryRef ? kIOMapReadOnly : 0);
    if (IOConnectMapMemory64(gConnect, type, mach_task_self(), &address, &size, options) != kIOReturnSuccess)
        return -1;
    *out = (void *)(uintptr_t)address;
    if (mappedSize) *mappedSize = size;
    return 0;
}

static int connectService(void)
{
    if (gControl) return 0;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(XUANYUAN_AUDIO_CLASS));
    if (!service) return -1;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &gConnect);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) return -1;
    void *control = NULL, *out = NULL, *in = NULL, *ref = NULL, *haptic = NULL;
    mach_vm_size_t refSize = 0, hapticSize = 0;
    if (mapType(XuanyuanAudioMemoryControl, &control, NULL) ||
        mapType(XuanyuanAudioMemoryOutput, &out, NULL) ||
        mapType(XuanyuanAudioMemoryInput, &in, NULL) ||
        mapType(XuanyuanAudioMemoryRef, &ref, &refSize) ||
        refSize < XUANYUAN_AUDIO_REF_RING_FRAMES * XUANYUAN_AUDIO_OUT_CHANNELS * sizeof(int16_t))
        goto fail;
    if (mapType(XuanyuanAudioMemoryHaptic, &haptic, &hapticSize) == 0 &&
        hapticSize < XUANYUAN_AUDIO_HAPTIC_RING_FRAMES * sizeof(int16_t)) {
        IOConnectUnmapMemory64(gConnect, XuanyuanAudioMemoryHaptic, mach_task_self(), (uintptr_t)haptic);
        haptic = NULL;
        hapticSize = 0;
    }
    XuanyuanAudioControl *c = control;
    if (c->magic != XUANYUAN_AUDIO_MAGIC || c->version != XUANYUAN_AUDIO_VERSION) goto fail;
    XuanyuanAudioProbe *p = (XuanyuanAudioProbe *)((uint8_t *)c + XUANYUAN_AUDIO_PROBE_OFFSET);
    if (p->magic != XUANYUAN_AUDIO_PROBE_MAGIC) {
        memset((void *)p, 0, sizeof *p);
        p->magic = XUANYUAN_AUDIO_PROBE_MAGIC;
    }
    if (gPendingVirtualStarts) {
        const UInt32 pending = gPendingVirtualStarts;
        const UInt32 current = __atomic_load_n(&p->hal_dev_tran[3], __ATOMIC_RELAXED);
        const UInt32 hawking = ((current & 0xffffu) + (pending & 0xffffu)) & 0xffffu;
        const UInt32 actuator = (current & 0xffff0000u) + (pending & 0xffff0000u);
        __atomic_store_n(&p->hal_dev_tran[3], hawking | actuator, __ATOMIC_RELAXED);
        gPendingVirtualStarts = 0;
    }
    gOut = out;
    gIn = in;
    gRef = ref;
    gRefSize = refSize;
    gHaptic = haptic;
    gHapticSize = hapticSize;
    gControl = c;
    updateVaSoundOutBits(p, kMeExclaveStatusMask, atomic_load(&gMeExclaveStatus) << kMeExclaveStatusShift);
    setHostClock();
    return 0;

fail:
    disconnectService(control, out, in, ref, haptic);
    return -1;
}

static uint32_t desiredOutputRouteLocked(void)
{
    return gReceiverUsers || (gSpeakerUsers && gSpeakerSel.count && gSpeakerSel.items[0] == 'earp')
        ? XuanyuanAudioRouteReceiver : XuanyuanAudioRouteSpeaker;
}

static kern_return_t syncOutputRouteLocked(void)
{
    const uint64_t route = desiredOutputRouteLocked();
    if ((int)route == gLastRequestedRoute) return KERN_SUCCESS;
    if (!gConnect) return KERN_FAILURE;
    const kern_return_t rc = IOConnectCallScalarMethod(gConnect, XuanyuanAudioSetRoute, &route, 1, NULL, NULL);
    if (rc == KERN_SUCCESS) gLastRequestedRoute = (int)route;
    return rc;
}

static kern_return_t callService(uint32_t selector)
{
    return gConnect ? IOConnectCallScalarMethod(gConnect, selector, NULL, 0, NULL, NULL) : KERN_FAILURE;
}

static XuanyuanAudioMicDiag *micDiagPtr(void)
{
    return gControl ? (XuanyuanAudioMicDiag *)((uint8_t *)gControl + XUANYUAN_AUDIO_MIC_DIAG_OFFSET) : NULL;
}

static void setHostClock(void)
{
    XuanyuanAudioDiag *diag = (XuanyuanAudioDiag *)((uint8_t *)gControl + XUANYUAN_AUDIO_DIAG_OFFSET);
    void *signed_symbol = dlsym(RTLD_DEFAULT, "AudioGetHostClockFrequency");
#if __has_feature(ptrauth_calls)
    const uintptr_t symbol = (uintptr_t)ptrauth_strip(signed_symbol, ptrauth_key_function_pointer);
    Float64 (*frequency)(void) = (Float64 (*)(void))signed_symbol;
#else
    const uintptr_t symbol = (uintptr_t)signed_symbol & (((uintptr_t)1 << 47) - 1);
    Float64 (*frequency)(void) = (Float64 (*)(void))symbol;
#endif
    if (!symbol) {
        diag->host_clock_result = -1;
        return;
    }
    const uint32_t *code = (const uint32_t *)symbol, adrp = code[0], ldr = code[1];
    if ((adrp & 0x9f000000u) != 0x90000000u ||
        (ldr & 0xffc00000u) != 0xfd400000u ||
        ((ldr >> 5) & 31) != (adrp & 31)) {
        diag->host_clock_result = -1;
        return;
    }
    int64_t page = (int64_t)(((adrp >> 5) & 0x7ffffu) << 2 | ((adrp >> 29) & 3u));
    if (page & (1 << 20)) page -= 1 << 21;
    const uint64_t address = ((uintptr_t)code & ~(uintptr_t)0xfff) + (uint64_t)(page << 12) +
                             ((ldr >> 10) & 0xfffu) * 8;
    const kern_return_t r = IOConnectCallScalarMethod(gConnect, XuanyuanAudioSetHostClock, &address, 1, NULL, NULL);
    diag->host_clock_result = r;
    diag->host_clock = (uint32_t)frequency();
}

static AudioStreamBasicDescription makeFormat(UInt32 channels)
{
    AudioStreamBasicDescription f = {0};
    f.mSampleRate = kRate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = sizeof(int16_t) * channels;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = sizeof(int16_t) * channels;
    f.mChannelsPerFrame = channels;
    f.mBitsPerChannel = 16;
    return f;
}

#define REPLY(type, value)                                                      \
    do {                                                                        \
        if (inDataSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
        *(type *)outData = (value);                                             \
        *outDataSize = sizeof(type);                                            \
        return 0;                                                               \
    } while (0)
#define REPLY_STR(text) REPLY(CFStringRef, CFSTR(text))

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out);
static ULONG AddRef(void *self) { (void)self; return atomic_fetch_add(&gRefs, 1) + 1; }
static ULONG Release(void *self)
{
    (void)self;
    UInt32 r = atomic_load(&gRefs);
    if (r) r = atomic_fetch_sub(&gRefs, 1) - 1;
    return r;
}

static void keepImageResident(void)
{
    Dl_info info;
    if (!dladdr((const void *)&keepImageResident, &info) || !info.dli_fbase) return;
    const struct mach_header_64 *header = info.dli_fbase;
    if (header->magic != MH_MAGIC_64) return;
    intptr_t slide = 0;
    const struct load_command *lc = (const void *)(header + 1);
    for (uint32_t i = 0; i < header->ncmds; ++i, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
        if (lc->cmd == LC_SEGMENT_64 &&
            !strcmp(((const struct segment_command_64 *)lc)->segname, SEG_TEXT)) {
            slide = (intptr_t)((uintptr_t)header - ((const struct segment_command_64 *)lc)->vmaddr);
            break;
        }
    }
    lc = (const void *)(header + 1);
    for (uint32_t i = 0; i < header->ncmds; ++i, lc = (const void *)((const uint8_t *)lc + lc->cmdsize)) {
        if (lc->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *seg = (const void *)lc;
        if (!seg->vmsize || !strcmp(seg->segname, SEG_PAGEZERO) || !strcmp(seg->segname, SEG_LINKEDIT)) continue;
        (void)mlock((const void *)((uintptr_t)seg->vmaddr + (uintptr_t)slide), (size_t)seg->vmsize);
    }
}

static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host)
{
    (void)d;
    mach_timebase_info_data_t timebase;
    if (mach_timebase_info(&timebase) != KERN_SUCCESS || !timebase.numer || !timebase.denom)
        return kAudioHardwareNotRunningError;
    gHostTicksPerFrame = 1000000000.0 * timebase.denom / (kRate * timebase.numer);
    const UInt64 now = mach_absolute_time();
    for (size_t i = 0; i < sizeof(gDevices) / sizeof(gDevices[0]); ++i)
        atomic_store(&gDevices[i].zeroOrigin, now);

    gHost = host;
    keepImageResident();
    pthread_mutex_lock(&gLock);
    connectService();
    if (gControl) {
        XuanyuanAudioDiag *diag = (XuanyuanAudioDiag *)((uint8_t *)gControl + XUANYUAN_AUDIO_DIAG_OFFSET);
        diag->loads += 1;
        XuanyuanAudioProbe *p = probePtr();
        if (p) {
            publishVaTelemetry(p);
            if (!atomic_exchange(&gTelemThreadStarted, 1u)) {
                pthread_t tid;
                if (pthread_create(&tid, NULL, vaTelemetryThread, NULL) == 0) pthread_detach(tid);
            }
        }
    }
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc,
                             const AudioServerPlugInClientInfo *c, AudioObjectID *o)
{
    (void)d; (void)desc; (void)c; (void)o;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID o)
{
    (void)d; (void)o;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o, const AudioServerPlugInClientInfo *c)
{
    (void)d; (void)o; (void)c;
    XuanyuanAudioProbe *p = probePtr();
    if (p) p->add_calls += 1;
    return 0;
}

static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o, const AudioServerPlugInClientInfo *c)
{
    (void)d; (void)o; (void)c;
    return 0;
}

static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o, UInt64 a, void *i)
{
    (void)d; (void)o; (void)a; (void)i;
    return 0;
}

static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o, UInt64 a, void *i)
{
    (void)d; (void)o; (void)a; (void)i;
    return 0;
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a);
static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                    const AudioObjectPropertyAddress *a, UInt32 qs, const void *q, UInt32 *size);
static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 inDataSize, UInt32 *outDataSize, void *outData);

static void traceProp(AudioObjectID o, const AudioObjectPropertyAddress *a, UInt32 kind, OSStatus r)
{
    if (!gControl) return;
    XuanyuanAudioTrace *tr = (XuanyuanAudioTrace *)((uint8_t *)gControl + XUANYUAN_AUDIO_TRACE_OFFSET);
    const UInt32 info = (UInt32)o << 24 | (a->mScope >> 24) << 16 | kind | (r ? 2u : 0u);
    const UInt32 n = tr->count < XUANYUAN_AUDIO_TRACE_SLOTS ? tr->count : XUANYUAN_AUDIO_TRACE_SLOTS;
    for (UInt32 i = 0; i < n; ++i) {
        if (tr->entry[i][0] == a->mSelector && tr->entry[i][1] == info) return;
    }
    if (n < XUANYUAN_AUDIO_TRACE_SLOTS) {
        tr->entry[n][0] = a->mSelector;
        tr->entry[n][1] = info;
        tr->count = n + 1;
    }
}

static AudioObjectPropertyScope sourceScope(const HALDevice *dev)
{
    return dev->id == kCodec ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
}

static bool hasDeviceSource(const HALDevice *dev, AudioObjectPropertyScope scope)
{
    const AudioObjectPropertyScope opposite =
        dev->id == kCodec ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput;
    return dev->source && scope != opposite;
}

static HALSourceSelection *sourceSelection(const HALDevice *dev)
{
    return dev->id == kCodec ? &gCodecSel : &gSpeakerSel;
}

static const UInt32 *sourceItems(const HALDevice *dev, UInt32 *bytes)
{
    if (dev->id == kCodec) {
        *bytes = sizeof(kCodecSources);
        return kCodecSources;
    }
    *bytes = sizeof(kSpeakerSources);
    return kSpeakerSources;
}

static bool isCodecInputEnable(AudioObjectID o, const AudioObjectPropertyAddress *a)
{
    return o == kCodec && a->mSelector == kAppleEmbeddedAudioDevicePropertyInputEnableDevice &&
           (a->mScope == kAudioObjectPropertyScopeInput || a->mScope == kAudioObjectPropertyScopeGlobal);
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                   const AudioObjectPropertyAddress *a, Boolean *out)
{
    *out = false;
    if (!HasProperty(d, o, pid, a)) return kAudioHardwareUnknownPropertyError;

    switch (a->mSelector) {
    case kAppleEmbeddedAudioDevicePropertyInputEnableDevice:
    case kAudioLevelControlPropertyScalarValue:
    case kAudioLevelControlPropertyDecibelValue:
    case kAudioSelectorControlPropertyCurrentItem:
    case kAudioDevicePropertyDataSource:
    case kAudioDevicePropertyNominalSampleRate:
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
    case kAudioStreamPropertyIsActive:
        *out = true;
        break;
    }
    return 0;
}

static HALVolume *volumeForControl(AudioObjectID o)
{
    return o == kReceiverVol ? &gReceiverVol : &gSpeakerVol;
}

static Float32 clampScalar(Float32 scalar)
{
    return fminf(1.0f, fmaxf(0.0f, scalar));
}

static Float32 toDb(const HALVolume *vol, Float32 scalar)
{
    const Float32 r = 1.0f - clampScalar(scalar);
    return vol->minDb * r * r;
}

static Float32 toScalar(const HALVolume *vol, Float32 db)
{
    return db <= vol->minDb ? 0.0f : db >= 0 ? 1.0f : 1.0f - sqrtf(db / vol->minDb);
}

static OSStatus setVolume(AudioObjectID o, AudioObjectPropertySelector selector, UInt32 size, const void *data)
{
    if (size != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
    const Float32 value = *(const Float32 *)data;
    if (!isfinite(value)) return kAudioHardwareUnsupportedOperationError;
    HALVolume *vol = volumeForControl(o);
    const Float32 scalar = selector == kAudioLevelControlPropertyDecibelValue
        ? toScalar(vol, value) : clampScalar(value);
    pthread_mutex_lock(&gLock);
    atomic_store(&vol->scalar, scalar);
    atomic_store(&vol->gain, scalar > 0.0f ? powf(10.0f, toDb(vol, scalar) / 20.0f) : 0.0f);
    XuanyuanAudioControl *control = gControl;
    if (control) {
        XuanyuanAudioDiag *diag = (XuanyuanAudioDiag *)((uint8_t *)control + XUANYUAN_AUDIO_DIAG_OFFSET);
        diag->volume_milli = (UInt32)(scalar * 1000.0f);
        diag->volume_sets += 1;
    }
    pthread_mutex_unlock(&gLock);
    static const AudioObjectPropertyAddress changed[] = {
        {kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
    };
    if (gHost) gHost->PropertiesChanged(gHost, o, 2, changed);
    return 0;
}

static bool isSourceItemValid(const HALDevice *dev, UInt32 item)
{
    switch (item) {
    case 'imic': case 'smic': case 'fmic': case 'lmic':
    case 'tmic': case 'umic': case 'bmic': case 'ster':
    case 'imi1': case 'imi2': case 'imi3': case 'imi4':
        return dev->id == kCodec;
    case 'spkr': case 'earp': case 'recv': case 'prec':
        return dev->id == kSpeaker;
    default:
        return false;
    }
}

static OSStatus setSource(const HALDevice *dev, UInt32 size, const void *data)
{
    if (size % sizeof(UInt32) != 0 || size > sizeof(gCodecSel.items) || (size && !data))
        return kAudioHardwareBadPropertySizeError;

    const UInt32 count = size / sizeof(UInt32);
    UInt32 items[sizeof(gCodecSel.items) / sizeof(UInt32)];
    if (size) memcpy(items, data, size);
    for (UInt32 i = 0; i < count; ++i) {
        if (!isSourceItemValid(dev, items[i])) return kAudioHardwareUnsupportedOperationError;
    }

    HALSourceSelection *sel = sourceSelection(dev);
    pthread_mutex_lock(&gLock);
    const bool changed = sel->count != count || memcmp(sel->items, items, size) != 0;
    sel->count = count;
    memcpy(sel->items, items, size);
    const kern_return_t routeStatus = (sel == &gSpeakerSel && atomic_load(&gOutUsers))
        ? syncOutputRouteLocked() : KERN_SUCCESS;
    pthread_mutex_unlock(&gLock);

    if (changed && gHost) {
        const AudioObjectPropertyAddress deviceChanges[] = {
            {kAudioDevicePropertyDataSource, sourceScope(dev), kAudioObjectPropertyElementMain},
            {kAudioDevicePropertyDataSource, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
        };
        const AudioObjectPropertyAddress controlChange = {
            kAudioSelectorControlPropertyCurrentItem, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain,
        };
        gHost->PropertiesChanged(gHost, dev->id, 2, deviceChanges);
        gHost->PropertiesChanged(gHost, dev->source, 1, &controlChange);
    }
    return routeStatus == KERN_SUCCESS ? 0 : kAudioHardwareNotRunningError;
}

static OSStatus setProperty(AudioObjectID o, const AudioObjectPropertyAddress *a, UInt32 size, const void *data)
{
    const HALDevice *dev = deviceForObject(o);
    if (!dev) return kAudioHardwareBadObjectError;
    const AudioObjectPropertySelector s = a->mSelector;
    if (o == dev->volume &&
        (s == kAudioLevelControlPropertyScalarValue || s == kAudioLevelControlPropertyDecibelValue))
        return setVolume(o, s, size, data);

    if ((o == dev->source && s == kAudioSelectorControlPropertyCurrentItem) ||
        (o == dev->id && s == kAudioDevicePropertyDataSource && hasDeviceSource(dev, a->mScope)))
        return setSource(dev, size, data);

    if (isCodecInputEnable(o, a)) {
        if (size != sizeof(UInt32) || !data) return kAudioHardwareBadPropertySizeError;
        atomic_store(&gCodecInputEnable, *(const UInt32 *)data != 0 ? 1u : 0u);
        static const AudioObjectPropertyAddress changed[] = {
            {kAppleEmbeddedAudioDevicePropertyInputEnableDevice, kAudioObjectPropertyScopeInput, 0},
            {kAppleEmbeddedAudioDevicePropertyInputEnableDevice, kAudioObjectPropertyScopeGlobal, 0},
        };
        // HALPropertySynchronizer waits for a notification even when the value stays the same.
        if (gHost) gHost->PropertiesChanged(gHost, dev->id, 2, changed);
        return 0;
    }

    if (o == dev->id && s == kAudioDevicePropertyNominalSampleRate) {
        if (size != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        return *(const Float64 *)data == kRate ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    if (o == dev->input || o == dev->output) {
        if (s == kAudioStreamPropertyVirtualFormat || s == kAudioStreamPropertyPhysicalFormat) {
            if (size != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
            const AudioStreamBasicDescription *f = data;
            const AudioStreamBasicDescription native = makeFormat(o == dev->input ? dev->inChannels : dev->outChannels);
            return f->mSampleRate == native.mSampleRate && f->mFormatID == native.mFormatID &&
                   f->mFormatFlags == native.mFormatFlags && f->mBytesPerPacket == native.mBytesPerPacket &&
                   f->mFramesPerPacket == native.mFramesPerPacket && f->mBytesPerFrame == native.mBytesPerFrame &&
                   f->mChannelsPerFrame == native.mChannelsPerFrame && f->mBitsPerChannel == native.mBitsPerChannel
                ? 0 : kAudioDeviceUnsupportedFormatError;
        }
        if (s == kAudioStreamPropertyIsActive) {
            if (size != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            const bool inactive = *(const UInt32 *)data == 0;
            if (atomic_exchange(&gStreamInactive[o], inactive) != inactive && gHost)
                gHost->PropertiesChanged(gHost, o, 1, a);
            return 0;
        }
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 size, const void *data)
{
    (void)d; (void)pid; (void)qs; (void)q;
    XuanyuanAudioProbe *p = probePtr();
    if (p) p->set_calls += 1;
    const OSStatus r = setProperty(o, a, size, data);
    traceProp(o, a, 1, r);
    noteErr(a->mSelector, r);
    return r;
}

static OSStatus propertyData(AudioObjectID o, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                             UInt32 inDataSize, UInt32 *outDataSize, void *outData);

static void recordUnknown(AudioObjectID o, const AudioObjectPropertyAddress *a)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    XuanyuanAudioControl *control = gControl;
    if (!control) return;
    XuanyuanAudioDiag *diag = (XuanyuanAudioDiag *)((uint8_t *)control + XUANYUAN_AUDIO_DIAG_OFFSET);
    const UInt32 limit = o < kCodec ? 20u : XUANYUAN_AUDIO_DIAG_SLOTS;
    if (__atomic_load_n(&diag->count, __ATOMIC_RELAXED) >= limit) return;
    const UInt32 selector = a->mSelector;
    const UInt32 where = (UInt32)o << 24 | ((a->mScope >> 24) & 0xffu) << 16 | (a->mElement & 0xffffu);
    pthread_mutex_lock(&lock);
    const UInt32 count = __atomic_load_n(&diag->count, __ATOMIC_RELAXED);
    if (count >= limit) {
        pthread_mutex_unlock(&lock);
        return;
    }
    for (UInt32 i = 0; i < count; ++i) {
        if (diag->selector[i] == selector && diag->where[i] == where) {
            pthread_mutex_unlock(&lock);
            return;
        }
    }
    diag->selector[count] = selector;
    diag->where[count] = where;
    __atomic_store_n(&diag->count, count + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&lock);
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid, const AudioObjectPropertyAddress *a)
{
    (void)d; (void)pid;
    XuanyuanAudioProbe *p = probePtr();
    if (p) {
        p->has_calls += 1;
        if (o < 32) __atomic_fetch_or(&p->obj_mask, 1u << o, __ATOMIC_RELAXED);
    }
    _Alignas(max_align_t) UInt8 scratch[1024] = {0};
    UInt32 written = 0;
    const OSStatus r = propertyData(o, a, 0, NULL, sizeof scratch, &written, scratch);
    if (r == kAudioHardwareUnknownPropertyError) recordUnknown(o, a);
    return r == 0;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                    const AudioObjectPropertyAddress *a, UInt32 qs, const void *q, UInt32 *size)
{
    (void)d; (void)pid;
    XuanyuanAudioProbe *p = probePtr();
    if (p) {
        p->size_calls += 1;
        if (o < 32) __atomic_fetch_or(&p->obj_mask, 1u << o, __ATOMIC_RELAXED);
    }
    _Alignas(max_align_t) UInt8 scratch[1024] = {0};
    UInt32 written = 0;
    const OSStatus r = propertyData(o, a, qs, q, sizeof scratch, &written, scratch);
    if (r == 0) *size = written;
    else if (r == kAudioHardwareUnknownPropertyError) recordUnknown(o, a);
    noteErr(a->mSelector, r);
    return r;
}

static OSStatus replyIDs(const UInt32 *ids, UInt32 bytes, UInt32 capacity, UInt32 *written, void *data)
{
    *written = (capacity < bytes ? capacity : bytes) / sizeof(*ids) * sizeof(*ids);
    if (*written) memcpy(data, ids, *written);
    return 0;
}

static OSStatus replySourceSelection(const HALDevice *dev, UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
    pthread_mutex_lock(&gLock);
    const HALSourceSelection selection = *sourceSelection(dev);
    pthread_mutex_unlock(&gLock);

    return replyIDs(selection.items, selection.count * sizeof(UInt32), inDataSize, outDataSize, outData);
}

static OSStatus plugInProperty(const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                              UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioPlugInClassID);
    case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kAudioObjectUnknown);
    case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
    case kAudioPlugInPropertyBoxList:
    case kAudioPlugInPropertyClockDeviceList:
        *outDataSize = 0;
        return 0;
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:
        return replyIDs(kDeviceIDs, sizeof(kDeviceIDs), inDataSize, outDataSize, outData);
    case kAudioPlugInPropertyTranslateUIDToDevice: {
        const CFStringRef uid = q && qs == sizeof(CFStringRef) ? *(const CFStringRef *)q : NULL;
        if (uid) {
            for (size_t i = 0; i < sizeof(gDevices) / sizeof(gDevices[0]); ++i) {
                if (CFEqual(uid, gDevices[i].name)) REPLY(AudioObjectID, gDevices[i].id);
            }
        }
        REPLY(AudioObjectID, kAudioObjectUnknown);
    }
    case kAudioPlugInPropertyResourceBundle: REPLY_STR("");
    default: return kAudioHardwareUnknownPropertyError;
    }
}

static UInt32 scopedChannels(const HALDevice *dev, AudioObjectPropertyScope scope)
{
    if (scope == kAudioObjectPropertyScopeInput) return dev->inChannels;
    if (scope == kAudioObjectPropertyScopeOutput) return dev->outChannels;
    return dev->outChannels ? dev->outChannels : dev->inChannels;
}

static pthread_once_t gCodecMicCapabilitiesOnce = PTHREAD_ONCE_INIT;
static CFDictionaryRef gCodecMicCapabilities;

static void initCodecMicCapabilities(void)
{
    const int32_t maxInputChannels = kCodecChannels;
    CFNumberRef count = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &maxInputChannels);
    if (!count) return;

    const void *keys[] = {CFSTR("MaxInputChannelCount")};
    const void *values[] = {count};
    gCodecMicCapabilities = CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1,
                                                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(count);
}

static CFDictionaryRef codecMicCapabilitiesDict(void)
{
    pthread_once(&gCodecMicCapabilitiesOnce, initCodecMicCapabilities);
    return gCodecMicCapabilities;
}

static OSStatus deviceProperty(const HALDevice *dev, const AudioObjectPropertyAddress *a,
                               UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
    const AudioObjectPropertySelector s = a->mSelector;
    const bool input = a->mScope == kAudioObjectPropertyScopeInput;
    const bool output = a->mScope == kAudioObjectPropertyScopeOutput;
    switch (s) {
    case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioDeviceClassID);
    case kAudioObjectPropertyOwner: REPLY(AudioObjectID, kPlugIn);
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyModelName:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID: REPLY(CFStringRef, dev->name);
    case kAudioObjectPropertyManufacturer: REPLY_STR("UniXNU");
    case kAudioObjectPropertySerialNumber: REPLY_STR("0001");
    case kAudioObjectPropertyFirmwareVersion: REPLY_STR("1.0");
    case kAudioObjectPropertyIdentify:
    case 'accs':
    case 'auto': REPLY(UInt32, 0);
    case kAudioObjectPropertyElementName: REPLY_STR("");
    case kAudioDevicePropertyConfigurationApplication: REPLY_STR("com.apple.Preferences");
    case kAudioDevicePropertyTransportType: REPLY(UInt32, kAudioDeviceTransportTypeBuiltIn);
    case kAudioDevicePropertyRelatedDevices: REPLY(AudioObjectID, dev->id);
    case kAudioDevicePropertyClockDomain: REPLY(UInt32, 1u);
    case kAudioDevicePropertyDeviceIsAlive: REPLY(UInt32, 1);
    case kAudioDevicePropertyDeviceIsRunning: REPLY(UInt32, atomic_load(&dev->running) != 0);
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        REPLY(UInt32, input ? (dev->id == kCodec ? 1u : 0u) : (dev->id == kSpeaker ? 1u : 0u));
    case kAppleEmbeddedAudioDevicePropertyInputEnableDevice:
        if (isCodecInputEnable(dev->id, a)) REPLY(UInt32, atomic_load(&gCodecInputEnable));
        break;
    case kAppleEmbeddedAudioDevicePropertyMicCapabilities: {
        if (dev->id != kCodec || a->mScope != kAudioObjectPropertyScopeGlobal) break;
        CFDictionaryRef dict = codecMicCapabilitiesDict();
        if (!dict) return kAudioHardwareUnknownPropertyError;
        REPLY(CFDictionaryRef, dict);
    }
    case kAudioDevicePropertyVoiceProcessingSupported:
        if (dev->id == kSpeaker || dev->id == kReceiver || dev->id == kCodec) REPLY(UInt32, 1);
        break;
    case kAudioDevicePropertyLatency:
        if (!scopedChannels(dev, a->mScope)) REPLY(UInt32, 0);
        if (dev->id == kCodec) REPLY(UInt32, 960u);
        if (dev->id == kHawking || dev->id == kActuator) REPLY(UInt32, 480u);
        REPLY(UInt32, input ? 0u : 1440u);
    case kAudioDevicePropertySafetyOffset:
        if (!scopedChannels(dev, a->mScope)) REPLY(UInt32, 0);
        if (!input && (dev->id == kSpeaker || dev->id == kReceiver)) REPLY(UInt32, 1920u);
        REPLY(UInt32, dev->id == kHawking || dev->id == kActuator ? 240u : 480u);
    case kAudioDevicePropertyNominalSampleRate: REPLY(Float64, kRate);
    case kAudioDevicePropertyAvailableNominalSampleRates: REPLY(AudioValueRange, ((AudioValueRange){kRate, kRate}));
    case kAudioDevicePropertyIsHidden: REPLY(UInt32, 0);
    case kAudioDevicePropertyZeroTimeStampPeriod: REPLY(UInt32, kZeroPeriod);
    case kAudioDevicePropertyClockIsStable: REPLY(UInt32, 1);
    case kAudioDevicePropertyClockAlgorithm: REPLY(UInt32, kAudioDeviceClockAlgorithmRaw);
    case kAudioDevicePropertyDataSource:
        if (hasDeviceSource(dev, a->mScope))
            return replySourceSelection(dev, inDataSize, outDataSize, outData);
        break;
    case kAudioDevicePropertyDataSources:
    case kVirtualAudioDevicePropertyDataSources:
        if (hasDeviceSource(dev, a->mScope)) {
            UInt32 bytes;
            const UInt32 *items = sourceItems(dev, &bytes);
            return replyIDs(items, bytes, inDataSize, outDataSize, outData);
        }
        break;
    case kAudioDevicePropertyPreferredChannelsForStereo: {
        const UInt32 channels = scopedChannels(dev, a->mScope);
        if (!channels) break;
        if (inDataSize < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        ((UInt32 *)outData)[0] = 1;
        ((UInt32 *)outData)[1] = channels == 1 ? 1 : 2;
        *outDataSize = 2 * sizeof(UInt32);
        return 0;
    }
    case kAudioDevicePropertyPreferredChannelLayout: {
        const UInt32 channels = scopedChannels(dev, a->mScope);
        if (!channels) break;
        const UInt32 bytes = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                      channels * sizeof(AudioChannelDescription));
        if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
        AudioChannelLayout *layout = outData;
        memset(layout, 0, bytes);
        layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
        layout->mNumberChannelDescriptions = channels;
        if (channels == kCodecChannels) {
            for (UInt32 i = 0; i < channels; ++i)
                layout->mChannelDescriptions[i].mChannelLabel = kAudioChannelLabel_Discrete_0 + i;
        } else {
            layout->mChannelDescriptions[0].mChannelLabel =
                channels == 1 ? kAudioChannelLabel_Mono : kAudioChannelLabel_Left;
            if (channels == 2) layout->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
        }
        *outDataSize = bytes;
        return 0;
    }
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyStreams:
    case kAudioObjectPropertyControlList: {
        AudioObjectID list[4];
        UInt32 n = 0;
        if (s != kAudioObjectPropertyControlList) {
            if (!input && dev->output) list[n++] = dev->output;
            if (!output && dev->input) list[n++] = dev->input;
        }
        if (s != kAudioDevicePropertyStreams) {
            if (!input && dev->volume) list[n++] = dev->volume;
            if (hasDeviceSource(dev, a->mScope)) list[n++] = dev->source;
        }
        return replyIDs(list, n * sizeof(*list), inDataSize, outDataSize, outData);
    }
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus streamProperty(const HALDevice *dev, AudioObjectID o, AudioObjectPropertySelector s,
                               UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
    const bool input = o == dev->input;
    const UInt32 channels = input ? dev->inChannels : dev->outChannels;
    switch (s) {
    case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioStreamClassID);
    case kAudioObjectPropertyOwner: REPLY(AudioObjectID, dev->id);
    case kAudioObjectPropertyName:
        if (input) REPLY_STR("Microphone");
        REPLY(CFStringRef, dev->name);
    case kAudioObjectPropertyOwnedObjects:
    case 'taps':
        *outDataSize = 0;
        return 0;
    case kAudioStreamPropertyIsActive: REPLY(UInt32, !atomic_load(&gStreamInactive[o]));
    case kAudioStreamPropertyDirection: REPLY(UInt32, input);
    case kAudioStreamPropertyTerminalType:
        REPLY(UInt32, input ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
    case kAudioStreamPropertyStartingChannel: REPLY(UInt32, 1);
    case kAudioStreamPropertyLatency:
        if (o == kCodecIn) REPLY(UInt32, 480u);
        REPLY(UInt32, o == kSpeakerOut || o == kReceiverOut ? 1920u : 0u);
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat: REPLY(AudioStreamBasicDescription, makeFormat(channels));
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats:
        REPLY(AudioStreamRangedDescription, ((AudioStreamRangedDescription){makeFormat(channels), {kRate, kRate}}));
    default: return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus volumeProperty(AudioObjectID o, AudioObjectID owner, AudioObjectPropertySelector s,
                               UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
    const HALVolume *vol = volumeForControl(o);
    switch (s) {
    case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioLevelControlClassID);
    case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioVolumeControlClassID);
    case kAudioObjectPropertyOwner: REPLY(AudioObjectID, owner);
    case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
    case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
    case kAudioControlPropertyElement:
        REPLY(AudioObjectPropertyElement, o == kReceiverVol ? RECEIVER_VOLUME_ELEMENT : kAudioObjectPropertyElementMain);
    case kAudioLevelControlPropertyScalarValue: REPLY(Float32, atomic_load(&vol->scalar));
    case kAudioLevelControlPropertyDecibelValue: REPLY(Float32, toDb(vol, atomic_load(&vol->scalar)));
    case kAudioLevelControlPropertyDecibelRange: REPLY(AudioValueRange, ((AudioValueRange){vol->minDb, 0.0}));
    case kAudioLevelControlPropertyConvertScalarToDecibels:
        if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        REPLY(Float32, toDb(vol, *(Float32 *)outData));
    case kAudioLevelControlPropertyConvertDecibelsToScalar:
        if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        REPLY(Float32, toScalar(vol, *(Float32 *)outData));
    default: return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus sourceProperty(const HALDevice *dev, AudioObjectPropertySelector s, UInt32 qs, const void *q,
                               UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
    switch (s) {
    case kAudioObjectPropertyBaseClass: REPLY(AudioClassID, kAudioSelectorControlClassID);
    case kAudioObjectPropertyClass: REPLY(AudioClassID, kAudioDataSourceControlClassID);
    case kAudioObjectPropertyOwner: REPLY(AudioObjectID, dev->id);
    case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; return 0;
    case kAudioControlPropertyScope: REPLY(AudioObjectPropertyScope, sourceScope(dev));
    case kAudioControlPropertyElement: REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
    case kAudioSelectorControlPropertyCurrentItem:
        return replySourceSelection(dev, inDataSize, outDataSize, outData);
    case kAudioSelectorControlPropertyAvailableItems: {
        UInt32 bytes;
        const UInt32 *items = sourceItems(dev, &bytes);
        return replyIDs(items, bytes, inDataSize, outDataSize, outData);
    }
    case kAudioSelectorControlPropertyItemName: {
        const UInt32 item = q && qs == sizeof(UInt32) ? *(const UInt32 *)q : 0;
        switch (item) {
        case 'imic': REPLY_STR("Bottom");
        case 'smic':
        case 'bmic': REPLY_STR("Back");
        case 'fmic': REPLY_STR("Front");
        case 'lmic': REPLY_STR("Left");
        case 'tmic': REPLY_STR("Top");
        case 'umic': REPLY_STR("Upper");
        case 'ster': REPLY_STR("Stereo");
        case 'imi1': REPLY_STR("Mic 1");
        case 'imi2': REPLY_STR("Mic 2");
        case 'imi3': REPLY_STR("Mic 3");
        case 'imi4': REPLY_STR("Mic 4");
        case 'spkr': REPLY_STR("Speaker");
        case 'earp': REPLY_STR("Receiver");
        default: REPLY_STR("");
        }
    }
    default: return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus propertyData(AudioObjectID o, const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                             UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
    const HALDevice *dev = deviceForObject(o);
    if (!dev && o != kPlugIn) return kAudioHardwareBadObjectError;
    const AudioObjectPropertySelector s = a->mSelector;
    if (s == kAudioObjectPropertyCustomPropertyInfoList) {
        if (o == kCodec) {
            static const XuanyuanCustomPropertyInfo kCodecCustomProps[] = {
                {kAppleEmbeddedAudioDevicePropertyMicCapabilities,
                 kAudioServerPlugInCustomPropertyDataTypeCFPropertyList,
                 kAudioServerPlugInCustomPropertyDataTypeNone},
            };
            const UInt32 count = inDataSize / sizeof(kCodecCustomProps[0]);
            const UInt32 n = count < 1u ? count : 1u;
            *outDataSize = n * (UInt32)sizeof(kCodecCustomProps[0]);
            if (n) memcpy(outData, kCodecCustomProps, *outDataSize);
            return 0;
        }
        *outDataSize = 0;
        return 0;
    }
    if (o == kPlugIn) return plugInProperty(a, qs, q, inDataSize, outDataSize, outData);
    if (o == dev->id) return deviceProperty(dev, a, inDataSize, outDataSize, outData);
    if (o == dev->volume) return volumeProperty(o, dev->id, s, inDataSize, outDataSize, outData);
    if (o == dev->source) return sourceProperty(dev, s, qs, q, inDataSize, outDataSize, outData);
    return streamProperty(dev, o, s, inDataSize, outDataSize, outData);
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 inDataSize, UInt32 *outDataSize, void *outData)
{
    (void)d; (void)pid;
    XuanyuanAudioProbe *p = probePtr();
    if (p) {
        p->get_calls += 1;
        if (o < 32) __atomic_fetch_or(&p->obj_mask, 1u << o, __ATOMIC_RELAXED);
        if (a->mSelector == 'siso') p->siso_sz = inDataSize;
        else if (a->mSelector == 'exsm') p->exsm_sz = inDataSize;
        else if (a->mSelector == 'drte') p->drte_sz = inDataSize;
    }
    const OSStatus r = propertyData(o, a, qs, q, inDataSize, outDataSize, outData);
    // The caller owns the returned dictionary reference.
    if (r == 0 && o == kCodec && a->mSelector == kAppleEmbeddedAudioDevicePropertyMicCapabilities &&
        *outDataSize == sizeof(CFDictionaryRef)) {
        CFDictionaryRef dict = *(CFDictionaryRef *)outData;
        if (dict) CFRetain(dict);
    }
    traceProp(o, a, 0, r);
    noteErr(a->mSelector, r);
    if (r == kAudioHardwareUnknownPropertyError) recordUnknown(o, a);
    publishVaTelemetry(p);
    return r;
}

static void resetInputReader(void)
{
    gInPrimed = false;
    gInReadPos = 0;
    gInSeq = 0;
}

static UInt64 outputFrameAtHost(const XuanyuanAudioControl *control, UInt64 host)
{
    const UInt64 anchor = control->out_anchor_host;
    return host > anchor ? (UInt64)((Float64)(host - anchor) / gHostTicksPerFrame) : 0;
}

static void recordDeviceStart(XuanyuanAudioProbe *p, AudioObjectID o)
{
    if (o == kHawking || o == kActuator) {
        volatile UInt32 *packed = p ? &p->hal_dev_tran[3] : &gPendingVirtualStarts;
        if (o == kActuator) {
            __atomic_fetch_add(packed, 1u << 16, __ATOMIC_RELAXED);
        } else {
            UInt32 current = __atomic_load_n(packed, __ATOMIC_RELAXED);
            UInt32 next;
            do {
                next = (current & 0xffff0000u) | ((current + 1u) & 0xffffu);
            } while (!__atomic_compare_exchange_n(packed, &current, next, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
        }
    } else if (p) {
        const unsigned slot = o == kSpeaker ? 0 : o == kCodec ? 1 : 2;
        __atomic_fetch_add(&p->hal_dev_tran[slot], 1u, __ATOMIC_RELAXED);
    }
}

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client)
{
    (void)d; (void)client;
    HALDevice *dev = deviceByID(o);
    if (!dev) return kAudioHardwareBadObjectError;
    const bool hardwareOut = o == kSpeaker || o == kReceiver;
    pthread_mutex_lock(&gLock);
    OSStatus r = 0;
    if ((hardwareOut || o == kCodec) && connectService()) r = kAudioHardwareNotRunningError;
    if (o == kActuator) {
        const bool connected = connectService() == 0;
        if (gHapticUsers++ == 0 && connected && gHaptic &&
            callService(XuanyuanAudioStartHaptic) == KERN_SUCCESS)
            atomic_store(&gHapticIoRunning, true);
    }
    XuanyuanAudioProbe *p = probePtr();
    if (p) {
        if (p->start_calls == 0) {
            for (UInt32 i = 0; i < 4; ++i) __atomic_store_n(&p->hal_devs[i], 0u, __ATOMIC_RELAXED);
        }
        p->start_calls += 1;
    }
    if (!r && hardwareOut) {
        UInt32 *users = o == kSpeaker ? &gSpeakerUsers : &gReceiverUsers;
        ++*users;
        kern_return_t kr = syncOutputRouteLocked();
        if (kr == KERN_SUCCESS && atomic_load(&gOutUsers) == 0) {
            setHostClock();
            kr = callService(XuanyuanAudioStartOutput);
        }
        if (kr == KERN_SUCCESS) {
            atomic_fetch_add(&gOutUsers, 1);
        } else {
            --*users;
            (void)syncOutputRouteLocked();
            r = kAudioHardwareNotRunningError;
        }
    }
    if (!r && o == kCodec) {
        if (gMicUsers == 0) {
            resetInputReader();
            const kern_return_t kr = callService(XuanyuanAudioStartInput);
            XuanyuanAudioMicDiag *diag = micDiagPtr();
            if (diag) diag->hal_in_start_calls += 1;
            if (kr == KERN_SUCCESS) atomic_store(&gCodecIoRunning, true);
            else r = kAudioHardwareNotRunningError;
        }
        if (!r) ++gMicUsers;
    }
    if (!r) {
        if (atomic_load(&dev->running) == 0) {
            UInt64 origin = mach_absolute_time();
            if (hardwareOut) {
                XuanyuanAudioControl *control = gControl;
                const UInt64 frame = outputFrameAtHost(control, origin);
                // Place each output clock's sample zero on the kernel's shared frame timeline.
                atomic_store(&dev->outputOriginFrame, frame);
                origin = control->out_anchor_host + (UInt64)((Float64)frame * gHostTicksPerFrame);
            }
            atomic_store(&dev->zeroOrigin, origin);
            atomic_fetch_add(&dev->zeroSeed, 1);
        }
        atomic_fetch_add(&dev->running, 1);
        recordDeviceStart(p, o);
    }
    pthread_mutex_unlock(&gLock);
    return r;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client)
{
    (void)d; (void)client;
    HALDevice *dev = deviceByID(o);
    if (!dev) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (atomic_load(&dev->running)) {
        atomic_fetch_sub(&dev->running, 1);
        if (o == kSpeaker || o == kReceiver) {
            UInt32 *users = o == kSpeaker ? &gSpeakerUsers : &gReceiverUsers;
            --*users;
            if (atomic_fetch_sub(&gOutUsers, 1) == 1) {
                callService(XuanyuanAudioStopOutput);
                gLastRequestedRoute = -1;
                while (atomic_exchange(&gRefReaderActive, true)) usleep(1000);
                memset(gRefReaders, 0, sizeof(gRefReaders));
                atomic_store(&gRefReaderActive, false);
            } else {
                (void)syncOutputRouteLocked();
            }
        }
        if (o == kActuator && gHapticUsers && --gHapticUsers == 0 &&
            atomic_exchange(&gHapticIoRunning, false)) {
            while (atomic_load(&gHapticWriterActive)) usleep(1000);
            callService(XuanyuanAudioStopHaptic);
        }
        if (o == kCodec && gMicUsers && --gMicUsers == 0) {
            atomic_store(&gCodecIoRunning, false);
            callService(XuanyuanAudioStopInput);
            // Drain an in-flight read before resetting the cursor on the control thread.
            while (atomic_load(&gCodecReaderActive)) usleep(1000);
            resetInputReader();
            XuanyuanAudioMicDiag *diag = micDiagPtr();
            if (diag) diag->hal_in_stop_calls += 1;
        }
    }
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                 Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed)
{
    (void)d; (void)client;
    const HALDevice *dev = deviceByID(o);
    if (!dev) return kAudioHardwareBadObjectError;
    XuanyuanAudioProbe *p = probePtr();
    if (p) __atomic_add_fetch(&p->hal_devs[0], 1u, __ATOMIC_RELAXED);
    const UInt64 now = mach_absolute_time();
    const UInt64 origin = atomic_load(&dev->zeroOrigin);
    const Float64 period = gHostTicksPerFrame * kZeroPeriod;
    const UInt64 elapsed = now > origin ? now - origin : 0;
    const UInt64 wraps = (UInt64)((Float64)elapsed / period);
    const UInt64 offset = (UInt64)((Float64)wraps * period);
    *sampleTime = (Float64)(wraps * kZeroPeriod);
    *hostTime = origin + (offset < elapsed ? offset : elapsed);
    *seed = atomic_load(&dev->zeroSeed);
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                  UInt32 op, Boolean *will, Boolean *inPlace)
{
    (void)d; (void)client;
    const HALDevice *dev = deviceByID(o);
    if (!dev) return kAudioHardwareBadObjectError;
    XuanyuanAudioProbe *p = probePtr();
    if (p) __atomic_add_fetch(&p->hal_devs[1], 1u, __ATOMIC_RELAXED);
    *will = (op == kAudioServerPlugInIOOperationWriteMix && dev->output) ||
            (op == kAudioServerPlugInIOOperationReadInput && dev->input);
    *inPlace = true;
    return 0;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                 UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info)
{
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    XuanyuanAudioProbe *p = probePtr();
    if (p) __atomic_add_fetch(&p->hal_devs[2], 1u, __ATOMIC_RELAXED);
    return 0;
}

static void noteThread(XuanyuanAudioDiag *diag)
{
    const thread_act_t self = mach_thread_self();
    thread_extended_info_data_t info;
    mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
    if (thread_info(self, THREAD_EXTENDED_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS) {
        diag->io_pri = info.pth_curpri;
        diag->io_base = info.pth_priority;
        diag->io_policy = info.pth_policy;
        if (!diag->io_pri_min || info.pth_curpri < diag->io_pri_min) diag->io_pri_min = info.pth_curpri;
    }
    thread_time_constraint_policy_data_t tc;
    count = THREAD_TIME_CONSTRAINT_POLICY_COUNT;
    boolean_t def = false;
    if (thread_policy_get(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&tc, &count, &def) == KERN_SUCCESS) {
        diag->io_tc = def ? 0 : 1;
        diag->io_period = tc.period;
        diag->io_computation = tc.computation;
        diag->io_constraint = tc.constraint;
    } else {
        diag->io_tc = -1;
    }
    mach_port_deallocate(mach_task_self(), self);
}

static void readInput(int16_t *dst, UInt32 frames)
{
    XuanyuanAudioMicDiag *diag = micDiagPtr();
    const uint32_t seq = gControl ? __atomic_load_n(&gControl->in_seq, __ATOMIC_ACQUIRE) : 1u;
    const uint64_t avail = gControl ? __atomic_load_n(&gControl->in_written, __ATOMIC_ACQUIRE) : 0;
    if (!gIn || !avail || (seq & 1u)) {
        memset(dst, 0, (size_t)frames * kCodecChannels * sizeof(*dst));
        if (diag) {
            diag->hal_in_underruns += 1;
            diag->hal_in_reads += 1;
            diag->hal_in_frames += frames;
            diag->hal_in_last_peak = 0;
        }
        return;
    }

    const uint32_t ring = XUANYUAN_AUDIO_RING_FRAMES;
    const UInt32 want = frames < ring ? frames : ring;
    const uint64_t cushion = kInCushion + want;
    const uint64_t target = avail > cushion ? avail - cushion : 0;
    if (!gInPrimed || seq != gInSeq) {
        gInSeq = seq;
        gInReadPos = target;
        gInPrimed = true;
    }
    if (avail > gInReadPos && avail - gInReadPos > ring - want) {
        gInReadPos = target;
        if (diag) diag->hal_in_overruns += 1;
    }

    const uint64_t start = gInReadPos;
    const uint64_t ready = avail > start ? avail - start : 0;
    UInt32 take = ready < want ? (UInt32)ready : want;
    uint32_t peak = 0, nonzero = 0;
    for (UInt32 i = 0; i < take; ++i) {
        const int32_t sample = __atomic_load_n(&gIn[(start + i) % ring], __ATOMIC_RELAXED);
        const uint32_t magnitude = sample < 0 ? (uint32_t)-sample : (uint32_t)sample;
        int16_t *frame = dst + (size_t)i * kCodecChannels;
        for (UInt32 channel = 0; channel < kCodecChannels; ++channel) frame[channel] = (int16_t)sample;
        if (magnitude > peak) peak = magnitude;
        nonzero += sample != 0;
    }
    const uint64_t latest = __atomic_load_n(&gControl->in_written, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&gControl->in_seq, __ATOMIC_ACQUIRE) != seq ||
        (latest > start && latest - start > ring)) {
        gInPrimed = false;
        take = peak = nonzero = 0;
        if (diag && latest > start && latest - start > ring) diag->hal_in_overruns += 1;
    }
    if (take < frames) {
        memset(dst + (size_t)take * kCodecChannels, 0, (size_t)(frames - take) * kCodecChannels * sizeof(*dst));
        if (diag) diag->hal_in_underruns += 1;
    }
    gInReadPos += take;
    if (diag) {
        diag->hal_in_reads += 1;
        diag->hal_in_frames += frames;
        diag->hal_in_last_peak = peak;
        if (peak > diag->hal_in_peak) diag->hal_in_peak = peak;
        diag->hal_in_nonzero += nonzero;
    }
}

// readRefInput is serialized by gRefReaderActive for both reference streams.
static bool btAudioActiveCached(void)
{
    static uint64_t refreshAt;
    static bool active;
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (now < refreshAt) return active;
    refreshAt = now + 250000000ULL;

    char line[320] = {0};
    size_t size = sizeof(line);
    active = false;
    if (sysctlbyname("kern.xuanyuan_bt_audio_link", line, &size, NULL, 0) != 0 ||
        size == 0 || size > sizeof(line) || line[size - 1] != '\0') return active;
    const char *sco = strstr(line, " sco=");
    const char *a2dp = strstr(line, " a2dp=");
    active = (sco && sco[5] >= '1' && sco[5] <= '9') || (a2dp && a2dp[6] == '1');
    return active;
}

static void readRefInput(int16_t *dst, UInt32 frames, AudioObjectID stream)
{
    XuanyuanAudioControl *control = gControl;
    const uint32_t seq = control ? __atomic_load_n(&control->ref_seq, __ATOMIC_ACQUIRE) : 1u;
    const uint64_t avail = control ? __atomic_load_n(&control->ref_written, __ATOMIC_ACQUIRE) : 0;
    const uint32_t ring = XUANYUAN_AUDIO_REF_RING_FRAMES;
    const uint32_t channels = XUANYUAN_AUDIO_OUT_CHANNELS;
    // Reserve one period so an unpublished producer write cannot overwrite these samples.
    const UInt32 safeHistory = ring - XUANYUAN_AUDIO_PERIOD_FRAMES;
    const UInt32 want = frames < safeHistory ? frames : safeHistory;
    UInt32 take = 0;
    uint32_t peak = 0;
    uint64_t nonzero = 0;
    __typeof__(gRefReaders[0]) *reader = &gRefReaders[stream == kReceiverIn];
    const bool localOutput = atomic_load(&gOutUsers) != 0;
    const bool btActive = localOutput && btAudioActiveCached();
    if (btActive) reader->primed = false;
    if (control && gRef && gRefSize && localOutput && !btActive && !(seq & 1u) && avail) {
        const uint64_t target = avail > want ? avail - want : 0;
        if (!reader->primed || reader->seq != seq ||
            (avail > reader->readPos && avail - reader->readPos > safeHistory)) {
            reader->readPos = target;
            reader->seq = seq;
            reader->primed = true;
        }
        const uint64_t start = reader->readPos;
        const uint64_t ready = avail > start ? avail - start : 0;
        take = ready < want ? (UInt32)ready : want;
        for (UInt32 i = 0; i < take; ++i) {
            const size_t offset = ((start + i) % ring) * channels;
            for (uint32_t ch = 0; ch < channels; ++ch) {
                const int32_t sample = __atomic_load_n(&gRef[offset + ch], __ATOMIC_RELAXED);
                const uint32_t magnitude = sample < 0 ? (uint32_t)-sample : (uint32_t)sample;
                dst[(size_t)i * channels + ch] = (int16_t)sample;
                if (magnitude > peak) peak = magnitude;
                nonzero += sample != 0;
            }
        }
        __atomic_thread_fence(__ATOMIC_ACQ_REL);
        const uint64_t latest = __atomic_load_n(&control->ref_written, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&control->ref_seq, __ATOMIC_ACQUIRE) != seq ||
            (latest > start && latest - start > safeHistory) || !atomic_load(&gOutUsers)) {
            reader->primed = false;
            take = peak = 0;
            nonzero = 0;
        }
        reader->readPos += take;
    }
    if (take < frames)
        memset(dst + (size_t)take * channels, 0, (size_t)(frames - take) * channels * sizeof(*dst));
    XuanyuanAudioMicDiag *diag = micDiagPtr();
    if (diag) {
        __atomic_add_fetch(&diag->hal_ref_reads, 1u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&diag->hal_ref_frames, frames, __ATOMIC_RELAXED);
        __atomic_store_n(&diag->hal_ref_last_peak, peak, __ATOMIC_RELAXED);
        if (peak > __atomic_load_n(&diag->hal_ref_peak, __ATOMIC_RELAXED))
            __atomic_store_n(&diag->hal_ref_peak, peak, __ATOMIC_RELAXED);
        __atomic_add_fetch(&diag->hal_ref_nonzero, nonzero, __ATOMIC_RELAXED);
    }
}

static void mixSample(int16_t *slot, int32_t sample)
{
    int16_t previous = __atomic_load_n(slot, __ATOMIC_RELAXED);
    do {
        const int32_t sum = (int32_t)previous + sample;
        const int16_t mixed = (int16_t)(sum > INT16_MAX ? INT16_MAX : sum < INT16_MIN ? INT16_MIN : sum);
        if (__atomic_compare_exchange_n(slot, &previous, mixed, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    } while (true);
}

static void noteOutputCycle(XuanyuanAudioDiag *diag, UInt32 writes, UInt32 frames, UInt32 peak,
                            UInt64 host, UInt64 first, UInt64 written, int32_t ahead, int32_t skew)
{
    // Only the detailed timing statistics are best-effort when both outputs report at once.
    static atomic_flag reporting = ATOMIC_FLAG_INIT;
    if (atomic_flag_test_and_set_explicit(&reporting, memory_order_acquire)) return;
    if (!diag->last_host || skew < diag->skew_min) diag->skew_min = skew;
    if (!diag->last_host || skew > diag->skew_max) diag->skew_max = skew;
    if (!diag->last_host || ahead < diag->ahead_min) diag->ahead_min = ahead;
    if (!diag->last_host || ahead > diag->ahead_max) diag->ahead_max = ahead;
    diag->io_frames = frames;
    if ((writes - 1) % 256 == 0) noteThread(diag);
    if (peak > 0) {
        if (!diag->behind_min) diag->behind_min = (int32_t)writes;
        diag->behind_max += 1;
    }
    if (diag->last_host && host >= diag->last_host) {
        const Float64 ms = (Float64)(host - diag->last_host) / gHostTicksPerFrame / (kRate / 1000.0);
        diag->interval[ms < 15 ? 0 : ms < 25 ? 1 : ms < 40 ? 2 : ms < 80 ? 3 : ms < 160 ? 4 : 5] += 1;
        if (ms < 160 && first > diag->last_end) {
            diag->gaps += 1;
            diag->gap_frames += (UInt32)(first - diag->last_end);
        }
    }
    diag->last_host = host;
    diag->last_end = first + frames;
    diag->frames_total += frames;
    if (first < written) {
        diag->overlaps += 1;
        if (written - first > diag->overlap_max) diag->overlap_max = (UInt32)(written - first);
    }
    atomic_flag_clear_explicit(&reporting, memory_order_release);
}

static void writeMix(const HALDevice *dev, const int16_t *src, UInt32 frames, const AudioServerPlugInIOCycleInfo *info)
{
    XuanyuanAudioControl *control = gControl;
    if (!control || !atomic_load(&dev->running)) return;
    const UInt64 host = mach_absolute_time();
    const UInt64 origin = atomic_load(&dev->outputOriginFrame);
    const int64_t outputFrame = (int64_t)origin + (int64_t)info->mOutputTime.mSampleTime;
    if (outputFrame < 0) return;
    const UInt64 first = (UInt64)outputFrame;
    const int64_t now = (int64_t)outputFrameAtHost(control, host);
    const uint64_t readLead = __atomic_load_n(&control->out_frames, __ATOMIC_RELAXED) >= 960u ? 960u : 0u;
    const uint64_t safeFloor = (now > 0 ? (uint64_t)now : 0u) + readLead;
    const UInt64 end = first + frames;
    UInt32 skip = 0;
    if (first < safeFloor) skip = (end <= safeFloor) ? frames : (UInt32)(safeFloor - first);

    const UInt64 written = __atomic_load_n(&control->out_written, __ATOMIC_RELAXED);
    const Float32 gain = atomic_load_explicit(&volumeForControl(dev->volume)->gain, memory_order_relaxed);
    UInt32 peak = 0;
    // Include late input in the peak diagnostic without mixing it into the ring.
    for (size_t i = 0; i < (size_t)skip * kOutputChannels; ++i) {
        const int32_t sample = src[i];
        const UInt32 mag = (UInt32)(sample < 0 ? -sample : sample);
        if (mag > peak) peak = mag;
    }
    for (UInt32 i = skip; i < frames; ++i) {
        int16_t *dst = gOut + kOutputChannels * ((first + i) % XUANYUAN_AUDIO_RING_FRAMES);
        for (UInt32 channel = 0; channel < kOutputChannels; ++channel) {
            const int32_t sample = src[(size_t)i * kOutputChannels + channel];
            const UInt32 mag = (UInt32)(sample < 0 ? -sample : sample);
            if (mag > peak) peak = mag;
            const int32_t scaled = (int32_t)((Float32)sample * gain);
            if (scaled) mixSample(dst + channel, scaled);
        }
    }

    UInt64 head = written;
    while (head < end &&
           !__atomic_compare_exchange_n(&control->out_written, &head, end, true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    __atomic_store_n(&control->out_written_host, host, __ATOMIC_RELAXED);
    XuanyuanAudioDiag *diag = (XuanyuanAudioDiag *)((uint8_t *)control + XUANYUAN_AUDIO_DIAG_OFFSET);
    UInt32 priorPeak = __atomic_load_n(&diag->mix_peak, __ATOMIC_RELAXED);
    while (priorPeak < peak &&
           !__atomic_compare_exchange_n(&diag->mix_peak, &priorPeak, peak, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    const UInt32 writes = __atomic_add_fetch(&diag->writes, 1u, __ATOMIC_RELAXED);
    noteOutputCycle(diag, writes, frames, peak, host, first, written, (int32_t)(outputFrame - now),
                    (int32_t)((int64_t)origin + (int64_t)info->mCurrentTime.mSampleTime - now));
}

static void writeHaptic(const int16_t *samples, UInt32 frames)
{
    XuanyuanAudioControl *control = gControl;
    if (!control || !gHaptic || !gHapticSize || !samples || !frames ||
        !__atomic_load_n(&control->haptic_state, __ATOMIC_ACQUIRE)) return;

    const uint64_t pos = __atomic_load_n(&control->haptic_written, __ATOMIC_RELAXED);
    const UInt32 ringFrames = XUANYUAN_AUDIO_HAPTIC_RING_FRAMES;
    const UInt32 first = frames > ringFrames ? frames - ringFrames : 0;
    __atomic_fetch_add(&control->haptic_seq, 1u, __ATOMIC_ACQ_REL);
    for (UInt32 i = first; i < frames; ++i)
        __atomic_store_n(&gHaptic[(pos + i) % ringFrames], samples[i], __ATOMIC_RELAXED);
    __atomic_store_n(&control->haptic_written, pos + frames, __ATOMIC_RELEASE);
    __atomic_fetch_add(&control->haptic_seq, 1u, __ATOMIC_RELEASE);
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, AudioObjectID stream,
                              UInt32 client, UInt32 op, UInt32 frames,
                              const AudioServerPlugInIOCycleInfo *info, void *main, void *secondary)
{
    (void)d; (void)client; (void)secondary;
    const HALDevice *dev = deviceByID(o);
    if (!dev || !stream || (stream != dev->input && stream != dev->output)) return kAudioHardwareBadObjectError;
    XuanyuanAudioProbe *probe = probePtr();
    if (probe) __atomic_add_fetch(&probe->hal_devs[3], 1u, __ATOMIC_RELAXED);
    if (op == kAudioServerPlugInIOOperationReadInput && stream == dev->input) {
        bool idle = false;
        if (stream == kCodecIn && atomic_load(&gCodecIoRunning) &&
            atomic_compare_exchange_strong(&gCodecReaderActive, &idle, true)) {
            if (atomic_load(&gCodecIoRunning) && !atomic_load(&gStreamInactive[stream]))
                readInput(main, frames);
            else
                memset(main, 0, (size_t)frames * kCodecChannels * sizeof(int16_t));
            atomic_store(&gCodecReaderActive, false);
        } else if ((stream == kSpeakerIn || stream == kReceiverIn) &&
                   !atomic_load(&gStreamInactive[stream]) &&
                   atomic_compare_exchange_strong(&gRefReaderActive, &idle, true)) {
            readRefInput(main, frames, stream);
            atomic_store(&gRefReaderActive, false);
        } else {
            memset(main, 0, (size_t)frames * dev->inChannels * sizeof(int16_t));
        }
    }
    if (op == kAudioServerPlugInIOOperationWriteMix && stream == dev->output &&
        (stream == kSpeakerOut || stream == kReceiverOut) && !atomic_load(&gStreamInactive[stream]))
        writeMix(dev, main, frames, info);
    if (op == kAudioServerPlugInIOOperationWriteMix && stream == kActuatorOut &&
        !atomic_load(&gStreamInactive[stream]) && atomic_load(&gHapticIoRunning)) {
        bool idle = false;
        if (atomic_compare_exchange_strong(&gHapticWriterActive, &idle, true)) {
            if (atomic_load(&gHapticIoRunning)) writeHaptic(main, frames);
            atomic_store(&gHapticWriterActive, false);
        }
    }
    return 0;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                               UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info)
{
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    return 0;
}

static AudioServerPlugInDriverInterface gInterface = {
    NULL, QueryInterface, AddRef, Release, Initialize, CreateDevice, DestroyDevice, AddDeviceClient, RemoveDeviceClient,
    PerformDeviceConfigurationChange, AbortDeviceConfigurationChange, HasProperty, IsPropertySettable,
    GetPropertyDataSize, GetPropertyData, SetPropertyData, StartIO, StopIO, GetZeroTimeStamp,
    WillDoIOOperation, BeginIOOperation, DoIOOperation, EndIOOperation,
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out)
{
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    HRESULT r = E_NOINTERFACE;
    if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
        AddRef(self);
        *out = &gInterfacePtr;
        r = S_OK;
    }
    CFRelease(requested);
    return r;
}

__attribute__((visibility("default"))) void *XuanyuanAudio_Create(CFAllocatorRef allocator, CFUUIDRef type)
{
    (void)allocator;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    if (!gHostTicksPerFrame) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        gHostTicksPerFrame = 1e9 / kRate * tb.denom / tb.numer;
    }
    return &gInterfacePtr;
}
