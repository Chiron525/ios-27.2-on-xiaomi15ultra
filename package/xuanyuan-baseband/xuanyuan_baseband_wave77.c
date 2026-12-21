/* Process-private 24B119 radio capabilities and CommCenter IMS policy. */
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <mach-o/loader.h>
#include <mach/vm_prot.h>
#include <string.h>

struct xy_abm_result {
    int32_t code;
    uint32_t pad;
    _Alignas(8) uint8_t sso[24];
};
_Static_assert(sizeof(struct xy_abm_result) == 32, "TelephonyXPC::Result size");

static bool g_is_commcenter;

bool xy_bb_is_commcenter(void)
{
    return __atomic_load_n(&g_is_commcenter, __ATOMIC_ACQUIRE);
}

static bool xy_bb_std_string_view(const void *std_string, const char **out_data, size_t *out_len)
{
    if (!std_string || !out_data || !out_len) return false;
    const uint8_t *bytes = std_string;
    // Standard Apple arm64e libc++ alternate layout: long flag in bytes[23] & 0x80.
    size_t length = bytes[23];
    const char *data = (const char *)bytes;
    if (length & 0x80) {
        memcpy(&data, bytes, sizeof(data));
        memcpy(&length, bytes + sizeof(data), sizeof(length));
        if (data && length <= 256) {
            *out_data = data;
            *out_len = length;
            return true;
        }
        return false;
    }
    if (length <= 22 && bytes[length] == '\0') {
        *out_data = data;
        *out_len = length;
        return true;
    }
    // Fallback check for default LSB SSO layout (short length in bytes[0] >> 1, data at bytes + 1).
    if ((bytes[0] & 1u) == 0) {
        size_t lsb_len = bytes[0] >> 1;
        if (lsb_len <= 22 && bytes[1 + lsb_len] == '\0') {
            *out_data = (const char *)(bytes + 1);
            *out_len = lsb_len;
            return true;
        }
    }
    return false;
}

bool xy_bb_std_string_equals(const void *std_string, const char *literal, size_t literal_len)
{
    const char *data = NULL;
    size_t length = 0;
    if (!literal || !xy_bb_std_string_view(std_string, &data, &length)) return false;
    return data && length == literal_len && memcmp(data, literal, length) == 0;
}

#if !defined(BB_HOST_TEST) && !defined(BB_IMS_HOST_TEST)
#include <time.h>
#endif

static bool xy_bb_in_cold_boot_window(void)
{
#if defined(BB_HOST_TEST) || defined(BB_IMS_HOST_TEST)
    return true;
#else
    // Protect the first 90 s of cold boot from early Sahara/ABM reset races; after 90 s,
    // allow genuine runtime/airplane-mode reset requests to reach our repaired recovery path.
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < 90ULL * 1000000000ULL;
#endif
}

bool xy_bb_should_suppress_abm_command(const void *command_std_string)
{
    return xy_bb_is_commcenter() && xy_bb_in_cold_boot_window() &&
        xy_bb_std_string_equals(command_std_string, "CommandResetBaseband", 20);
}

#if !defined(BB_HOST_TEST) || defined(BB_IMS_HOST_TEST)
#ifdef BB_IMS_HOST_TEST
#include "xuanyuan_baseband_24B119_cf_host.h"
#else
#include <CoreFoundation/CoreFoundation.h>
#endif
#include <stdlib.h>

static _Thread_local unsigned g_cb_verify_depth;
static const char skywalk_domain[] = "ipTelephony";
static const char skywalk_feature[] = "PSVoiceOnApUseSkywalk";
static const char skywalk_entry[] = "ipTelephony/PSVoiceOnApUseSkywalk";

void xy_bb_verify_enter(void) { ++g_cb_verify_depth; }
void xy_bb_verify_leave(void) { --g_cb_verify_depth; }

bool xy_bb_append_disabled(const char *previous, char *out, size_t capacity)
{
    if (!previous) previous = "";
    size_t length = strlen(previous);
    for (const char *part = previous; *part;) {
        const char *end = strchr(part, ':');
        size_t size = end ? (size_t)(end - part) : strlen(part);
        if (size == sizeof(skywalk_entry) - 1 && memcmp(part, skywalk_entry, size) == 0) {
            if (capacity <= length) return false;
            memcpy(out, previous, length + 1);
            return true;
        }
        if (!end) break;
        part = end + 1;
    }
    const bool separator = length && previous[length - 1] != ':';
    if (length > capacity || capacity - length < sizeof(skywalk_entry) + separator) return false;
    memcpy(out, previous, length);
    if (separator) out[length++] = ':';
    memcpy(out + length, skywalk_entry, sizeof(skywalk_entry));
    return true;
}

