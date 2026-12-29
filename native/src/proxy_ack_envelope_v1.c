#include "atto/proxy_ack_envelope_v1.h"
#include <openssl/crypto.h>
#include <openssl/hmac.h>
static bool nonzero(const uint8_t *p, size_t n) {
    uint8_t v=0; for(size_t i=0;i<n;i++) v|=p[i]; return v!=0;
}
static uint64_t be64(const uint8_t *p) {
    uint64_t v=0; for(size_t i=0;i<8;i++) v=(v<<8)|p[i]; return v;
}
bool atto_proxy_ack_verify_v1(const uint8_t *frame, size_t length,
    const atto_proxy_ack_keys_v1 *keys, uint8_t local_role,
    const atto_proxy_ack_bounds_v1 *bounds, uint64_t *offset) {
    static const uint8_t domain[8]={'A','T','T','O','A','C','K','1'};
    if(!frame||length!=ATTO_PROXY_ACK_SIZE_V1||!keys||!bounds||!offset||local_role>1||
       !nonzero(keys->session,16)||!nonzero(keys->initiator_key,32)||!nonzero(keys->responder_key,32)||
       CRYPTO_memcmp(keys->initiator_key,keys->responder_key,32)==0||bounds->direction>1||
       bounds->id==0||bounds->incarnation==0||bounds->acknowledged>bounds->completed) return false;
    if(CRYPTO_memcmp(frame,domain,8)!=0||CRYPTO_memcmp(frame+8,keys->session,16)!=0||
       frame[24]!=bounds->direction||be64(frame+25)!=bounds->id||be64(frame+33)!=bounds->incarnation) return false;
    const uint8_t *peer=local_role==0?keys->responder_key:keys->initiator_key;
    uint8_t tag[32]={0}; unsigned int n=0;
    bool valid=HMAC(EVP_sha256(),peer,32,frame,49,tag,&n)!=NULL&&n==32&&CRYPTO_memcmp(tag,frame+49,32)==0;
    OPENSSL_cleanse(tag,sizeof tag);
    if(!valid) return false;
    uint64_t candidate=be64(frame+41);
    if(candidate<bounds->acknowledged||candidate>bounds->completed) return false;
    *offset=candidate;
    return true;
}
