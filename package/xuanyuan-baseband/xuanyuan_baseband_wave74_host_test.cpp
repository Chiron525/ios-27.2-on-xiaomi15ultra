#include "xuanyuan_baseband_24B119_cf_host.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <thread>

struct Object {
    unsigned refs;
    unsigned type;
    std::map<std::string, CFTypeRef> values;
};

static Object trueValue = {0, 1, {}}, falseValue = {0, 1, {}};
const CFTypeRef kCFBooleanTrue = &trueValue, kCFBooleanFalse = &falseValue;
const int kCFTypeDictionaryKeyCallBacks = 0, kCFTypeDictionaryValueCallBacks = 0;
static thread_local int failAfter = -1;
static thread_local unsigned liveObjects;

static Object *object(CFTypeRef value) { return const_cast<Object *>(static_cast<const Object *>(value)); }
static void retain(CFTypeRef value) { if (object(value)->refs) ++object(value)->refs; }

extern "C" unsigned CFGetTypeID(CFTypeRef value) { return object(value)->type; }
extern "C" unsigned CFDictionaryGetTypeID() { return 2; }
extern "C" void CFRelease(CFTypeRef value)
{
    Object *obj = object(value);
    if (!obj->refs || --obj->refs) return;
    for (const auto &item : obj->values) CFRelease(item.second);
    --liveObjects;
    delete obj;
}

extern "C" CFTypeRef CFDictionaryGetValue(CFDictionaryRef dict, CFStringRef key)
{
    assert(dict && CFGetTypeID(dict) == 2);
    const auto &values = object(dict)->values;
    const auto it = values.find(key);
    return it == values.end() ? nullptr : it->second;
}

extern "C" void CFDictionarySetValue(CFMutableDictionaryRef dict, CFStringRef key, CFTypeRef value)
{
    assert(dict && CFGetTypeID(dict) == 2);
    retain(value);
    auto &entry = object(dict)->values[key];
    if (entry) CFRelease(entry);
    entry = value;
}

extern "C" CFMutableDictionaryRef CFDictionaryCreateMutable(const void *, long, const void *, const void *)
{
    if (failAfter == 0) return nullptr;
    if (failAfter > 0) --failAfter;
    ++liveObjects;
    return new Object{1, 2, {}};
}

extern "C" CFMutableDictionaryRef CFDictionaryCreateMutableCopy(const void *, long, CFDictionaryRef source)
{
    assert(source && CFGetTypeID(source) == 2);
    auto *copy = CFDictionaryCreateMutable(nullptr, 0, nullptr, nullptr);
    if (copy)
        for (const auto &item : object(source)->values) CFDictionarySetValue(copy, item.first.c_str(), item.second);
    return copy;
}

extern "C" {
CFTypeRef xy_bb_patch_ims_config_plist(CFTypeRef);
void xy_bb_host_set_commcenter(bool);
bool xy_bb_append_disabled(const char *, char *, size_t);
bool xy_bb_should_use_ap_media(bool, bool, bool, bool (*)(bool, bool, bool));
bool xy_bb_should_ignore_resets(bool (*original)(void));
bool xy_bb_std_string_equals(const void *, const char *, size_t);
bool xy_bb_should_suppress_abm_command(const void *);
bool xy_bb_feature_enabled(const char *, const char *, bool (*)(const char *, const char *));
CFDictionaryRef xy_bb_host_test_merge(const void *);
bool xy_bb_host_test_verify(const void *, int, int);
bool xy_bb_host_test_verify_type(const void *, int);
}

static CFMutableDictionaryRef makeDict()
{
    return CFDictionaryCreateMutable(nullptr, 0, nullptr, nullptr);
}

