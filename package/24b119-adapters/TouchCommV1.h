// SPDX-License-Identifier: BSD-2-Clause-Patent
// TouchComm v1 wire facts from the pinned Xiaomi/Synaptics driver. Independent
// bounded parsing only; no I/O, command submission or report configuration.
#pragma once
#include <stdint.h>
#include <stddef.h>
struct touch_v1_header {unsigned code,length;};
static inline unsigned touch_v1_le16(const uint8_t *p) {return p[0]|((unsigned)p[1]<<8);}
static inline int touch_v1_header(const uint8_t *data,size_t size,struct touch_v1_header *out)
{
    if(!data || !out || size!=4)return -22;
    if(data[0]!=0xa5 || data[1]==3 || data[1]==0xff)return -71;
    unsigned length=touch_v1_le16(data+2);
    if(length>4089)return -90;
    struct touch_v1_header h={data[1],length};*out=h;return 0;
}
static inline int touch_v1_body_exact(const struct touch_v1_header *h,const uint8_t *data,size_t size)
{
    if(!h || !data || !h->length || h->length>4089 || size!=h->length+3)return -22;
    if(data[0]!=0xa5 || data[1]!=3 || data[h->length+2]!=0x5a)return -71;
    return 0;
}

static inline int touch_v1_body(const struct touch_v1_header *h,const uint8_t *data,size_t size)
{
    if(!h || size!=h->length+7)return -22;
    int framing=touch_v1_body_exact(h,data,size-4);
    if(framing)return framing;
    // v63 observed no optional CRC/RC. Refuse a changed transport requirement
    // before another command, rather than treating unknown CRC bytes as valid.
    for(unsigned i=h->length+3;i<h->length+7;++i)if(data[i]!=0x5a)return -95;
    return 0;
}

struct touch_v1_app_info {
    unsigned version,status,static_size,dynamic_size,app_block,app_size;
    unsigned report_config_max,report_payload_max,max_x,max_y,objects,buttons,rows,cols;
    unsigned hybrid,force,has_hybrid,has_force;
    uint8_t config[16];
};
static inline int touch_v1_parse_app(const uint8_t *p,size_t size,struct touch_v1_app_info *out)
{
    // Through rows/columns is the required common layout. Tail fields are
    // optional across firmware generations (xuanyuan actually returns46).
    if(!p || !out || size<44 || size>4089)return -22;
#ifdef __cplusplus
    struct touch_v1_app_info app{};
#else
    struct touch_v1_app_info app={0};
#endif
    app.version=touch_v1_le16(p);app.status=touch_v1_le16(p+2);
    app.static_size=touch_v1_le16(p+4);app.dynamic_size=touch_v1_le16(p+6);
    app.app_block=touch_v1_le16(p+8);app.app_size=touch_v1_le16(p+10);
    app.report_config_max=touch_v1_le16(p+12);app.report_payload_max=touch_v1_le16(p+14);
    for(unsigned i=0;i<16;++i)app.config[i]=p[16+i];
    app.max_x=touch_v1_le16(p+32);app.max_y=touch_v1_le16(p+34);
    app.objects=touch_v1_le16(p+36);app.buttons=touch_v1_le16(p+38);
    app.rows=touch_v1_le16(p+40);app.cols=touch_v1_le16(p+42);
    if(size>=46){app.hybrid=touch_v1_le16(p+44);app.has_hybrid=1;}
    if(size>=48){app.force=touch_v1_le16(p+46);app.has_force=1;}
    *out=app;return 0;
}

// Exact currently observed xuanyuan format; do not decode a different firmware
// configuration with this parser. Bit stream packs index/class in low/high4.
static inline int touch_v1_xuanyuan_format(const uint8_t *p,size_t size)
{
    static const uint8_t format[]={0x10,8,0x1b,48,0x18,8,1,6,4,7,4,8,16,9,16,10,16,11,8,12,8,3,0};
    if(!p || size<sizeof format || size>128)return -22;
    for(unsigned i=0;i<sizeof format;++i)if(p[i]!=format[i])return -71;
    for(size_t i=sizeof format;i<size;++i)if(p[i])return -71;
    return 0;
}
struct touch_v1_contact {unsigned active,classification,x,y,pressure,width_x,width_y;};
struct touch_v1_frame {unsigned objects,contacts,active_mask,gesture;struct touch_v1_contact contact[10];};
static inline int touch_v1_decode_xuanyuan(const uint8_t *p,size_t size,unsigned max_x,unsigned max_y,
    struct touch_v1_frame *out)
{
    if(!p || !out || !max_x || !max_y || size<8)return -22;
    unsigned count=p[7];
    if(count>10 || size!=8u+9u*count)return -71;
#ifdef __cplusplus
    struct touch_v1_frame frame{};
#else
    struct touch_v1_frame frame={0};
#endif
    frame.objects=count;frame.gesture=p[0];unsigned seen=0;
    for(unsigned i=0;i<count;++i) {
        const uint8_t *c=p+8+9*i;unsigned id=c[0]&15u,kind=c[0]>>4;
        unsigned x=touch_v1_le16(c+1),y=touch_v1_le16(c+3);
        if(id>=10 || (seen&(1u<<id)) || x>max_x || y>max_y)return -71;
        seen|=1u<<id;
        frame.contact[id].classification=kind;frame.contact[id].x=x;frame.contact[id].y=y;
        frame.contact[id].pressure=touch_v1_le16(c+5);frame.contact[id].width_x=c[7];frame.contact[id].width_y=c[8];
        if(kind==1 || kind==2) {frame.contact[id].active=1;frame.active_mask|=1u<<id;++frame.contacts;}
    }
    *out=frame;return 0;
}
