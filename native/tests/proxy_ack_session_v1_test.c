#include "atto/proxy_ack_session_v1.h"
#include <assert.h>
#include <openssl/hmac.h>
#include <stdio.h>
#include <string.h>
static const atto_proxy_ack_keys_v1 keys={{1},{9},{2}};
static void put(uint8_t *p,uint64_t v){for(int j=7;j>=0;j--){p[j]=(uint8_t)v;v>>=8;}}
static void frame(uint8_t f[81],size_t i,uint64_t x){memset(f,0,81);memcpy(f,"ATTOACK1",8);memcpy(f+8,keys.session,16);f[24]=(uint8_t)i;put(f+25,1);put(f+33,i+1);put(f+41,x);unsigned n=0;assert(HMAC(EVP_sha256(),keys.responder_key,32,f,49,f+49,&n)&&n==32);}
int main(void){uint8_t f[81];unsigned long steps=0;
 for(uint64_t budget=0;budget<4;budget++)for(unsigned code=0;code<65536;code++){
  atto_proxy_ack_session_v1 g;size_t h[2];atto_proxy_ack_send_v1 p[2]={{0}};assert(atto_proxy_ack_session_init_v1(&g,&keys,0,2,budget));assert(atto_proxy_ack_session_open_v1(&g,0,1,1,budget,&h[0]));assert(atto_proxy_ack_session_open_v1(&g,1,1,2,budget,&h[1]));
  uint64_t a[2]={0},c[2]={0},s[2]={0};bool used[2]={true,true},poison=false,closed=false;int active=-1;unsigned x=code;
  for(unsigned j=0;j<4;j++,x/=16){unsigned op=x%16,i=op/8,k=op%8;bool want=false,got=false;uint64_t debt=s[0]-a[0]+s[1]-a[1];
   if(k==0){want=used[i]&&!poison&&active<0&&debt<budget;got=atto_proxy_ack_session_admit_v1(&g,h[i],1,&p[i]);if(want){s[i]++;active=(int)i;}}
   if(k==1||k==2){want=active==(int)i;got=atto_proxy_ack_session_finish_v1(&g,&p[i],k==1);if(want){if(k==1)c[i]=s[i];else poison=true;active=-1;}}
   if(k==3||k==4){uint64_t off=k==3?c[i]:s[i];frame(f,i,off);want=used[i]&&!poison&&off>=a[i]&&off<=c[i];got=atto_proxy_ack_session_apply_v1(&g,h[i],f,81);if(want)a[i]=off;}
   if(k==5){atto_proxy_ack_session_poison_v1(&g);want=got=true;poison=true;}
   if(k==6){want=poison;got=atto_proxy_ack_session_confirm_close_v1(&g);if(want)closed=true;}
   if(k==7){want=used[i]&&closed&&active!=(int)i;got=atto_proxy_ack_session_retire_v1(&g,h[i]);if(want){used[i]=false;a[i]=c[i]=s[i]=0;}}
   assert(want==got&&g.debt==s[0]-a[0]+s[1]-a[1]&&g.poisoned==poison&&g.closed==closed&&g.active==(active<0?64u:h[active]));for(unsigned z=0;z<2;z++){assert(g.slots[h[z]].used==used[z]);assert(g.slots[h[z]].admitted==s[z]&&g.slots[h[z]].bounds.completed==c[z]&&g.slots[h[z]].bounds.acknowledged==a[z]);}steps++;
  }
 }
 atto_proxy_ack_session_v1 g,foreign;size_t a,b;atto_proxy_ack_send_v1 p,q;
 assert(atto_proxy_ack_session_init_v1(&g,&keys,0,2,2)&&atto_proxy_ack_session_init_v1(&foreign,&keys,0,1,2));assert(atto_proxy_ack_session_open_v1(&g,0,1,1,2,&a)&&atto_proxy_ack_session_open_v1(&g,1,1,2,2,&b));assert(!atto_proxy_ack_session_open_v1(&g,0,2,3,2,&a));assert(atto_proxy_ack_session_admit_v1(&g,a,2,&p));assert(!atto_proxy_ack_session_admit_v1(&g,b,1,&q));size_t other;atto_proxy_ack_send_v1 foreign_pin;assert(atto_proxy_ack_session_open_v1(&foreign,0,1,1,2,&other)&&atto_proxy_ack_session_admit_v1(&foreign,other,2,&foreign_pin));assert(!atto_proxy_ack_session_finish_v1(&foreign,&p,true));assert(atto_proxy_ack_session_finish_v1(&foreign,&foreign_pin,true));q=p;q.end--;assert(!atto_proxy_ack_session_finish_v1(&g,&q,true));q=p;q.session[0]^=1;assert(!atto_proxy_ack_session_finish_v1(&g,&q,true));q=p;q.incarnation++;assert(!atto_proxy_ack_session_finish_v1(&g,&q,true));assert(atto_proxy_ack_session_finish_v1(&g,&p,true));assert(!atto_proxy_ack_session_admit_v1(&g,b,1,&q));frame(f,0,2);assert(atto_proxy_ack_session_apply_v1(&g,a,f,81));assert(atto_proxy_ack_session_admit_v1(&g,b,1,&q));atto_proxy_ack_session_poison_v1(&g);assert(atto_proxy_ack_session_confirm_close_v1(&g));assert(!atto_proxy_ack_session_retire_v1(&g,b));assert(atto_proxy_ack_session_retire_v1(&g,a));assert(atto_proxy_ack_session_finish_v1(&g,&q,false)&&atto_proxy_ack_session_retire_v1(&g,b)&&g.debt==0);assert(!atto_proxy_ack_session_finish_v1(&g,&q,false));
 printf("%lu model steps and identity/drain boundaries PASS\n",steps);return 0;
}
