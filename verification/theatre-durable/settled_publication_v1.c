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

/* Host witness for the fixed Raft reservation authority v2. */
static size_t reservation_message(unsigned char m[160],const char *scope,unsigned id,unsigned read,const char *decision){
    int n=snprintf((char*)m,160,"atto-reservation-reference-v2/%s/%u/%u/%s",scope,id,read,decision);require(n>0&&n<160);return (size_t)n;
}
static int reservation_certificate(const char *scope,unsigned id,unsigned read,const char *decision,const unsigned char keys[5][32],const unsigned *voters,const unsigned char votes[5][64],unsigned count){
    if(strlen(scope)!=64||id>1||read<1||read>3||(strcmp(decision,"commit")&&strcmp(decision,"abort"))||count<3||count>5)return 0;
    unsigned seen=0;unsigned char m[160];size_t n=reservation_message(m,scope,id,read,decision);
    for(unsigned i=0;i<count;i++){unsigned v=voters[i];if(v<1||v>5||(seen&(1u<<(v-1))))return 0;seen|=1u<<(v-1);if(!verify_sig(keys[v-1],m,n,votes[i]))return 0;}return 1;
}
static void reservation_certificate_test(void){
    static const char scope[]="f5a5c89b9dc480de4742fc69e22dbebd441ffe8548da5c73d8cff2af2ce03a61",foreign[]="0000000000000000000000000000000000000000000000000000000000000000";
    unsigned char keys[5][32],all[5][64],votes[5][64],m[160],tmp[32];unsigned voters[5];char hex[129];
    size_t n=reservation_message(m,scope,0,3,"commit");
    for(unsigned i=0;i<5;i++)require(sign_fixture((unsigned char)(i+1),m,n,all[i],keys[i]));
    for(unsigned i=0;i<64;i++){hex[2*i]="0123456789abcdef"[all[0][i]>>4];hex[2*i+1]="0123456789abcdef"[all[0][i]&15];}hex[128]=0;
    require(!strcmp(hex,"3cd0f806079bfe410edfc9f80325e50bd2f34c29498022067edd017ac4bb73ce8c41620ad6d1ed899f23cd827d8edf1bf5dc7a7fa37669d33bdebc25342b2703"));
    for(unsigned mask=0;mask<32;mask++){unsigned k=0;for(unsigned i=0;i<5;i++)if(mask&(1u<<i)){voters[k]=i+1;memcpy(votes[k++],all[i],64);}require(reservation_certificate(scope,0,3,"commit",keys,voters,votes,k)==(k>=3));}
    for(unsigned i=0;i<3;i++){voters[i]=i+1;memcpy(votes[i],all[i],64);}
    require(!reservation_certificate(foreign,0,3,"commit",keys,voters,votes,3));
    require(!reservation_certificate(scope,1,3,"commit",keys,voters,votes,3));
    require(!reservation_certificate(scope,0,2,"commit",keys,voters,votes,3));
    require(!reservation_certificate(scope,0,3,"abort",keys,voters,votes,3));
    voters[1]=1;require(!reservation_certificate(scope,0,3,"commit",keys,voters,votes,3));voters[1]=2;
    for(unsigned bit=0;bit<512;bit++){votes[1][bit/8]^=(unsigned char)(1u<<(bit%8));require(!reservation_certificate(scope,0,3,"commit",keys,voters,votes,3));votes[1][bit/8]^=(unsigned char)(1u<<(bit%8));}
    n=reservation_message(m,scope,0,3,"abort");for(unsigned i=0;i<3;i++)require(sign_fixture((unsigned char)(i+1),m,n,votes[i],tmp));
    require(reservation_certificate(scope,0,3,"abort",keys,voters,votes,3));require(!reservation_certificate(scope,0,3,"commit",keys,voters,votes,3));
    puts("RESERVATION_INSTANCE_CERTIFICATE_PASS subsets=32 bitflips=512 cross_scope=4 abort=1 guest_atto=0");
}
int main(void){
    reservation_certificate_test();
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
