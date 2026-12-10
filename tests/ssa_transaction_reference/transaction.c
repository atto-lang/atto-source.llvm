/* Standalone reference: single-threaded, valid nonaliasing output pair. */
typedef long long I;
typedef unsigned long long U;
#define MIN (-9223372036854775807LL-1)
#define MAX 9223372036854775807LL
_Static_assert(sizeof(I)==8,"i64 required");
static int mul(I a,I b,I *r) {
    U x=a<0?0-(U)a:(U)a, y=b<0?0-(U)b:(U)b;
    int neg=(a<0)!=(b<0);
    U limit=neg?(1ULL<<63):(U)MAX;
    if(x && y>limit/x) return 0;
    U bits=x*y;
    if(neg) bits=0-bits;
    __builtin_memcpy(r,&bits,8);
    return 1;
}
static int divi(I a,I b,I *r) {
    if(!b || (a==MIN && b==-1)) return 0;
    *r=a/b; return 1;
}
static I state[4];
I *buffer(void){return state;}
/* Multiply first, divide intermediate second; both public writes delayed. */
int transact(I a,I b,I c,I *out,int mutation){
    I x,y;
    if(!mul(a,b,&x)) return 0;
    if(mutation==1) out[0]=x;
    if(!divi(x,c,&y)) {
        if(mutation==2) out[1]=0;
        return 0;
    }
    out[0]=x;out[1]=y;return 1;
}
int run(I a,I b,I c,int mutation){return transact(a,b,c,state+1,mutation);}
