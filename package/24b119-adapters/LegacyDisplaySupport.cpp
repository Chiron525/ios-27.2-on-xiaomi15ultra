// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bound copies by the backing IOSurface memory descriptor.
#include <IOKit/IOMemoryDescriptor.h>
#include <string.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
static OSObject *xy_default_surface;
extern "C" unsigned xy_fb_checksum(uint32_t *width, uint32_t *height, uint64_t *bytes) {
    OSObject *surface = xy_default_surface;
    if (!surface) return 0;
    IOMemoryDescriptor *memory = native_legacy_surface_descriptor(surface);
    if (!memory) return 0;
    IOMemoryMap *map = memory->map();
    if (!map) return 0;
    const uint8_t *base = (const uint8_t *)map->getAddress();
    const uint64_t length = memory->getLength();
    uint64_t sum = 0;
    for (uint64_t i = 0; base && i + 8 <= length; i += 8) {
        uint64_t word = 0;
        memcpy(&word, base + i, sizeof(word));
        sum += word;
    }
    map->release();
    if (width) *width = (uint32_t)native_legacy_surface_width(surface);
    if (height) *height = (uint32_t)native_legacy_surface_height(surface);
    if (bytes) *bytes = length;
    return (unsigned)(sum ^ (sum >> 32));
}
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("xuanyuan-fb: default surface factory failed\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("xuanyuan-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    xy_default_surface=surface;
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
