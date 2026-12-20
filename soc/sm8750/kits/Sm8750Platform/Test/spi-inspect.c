#include <assert.h>
#include <stdio.h>
#include "../SpiInspect.h"
struct model {unsigned mask,se,count;int fail;uint32_t votes;unsigned engine;};
static int read_model(void *ctx,unsigned space,uint32_t offset,uint32_t *out){
 struct model *m=ctx;unsigned n=m->count++;
 if((int)n==m->fail)return -1;
 if(space){m->se++;assert(offset==0x40||offset==0x64||offset==0x68||offset==0xe24);*out=offset;return 0;}
 if(offset==0x52008){*out=m->votes;return 0;}
 const unsigned branches[]={0x2315c,0x23148,0x23140,0x23144,m->engine==0?0x18004u:0x183ccu};
 for(unsigned i=0;i<5;i++)if(offset==branches[i]){*out=(m->mask&(1u<<i))?1:0x80000000u;return 0;}
 assert(0);return -1;
}
int main(void){
 const uint32_t votes=(15u<<18)|(1u<<26);struct sm8750_spi_snapshot out;
 for(unsigned mask=0;mask<32;mask++){
  struct model m={mask,0,0,-1,votes,4};struct sm8750_spi_observer io={&m,read_model};int r=sm8750_spi_inspect(&io,&out);
  assert(r==(mask==31?0:-11));assert(m.se==(mask==31?4:0));
 }
 for(unsigned bit=0;bit<32;bit++)if(votes&(1u<<bit)){
  struct model m={31,0,0,-1,votes&~(1u<<bit),4};struct sm8750_spi_observer io={&m,read_model};
  assert(sm8750_spi_inspect(&io,&out)==-11 && m.se==0);
 }
 for(int fail=0;fail<10;fail++){
  struct model m={31,0,0,fail,votes,4};struct sm8750_spi_observer io={&m,read_model};
  assert(sm8750_spi_inspect(&io,&out)==-5);assert(m.count==(unsigned)fail+1);
 }
 assert(sm8750_spi_inspect(0,&out)==-22);
 for(unsigned mask=0;mask<32;mask++){
  struct model m={mask,0,0,-1,0x007c0000u,0};struct sm8750_spi_observer io={&m,read_model};
  int r=sm8750_spi_inspect_engine(&io,0,&out);
  assert(r==(mask==31?0:-11) && m.se==(mask==31?4:0));
 }
 struct model wrong={31,0,0,-1,votes,0};struct sm8750_spi_observer se0={&wrong,read_model};
 assert(sm8750_spi_inspect_engine(&se0,0,&out)==-11 && wrong.se==0);
 assert(sm8750_spi_inspect_engine(&se0,1,&out)==-22);
 puts("32 SE4 and 32 SE0 branch states, 5 missing votes, 10 injected failures and invalid argument passed");
}