static CFDictionaryRef xy_bb_dictionary(CFTypeRef value)
{
    return value && CFGetTypeID(value) == CFDictionaryGetTypeID() ? (CFDictionaryRef)value : NULL;
}

static CFDictionaryRef xy_bb_subdict(CFDictionaryRef parent, CFStringRef key)
{
    return parent ? xy_bb_dictionary(CFDictionaryGetValue(parent, key)) : NULL;
}

static CFMutableDictionaryRef xy_bb_clone(CFDictionaryRef source)
{
    if (source) return CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, source);
    return CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
                                     &kCFTypeDictionaryValueCallBacks);
}

/* Takes the parser/wrapper's +1 reference and returns a +1 reference. Copy each
 * affected branch so other owners and verification-time readers see stock data. */
CFTypeRef xy_bb_patch_ims_config_plist(CFTypeRef plist)
{
    if (!xy_bb_is_commcenter() || g_cb_verify_depth || !plist) return plist;
    CFDictionaryRef root = xy_bb_dictionary(plist);
    if (!root || (!CFDictionaryGetValue(root, CFSTR("IMSConfig")) &&
                  !CFDictionaryGetValue(root, CFSTR("Show4GSwitch")))) return plist;

    const struct {
        CFStringRef key;
        bool enabled;
    } switches[] = {
        {CFSTR("Show4GSwitch"), true},
        {CFSTR("Show4GSwitchWith5G"), true},
        {CFSTR("Show5GSwitch"), true},
        {CFSTR("Show5GStandaloneSwitch"), true},
        {CFSTR("ShowVoNRSwitch"), true},
        {CFSTR("ShowHighDataModeSwitch"), true},
        {CFSTR("Show5GWarningUnsupportedCarrier"), false},
        {CFSTR("ShowVoNRWarningUnsupportedCarrier"), false},
        {CFSTR("ShowVolteSwitch"), false},
        {CFSTR("Enable5GAutoAfterUpgrade"), true},
        {CFSTR("Enable5GAutoByDefault"), true},
        {CFSTR("Enable5GStandaloneByDefault"), true},
        {CFSTR("SupportsVoNR"), true},
    };
    const size_t switch_count = sizeof(switches) / sizeof(switches[0]);
    bool patch_switches = false;
    for (size_t i = 0; i < switch_count; ++i) {
        CFTypeRef desired = switches[i].enabled ? kCFBooleanTrue : kCFBooleanFalse;
        if (CFDictionaryGetValue(root, switches[i].key) != desired) {
            patch_switches = true;
            break;
        }
    }

    CFDictionaryRef ims = xy_bb_subdict(root, CFSTR("IMSConfig"));
    CFDictionaryRef media = xy_bb_subdict(ims, CFSTR("Media"));
    CFDictionaryRef voice = xy_bb_subdict(media, CFSTR("VoiceOnAP"));
    CFDictionaryRef internal = xy_bb_subdict(ims, CFSTR("Internal"));
    CFDictionaryRef sms = xy_bb_subdict(ims, CFSTR("SMS"));
    CFDictionaryRef ims_voice = xy_bb_subdict(ims, CFSTR("Voice"));
    CFDictionaryRef sms_domains = xy_bb_subdict(sms, CFSTR("SupportedDomains"));
    const bool ap_done = voice && internal &&
        CFDictionaryGetValue(voice, CFSTR("EnableAPOnlyMode")) == kCFBooleanTrue &&
        CFDictionaryGetValue(internal, CFSTR("UseAPMediaStack")) == kCFBooleanTrue &&
        CFDictionaryGetValue(internal, CFSTR("AllowRTPStackHandover")) == kCFBooleanFalse;
    const bool patch_ap = ims && !ap_done;
    const bool patch_sms_fallback = sms && CFDictionaryGetValue(sms, CFSTR("TransportFallback")) != kCFBooleanTrue;
    const bool patch_vonr = ims &&
        (!ims_voice || CFDictionaryGetValue(ims_voice, CFSTR("EnableVoNRByDefault")) != kCFBooleanTrue);
    const bool patch_sms_nr = sms &&
        (!sms_domains || CFDictionaryGetValue(sms_domains, CFSTR("NR")) != kCFBooleanTrue);
    const bool patch_sms = patch_sms_fallback || patch_sms_nr;
    const bool patch_ims = patch_ap || patch_vonr || patch_sms;
    if (!patch_switches && !patch_ims) return plist;

    CFMutableDictionaryRef root_copy = xy_bb_clone(root);
    CFMutableDictionaryRef ims_copy = patch_ims ? xy_bb_clone(ims) : NULL;
    CFMutableDictionaryRef media_copy = patch_ap ? xy_bb_clone(media) : NULL;
    CFMutableDictionaryRef voice_copy = patch_ap ? xy_bb_clone(voice) : NULL;
    CFMutableDictionaryRef internal_copy = patch_ap ? xy_bb_clone(internal) : NULL;
    CFMutableDictionaryRef sms_copy = patch_sms ? xy_bb_clone(sms) : NULL;
    CFMutableDictionaryRef ims_voice_copy = patch_vonr ? xy_bb_clone(ims_voice) : NULL;
    CFMutableDictionaryRef sms_domains_copy = patch_sms_nr ? xy_bb_clone(sms_domains) : NULL;
    if (root_copy && (!patch_ims || ims_copy) && (!patch_ap || (media_copy && voice_copy && internal_copy)) &&
        (!patch_sms || sms_copy) && (!patch_vonr || ims_voice_copy) && (!patch_sms_nr || sms_domains_copy)) {
        if (patch_switches) {
            for (size_t i = 0; i < switch_count; ++i)
                CFDictionarySetValue(root_copy, switches[i].key, switches[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
        }
        if (patch_ap) {
            CFDictionarySetValue(voice_copy, CFSTR("EnableAPOnlyMode"), kCFBooleanTrue);
            CFDictionarySetValue(media_copy, CFSTR("VoiceOnAP"), voice_copy);
            CFDictionarySetValue(ims_copy, CFSTR("Media"), media_copy);
            CFDictionarySetValue(internal_copy, CFSTR("UseAPMediaStack"), kCFBooleanTrue);
            CFDictionarySetValue(internal_copy, CFSTR("AllowRTPStackHandover"), kCFBooleanFalse);
            CFDictionarySetValue(ims_copy, CFSTR("Internal"), internal_copy);
        }
        if (patch_vonr) {
            CFDictionarySetValue(ims_voice_copy, CFSTR("EnableVoNRByDefault"), kCFBooleanTrue);
            CFDictionarySetValue(ims_copy, CFSTR("Voice"), ims_voice_copy);
        }
        if (patch_sms_fallback)
            CFDictionarySetValue(sms_copy, CFSTR("TransportFallback"), kCFBooleanTrue);
        if (patch_sms_nr) {
            CFDictionarySetValue(sms_domains_copy, CFSTR("NR"), kCFBooleanTrue);
            CFDictionarySetValue(sms_copy, CFSTR("SupportedDomains"), sms_domains_copy);
        }
        if (patch_sms) CFDictionarySetValue(ims_copy, CFSTR("SMS"), sms_copy);
        if (patch_ims) CFDictionarySetValue(root_copy, CFSTR("IMSConfig"), ims_copy);
        CFRelease(plist);
        plist = root_copy;
        root_copy = NULL;
    }
    CFMutableDictionaryRef temporaries[] = {
        root_copy, ims_copy, media_copy, voice_copy, internal_copy, sms_copy, ims_voice_copy, sms_domains_copy,
    };
    for (size_t i = 0; i < sizeof(temporaries) / sizeof(temporaries[0]); ++i)
        if (temporaries[i]) CFRelease(temporaries[i]);
    return plist;
}

bool xy_bb_should_use_ap_media(bool wifi, bool ap_only, bool cs, bool (*original)(bool, bool, bool))
{
    if (!xy_bb_is_commcenter()) return original ? original(wifi, ap_only, cs) : false;
    return !cs;
}

bool xy_bb_should_ignore_resets(bool (*original)(void))
{
    if (xy_bb_is_commcenter() && xy_bb_in_cold_boot_window()) return true;
    return original ? original() : false;
}

bool xy_bb_feature_enabled(const char *domain, const char *feature, bool (*original)(const char *, const char *))
{
    if (xy_bb_is_commcenter() && domain && feature && strcmp(domain, skywalk_domain) == 0 &&
        strcmp(feature, skywalk_feature) == 0) return false;
    return original(domain, feature);
}

#ifdef BB_IMS_HOST_TEST
void xy_bb_host_set_commcenter(bool active) { __atomic_store_n(&g_is_commcenter, active, __ATOMIC_RELEASE); }
#endif
#endif

enum {
    BB_BOOL_WORDS = 7,
    BB_FRAMED_WORDS = 13,
    BB_MAX_DATA_SPAN = 0x10000,
};

struct bb_cache {
    uint64_t guard;
    uint64_t value;
};

/* The instruction layout follows the NX789J cache decoder. 24B119 uses
 * PC-diversified pointer authentication in its framed getters. */
static bool
decode_adrp(uint64_t pc, uint32_t insn, uint64_t *page)
{
    if ((insn & 0x9f00001fu) != 0x90000008u) {
        return false;
    }
    uint32_t imm = ((insn >> 5) & 0x7ffffu) * 4u + ((insn >> 29) & 3u);
    uint64_t base = pc & ~UINT64_C(0xfff);
    if (imm & 0x100000u) {
        uint64_t distance = (UINT64_C(0x200000) - imm) * 4096;
        if (distance > base) {
            return false;
        }
        *page = base - distance;
    } else {
        uint64_t distance = (uint64_t)imm * 4096;
        if (distance > UINT64_MAX - base) {
            return false;
        }
        *page = base + distance;
    }
    return true;
}

bool
bb_decode_cache(uint64_t pc, const uint32_t *words, size_t count,
    bool framed, unsigned width, struct bb_cache *out)
{
    uint32_t load;
    switch (width) {
    case 1: load = 0x39400100u; break; /* ldrb w0, [x8, #offset] */
    case 4: load = 0xb9400100u; break; /* ldr  w0, [x8, #offset] */
    case 8: load = 0xf9400100u; break; /* ldr  x0, [x8, #offset] */
    default: return false;
    }
    if (!pc || (pc & 3u) || pc > UINT64_MAX - BB_FRAMED_WORDS * 4u ||
        !words || !out || count != (framed ? BB_FRAMED_WORDS : BB_BOOL_WORDS) ||
        (!framed && width != 1)) {
        return false;
    }
    if (framed && (words[0] != 0xdac1a7feu || /* pacibsppc */
        words[1] != 0xa9be4ff4u || words[2] != 0xa9017bfdu ||
        words[3] != 0x910043fdu || words[10] != 0xa9417bfdu ||
        words[11] != 0xa8c24ff4u || words[12] != 0x5520019fu)) { /* retabsppc to entry */
        return false;
    }
    if (!framed && words[6] != 0xd65f03c0u) { /* ret */
        return false;
    }

    size_t core = framed ? 4 : 0;
    const uint32_t *insn = words + core;
    uint64_t guard_page, value_page;
    if (!decode_adrp(pc + core * 4, insn[0], &guard_page) ||
        (insn[1] & 0xffc003ffu) != 0x91000108u || /* add x8, x8, #offset */
        insn[2] != 0x38bfc108u || /* ldaprb w8, [x8] */
        insn[3] != (framed ? 0x360000c8u : 0x36000088u) || /* tbz to slow path */
        !decode_adrp(pc + (core + 4) * 4, insn[4], &value_page) ||
        (insn[5] & 0xffc003ffu) != load) {
        return false;
    }
    uint32_t guard_off = (insn[1] >> 10) & 0xfffu;
    uint32_t value_off = ((insn[5] >> 10) & 0xfffu) * width;
    if (guard_off > UINT64_MAX - guard_page || value_off > UINT64_MAX - value_page) {
        return false;
    }
    uint64_t guard = guard_page + guard_off;
    uint64_t value = value_page + value_off;
    uint64_t span = guard > value ? guard - value : value - guard;
    if (!guard || !value || (value & (width - 1u)) ||
        (guard >= value && span < width) || span > BB_MAX_DATA_SPAN) {
        return false;
    }

    *out = (struct bb_cache){guard, value};
    return true;
}

#ifndef BB_HOST_TEST
#include <Block.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <os/log.h>
#include <ptrauth.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xpc/xpc.h>

static const char capabilities_path[] = "/usr/lib/libTelephonyCapabilities.dylib";
static const char util_path[] = "/usr/lib/libTelephonyUtilDynamic.dylib";

struct bb_policy {
    const char *symbol;
    bool framed;
    unsigned width;
    uint64_t desired;
};

static const struct bb_policy policies[] = {
    {"_ZN12capabilities3abs10shouldBootEv", false, 1, 0},
    {"_ZN12capabilities3abs26shouldPanicOnBasebandResetEv", false, 1, 0},
    {"_ZN12capabilities5radio25getPacketFilteringVersionEv", true, 4, 0},
    {"_ZN12capabilities2ct24supportedPDPContextCountEv", true, 8, 4},
    {"_ZN12capabilities2ct45supportsSimultaneousNRStandaloneInDualSIMModeEv", true, 1, 0},
    {"_ZN12capabilities2ct30supportsEmergencyQMIExtensionsEv", true, 1, 0},
    {"_ZN12capabilities2ct29getProvisioningProfileSupportEv", true, 4, 0},
    {"_ZN12capabilities2ct23supportedVinylSlotCountEv", true, 8, 0},
};

struct bb_getter {
    void *symbol;
    struct bb_cache cache;
};

static const struct mach_header_64 *
symbol_image(void *symbol, const char *expected, uintptr_t *pc)
{
    Dl_info info;
    *pc = (uintptr_t)ptrauth_strip(symbol, ptrauth_key_function_pointer);
    if (!symbol || !dladdr((const void *)*pc, &info) || !info.dli_fbase ||
        !info.dli_fname || strcmp(info.dli_fname, expected) != 0) {
        return NULL;
    }
    const struct mach_header_64 *header = info.dli_fbase;
    return header->magic == MH_MAGIC_64 ? header : NULL;
}
#endif

static bool
in_segment(const struct segment_command_64 *segment, uintptr_t bias,
    uint64_t address, size_t width, vm_prot_t protection)
{
    if (!segment || segment->initprot != protection || __builtin_add_overflow(segment->vmaddr, bias, &bias)) {
        return false;
    }
    return address >= bias && width <= segment->vmsize && address - bias <= segment->vmsize - width;
}

#ifndef BB_HOST_TEST
static
#endif
bool
bb_locate_cache(const struct mach_header_64 *header, uintptr_t pc, bool framed,
    unsigned width, struct bb_cache *out)
{
    const uint8_t *command = (const uint8_t *)(header + 1);
    size_t remaining = header->sizeofcmds;
    const struct segment_command_64 *text = NULL, *dirty = NULL;
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        if (remaining < sizeof(struct load_command)) {
            return false;
        }
        const struct load_command *load = (const struct load_command *)command;
        if (load->cmdsize < sizeof(*load) || load->cmdsize > remaining) {
            return false;
        }
        if (load->cmd == LC_SEGMENT_64 && load->cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *segment = (const struct segment_command_64 *)command;
            if (strncmp(segment->segname, "__TEXT", sizeof(segment->segname)) == 0) {
                text = segment;
            }
            if (strncmp(segment->segname, "__DATA_DIRTY", sizeof(segment->segname)) == 0) {
                dirty = segment;
            }
        }
        remaining -= load->cmdsize;
        command += load->cmdsize;
    }
    if (remaining || !text || (uintptr_t)header < text->vmaddr) {
        return false;
    }
    uintptr_t bias = (uintptr_t)header - text->vmaddr;
    uint32_t words[BB_FRAMED_WORDS];
    size_t count = framed ? BB_FRAMED_WORDS : BB_BOOL_WORDS;
    if (!in_segment(text, bias, pc, count * sizeof(words[0]), VM_PROT_READ | VM_PROT_EXECUTE)) {
        return false;
    }
    memcpy(words, (const void *)pc, count * sizeof(words[0]));
    struct bb_cache cache;
    if (!bb_decode_cache(pc, words, count, framed, width, &cache) ||
        !in_segment(dirty, bias, cache.guard, 1, VM_PROT_READ | VM_PROT_WRITE) ||
        !in_segment(dirty, bias, cache.value, width, VM_PROT_READ | VM_PROT_WRITE)) {
        return false;
    }
    *out = cache;
    return true;
}

#ifndef BB_HOST_TEST
static bool
locate_cache(void *handle, const struct bb_policy *policy, struct bb_getter *getter)
{
    void *symbol = dlsym(handle, policy->symbol);
    uintptr_t pc;
    const struct mach_header_64 *header = symbol_image(symbol, capabilities_path, &pc);
    struct bb_cache cache;
    if (!header || !bb_locate_cache(header, pc, policy->framed, policy->width, &cache)) {
        return false;
    }
    *getter = (struct bb_getter){symbol, cache};
    return true;
}

static uint64_t
read_getter(const struct bb_getter *getter, unsigned width)
{
    switch (width) {
    case 1: return ((uint8_t (*)(void))getter->symbol)();
    case 4: return ((uint32_t (*)(void))getter->symbol)();
    case 8: return ((uint64_t (*)(void))getter->symbol)();
    default: return UINT64_MAX;
    }
}

static bool
apply_policy(const struct bb_getter *getter, const struct bb_policy *policy)
{
    if (!getter->symbol) {
        return false;
    }
    (void)read_getter(getter, policy->width);
    const uint8_t *guard = (const void *)(uintptr_t)getter->cache.guard;
    if ((__atomic_load_n(guard, __ATOMIC_ACQUIRE) & 1u) == 0) {
        return false;
    }

    void *value = (void *)(uintptr_t)getter->cache.value;
    switch (policy->width) {
    case 1: __atomic_store_n((uint8_t *)value, (uint8_t)policy->desired, __ATOMIC_RELEASE); break;
    case 4: __atomic_store_n((uint32_t *)value, (uint32_t)policy->desired, __ATOMIC_RELEASE); break;
    case 8: __atomic_store_n((uint64_t *)value, policy->desired, __ATOMIC_RELEASE); break;
    }
    return read_getter(getter, policy->width) == policy->desired;
}

extern bool xy_bb_original_ap_media(bool, bool, bool)
    __asm__("__ZN2sd28IMSSubscriberConfigInterface21shouldUseAPMediaStackEbbb") __attribute__((weak_import));
extern bool xy_bb_original_feature(const char *, const char *) __asm__("__os_feature_enabled_impl");
extern bool xy_bb_original_ignore_resets(void)
    __asm__("__ZN12capabilities3abs18shouldIgnoreResetsEv") __attribute__((weak_import));

typedef void (^xy_abm_completion_t)(const struct xy_abm_result *, void *);

extern struct xy_abm_result xy_bb_original_abm_perform_sync(const void *, const void *, void *, void **)
    __asm__("__ZN3abm6client14PerformCommandENSt3__110shared_ptrINS0_7ManagerEEERKNS1_12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEPvPSD_")
    __attribute__((weak_import));
extern void xy_bb_original_abm_perform_async(const void *, const void *, xy_abm_completion_t, void *)
    __asm__("__ZN3abm6client14PerformCommandENSt3__110shared_ptrINS0_7ManagerEEERKNS1_12basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEU13block_pointerFvN12TelephonyXPC6ResultEPvESF_")
    __attribute__((weak_import));

static CFPropertyListRef xy_bb_plist_data(CFAllocatorRef allocator, CFDataRef data, CFOptionFlags options,
    CFPropertyListFormat *format, CFErrorRef *error)
{
    if (!xy_bb_is_commcenter()) return CFPropertyListCreateWithData(allocator, data, options, format, error);
    return xy_bb_patch_ims_config_plist(CFPropertyListCreateWithData(allocator, data, options, format, error));
}

static CFPropertyListRef xy_bb_plist_stream(CFAllocatorRef allocator, CFReadStreamRef stream, CFIndex length,
    CFOptionFlags options, CFPropertyListFormat *format, CFErrorRef *error)
{
    if (!xy_bb_is_commcenter())
        return CFPropertyListCreateWithStream(allocator, stream, length, options, format, error);
    return xy_bb_patch_ims_config_plist(
        CFPropertyListCreateWithStream(allocator, stream, length, options, format, error));
}

static bool xy_bb_ap_media(bool wifi, bool ap_only, bool cs)
{
    return xy_bb_should_use_ap_media(wifi, ap_only, cs, xy_bb_original_ap_media);
}

static bool xy_bb_feature(const char *domain, const char *feature)
{
    return xy_bb_feature_enabled(domain, feature, xy_bb_original_feature);
}

static bool xy_bb_ignore_resets(void)
{
    return xy_bb_should_ignore_resets(xy_bb_original_ignore_resets);
}

static void xy_bb_log_abm_command(const char *mode, const void *command, bool suppressed)
{
    static uint32_t logged;
    if (__atomic_fetch_add(&logged, 1u, __ATOMIC_RELAXED) >= 64u) return;
    const char *name = "?";
    size_t len = 1;
    if (xy_bb_std_string_view(command, &name, &len) && len > 64) len = 64;
    os_log(OS_LOG_DEFAULT, "XBB ABM cmd mode=%{public}s sup=%d name=%{public}.*s",
           mode, suppressed ? 1 : 0, (int)len, name);
}

static struct xy_abm_result xy_bb_abm_perform_sync(const void *manager, const void *command,
    void *input, void **output)
{
    const bool sup = xy_bb_should_suppress_abm_command(command);
    xy_bb_log_abm_command("sync", command, sup);
    if (sup) {
        os_log(OS_LOG_DEFAULT, "XBB ABM reset suppressed mode=%{public}s", "sync");
        if (output) *output = xpc_dictionary_create(NULL, NULL, 0);
        struct xy_abm_result ok = {0};
        return ok;
    }
    if (xy_bb_original_abm_perform_sync)
        return xy_bb_original_abm_perform_sync(manager, command, input, output);
    if (output) *output = NULL;
    return (struct xy_abm_result){.code = -1};
}

static void xy_bb_abm_perform_async(const void *manager, const void *command,
    xy_abm_completion_t completion, void *input)
{
    const bool sup = xy_bb_should_suppress_abm_command(command);
    xy_bb_log_abm_command("async", command, sup);
    if (!sup) {
        if (xy_bb_original_abm_perform_async) {
            xy_bb_original_abm_perform_async(manager, command, completion, input);
        } else if (completion) {
            struct xy_abm_result unavailable = {.code = -1};
            completion(&unavailable, NULL);
        }
        return;
    }

    os_log(OS_LOG_DEFAULT, "XBB ABM reset suppressed mode=%{public}s", "async");
    if (!completion) return;
    xy_abm_completion_t copy = Block_copy(completion);
    if (copy) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            struct xy_abm_result ok = {0};
            xpc_object_t dict = xpc_dictionary_create(NULL, NULL, 0);
            copy(&ok, dict);
            if (dict) xpc_release(dict);
            Block_release(copy);
        });
    } else {
        struct xy_abm_result ok = {0};
        xpc_object_t dict = xpc_dictionary_create(NULL, NULL, 0);
        completion(&ok, dict);
        if (dict) xpc_release(dict);
    }
}