static CFDictionaryRef sample(bool withIMS = true, bool withSMS = true, bool withExistingSubdicts = false)
{
    auto *root = makeDict();
    CFDictionarySetValue(root, "StockSetting", kCFBooleanTrue);
    if (withIMS) {
        CFDictionarySetValue(root, "Show5GStandaloneSwitch", kCFBooleanFalse);
        CFDictionarySetValue(root, "ShowVoNRSwitch", kCFBooleanFalse);
        CFDictionarySetValue(root, "Show5GWarningUnsupportedCarrier", kCFBooleanTrue);
        CFDictionarySetValue(root, "ShowVoNRWarningUnsupportedCarrier", kCFBooleanTrue);
        CFDictionarySetValue(root, "ShowVolteSwitch", kCFBooleanTrue);
        auto *ims = makeDict();
        auto *media = makeDict();
        auto *voice = makeDict();
        CFDictionarySetValue(voice, "EnableAPOnlyMode", kCFBooleanFalse);
        CFDictionarySetValue(voice, "StockVoice", kCFBooleanTrue);
        CFDictionarySetValue(media, "VoiceOnAP", voice);
        CFDictionarySetValue(ims, "Media", media);
        if (withExistingSubdicts) {
            auto *imsVoice = makeDict();
            CFDictionarySetValue(imsVoice, "EnableVoNRByDefault", kCFBooleanFalse);
            CFDictionarySetValue(imsVoice, "StockVoice", kCFBooleanTrue);
            CFDictionarySetValue(ims, "Voice", imsVoice);
            CFRelease(imsVoice);
        }
        if (withSMS) {
            auto *sms = makeDict();
            CFDictionarySetValue(sms, "TransportFallback", kCFBooleanFalse);
            if (withExistingSubdicts) {
                auto *domains = makeDict();
                CFDictionarySetValue(domains, "NR", kCFBooleanFalse);
                CFDictionarySetValue(domains, "LTE", kCFBooleanTrue);
                CFDictionarySetValue(sms, "SupportedDomains", domains);
                CFRelease(domains);
            }
            CFDictionarySetValue(ims, "SMS", sms);
            CFRelease(sms);
        }
        CFDictionarySetValue(root, "IMSConfig", ims);
        CFRelease(voice);
        CFRelease(media);
        CFRelease(ims);
    }
    return root;
}

static void checkCarrierSwitches(CFDictionaryRef root)
{
    for (const char *key : {"Show4GSwitch", "Show4GSwitchWith5G", "Show5GSwitch",
                            "Show5GStandaloneSwitch", "ShowVoNRSwitch", "ShowHighDataModeSwitch",
                            "Enable5GAutoAfterUpgrade", "Enable5GAutoByDefault",
                            "Enable5GStandaloneByDefault", "SupportsVoNR"})
        assert(CFDictionaryGetValue(root, key) == kCFBooleanTrue);
    for (const char *key : {"Show5GWarningUnsupportedCarrier", "ShowVoNRWarningUnsupportedCarrier", "ShowVolteSwitch"})
        assert(CFDictionaryGetValue(root, key) == kCFBooleanFalse);
}

static void checkStock(CFDictionaryRef root)
{
    assert(!CFDictionaryGetValue(root, "Show4GSwitch"));
    assert(CFDictionaryGetValue(root, "Show5GStandaloneSwitch") == kCFBooleanFalse);
    assert(CFDictionaryGetValue(root, "ShowVoNRSwitch") == kCFBooleanFalse);
    assert(CFDictionaryGetValue(root, "ShowVoNRWarningUnsupportedCarrier") == kCFBooleanTrue);
    CFTypeRef ims = CFDictionaryGetValue(root, "IMSConfig");
    assert(!CFDictionaryGetValue(ims, "Internal"));
    assert(!CFDictionaryGetValue(ims, "Voice"));
    CFTypeRef sms = CFDictionaryGetValue(ims, "SMS");
    assert(CFDictionaryGetValue(sms, "TransportFallback") == kCFBooleanFalse);
    assert(!CFDictionaryGetValue(sms, "SupportedDomains"));
}

static void checkPatched(CFDictionaryRef root, bool withSMS)
{
    checkCarrierSwitches(root);
    CFTypeRef ims = CFDictionaryGetValue(root, "IMSConfig");
    CFTypeRef media = CFDictionaryGetValue(ims, "Media");
    CFTypeRef voice = CFDictionaryGetValue(media, "VoiceOnAP");
    CFTypeRef internal = CFDictionaryGetValue(ims, "Internal");
    assert(CFDictionaryGetValue(voice, "EnableAPOnlyMode") == kCFBooleanTrue);
    assert(CFDictionaryGetValue(voice, "StockVoice") == kCFBooleanTrue);
    assert(CFDictionaryGetValue(internal, "UseAPMediaStack") == kCFBooleanTrue);
    assert(CFDictionaryGetValue(internal, "AllowRTPStackHandover") == kCFBooleanFalse);
    CFTypeRef sms = CFDictionaryGetValue(ims, "SMS");
    CFTypeRef imsVoice = CFDictionaryGetValue(ims, "Voice");
    assert(CFDictionaryGetValue(imsVoice, "EnableVoNRByDefault") == kCFBooleanTrue);
    if (withSMS) {
        assert(CFDictionaryGetValue(sms, "TransportFallback") == kCFBooleanTrue);
        CFTypeRef domains = CFDictionaryGetValue(sms, "SupportedDomains");
        assert(CFDictionaryGetValue(domains, "NR") == kCFBooleanTrue);
    } else {
        assert(!sms);
    }
    assert(CFDictionaryGetValue(root, "StockSetting") == kCFBooleanTrue);
}

extern "C" CFDictionaryRef xy_bb_host_merge(const void *path, const void *files)
{
    assert(!files);
    auto *root = static_cast<CFDictionaryRef>(path);
    retain(root);
    return root;
}

