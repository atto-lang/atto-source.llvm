/* Freestanding, no imports, independent unsigned-magnitude division oracle.
 * The same linked Atto object is exercised inside Wasmtime and Node. */
#include <stdint.h>
extern int32_t oreslang_scalar_entry(int64_t,int64_t,int64_t,int64_t,int64_t*);
static uint64_t magnitude(int64_t x) {
    return x<0 ? UINT64_C(0)-(uint64_t)x : (uint64_t)x;
}
static int overflow_mul(int64_t a,int64_t b){
    uint64_t x=magnitude(a), y=magnitude(b);
    uint64_t limit=((a<0)!=(b<0)) ? UINT64_C(9223372036854775808) : (uint64_t)INT64_MAX;
    return y!=0 && x>limit/y;
}
int32_t verify(void) {
    static const int64_t edge[]={INT64_MIN,INT64_MIN+1,-3037000500LL,-3037000499LL,-2,-1,0,1,2,3037000499LL,3037000500LL,INT64_MAX-1,INT64_MAX};
    static const int64_t sentinel[]={INT64_MIN,73,INT64_MAX};
    unsigned n[4]={0};
    for(unsigned i=0;i<13;i++)for(unsigned j=0;j<13;j++)
    for(unsigned k=0;k<13;k++)for(unsigned p=0;p<3;p++){
        int64_t a=edge[i], b=edge[j], d=edge[k], prior=sentinel[p],out=prior,expected=prior;
        int32_t rc=0; unsigned route=0;
        if(overflow_mul(a,b)){expected=73;route=1;}
        else {
            int64_t product=a*b;
            if(d==0){rc=2;route=2;}
            else if(product==INT64_MIN && d==-1){expected=73;route=3;}
            else expected=product/d;
        }
        if(oreslang_scalar_entry(a,b,d,0,&out)!=rc || out!=expected)return -1;
        n[route]++;
    }
    if(n[0]!=3558||n[1]!=2730||n[2]!=297||n[3]!=6)return -2;
    return 6591;
}
