/* HOST_ONLY: bounded size class census and choice, not runtime allocation. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#define N 17u
typedef struct { uint32_t live, reusable, retired; } Counts;
typedef struct { uint64_t live, reusable, retired, total; } Census;
static uint64_t bytes(unsigned i){return 56u+8u*i;}
static int census(const Counts c[N],uint64_t cap,Census *out){
    Census v={0,0,0,0};
    for(unsigned i=0;i<N;i++){
        v.live+=bytes(i)*c[i].live;
        v.reusable+=bytes(i)*c[i].reusable;
        v.retired+=bytes(i)*c[i].retired;
    }
    v.total=v.live+v.reusable+v.retired;
    if(v.total>cap)return 0;
    *out=v;return 1;
}
/* 0..16 reuse; 17..33 fresh; -1 denied. */
static int choose(const Counts c[N],unsigned request,uint64_t cap,uint64_t tail){
    Census v;
    if(request>=N||!census(c,cap,&v))return -1;
    for(unsigned i=request;i<N;i++)if(c[i].reusable)return (int)i;
    return bytes(request)<=cap-v.total&&bytes(request)<=tail?(int)(N+request):-1;
}
int main(void){
    uint64_t cases=0,reuse=0,fresh=0,deny=0;
    for(uint32_t mask=0;mask<(1u<<N);mask++){
        Counts c[N]={{0}};uint64_t total=0;
        for(unsigned i=0;i<N;i++){
            c[i].reusable=(mask>>i)&1u;
            c[i].live=(i%3u==0);c[i].retired=(i%5u==0);
            total+=bytes(i)*(c[i].reusable+c[i].live+c[i].retired);
        }
        for(unsigned req=0;req<N;req++){
            int best=-1;
            for(unsigned i=N;i-- > req;)if(mask&(1u<<i))best=(int)i;
            for(unsigned mode=0;mode<3;mode++){
                uint64_t cap=total+(mode?bytes(req):0),tail=mode==2?bytes(req):0;
                int expected=best>=0?best:(mode==2?(int)(N+req):-1);
                int actual=choose(c,req,cap,tail);
                assert(actual==expected);cases++;
                if(actual<0)deny++;else if(actual<(int)N)reuse++;else fresh++;
            }
        }
        assert(choose(c,0,total-1,UINT64_MAX)==-1);
    }
    Counts max[N];for(unsigned i=0;i<N;i++)max[i]=(Counts){UINT32_MAX,UINT32_MAX,UINT32_MAX};
    Census v;assert(census(max,UINT64_MAX,&v));assert(v.total==UINT64_C(26285199845400));
    assert(choose(max,N,UINT64_MAX,UINT64_MAX)==-1);
    printf("PASS cases=%llu reuse=%llu fresh=%llu denied=%llu\n",(unsigned long long)cases,(unsigned long long)reuse,(unsigned long long)fresh,(unsigned long long)deny);
}
