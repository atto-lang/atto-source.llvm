/* Shared OpenSSL host witness; trusted enrollment, not durable issuance. */
#include <openssl/evp.h>
#include <stdint.h>
#include <string.h>
static const char *gold[3]={
"7753074777750a67751bd2d8a70e20a3bf19a2ea2f8147e10387ffadc89952e1f7cdca373142445573a883b0e5093b15f583dbeb5899bfbf19383d5fc3d9fc05",
"21d98602258ccc8f3c9b3ce16767d4f36bdf3473d5b233c69c4982b81cf44d5ad6df7adefdd48b87eea90ca9ea6daaccf280875d8e551d8eba84c52c60f8810d",
"a94184fcb3cda40355d35d8aab1c8f1d0b4d3a7afe2e460fcd7f2abbbb3c68ed52fbe8cc352d0258bd28746201651f68a987a1d9e3a60c0acac9dd306bf98e04"};
static size_t receipt_msg(unsigned char *out,const unsigned char *digest,const unsigned char *id,uint64_t epoch,const unsigned char *intent){
    static const char tag[]="atto-tx-prepare-receipt-v1";
    size_t n=sizeof tag;memcpy(out,tag,n);memcpy(out+n,digest,32);n+=32;memcpy(out+n,id,16);n+=16;
    for(unsigned i=0;i<8;i++)out[n+i]=(unsigned char)(epoch>>(56-8*i));
    n+=8;memcpy(out+n,intent,32);return n+32;
}
static int sign_receipt(unsigned char seed_byte,const unsigned char *m,size_t n,unsigned char sig[64],unsigned char pk[32]){
    unsigned char seed[32];memset(seed,seed_byte,32);
    EVP_PKEY *key=EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519,NULL,seed,32);
    EVP_MD_CTX *ctx=EVP_MD_CTX_new();size_t sn=64,pn=32;
    int ok=key&&ctx&&EVP_PKEY_get_raw_public_key(key,pk,&pn)==1&&pn==32&&
      EVP_DigestSignInit(ctx,NULL,NULL,NULL,key)==1&&EVP_DigestSign(ctx,sig,&sn,m,n)==1&&sn==64;
    EVP_MD_CTX_free(ctx);EVP_PKEY_free(key);return ok;
}
static int verify_receipt(const unsigned char pk[32],const unsigned char *m,size_t n,const unsigned char sig[64]){
    EVP_PKEY *key=EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519,NULL,pk,32);EVP_MD_CTX *ctx=EVP_MD_CTX_new();
    int ok=key&&ctx&&EVP_DigestVerifyInit(ctx,NULL,NULL,NULL,key)==1&&EVP_DigestVerify(ctx,sig,64,m,n)==1;
    EVP_MD_CTX_free(ctx);EVP_PKEY_free(key);return ok;
}
static int golden(const unsigned char sig[64],unsigned i){
    static const char h[]="0123456789abcdef";char s[129];
    for(unsigned j=0;j<64;j++){s[j*2]=h[sig[j]>>4];s[j*2+1]=h[sig[j]&15];}s[128]=0;return strcmp(s,gold[i])==0;
}