#define XY_BB_INTERPOSE(replacement, original) \
    __attribute__((used, section("__DATA,__interpose"))) \
    static const struct { const void *replacement_fn, *original_fn; } xy_interpose_##original = { \
        (const void *)(uintptr_t)&replacement, (const void *)(uintptr_t)&original, \
    }

XY_BB_INTERPOSE(xy_bb_plist_data, CFPropertyListCreateWithData);
XY_BB_INTERPOSE(xy_bb_plist_stream, CFPropertyListCreateWithStream);
XY_BB_INTERPOSE(xy_bb_ap_media, xy_bb_original_ap_media);
XY_BB_INTERPOSE(xy_bb_feature, xy_bb_original_feature);
XY_BB_INTERPOSE(xy_bb_ignore_resets, xy_bb_original_ignore_resets);
XY_BB_INTERPOSE(xy_bb_abm_perform_sync, xy_bb_original_abm_perform_sync);
XY_BB_INTERPOSE(xy_bb_abm_perform_async, xy_bb_original_abm_perform_async);

static bool xy_bb_disable_skywalk(void)
{
    const char *previous = getenv("FEATUREFLAGS_DISABLED");
    size_t length = previous ? strlen(previous) : 0;
    if (length > SIZE_MAX - sizeof(skywalk_entry) - 1) return false;
    size_t capacity = length + sizeof(skywalk_entry) + 1;
    char *flags = malloc(capacity);
    if (!flags) return false;
    bool ok = xy_bb_append_disabled(previous, flags, capacity) && setenv("FEATUREFLAGS_DISABLED", flags, 1) == 0;
    free(flags);
    return ok;
}

