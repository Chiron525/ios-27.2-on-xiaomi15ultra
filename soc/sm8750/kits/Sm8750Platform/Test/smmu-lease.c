#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../SmmuLeasePlan.h"
extern int sm8750_smmu_configuration_take(uint32_t);
extern int sm8750_smmu_configuration_give(uint32_t);
extern uint32_t sm8750_smmu_configuration_owner(void);
struct model {uint32_t smr[8],s2cr[8],ctl[8],cba[8],cidr[8],fault,contextfault,scr0,actlr;uint64_t ttbr[8][2];unsigned reads;int fail;};
static int load32(void *arg,uint32_t at,uint32_t *out){
 struct model *m=arg;if((int)m->reads++==m->fail)return -1;
 if(at==0x20)*out=0x4c017e08;else if(at==0x24)*out=0x60000008;else if(at==0x28)*out=0x5111;
 else if(at==0)*out=m->scr0;else if(at==0x48)*out=m->fault;
 else if(at>=0x800 && at<0x820)*out=m->smr[(at-0x800)/4];
 else if(at>=0xc00 && at<0xc20)*out=m->s2cr[(at-0xc00)/4];
 else if(at>=0x1800 && at<0x1820)*out=m->cba[(at-0x1800)/4];
 else if(at>=0x80000 && at<0x88000){unsigned i=(at-0x80000)/4096,off=at&4095;
  if(!off)*out=m->ctl[i];else if(off==0x34)*out=m->cidr[i];
  else if(off==4 && i==5)*out=m->actlr;else if(off==0x58 && i==5)*out=m->contextfault;
  else {assert(!"unexpected context word");return -1;}
 }else {assert(!"unexpected register");return -1;}return 0;
}
static int load64(void *arg,uint32_t at,uint64_t *out){
 struct model *m=arg;if((int)m->reads++==m->fail)return -1;
 assert(at>=0x80000 && at<0x88000 && ((at&4095)==0x20 || (at&4095)==0x28));
 *out=m->ttbr[(at-0x80000)/4096][((at&4095)-0x20)/8];return 0;
}
static struct model initial(void){
 struct model m={0};m.fail=-1;m.scr0=0x2c0406;m.actlr=0x123;
 m.smr[0]=0x80000060;m.s2cr[0]=0;m.smr[1]=0x80001234;m.s2cr[1]=1;
 m.ctl[0]=1;m.cba[0]=1;m.ttbr[0][0]=1ULL<<48;m.ttbr[0][1]=2ULL<<48;
 m.ctl[1]=1;m.cba[1]=0;m.cidr[1]=3;return m;
}
static uint64_t counter;
static void *contend(void *arg){uint32_t tag=(uint32_t)(uintptr_t)arg;
 for(unsigned i=0;i<50000;i++){while(sm8750_smmu_configuration_take(tag)){}
  assert(sm8750_smmu_configuration_owner()==tag);counter++;
  assert(!sm8750_smmu_configuration_give(tag));}return NULL;
}
int main(void){
 struct model m=initial();struct smmu_lease_io io={&m,load32,load64};struct smmu_lease_plan p;
 assert(!smmu_plan_lease(&io,0x100000,0xb6,5,&p));unsigned reads=m.reads;
 assert(p.bank==5 && p.slot==2 && p.asid==4 && p.cb==0x85000 && p.actlr==0x123);
 for(unsigned i=0;i<reads;i++){m=initial();m.fail=(int)i;memset(&p,0x55,sizeof(p));struct smmu_lease_plan old=p;
  assert(smmu_plan_lease(&io,0x100000,0xb6,5,&p)==-5);assert(!memcmp(&p,&old,sizeof(p)));}
 m=initial();m.smr[7]=0x800000b0|(15u<<16);assert(smmu_plan_lease(&io,0x100000,0xb6,5,&p)==-16);
 m=initial();m.s2cr[1]=5;assert(smmu_plan_lease(&io,0x100000,0xb6,5,&p)==-16);
 m=initial();m.ctl[5]=1;assert(smmu_plan_lease(&io,0x100000,0xb6,5,&p)==-16);
 m=initial();m.fault=2;assert(smmu_plan_lease(&io,0x100000,0xb6,5,&p)==-16);
 m=initial();m.scr0&=~0x400;assert(smmu_plan_lease(&io,0x100000,0xb6,5,&p)==-16);
 m=initial();assert(smmu_plan_lease(&io,0x85000,0xb6,5,&p)==-19);
 m=initial();m.smr[2]=0xffffffff;assert(smmu_plan_lease(&io,0x100000,0xb6,5,&p)==-19);
 m=initial();m.ttbr[0][0]=4ULL<<48;assert(!smmu_plan_lease(&io,0x100000,0xb6,5,&p) && p.asid==1);
 m=initial();m.smr[2]=0x7fff7fff;m.s2cr[2]=0x100ff;
 assert(!smmu_plan_lease(&io,0x100000,0xb6,5,&p) && p.slot==2 && p.initial_smr==0x7fff7fff && p.initial_s2cr==0x100ff);
 m=initial();m.ctl[5]=0x1000;m.s2cr[2]=0x0300006e;
 assert(!smmu_plan_lease(&io,0x100000,0xb6,5,&p) && p.initial_s2cr==0x0300006e);
 m=initial();m.contextfault=0x400;
 assert(!smmu_plan_lease(&io,0x100000,0xb6,5,&p));
 m=initial();m.contextfault=2;
 assert(smmu_plan_lease(&io,0x100000,0xb6,5,&p)==-16);
 m=initial();m.ttbr[0][0]=UINT64_MAX;assert(smmu_plan_lease(&io,0x100000,0xb6,5,&p)==-19);
 m=initial();m.cba[0]=0xffffffffu;assert(smmu_plan_lease(&io,0x100000,0xb6,5,&p)==-19);
 m=initial();m.cidr[1]=0xffffffffu;assert(smmu_plan_lease(&io,0x100000,0xb6,5,&p)==-19);
 struct smmu_stream_slot_plan extra;
 m=initial();assert(!smmu_plan_stream_slot(&io,0x100000,0xa3,2,&extra));
 unsigned slot_reads=m.reads;
 assert(extra.slot==3 && !extra.initial_smr && !extra.initial_s2cr);
 for(unsigned i=0;i<slot_reads;i++) {
  m=initial();m.fail=(int)i;memset(&extra,0x55,sizeof(extra));struct smmu_stream_slot_plan old=extra;
  assert(smmu_plan_stream_slot(&io,0x100000,0xa3,2,&extra)==-5);
  assert(!memcmp(&extra,&old,sizeof(extra)));
 }
 m=initial();m.smr[7]=0x800000a0u|(15u<<16);
 assert(smmu_plan_stream_slot(&io,0x100000,0xa3,2,&extra)==-16);
 m=initial();m.smr[2]=0x800000a3u;
 assert(smmu_plan_stream_slot(&io,0x100000,0xa3,2,&extra)==-16); // Exclusion cannot hide a collision.
 m=initial();m.smr[3]=0x7fff7fff;m.s2cr[3]=0x100ff;
 assert(!smmu_plan_stream_slot(&io,0x100000,0xa3,2,&extra) && extra.slot==3 && extra.initial_smr==0x7fff7fff && extra.initial_s2cr==0x100ff);
 m=initial();m.s2cr[3]=0x30000;
 assert(!smmu_plan_stream_slot(&io,0x100000,0xa3,2,&extra) && extra.slot==4);
 m=initial();m.smr[3]=~0u;assert(smmu_plan_stream_slot(&io,0x100000,0xa3,2,&extra)==-19);
 m=initial();m.s2cr[3]=~0u;assert(smmu_plan_stream_slot(&io,0x100000,0xa3,2,&extra)==-19);
 m=initial();m.fault=1;assert(smmu_plan_stream_slot(&io,0x100000,0xa3,2,&extra)==-16);
 m=initial();m.scr0|=1;assert(smmu_plan_stream_slot(&io,0x100000,0xa3,2,&extra)==-16);
 m=initial();assert(smmu_plan_stream_slot(&io,0xc1f,0xa3,2,&extra)==-19);
 assert(smmu_plan_stream_slot(&io,0x100000,0xa3,8,&extra)==-19);
 for(unsigned i=2;i<8;i++)m.smr[i]=0x800000d0u+i;
 assert(smmu_plan_stream_slot(&io,0x100000,0xa3,2,&extra)==-28);
 printf("PASS: additional exact stream slot, excluded-slot/masked collisions, preserved invalid fields and all %u read failures\n",slot_reads);
 assert(sm8750_smmu_configuration_take(0)==-22);assert(!sm8750_smmu_configuration_take(11));
 assert(sm8750_smmu_configuration_take(11)==-16 && sm8750_smmu_configuration_give(12)==-16);
 assert(sm8750_smmu_configuration_owner()==11);assert(!sm8750_smmu_configuration_give(11));
 pthread_t a,b;assert(!pthread_create(&a,0,contend,(void *)(uintptr_t)1));assert(!pthread_create(&b,0,contend,(void *)(uintptr_t)2));
 assert(!pthread_join(a,0) && !pthread_join(b,0));assert(counter==100000 && !sm8750_smmu_configuration_owner());
 printf("PASS: lease planner legacy/AArch64 ASIDs, SID/masked-bank conflicts, all %u read failures, disabled/global-fault/bounds refusals; 100000 contended atomic lock operations\n",reads);
}
