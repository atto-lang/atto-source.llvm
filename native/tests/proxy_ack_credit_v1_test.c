#include "atto/proxy_ack_credit_v1.h"
#include <assert.h>
#include <openssl/hmac.h>
#include <stdio.h>
#include <string.h>
static const atto_proxy_ack_keys_v1 keys={{1},{9},{2}};
static void put64(uint8_t *p,uint64_t v){for(int i=7;i>=0;i--){p[i]=(uint8_t)v;v>>=8;}}
static void frame(uint8_t f[81],uint64_t off){
    memset(f,0,81);memcpy(f,"ATTOACK1",8);memcpy(f+8,keys.session,16);put64(f+25,1);put64(f+33,1);put64(f+41,off);
    unsigned n=0;assert(HMAC(EVP_sha256(),keys.responder_key,32,f,49,f+49,&n)&&n==32);
}
int main(void){
    uint8_t f[81]; unsigned long count=0;
    for(uint64_t w=0;w<4;w++)for(unsigned code=0;code<4096;code++){
        atto_proxy_ack_credit_v1 g;assert(atto_proxy_ack_credit_init_v1(&g,&keys,0,0,1,1,w));
        uint64_t a=0,c=0,s=0;bool live=true;unsigned x=code;
        for(unsigned step=0;step<4;step++,x/=8){
            unsigned op=x%8;bool expected=false,got=false;uint64_t end=UINT64_MAX;
            if(op<2){uint64_t n=op+1;expected=live&&s==c&&s-a+n<=w;got=atto_proxy_ack_credit_admit_v1(&g,n,&end);if(expected){s+=n;assert(end==s);}else assert(end==UINT64_MAX);}
            else if(op<4){expected=live&&s!=c;got=atto_proxy_ack_credit_finish_v1(&g,s,op==2);if(expected){if(op==2)c=s;else live=false;}}
            else if(op<7){uint64_t off=op==4?0:op==5?c:s;frame(f,off);expected=live&&off>=a&&off<=c;got=atto_proxy_ack_credit_apply_v1(&g,f,81);if(expected)a=off;}
            else {atto_proxy_ack_credit_poison_v1(&g);live=false;expected=got=true;}
            assert(got==expected&&g.live==live&&g.admitted==s&&g.bounds.completed==c&&g.bounds.acknowledged==a);count++;
        }
    }
    atto_proxy_ack_credit_v1 g;uint64_t end=0;
    assert(atto_proxy_ack_credit_init_v1(&g,&keys,0,0,1,1,INT64_MAX));
    for(unsigned i=0;i<2;i++){assert(atto_proxy_ack_credit_admit_v1(&g,INT64_MAX,&end));assert(atto_proxy_ack_credit_finish_v1(&g,end,true));frame(f,end);assert(atto_proxy_ack_credit_apply_v1(&g,f,81));}
    assert(atto_proxy_ack_credit_admit_v1(&g,1,&end)&&end==UINT64_MAX);assert(!atto_proxy_ack_credit_finish_v1(&g,end-1,true));assert(!atto_proxy_ack_credit_finish_v1(&g,end-2,true));
    frame(f,end);assert(!atto_proxy_ack_credit_apply_v1(&g,f,81));assert(atto_proxy_ack_credit_finish_v1(&g,end,true));assert(!atto_proxy_ack_credit_finish_v1(&g,end,true));
    f[80]^=1;assert(!atto_proxy_ack_credit_apply_v1(&g,f,81));f[80]^=1;assert(atto_proxy_ack_credit_apply_v1(&g,f,81));assert(!atto_proxy_ack_credit_admit_v1(&g,1,&end));
    atto_proxy_ack_credit_poison_v1(&g);assert(!atto_proxy_ack_credit_apply_v1(&g,f,81));assert(!atto_proxy_ack_credit_finish_v1(&g,end,true));
    assert(!atto_proxy_ack_credit_init_v1(&g,&keys,0,0,1,1,UINT64_MAX));
    printf("%lu transitions; unsigned boundary, stale completion and invalid MAC PASS\n",count);return 0;
}
