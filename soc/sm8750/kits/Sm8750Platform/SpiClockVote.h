// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adopt QUP1 SE0 or SE4 apps votes. Uses the shared GCC word lock; no unlocked fallback.
#pragma once
#include "PeripheralIO.h"
static inline int sm8750_spi_clock_vote_engine(const struct peripheral_io *gcc,unsigned engine,
                                              uint32_t *before,uint32_t *after){
    if(engine!=0 && engine!=4)return -22;
    const uint32_t votes=(15u<<18)|(1u<<(22+engine));
    if(!gcc || !gcc->read || !gcc->write || !gcc->delay || !before || !after)return -22;
    *before=*after=peripheral_read(gcc,SM8750_GCC_VOTE);
    if(*before==0xffffffffu)return -19;
    if((*before&votes)==votes)return 0;
    uint32_t waits=0;
    if(sm8750_gcc_vote_take(gcc,SM8750_GCC_OWNER_TOUCH,&waits))return -16;
    uint32_t current=peripheral_read(gcc,SM8750_GCC_VOTE);
    if(current==0xffffffffu){sm8750_gcc_vote_give(SM8750_GCC_OWNER_TOUCH);return -19;}
    *before=current;
    if((current&votes)!=votes)
        peripheral_write(gcc,SM8750_GCC_VOTE,current|votes);
    *after=peripheral_read(gcc,SM8750_GCC_VOTE);
    sm8750_gcc_vote_give(SM8750_GCC_OWNER_TOUCH);
    return (*after!=0xffffffffu && (*after&votes)==votes && (*after&current)==current)?0:-5;
}

// Existing callers select SE4. Boards with SE0 must name that engine.
static inline int sm8750_spi_clock_vote(const struct peripheral_io *gcc,uint32_t *before,uint32_t *after){
    return sm8750_spi_clock_vote_engine(gcc,4,before,after);
}
