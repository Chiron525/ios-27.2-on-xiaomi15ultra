#include "../GpiSpiSequence.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static const uint32_t txbase=0x10000000,rxbase=0x10001000;
static void ere(const struct gpi_spi_step *p,unsigned channel,uint32_t words[4]) {
 words[0]=(channel?rxbase+p->rx_eot:txbase+p->tx_eot);words[1]=0;
 words[2]=(2u<<24)|p->length;words[3]=(channel<<24)|0x220003;
}
int main(void) {
 struct gpi_spi_cursor c={0};struct gpi_spi_step p;uint32_t words[4];
 unsigned wraps[3]={0},faults=0;
 for(unsigned i=0;i<1024;i++) {
  assert(!gpi_spi_plan(&c,1+i%4096,&p));
  assert(p.tx[0]==(3*i)%64 && p.rx==i%64 && p.event[0]==(2*i)%128);
  wraps[0]+=p.next_tx<c.tx;wraps[1]+=p.next_rx<c.rx;wraps[2]+=p.next_event<c.event;
  unsigned seen=0;
  for(unsigned k=0;k<2;k++) {
   unsigned channel=(i+k)&1;ere(&p,channel,words);
   for(unsigned field=0;field<4;field++) {
    uint32_t old=words[field];words[field]^=field==3?1u<<24:1u;unsigned saved=seen;
    assert(gpi_spi_take_event(&p,txbase,rxbase,words,&seen) && seen==saved);++faults;words[field]=old;
   }
   assert(!gpi_spi_take_event(&p,txbase,rxbase,words,&seen));
   unsigned saved=seen;assert(gpi_spi_take_event(&p,txbase,rxbase,words,&seen) && seen==saved);++faults;
  }
  assert(seen==3);
  struct gpi_spi_cursor failed=c;
  assert(gpi_spi_commit(&failed,&p,1,1) && failed.poisoned && failed.tx==c.tx);
  failed=c;assert(gpi_spi_commit(&failed,&p,3,0) && failed.poisoned && failed.completed==c.completed);
  assert(!gpi_spi_commit(&c,&p,seen,1));
 }
 assert(wraps[0]==48 && wraps[1]==16 && wraps[2]==16 && c.completed==1024);
 struct gpi_spi_step saved;memset(&p,0x55,sizeof p);saved=p;
 c.poisoned=1;assert(gpi_spi_plan(&c,64,&p) && !memcmp(&p,&saved,sizeof p));
 c=(struct gpi_spi_cursor){0};assert(gpi_spi_plan(&c,0,&p) && gpi_spi_plan(&c,4097,&p));
 c.tx=64;assert(gpi_spi_plan(&c,64,&p));c.tx=0;c.rx=64;assert(gpi_spi_plan(&c,64,&p));
 c.rx=0;c.event=128;assert(gpi_spi_plan(&c,64,&p));c.event=0;c.completed=UINT32_MAX;assert(gpi_spi_plan(&c,64,&p));
 printf("PASS: 1024 sequential transfers, TX/RX/event wraps48/16/16, %u corrupt/duplicate event refusals, incomplete/unsettled poisoning and bounds\n",faults);
}