extern "C" bool xy_bb_host_verify_type(const void *input, int signature)
{
    auto *root = static_cast<CFDictionaryRef>(input);
    auto *result = xy_bb_host_test_merge(root);
    assert(result == root);
    checkStock(result);
    CFRelease(result);
    if (signature < 0) return false;
    std::thread other([] {
        auto *patched = xy_bb_patch_ims_config_plist(sample());
        checkPatched(patched, true);
        CFRelease(patched);
        assert(liveObjects == 0);
    });
    other.join();
    return true;
}

extern "C" bool xy_bb_host_verify(const void *input, int signature, int key)
{
    assert(key == 17);
    assert(xy_bb_host_test_verify_type(input, signature));
    assert(!xy_bb_host_test_verify_type(input, -1));
    auto *root = static_cast<CFDictionaryRef>(input);
    retain(root);
    auto *result = xy_bb_patch_ims_config_plist(root);
    assert(result == root);
    checkStock(result);
    CFRelease(result);
    return true;
}

static void testShouldIgnoreResets()
{
    static unsigned originalCalls = 0;
    const auto originalFalse = [] { ++originalCalls; return false; };
    const auto originalTrue = [] { ++originalCalls; return true; };

    xy_bb_host_set_commcenter(true);
    assert(xy_bb_should_ignore_resets(originalFalse));
    assert(xy_bb_should_ignore_resets(nullptr));
    assert(originalCalls == 0);

    xy_bb_host_set_commcenter(false);
    assert(!xy_bb_should_ignore_resets(originalFalse));
    assert(originalCalls == 1);
    assert(xy_bb_should_ignore_resets(originalTrue));
    assert(originalCalls == 2);
    assert(!xy_bb_should_ignore_resets(nullptr));
    assert(originalCalls == 2);
}

static void testABMCommandSuppression()
{
    constexpr char command[] = "CommandResetBaseband";
    constexpr size_t length = sizeof(command) - 1;
    const std::string shortReset(command);
    unsigned char shortLayout[24] = {};
    std::memcpy(shortLayout, shortReset.c_str(), sizeof(command));
    shortLayout[23] = length;
    // The Linux host may use a different std::string ABI from the target.
    const void *shortString = shortLayout;
    if (sizeof(shortReset) == sizeof(shortLayout) &&
        shortReset.data() == reinterpret_cast<const char *>(&shortReset))
        shortString = &shortReset;

    auto heap = std::make_unique<char[]>(sizeof(command));
    std::memcpy(heap.get(), command, sizeof(command));
    const char *heapData = heap.get();
    unsigned char longLayout[24] = {};
    std::memcpy(longLayout, &heapData, sizeof(heapData));
    std::memcpy(longLayout + sizeof(heapData), &length, sizeof(length));
    longLayout[23] = 0x80;

    unsigned char otherLayout[24];
    std::memcpy(otherLayout, shortLayout, sizeof(otherLayout));
    otherLayout[0] = 'X';
    assert(xy_bb_std_string_equals(shortString, command, length));
    assert(xy_bb_std_string_equals(longLayout, command, length));
    assert(!xy_bb_std_string_equals(otherLayout, command, length));
    assert(!xy_bb_std_string_equals(longLayout, command, length - 1));
    assert(!xy_bb_std_string_equals(nullptr, command, length));
    assert(!xy_bb_std_string_equals(shortString, nullptr, length));

    xy_bb_host_set_commcenter(true);
    assert(xy_bb_should_suppress_abm_command(shortString));
    assert(xy_bb_should_suppress_abm_command(longLayout));
    assert(!xy_bb_should_suppress_abm_command(otherLayout));
    assert(!xy_bb_should_suppress_abm_command(nullptr));
    xy_bb_host_set_commcenter(false);
    assert(!xy_bb_should_suppress_abm_command(shortString));
    assert(!xy_bb_should_suppress_abm_command(longLayout));
}

