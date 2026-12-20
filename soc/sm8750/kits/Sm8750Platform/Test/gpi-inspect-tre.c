#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../GpiInspect.h"
#include "../GpiTre.h"
struct model {unsigned instance,reads;int fail,allones;};
static int read_model(void *arg,uint32_t offset,uint32_t *out){
 struct model *m=arg;unsigned n=m->reads++;
 uint32_t base=0x10000+0x4000*m->instance,expected=base+(n/4==2?0x1000:0x80*(n/4))+(n%4)*4;
 assert(offset==expected);
 if((int)n==m->fail)return -1;
 *out=(m->allones && n==0)?0xffffffffu:offset;return 0;
}
int main(void){
 for(unsigned i=1;i<=4;i++){
  struct model m={i,0,-1,0};struct gpi_inspect_io io={&m,read_model};struct gpi_instance_snapshot result;
  assert(gpi_inspect_instance(&io,i,0x10000,0x60000,&result)==0 && m.reads==12);
  assert(result.config[0]==0x10000+0x4000*i);assert(result.config[2]==0x11000+0x4000*i);
 }
 for(int n=0;n<12;n++){
  struct model m={1,0,n,0};struct gpi_inspect_io io={&m,read_model};struct gpi_instance_snapshot result,original;
  memset(&result,0x55,sizeof(result));original=result;
  assert(gpi_inspect_instance(&io,1,0x10000,0x60000,&result)==-5);assert(!memcmp(&result,&original,sizeof(result)));
 }
 struct model m={1,0,-1,0};struct gpi_inspect_io io={&m,read_model};struct gpi_instance_snapshot out;
 assert(gpi_inspect_instance(&io,12,0x10000,0x60000,&out)==-22 && m.reads==0);
 assert(gpi_inspect_instance(&io,1,0x10001,0x60000,&out)==-22 && m.reads==0);
 assert(gpi_inspect_instance(&io,1,0x80000,0x60000,&out)==-22 && m.reads==0);
 assert(gpi_inspect_instance(&io,1,0x10000,0x1500f,&out)==-22 && m.reads==0);
 m.allones=1;assert(gpi_inspect_instance(&io,1,0x10000,0x60000,&out)==-19);
 struct gpi_dma_tre tre,original;
 assert(gpi_encode_dma(&tre,0x556677881122ULL,0x100,48,0x601)==0);
 const uint32_t golden[4]={0x77881122,0x00005566,0x100,0x00100601};assert(!memcmp(tre.word,golden,sizeof(golden)));
 for(unsigned bits=32;bits<=48;bits++){
  uint64_t limit=1ULL<<bits;
  assert(gpi_encode_dma(&tre,limit-1,1,bits,0)==0);original=tre;
  assert(gpi_encode_dma(&tre,limit-1,2,bits,0)==-22);assert(!memcmp(&tre,&original,sizeof(tre)));
  assert(gpi_encode_dma(&tre,limit,1,bits,0)==-22);
 }
 assert(gpi_encode_dma(&tre,1,0xffffff,48,0xf01)==0);
 assert(gpi_encode_dma(&tre,1,0x1000000,48,0)==-22);
 assert(gpi_encode_dma(&tre,0,1,48,0)==-22);
 assert(gpi_encode_dma(&tre,1,1,64,0)==-22);
 assert(gpi_encode_dma(&tre,1,1,48,2)==-22);
 puts("GPI EE-offset, MMIO bounds, 12 read failures, all-ones rejection and DMA TRE golden/boundary tests passed");
}
