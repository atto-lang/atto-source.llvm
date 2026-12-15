/* Host-only wire witness for JS settled publication fixture; not Atto lowering. */
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void require(int ok){if(!ok){fputs("settlement publication mismatch\n",stderr);exit(1);}}
static void hash(const void *p,size_t n,unsigned char out[32]){unsigned len=0;require(EVP_Digest(p,n,out,&len,EVP_sha256(),NULL)==1&&len==32);}
static int sign_fixture(unsigned char i,const unsigned char *m,size_t n,unsigned char sig[64],unsigned char pub[32]){
    unsigned char seed[32];memset(seed,i,32);size_t sn=64,pn=32;
    EVP_PKEY *k=EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519,NULL,seed,32);EVP_MD_CTX *ctx=EVP_MD_CTX_new();
    int ok=k&&ctx&&EVP_PKEY_get_raw_public_key(k,pub,&pn)==1&&pn==32&&EVP_DigestSignInit(ctx,NULL,NULL,NULL,k)==1&&EVP_DigestSign(ctx,sig,&sn,m,n)==1&&sn==64;
    EVP_MD_CTX_free(ctx);EVP_PKEY_free(k);return ok;
}
static int verify_sig(const unsigned char pub[32],const unsigned char *m,size_t n,const unsigned char sig[64]){
    EVP_PKEY *k=EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519,NULL,pub,32);EVP_MD_CTX *ctx=EVP_MD_CTX_new();
    int ok=k&&ctx&&EVP_DigestVerifyInit(ctx,NULL,NULL,NULL,k)==1&&EVP_DigestVerify(ctx,sig,64,m,n)==1;
    EVP_MD_CTX_free(ctx);EVP_PKEY_free(k);return ok;
}
typedef struct {unsigned char plan[32],event[32],digest[32];} Scope;
static size_t settlement(unsigned char m[160],const Scope *s,unsigned char id){
    static const char tag[]="atto-fixture-settled-v1";size_t n=sizeof tag;
    memcpy(m,tag,n);memcpy(m+n,s->plan,32);n+=32;memcpy(m+n,s->event,32);n+=32;memcpy(m+n,s->digest,32);n+=32;
    memset(m+n,id,16);n+=16;uint64_t e=UINT64_C(9007199254740993);for(unsigned i=0;i<8;i++)m[n+i]=(unsigned char)(e>>(56-8*i));return n+8;
}
static size_t publication(unsigned char m[160],const Scope *s,const unsigned char proof[192]){
    static const char tag[]="atto-fixture-publication-v1";size_t n=sizeof tag;
    memcpy(m,tag,n);memcpy(m+n,s->plan,32);n+=32;memcpy(m+n,s->event,32);n+=32;memcpy(m+n,s->digest,32);n+=32;
    hash(proof,192,m+n);return n+32;
}
static int admit(const Scope *s,const unsigned char *proof,size_t n,const unsigned char *sig,size_t sn,const unsigned char keys[4][32]){
    if(n!=192||sn!=64)return 0;
    unsigned char m[160];for(unsigned i=0;i<3;i++){size_t len=settlement(m,s,(unsigned char)(i+1));if(!verify_sig(keys[i],m,len,proof+64*i))return 0;}
    size_t len=publication(m,s,proof);return verify_sig(keys[3],m,len,sig);
}
int main(void){
    Scope s;unsigned char m[160],proof[192],sig[64],keys[4][32],tmp[32],both[256],digest[32];char hex[65];
    static const char plan[]="fixture committed plan",payload[]="committed transfer",tag[]="atto-fixture-event-v1";
    hash(plan,sizeof plan-1,s.plan);hash(payload,sizeof payload-1,s.digest);memcpy(m,tag,sizeof tag);memcpy(m+sizeof tag,s.plan,32);hash(m,sizeof tag+32,s.event);
    for(unsigned i=0;i<3;i++){size_t n=settlement(m,&s,(unsigned char)(i+1));require(sign_fixture((unsigned char)(i+1),m,n,proof+64*i,keys[i]));}
    size_t n=publication(m,&s,proof);require(sign_fixture(9,m,n,sig,keys[3]));
    memcpy(both,proof,192);memcpy(both+192,sig,64);hash(both,sizeof both,digest);
    for(unsigned i=0;i<32;i++){hex[2*i]="0123456789abcdef"[digest[i]>>4];hex[2*i+1]="0123456789abcdef"[digest[i]&15];}hex[64]=0;
    require(!strcmp(hex,"cb846483173fb41f6477f93d9555a0776927dd60a21460c5ccdc6ec70c4447cb"));
    require(admit(&s,proof,192,sig,64,keys));
    for(unsigned bit=0;bit<512;bit++){
        unsigned char bad[64],altered[192];memcpy(bad,sig,64);bad[bit/8]^=(unsigned char)(1u<<(bit%8));require(!admit(&s,proof,192,bad,64,keys));
        for(unsigned part=0;part<3;part++){
            memcpy(altered,proof,192);altered[part*64+bit/8]^=(unsigned char)(1u<<(bit%8));n=publication(m,&s,altered);require(sign_fixture(9,m,n,bad,tmp));require(!admit(&s,altered,192,bad,64,keys));
        }
    }
    unsigned char bad[64],duplicate[192];n=publication(m,&s,proof);require(sign_fixture(1,m,n,bad,tmp));require(!admit(&s,proof,192,bad,64,keys));
    require(!admit(&s,proof,128,sig,64,keys));memcpy(duplicate,proof,192);memcpy(duplicate+64,proof,64);n=publication(m,&s,duplicate);require(sign_fixture(9,m,n,bad,tmp));require(!admit(&s,duplicate,192,bad,64,keys));
    unsigned char *scopes[]={s.plan,s.event,s.digest};
    for(unsigned i=0;i<3;i++){scopes[i][0]^=1;n=publication(m,&s,proof);require(sign_fixture(9,m,n,bad,tmp));require(!admit(&s,proof,192,bad,64,keys));scopes[i][0]^=1;}
    require(admit(&s,proof,192,sig,64,keys));
    puts("LLVM_SETTLED_PUBLICATION_PASS golden=1 bitflips=2048 duplicate=1 wrong_scope=3 wrong_key=1 guest_atto=0");return 0;
}