int main()
{
    testShouldIgnoreResets();
    testABMCommandSuppression();
    char flags[128];
    constexpr char entry[] = "ipTelephony/PSVoiceOnApUseSkywalk";
    assert(xy_bb_append_disabled(nullptr, flags, sizeof flags) && std::strcmp(flags, entry) == 0);
    assert(xy_bb_append_disabled("other:flag", flags, sizeof flags) &&
           std::strcmp(flags, (std::string("other:flag:") + entry).c_str()) == 0);
    auto previous = std::string("other:") + entry + ":more";
    assert(xy_bb_append_disabled(previous.c_str(), flags, sizeof flags) && flags == previous);
    auto similarlyNamed = std::string(entry) + "Suffix:";
    assert(xy_bb_append_disabled(similarlyNamed.c_str(), flags, sizeof flags) && flags == similarlyNamed + entry);
    assert(!xy_bb_append_disabled("", flags, sizeof entry - 1));
    assert(xy_bb_append_disabled("", flags, sizeof entry));

    const auto originalMedia = [](bool wifi, bool apOnly, bool cs) { return wifi && apOnly && cs; };
    const auto originalFeature = [](const char *, const char *) { return true; };
    auto *stock = sample();
    failAfter = 1;
    assert(xy_bb_patch_ims_config_plist(stock) == stock);
    assert(failAfter == 1);
    failAfter = -1;
    checkStock(stock);
    assert(xy_bb_host_test_merge(stock) == stock);
    CFRelease(stock); // Release the merge result.
    assert(xy_bb_should_use_ap_media(true, true, true, originalMedia));
    assert(!xy_bb_should_use_ap_media(false, false, false, originalMedia));
    assert(xy_bb_feature_enabled("ipTelephony", "PSVoiceOnApUseSkywalk", originalFeature));
    xy_bb_host_set_commcenter(true);
    for (bool wifi : {false, true})
        for (bool apOnly : {false, true}) {
            assert(xy_bb_should_use_ap_media(wifi, apOnly, false, originalMedia));
            assert(!xy_bb_should_use_ap_media(wifi, apOnly, true, originalMedia));
        }
    assert(!xy_bb_feature_enabled("ipTelephony", "PSVoiceOnApUseSkywalk", originalFeature));
    assert(xy_bb_feature_enabled("other", "PSVoiceOnApUseSkywalk", originalFeature));
    assert(xy_bb_host_test_verify(stock, 1, 17));
    auto *patched = xy_bb_host_test_merge(stock);
    assert(patched != stock);
    failAfter = 1;
    assert(xy_bb_patch_ims_config_plist(patched) == patched);
    assert(failAfter == 1);
    failAfter = -1;
    checkStock(stock);
    checkPatched(patched, true);
    CFRelease(patched);
    CFRelease(stock);
    auto *noIMS = sample(false);
    assert(xy_bb_patch_ims_config_plist(noIMS) == noIMS);
    CFRelease(noIMS);

    auto *switchOnly = makeDict();
    CFDictionarySetValue(switchOnly, "Show4GSwitch", kCFBooleanFalse);
    failAfter = 0;
    assert(xy_bb_patch_ims_config_plist(switchOnly) == switchOnly);
    assert(CFDictionaryGetValue(switchOnly, "Show4GSwitch") == kCFBooleanFalse);
    retain(switchOnly);
    failAfter = 1;
    auto *switchPatched = xy_bb_patch_ims_config_plist(switchOnly);
    assert(failAfter == 0);
    failAfter = -1;
    assert(switchOnly != switchPatched);
    assert(CFDictionaryGetValue(switchOnly, "Show4GSwitch") == kCFBooleanFalse);
    CFRelease(switchOnly);
    checkCarrierSwitches(switchPatched);
    assert(!CFDictionaryGetValue(switchPatched, "IMSConfig"));
    assert(xy_bb_patch_ims_config_plist(switchPatched) == switchPatched);
    CFRelease(switchPatched);
    assert(liveObjects == 0);

    auto *noSMS = xy_bb_patch_ims_config_plist(sample(true, false));
    checkPatched(noSMS, false);
    CFRelease(noSMS);
    auto *existing = xy_bb_patch_ims_config_plist(sample(true, true, true));
    checkPatched(existing, true);
    CFTypeRef ims = CFDictionaryGetValue(existing, "IMSConfig");
    assert(CFDictionaryGetValue(CFDictionaryGetValue(ims, "Voice"), "StockVoice") == kCFBooleanTrue);
    CFTypeRef sms = CFDictionaryGetValue(ims, "SMS");
    assert(CFDictionaryGetValue(CFDictionaryGetValue(sms, "SupportedDomains"), "LTE") == kCFBooleanTrue);
    CFRelease(existing);
    assert(liveObjects == 0);

    constexpr int allocations = 8; // Root, IMS, Media, VoiceOnAP, Internal, SMS, Voice, SupportedDomains.
    for (int budget = 0; budget <= allocations; ++budget) {
        auto *input = sample();
        retain(input);
        failAfter = budget;
        auto *result = xy_bb_patch_ims_config_plist(input);
        assert(failAfter == 0);
        failAfter = -1;
        if (budget < allocations) {
            assert(result == input);
            checkStock(result);
        } else {
            assert(result != input);
            checkPatched(result, true);
        }
        CFRelease(input);
        CFRelease(result);
        assert(liveObjects == 0);
    }
    assert(!xy_bb_patch_ims_config_plist(nullptr));
    puts("PASS libXuanyuanBaseband carrier switches, IMSConfig, verification TLS, feature flags and AP media (ASan/UBSan)");
}