static bool
write_marker(const char *path, const char *record, size_t length)
{
    char temporary[128];
    int size = snprintf(temporary, sizeof(temporary), "%s.XXXXXX", path);
    if (size < 0 || (size_t)size >= sizeof(temporary)) {
        return false;
    }
    int fd = mkstemp(temporary);
    if (fd < 0) {
        return false;
    }
    bool written = write(fd, record, length) == (ssize_t)length;
    int status = close(fd);
    if (written && status == 0 && rename(temporary, path) == 0) {
        return true;
    }
    unlink(temporary);
    return false;
}

static void
record_userland_status(const char *program, bool model, unsigned overridden,
    unsigned located, bool caps, bool util, bool get, bool set, bool skywalk_env)
{
    static const char directory[] = "/private/var/ngpu/autotest";
    char path[96], record[160];
    bool ignore_resets = xy_bb_is_commcenter() && xy_bb_original_abm_perform_sync && xy_bb_original_abm_perform_async;
    int length = snprintf(record, sizeof(record),
        "XBB USERLAND model=%d capabilities=0x%02x located=0x%02x caps=%d util=%d get=%d set=%d"
        " ap_media=%d sms_fb=%d no_skywalk=%d ignore_resets=%d\n",
        model, overridden, located, caps, util, get, set,
        xy_bb_is_commcenter() && xy_bb_original_ap_media, xy_bb_is_commcenter(), skywalk_env, ignore_resets);
    if (length > 0 && (size_t)length < sizeof(record)) {
        (void)mkdir(directory, 0755);
        (void)snprintf(path, sizeof(path), "%s/bb_userland_%s.txt", directory, program);
        if (!write_marker(path, record, (size_t)length)) {
            (void)snprintf(path, sizeof(path), "/tmp/xuanyuan_bb_%s.txt", program);
            (void)write_marker(path, record, (size_t)length);
        }
    }
    os_log(OS_LOG_DEFAULT, "XBB USERLAND model=%{public}d capabilities=0x%{public}02x "
        "located=0x%{public}02x caps=%{public}d util=%{public}d get=%{public}d set=%{public}d"
        " ap_media=%{public}d sms_fb=%{public}d no_skywalk=%{public}d ignore_resets=%{public}d process=%{public}s",
        model, overridden, located, caps, util, get, set,
        xy_bb_is_commcenter() && xy_bb_original_ap_media, xy_bb_is_commcenter(), skywalk_env, ignore_resets, program);
}

