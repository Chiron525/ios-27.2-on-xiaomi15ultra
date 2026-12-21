/* Minimal CoreFoundation interface used by the Linux sanitizer harness. */
#ifndef XUANYUAN_BASEBAND_CF_HOST_H
#define XUANYUAN_BASEBAND_CF_HOST_H

#include <stddef.h>

typedef const void *CFTypeRef;
typedef const void *CFDictionaryRef;
typedef void *CFMutableDictionaryRef;
typedef const char *CFStringRef;
#define CFSTR(s) (s)
#define kCFAllocatorDefault NULL

#ifdef __cplusplus
extern "C" {
#endif
extern const int kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks;
extern const CFTypeRef kCFBooleanTrue, kCFBooleanFalse;
unsigned CFGetTypeID(CFTypeRef value);
unsigned CFDictionaryGetTypeID(void);
CFTypeRef CFDictionaryGetValue(CFDictionaryRef dict, CFStringRef key);
CFMutableDictionaryRef CFDictionaryCreateMutableCopy(const void *allocator, long capacity, CFDictionaryRef source);
CFMutableDictionaryRef CFDictionaryCreateMutable(const void *allocator, long capacity, const void *keys, const void *values);
void CFDictionarySetValue(CFMutableDictionaryRef dict, CFStringRef key, CFTypeRef value);
void CFRelease(CFTypeRef value);
#ifdef __cplusplus
}
#endif
#endif
