#include "atto/proxy_ack_envelope_v1.h"
#include <assert.h>
#include <openssl/hmac.h>
#include <stdio.h>
#include <string.h>
static void put64(uint8_t *p,uint64_t v){for(int i=7;i>=0;i--){p[i]=(uint8_t)v;v>>=8;}}
static void make(uint8_t f[81],const uint8_t sid[16],const uint8_t key[32],uint8_t d,uint64_t id,uint64_t inc,uint64_t off){
    memcpy(f,"ATTOACK1",8);memcpy(f+8,sid,16);f[24]=d;put64(f+25,id);put64(f+33,inc);put64(f+41,off);
    unsigned n=0;assert(HMAC(EVP_sha256(),key,32,f,49,f+49,&n)!=NULL&&n==32);
}
static void reject(const uint8_t *f,size_t n,const atto_proxy_ack_keys_v1 *k,uint8_t r,const atto_proxy_ack_bounds_v1 *b){
    uint64_t out=UINT64_C(0xfeedfacecafebeef);assert(!atto_proxy_ack_verify_v1(f,n,k,r,b,&out));assert(out==UINT64_C(0xfeedfacecafebeef));
}
int main(void){
    atto_proxy_ack_keys_v1 k={{1},{9},{2}};atto_proxy_ack_bounds_v1 b={0,1,1,3,0};uint8_t good[81],m[82];uint64_t out;
    make(good,k.session,k.responder_key,0,1,1,3);char hex[163];for(size_t i=0;i<81;i++)snprintf(hex+2*i,3,"%02x",(unsigned)good[i]);
    assert(strcmp(hex,"4154544f41434b3101000000000000000000000000000000000000000000000001000000000000000100000000000000037d70ca4409b849b21ed9faebb80c31e96c127c393b21d7e44d46c11271573afa")==0);
    for(unsigned cycle=0;cycle<100;cycle++){
        assert(atto_proxy_ack_verify_v1(good,81,&k,0,&b,&out)&&out==3);
        for(size_t i=0;i<81;i++)for(unsigned j=0;j<8;j++){memcpy(m,good,81);m[i]^=(uint8_t)(1u<<j);reject(m,81,&k,0,&b);}
        for(size_t n=0;n<81;n++)reject(good,n,&k,0,&b);
        memcpy(m,good,81);m[81]=0;reject(m,82,&k,0,&b);
        make(m,k.session,k.initiator_key,0,1,1,3);reject(m,81,&k,0,&b);assert(atto_proxy_ack_verify_v1(m,81,&k,1,&b,&out)&&out==3);reject(good,81,&k,1,&b);
        make(m,k.session,k.responder_key,1,1,1,3);reject(m,81,&k,0,&b);
        make(m,k.session,k.responder_key,0,2,1,3);reject(m,81,&k,0,&b);
        make(m,k.session,k.responder_key,0,1,2,3);reject(m,81,&k,0,&b);
        make(m,k.session,k.responder_key,0,1,1,4);reject(m,81,&k,0,&b);
        atto_proxy_ack_keys_v1 old=k;old.session[0]=8;make(m,old.session,k.responder_key,0,1,1,3);reject(m,81,&k,0,&b);
        make(m,k.session,k.responder_key,0,1,1,UINT64_MAX);reject(m,81,&k,0,&b);
        atto_proxy_ack_bounds_v1 stale=b;stale.acknowledged=3;make(m,k.session,k.responder_key,0,1,1,2);reject(m,81,&k,0,&stale);assert(atto_proxy_ack_verify_v1(good,81,&k,0,&stale,&out)&&out==3);
        atto_proxy_ack_bounds_v1 max={1,UINT64_MAX,UINT64_MAX,UINT64_MAX,UINT64_MAX-1};make(m,k.session,k.responder_key,1,UINT64_MAX,UINT64_MAX,UINT64_MAX);assert(atto_proxy_ack_verify_v1(m,81,&k,0,&max,&out)&&out==UINT64_MAX);
        reject(good,81,&k,2,&b);reject(NULL,81,&k,0,&b);reject(good,81,NULL,0,&b);reject(good,81,&k,0,NULL);assert(!atto_proxy_ack_verify_v1(good,81,&k,0,&b,NULL));
        old=k;memcpy(old.initiator_key,old.responder_key,32);reject(good,81,&old,0,&b);old=k;memset(old.initiator_key,0,32);reject(good,81,&old,0,&b);
    }
    puts("64800 single-bit rejects; 9100 wire/state rejects; 700 invalid configuration/pointer rejects; output preservation and unsigned boundary checks PASS");return 0;
}
