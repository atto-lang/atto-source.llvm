#include "SourceActorScalarVM.h"
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
int main(void) {
    unsigned admitted=0, rejected=0, mutant=0;
    for (uint64_t i=0;i<=8192;i++) {
        int actual=ores_scalar_direct_slot_valid(i);
        int expected=i<32;
        assert(actual==expected);
        if(actual) admitted++; else rejected++;
        if((i<8192)!=expected) mutant++;
    }
    assert(!ores_scalar_direct_slot_valid(UINT64_MAX));
    assert(!ores_scalar_direct_slot_valid(UINT64_MAX-1));
    assert(ORES_SCALAR_DIRECT_SLOTS+ORES_SCALAR_MAX_FRAMES*ORES_SCALAR_FRAME_WORDS<=ORES_SCALAR_ARENA_WORDS);
    printf("admitted=%u rejected=%u high_controls=2 mutant=%u\n",admitted,rejected,mutant);
}
