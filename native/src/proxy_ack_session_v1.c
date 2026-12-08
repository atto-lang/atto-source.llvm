#include "atto/proxy_ack_session_v1.h"
#include <openssl/crypto.h>
#include <string.h>
static bool nz(const uint8_t *p,size_t n){uint8_t v=0;for(size_t i=0;i<n;i++)v|=p[i];return v!=0;}
static bool valid_slot(const atto_proxy_ack_session_v1 *s,size_t i){return s&&i<s->limit&&s->slots[i].used;}
bool atto_proxy_ack_session_init_v1(atto_proxy_ack_session_v1 *s,const atto_proxy_ack_keys_v1 *k,uint8_t r,size_t lim,uint64_t b){
    if(!s||!k||r>1||!lim||lim>ATTO_PROXY_ACK_SLOTS_V1||b>INT64_MAX||!nz(k->session,16)||!nz(k->initiator_key,32)||!nz(k->responder_key,32)||CRYPTO_memcmp(k->initiator_key,k->responder_key,32)==0)return false;
    memset(s,0,sizeof *s);s->keys=*k;s->role=r;s->limit=lim;s->budget=b;s->active=ATTO_PROXY_ACK_SLOTS_V1;return true;
}
bool atto_proxy_ack_session_open_v1(atto_proxy_ack_session_v1 *s,uint8_t d,uint64_t id,uint64_t inc,uint64_t w,size_t *out){
    if(!s||!out||s->poisoned||d>1||!id||inc<=s->high||w>s->budget)return false;
    size_t free_slot=s->limit;
    for(size_t i=0;i<s->limit;i++){const atto_proxy_ack_slot_v1 *v=&s->slots[i];if(v->used&&v->bounds.direction==d&&v->bounds.id==id)return false;if(!v->used&&free_slot==s->limit)free_slot=i;}
    if(free_slot==s->limit)return false;
    s->slots[free_slot]=(atto_proxy_ack_slot_v1){{d,id,inc,0,0},0,w,true};s->high=inc;*out=free_slot;return true;
}
bool atto_proxy_ack_session_admit_v1(atto_proxy_ack_session_v1 *s,size_t i,uint64_t n,atto_proxy_ack_send_v1 *out){
    if(!valid_slot(s,i)||!out||s->poisoned||s->active!=ATTO_PROXY_ACK_SLOTS_V1||!n)return false;
    atto_proxy_ack_slot_v1 *v=&s->slots[i];
    if(n>v->window-(v->admitted-v->bounds.acknowledged)||n>s->budget-s->debt||n>UINT64_MAX-v->admitted)return false;
    v->admitted+=n;s->debt+=n;s->active=i;
    *out=(atto_proxy_ack_send_v1){.owner=s,.incarnation=v->bounds.incarnation,.end=v->admitted,.slot=i};memcpy(out->session,s->keys.session,16);return true;
}
void atto_proxy_ack_session_poison_v1(atto_proxy_ack_session_v1 *s){if(s){s->poisoned=true;OPENSSL_cleanse(s->keys.initiator_key,32);OPENSSL_cleanse(s->keys.responder_key,32);}}
bool atto_proxy_ack_session_finish_v1(atto_proxy_ack_session_v1 *s,const atto_proxy_ack_send_v1 *p,bool success){
    if(!s||!p||p->owner!=s||!valid_slot(s,p->slot)||s->active!=p->slot||CRYPTO_memcmp(p->session,s->keys.session,16)!=0)return false;
    atto_proxy_ack_slot_v1 *v=&s->slots[p->slot];if(p->incarnation!=v->bounds.incarnation||p->end!=v->admitted||p->end==v->bounds.completed)return false;
    if(success)v->bounds.completed=p->end;else atto_proxy_ack_session_poison_v1(s);
    s->active=ATTO_PROXY_ACK_SLOTS_V1;return true;
}
bool atto_proxy_ack_session_apply_v1(atto_proxy_ack_session_v1 *s,size_t i,const uint8_t *frame,size_t n){
    if(!valid_slot(s,i)||s->poisoned)return false;
    atto_proxy_ack_slot_v1 *v=&s->slots[i];uint64_t x;
    if(!atto_proxy_ack_verify_v1(frame,n,&s->keys,s->role,&v->bounds,&x))return false;
    s->debt-=x-v->bounds.acknowledged;v->bounds.acknowledged=x;return true;
}
bool atto_proxy_ack_session_confirm_close_v1(atto_proxy_ack_session_v1 *s){if(!s||!s->poisoned)return false;s->closed=true;return true;}
bool atto_proxy_ack_session_retire_v1(atto_proxy_ack_session_v1 *s,size_t i){
    if(!valid_slot(s,i)||!s->closed||s->active==i)return false;
    atto_proxy_ack_slot_v1 *v=&s->slots[i];s->debt-=v->admitted-v->bounds.acknowledged;memset(v,0,sizeof *v);return true;
}
