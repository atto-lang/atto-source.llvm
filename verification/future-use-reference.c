/* HOST_ONLY: four-node directed graph future-use closure. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
static unsigned solve(uint32_t graph,unsigned seed){
    unsigned live=seed,previous;
    do {
        previous=live;
        for(unsigned i=0;i<4;i++)if(((graph>>(4*i))&15u)&live)live|=1u<<i;
    } while(live!=previous);
    return live;
}
static int oracle(uint32_t graph,unsigned seed,unsigned root){
    unsigned q[4]={root},head=0,tail=1,seen=1u<<root;
    while(head<tail){
        unsigned node=q[head++];
        if(seed&(1u<<node))return 1;
        for(unsigned j=0;j<4;j++)if((graph&(1u<<(4*node+j)))&&!(seen&(1u<<j))){
            seen|=1u<<j;assert(tail<4);q[tail++]=j;
        }
    }
    return 0;
}
int main(void){
    uint64_t cases=0,positive=0;
    for(uint32_t graph=0;graph<65536;graph++)for(unsigned seed=0;seed<16;seed++){
        unsigned live=solve(graph,seed);
        for(unsigned root=0;root<4;root++){
            int actual=(live&(1u<<root))!=0;
            assert(actual==oracle(graph,seed,root));cases++;positive+=(unsigned)actual;
        }
    }
    assert(solve((1u<<1)|(1u<<6),4)==7); /* transitive use */
    assert(solve(1u<<3,8)==9); /* cancellation-only successor */
    printf("PASS cases=%llu positive=%llu\n",(unsigned long long)cases,(unsigned long long)positive);
}
