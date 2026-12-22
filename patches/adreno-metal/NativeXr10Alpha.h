#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// Four little-endian high-aligned XR10 samples per BGRA pixel.
// Match the existing SDR shadow conversion. Keep alpha instead of forcing opaque.
static inline bool xrAlphaFormat(uint64_t f) { return f==552 || f==553; }
static inline size_t xrSourceBpp(uint64_t f) { return xrAlphaFormat(f)?8:4; }
static inline bool xrSourceFits(uint64_t f,size_t w,size_t h,size_t row,size_t available) {
 const size_t bpp=xrSourceBpp(f);
 if(!w || !h || w>SIZE_MAX/bpp || (f<552 || f>555))return false;
 const size_t bytes=w*bpp;
 return row>=bytes && available>=bytes && h-1<=(available-bytes)/row;
}
static inline void xrDecodeAlpha(const void *packed,void *bgra,size_t w) {
 auto *p=static_cast<const uint8_t *>(packed);
 auto *q=static_cast<uint8_t *>(bgra);
 for(size_t x=0;x<w;++x) {
  uint16_t v[4];memcpy(v,p+8*x,sizeof v);
  for(unsigned k=0;k<4;++k) {
   const unsigned c=v[k]>>6;
   q[4*x+k]=c<=384?0:(c>=894?255:(c-383)>>1);
  }
 }
}
static inline void xrEncodeAlpha(const void *bgra,void *packed,size_t w) {
 auto *p=static_cast<const uint8_t *>(bgra);
 auto *q=static_cast<uint8_t *>(packed);
 for(size_t x=0;x<w;++x) {
  uint16_t v[4];
  for(unsigned k=0;k<4;++k)v[k]=uint16_t((384u+2u*p[4*x+k])<<6);
  memcpy(q+8*x,v,sizeof v);
 }
}
