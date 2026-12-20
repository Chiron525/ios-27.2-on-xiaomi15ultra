// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared by all local apps-SMMU configuration writers. Never use an unlocked fallback.
#include <stdint.h>
static volatile uint32_t owner;
int sm8750_smmu_configuration_take(uint32_t tag){
    uint32_t expected=0;if(!tag)return -22;
    return __atomic_compare_exchange_n(&owner,&expected,tag,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)?0:-16;
}
int sm8750_smmu_configuration_give(uint32_t tag){
    uint32_t expected=tag;if(!tag)return -22;
    return __atomic_compare_exchange_n(&owner,&expected,0u,0,__ATOMIC_RELEASE,__ATOMIC_RELAXED)?0:-16;
}
uint32_t sm8750_smmu_configuration_owner(void){return __atomic_load_n(&owner,__ATOMIC_ACQUIRE);}
