#include "atto/proxy_ack_credit_v1.h"
#include <openssl/crypto.h>
static bool nonzero(const uint8_t *p, size_t n) {
    uint8_t v=0; for(size_t i=0;i<n;i++) v|=p[i]; return v!=0;
}
bool atto_proxy_ack_credit_init_v1(atto_proxy_ack_credit_v1 *g,
    const atto_proxy_ack_keys_v1 *keys, uint8_t role, uint8_t direction,
    uint64_t id, uint64_t incarnation, uint64_t window) {
    if(!g||!keys||role>1||direction>1||!id||!incarnation||window>INT64_MAX||
       !nonzero(keys->session,16)||!nonzero(keys->initiator_key,32)||!nonzero(keys->responder_key,32)||
       CRYPTO_memcmp(keys->initiator_key,keys->responder_key,32)==0) return false;
    atto_proxy_ack_credit_v1 next={0};
    next.keys=*keys; next.bounds=(atto_proxy_ack_bounds_v1){direction,id,incarnation,0,0};
    next.local_role=role; next.window=window; next.live=true;
    *g=next; OPENSSL_cleanse(&next,sizeof next); return true;
}
bool atto_proxy_ack_credit_admit_v1(atto_proxy_ack_credit_v1 *g, uint64_t n, uint64_t *end) {
    if(!g||!end||!g->live||!n||g->admitted!=g->bounds.completed||
       n>g->window-(g->admitted-g->bounds.acknowledged)||n>UINT64_MAX-g->admitted) return false;
    g->admitted+=n; *end=g->admitted; return true;
}
void atto_proxy_ack_credit_poison_v1(atto_proxy_ack_credit_v1 *g) {
    if(g){g->live=false; OPENSSL_cleanse(&g->keys,sizeof g->keys);}
}
bool atto_proxy_ack_credit_finish_v1(atto_proxy_ack_credit_v1 *g, uint64_t end, bool success) {
    if(!g||!g->live||end!=g->admitted||end==g->bounds.completed) return false;
    if(success) g->bounds.completed=end;
    else atto_proxy_ack_credit_poison_v1(g);
    return true;
}
bool atto_proxy_ack_credit_apply_v1(atto_proxy_ack_credit_v1 *g, const uint8_t *frame, size_t n) {
    uint64_t offset;
    if(!g||!g->live||!atto_proxy_ack_verify_v1(frame,n,&g->keys,g->local_role,&g->bounds,&offset)) return false;
    g->bounds.acknowledged=offset; return true;
}
