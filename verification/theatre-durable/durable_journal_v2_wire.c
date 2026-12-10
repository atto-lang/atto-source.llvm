/* Independent LLVM-toolchain host wire witness, not compiled Atto guest. */
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void require(int ok){if(!ok){fputs("journal wire mismatch\n",stderr);exit(1);}}
static void bytes(EVP_MD_CTX *h,const void *p,size_t n){require(EVP_DigestUpdate(h,p,n)==1);}
static void number(EVP_MD_CTX *h,uint64_t n){unsigned char b[8];for(unsigned i=0;i<8;++i)b[7-i]=(unsigned char)(n>>(8*i));bytes(h,b,8);}
static void field(EVP_MD_CTX *h,const void *p,size_t n){number(h,n);bytes(h,p,n);}
static void text(EVP_MD_CTX *h,const char *s){field(h,s,strlen(s));}
static EVP_MD_CTX *start(const char *domain){EVP_MD_CTX *h=EVP_MD_CTX_new();require(h!=NULL);require(EVP_DigestInit_ex(h,EVP_sha256(),NULL)==1);text(h,domain);return h;}
static void finish(EVP_MD_CTX *h,unsigned char out[32]){unsigned n=0;require(EVP_DigestFinal_ex(h,out,&n)==1&&n==32);EVP_MD_CTX_free(h);}
static void scope(EVP_MD_CTX *h,const char *tenant,const char *line){text(h,tenant);text(h,"a");text(h,"s");text(h,line);}
static void genesis(const char *tenant,const char *line,unsigned char out[32]){EVP_MD_CTX *h=start("atto.durable.journal.genesis.v2");scope(h,tenant,line);finish(h,out);}
static void event(const unsigned char prior[32],uint64_t v,uint32_t schema,const unsigned char *p,size_t n,unsigned char out[32]){EVP_MD_CTX *h=start("atto.durable.journal.event.v2");bytes(h,prior,32);number(h,v);number(h,schema);field(h,p,n);finish(h,out);}
static void snapshot(const unsigned char anchor[32],unsigned char out[32]){EVP_MD_CTX *h=start("atto.durable.snapshot.v2");const unsigned char state[]={0,255};scope(h,"t","line");number(h,3);number(h,1);bytes(h,anchor,32);field(h,state,sizeof state);finish(h,out);}
static void hex(const unsigned char data[32],char out[65]){static const char chars[]="0123456789abcdef";for(unsigned i=0;i<32;++i){out[2*i]=chars[data[i]>>4];out[2*i+1]=chars[data[i]&15];}out[64]=0;}
int main(void){
 unsigned char g[32],a[32],b[32],c[32],d[32];char out[65];const unsigned char abc[]={97,98,99},aa[]={0xaa},bb[]={0xbb};unsigned checks=0;
 genesis("t","line",g);event(g,1,7,abc,3,a);event(a,2,8,abc,0,b);event(b,3,9,aa,1,c);
 hex(c,out);require(strcmp(out,"e32f80ece7c131cfcad78001d6fc139d2228c38849dc20c19636e97b6e089a18")==0);++checks;
 snapshot(c,d);hex(d,out);require(strcmp(out,"a55eae846776bc9799fa7460aaa98af7b3c09bd62bb47244df70ef9268fefe02")==0);++checks;
 genesis("u","line",d);require(memcmp(g,d,32)!=0);++checks;genesis("t","other",d);require(memcmp(g,d,32)!=0);++checks;
 event(b,3,9,bb,1,d);require(memcmp(c,d,32)!=0);++checks;event(b,3,8,aa,1,d);require(memcmp(c,d,32)!=0);++checks;event(b,4,9,aa,1,d);require(memcmp(c,d,32)!=0);++checks;
 // Shared high-version canonical vectors (independent SHA-256 reference).
 event(g,UINT64_C(9007199254740992),1,abc,0,d);hex(d,out);require(strcmp(out,"343ba54007823101f33f4033c966f846d1b2bc4c56dad386cf2a71620fb04024")==0);++checks;
 event(g,UINT64_C(9007199254740993),1,abc,0,d);hex(d,out);require(strcmp(out,"f7210034d9e22ffe733da7818523cc4966a6d3e528d9453b8f3ad4463ad60f4d")==0);++checks;
 event(g,INT64_MAX,UINT32_MAX,abc,0,d);hex(d,out);require(strcmp(out,"f3d59f61919b4be12b2cc57502f0d8cf884871a188c64aaf546075011aad60f3")==0);++checks;
 memcpy(a,g,32);for(uint32_t n=1;n<=1024;++n){const unsigned char p[]={ (unsigned char)(n>>24),(unsigned char)(n>>16),(unsigned char)(n>>8),(unsigned char)n };event(a,n,1,p,4,b);require(memcmp(a,b,32)!=0);++checks;memcpy(a,b,32);}
 hex(a,out);require(strcmp(out,"a014a051a7ac540e9845405914a401be83af95c1d2566587913781ca782dda33")==0);++checks;
 printf("LLVM_JOURNAL_V2_HOST_PASS|checks=%u|chain=%s|guest_atto=0\n",checks,out);return 0;
}
