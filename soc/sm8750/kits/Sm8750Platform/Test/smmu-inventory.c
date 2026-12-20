#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../SmmuInventory.h"
struct fixture {uint32_t id0,id1,smr[4],s2cr[4],ctl[4];unsigned reads;int fail;};
static int read_model(void *arg,uint32_t off,uint32_t *out){
 struct fixture *m=arg;unsigned n=m->reads++;if((int)n==m->fail)return -1;
 if(off==0x20)*out=m->id0;else if(off==0x24)*out=m->id1;else if(off==0x28)*out=0x5111;
 else if(off==0)*out=0x406;else if(off==0x48)*out=0;
 else if(off>=0x800 && off<0x810)*out=m->smr[(off-0x800)/4];
 else if(off>=0xc00 && off<0xc10)*out=m->s2cr[(off-0xc00)/4];
 else if(off>=0x80000 && off<0x84000 && !(off&4095))*out=m->ctl[(off-0x80000)/4096];
 else {assert(!"unexpected register offset");return -1;}
 return 0;
}
static struct fixture initial(unsigned exids){
 struct fixture f={0};f.id0=(1u<<27)|(15u<<9)|(exids?256:0)|4;f.id1=0x60000004;f.fail=-1;
 // Exact SID b6, masked range b0-bf, and one foreign live bank reference.
 f.smr[0]=0xb6|(exids?0:0x80000000);f.s2cr[0]=0|(exids?0x400:0);
 f.smr[1]=0xb0|(15u<<16)|(exids?0:0x80000000);f.s2cr[1]=1|(exids?0x400:0);
 f.smr[2]=0x100|(exids?0:0x80000000);f.s2cr[2]=2|(exids?0x400:0);
 f.s2cr[3]=0x20000;f.ctl[1]=1;return f;
}
int main(void){
 for(unsigned exids=0;exids<2;exids++){
  struct fixture f=initial(exids);struct smmu_inventory_io io={&f,read_model};struct smmu_inventory r;
  assert(!smmu_inventory_read(&io,0x100000,0xb6,&r));assert(f.reads==17);
  assert(r.matching==2 && r.active_routes==3 && r.fault_slots==1 && r.first_fault_slot==3);
  assert(r.disabled_unreferenced==1 && r.first_bank==3 && r.cb_offset==0x80000);
  for(int fail=0;fail<17;fail++){
   f=initial(exids);f.fail=fail;memset(&r,0x55,sizeof(r));struct smmu_inventory old=r;
   assert(smmu_inventory_read(&io,0x100000,0xb6,&r)==-5);assert(!memcmp(&r,&old,sizeof(r)));
  }
  f=initial(exids);f.s2cr[3]=0;assert(!smmu_inventory_read(&io,0x100000,0xb6,&r));assert(!r.fault_slots && r.first_fault_slot==~0u);
  f=initial(exids);f.s2cr[0]=(exids?0x400:0)|99;assert(smmu_inventory_read(&io,0x100000,0xb6,&r)==-19);
  f=initial(exids);f.ctl[3]=0xffffffff;assert(smmu_inventory_read(&io,0x100000,0xb6,&r)==-19);
  f=initial(exids);f.smr[3]=0xffffffff;assert(smmu_inventory_read(&io,0x100000,0xb6,&r)==-19);
  f=initial(exids);assert(smmu_inventory_read(&io,0x80000,0xb6,&r)==-19);
  f=initial(exids);f.id1|=0x80000000;assert(smmu_inventory_read(&io,0x100000,0xb6,&r)==-19);
 }
 puts("SMMU inventory: legacy/EXIDS, masked conflicts, foreign banks, invalid slots, bounds and all 34 read failures passed");
}
