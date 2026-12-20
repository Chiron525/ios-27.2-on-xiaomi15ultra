#include <assert.h>
#include <stdio.h>
#include "../SpiClockVote.h"
struct model {uint32_t reg,writes,delays;int stuck;};
static uint32_t rd(void *ctx,uint32_t offset){assert(offset==SM8750_GCC_VOTE);return ((struct model *)ctx)->reg;}
static void wr(void *ctx,uint32_t offset,uint32_t value){struct model *m=ctx;assert(offset==SM8750_GCC_VOTE);assert((value|m->reg)==value);m->writes++;if(!m->stuck)m->reg=value;else if(m->stuck==2)m->reg=0xffffffffu;}
static void delay(void *ctx,unsigned us){((struct model *)ctx)->delays+=us;}
int main(void){
 const unsigned bits[]={18,19,20,21,26};const uint32_t other=0x4a000200;uint32_t before,after;
 for(unsigned n=0;n<32;n++){
  struct model m={other,0,0,0};for(unsigned i=0;i<5;i++)if(n&(1u<<i))m.reg|=1u<<bits[i];
  struct peripheral_io io={&m,rd,wr,delay};sm8750_gcc_vote_owner=0;
  assert(sm8750_spi_clock_vote(&io,&before,&after)==0);assert(m.reg==(other|SM8750_GCC_VOTE_TOUCH));
  assert(m.writes==(n==31?0u:1u));assert(sm8750_gcc_vote_owner==0);
 }
 struct model m={other,0,0,0};struct peripheral_io io={&m,rd,wr,delay};
 sm8750_gcc_vote_owner=123;assert(sm8750_spi_clock_vote(&io,&before,&after)==-16 && m.writes==0);assert(sm8750_gcc_vote_owner==123);
 sm8750_gcc_vote_owner=0;m.stuck=1;assert(sm8750_spi_clock_vote(&io,&before,&after)==-5);assert(sm8750_gcc_vote_owner==0);
 m.reg=other;m.stuck=2;assert(sm8750_spi_clock_vote(&io,&before,&after)==-5);
 m.reg=0xffffffff;assert(sm8750_spi_clock_vote(&io,&before,&after)==-19);
 assert(sm8750_spi_clock_vote(0,&before,&after)==-22);
 for(unsigned n=0;n<32;n++){
  const unsigned se0bits[]={18,19,20,21,22};
  struct model z={other,0,0,0};for(unsigned i=0;i<5;i++)if(n&(1u<<i))z.reg|=1u<<se0bits[i];
  struct peripheral_io se0={&z,rd,wr,delay};sm8750_gcc_vote_owner=0;
  assert(sm8750_spi_clock_vote_engine(&se0,0,&before,&after)==0);
  assert(z.reg==(other|0x007c0000u) && !(z.reg&(1u<<26)));
  assert(z.writes==(n==31?0u:1u));
 }
 assert(sm8750_spi_clock_vote_engine(&io,1,&before,&after)==-22);
 puts("32 SE4 and 32 SE0 vote combinations preserve unrelated bits; lock contention, readback failure, invalid read and argument checks passed");
}
