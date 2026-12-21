/* 24B119 CarrierBundleUtilities interposes. A non-trivial one-pointer return
 * models ctu::cf::CFSharedRef<CFDictionaryRef> and uses ARM64e's x8 sret slot. */
#ifdef BB_IMS_HOST_TEST
#include "xuanyuan_baseband_24B119_cf_host.h"
#include <type_traits>
#else
#include <CoreFoundation/CoreFoundation.h>
#endif
#include <stdint.h>

extern "C" {
bool xy_bb_is_commcenter(void);
CFTypeRef xy_bb_patch_ims_config_plist(CFTypeRef);
void xy_bb_verify_enter(void);
void xy_bb_verify_leave(void);
}

namespace xy_bb {
struct VerifyScope {
    VerifyScope() noexcept { xy_bb_verify_enter(); }
    ~VerifyScope() noexcept { xy_bb_verify_leave(); }
    VerifyScope(const VerifyScope &) = delete;
    VerifyScope &operator=(const VerifyScope &) = delete;
};

struct SharedDictionary {
    CFDictionaryRef dict;
    explicit SharedDictionary(CFDictionaryRef value = nullptr) noexcept : dict(value) {}
    SharedDictionary(SharedDictionary &&other) noexcept : dict(other.dict) { other.dict = nullptr; }
    ~SharedDictionary() noexcept { if (dict) CFRelease(dict); }
    SharedDictionary(const SharedDictionary &) = delete;
    SharedDictionary &operator=(const SharedDictionary &) = delete;
};
static_assert(sizeof(SharedDictionary) == sizeof(void *));
#ifdef BB_IMS_HOST_TEST
static_assert(!std::is_trivially_destructible_v<SharedDictionary>);
static_assert(std::is_nothrow_move_constructible_v<SharedDictionary>);
#endif
}

using xy_bb::SharedDictionary;
using xy_bb::VerifyScope;

#ifndef BB_IMS_HOST_TEST
extern SharedDictionary original_merge(const void *path, const void *files)
    __asm__("__Z28dictAfterMergingPlistsAtPathRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEERKNS_6vectorIS5_NS3_IS5_EEEE")
    __attribute__((weak_import));
extern bool original_verify(const void *path, int signature, int key)
    __asm__("__Z28VerifyCarrierBundleSignatureRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE15CBSignatureType16SignatureKeyType")
    __attribute__((weak_import));
extern bool original_verify_type(const void *path, int signature)
    __asm__("__Z35VerifyCarrierBundleSignatureForTypeRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE15CBSignatureType")
    __attribute__((weak_import));
#else
extern "C" CFDictionaryRef xy_bb_host_merge(const void *, const void *);
extern "C" bool xy_bb_host_verify(const void *, int, int);
extern "C" bool xy_bb_host_verify_type(const void *, int);
static SharedDictionary original_merge(const void *path, const void *files) { return SharedDictionary(xy_bb_host_merge(path, files)); }
#define original_verify xy_bb_host_verify
#define original_verify_type xy_bb_host_verify_type
#endif

static SharedDictionary xy_bb_merge(const void *path, const void *files)
{
    if (!xy_bb_is_commcenter()) return original_merge(path, files);
    SharedDictionary result = original_merge(path, files);
    result.dict = static_cast<CFDictionaryRef>(xy_bb_patch_ims_config_plist(result.dict));
    return result;
}

static bool xy_bb_verify(const void *path, int signature, int key)
{
    if (!xy_bb_is_commcenter()) return original_verify(path, signature, key);
    VerifyScope scope;
    return original_verify(path, signature, key);
}

static bool xy_bb_verify_type(const void *path, int signature)
{
    if (!xy_bb_is_commcenter()) return original_verify_type(path, signature);
    VerifyScope scope;
    return original_verify_type(path, signature);
}

using xy_bb::SharedDictionary;
using xy_bb::VerifyScope;

#ifndef BB_IMS_HOST_TEST
#define XY_BB_INTERPOSE(replacement, original) \
    __attribute__((used, section("__DATA,__interpose"))) \
    static const struct { const void *replacement_fn, *original_fn; } xy_interpose_##original = { \
        reinterpret_cast<const void *>(&replacement), reinterpret_cast<const void *>(&original), \
    }

XY_BB_INTERPOSE(xy_bb_merge, original_merge);
XY_BB_INTERPOSE(xy_bb_verify, original_verify);
XY_BB_INTERPOSE(xy_bb_verify_type, original_verify_type);
#else
extern "C" CFDictionaryRef xy_bb_host_test_merge(const void *path)
{
    SharedDictionary result = xy_bb_merge(path, nullptr);
    CFDictionaryRef dict = result.dict;
    result.dict = nullptr;
    return dict;
}

extern "C" bool xy_bb_host_test_verify(const void *path, int signature, int key)
{
    return xy_bb_verify(path, signature, key);
}

extern "C" bool xy_bb_host_test_verify_type(const void *path, int signature)
{
    return xy_bb_verify_type(path, signature);
}
#endif