__attribute__((constructor))
static void
xuanyuan_baseband_init(void)
{
    const char *program = getprogname();
    __atomic_store_n(&g_is_commcenter, program && strcmp(program, "CommCenter") == 0, __ATOMIC_RELEASE);
    if (!program || (!xy_bb_is_commcenter() && strcmp(program, "abm-helper") != 0)) return;
    bool skywalk_env = xy_bb_is_commcenter() && xy_bb_disable_skywalk();

    void *caps = dlopen(capabilities_path, RTLD_LAZY | RTLD_NOLOAD);
    if (!caps) {
        caps = dlopen(capabilities_path, RTLD_LAZY);
    }
    void *util = dlopen(util_path, RTLD_LAZY | RTLD_NOLOAD);
    if (!util) {
        util = dlopen(util_path, RTLD_LAZY);
    }
    bool caps_loaded = caps != NULL, util_loaded = util != NULL;
    bool model = false;
    unsigned overridden = 0, located = 0;
    struct bb_getter getters[sizeof(policies) / sizeof(policies[0])] = {0};
    if (caps_loaded) {
        for (size_t i = 0; i < sizeof(policies) / sizeof(policies[0]); ++i) {
            if (locate_cache(caps, &policies[i], &getters[i])) {
                located |= 1u << i;
            }
        }
    }
    bool get_valid = false, set_valid = false;
    if (util_loaded) {
        void *get = dlsym(util, "TelephonyCapabilitiesGetHardwareModel");
        void *set = dlsym(util, "TelephonyCapabilitiesSetHardwareModelFromString");
        uintptr_t pc;
        get_valid = symbol_image(get, util_path, &pc) != NULL;
        set_valid = symbol_image(set, util_path, &pc) != NULL;
        /* Both boot/reset getters must be available before selecting V53AP. */
        if (getters[0].symbol && getters[1].symbol && get_valid && set_valid) {
            /* Initialize the hardware model's dispatch_once before changing the value. */
            (void)((const void *(*)(void))get)();
            model = ((bool (*)(const char *))set)("V53AP");
            if (model) {
                for (size_t i = 0; i < sizeof(policies) / sizeof(policies[0]); ++i) {
                    if (apply_policy(&getters[i], &policies[i])) {
                        overridden |= 1u << i;
                    }
                }
            }
        }
    }
    if (util) {
        dlclose(util);
    }
    if (caps) {
        dlclose(caps);
    }
    record_userland_status(program, model, overridden, located, caps_loaded, util_loaded, get_valid, set_valid, skywalk_env);
}
#endif
