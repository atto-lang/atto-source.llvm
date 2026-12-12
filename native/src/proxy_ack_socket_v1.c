#define _POSIX_C_SOURCE 200809L
#include "atto/proxy_ack_socket_v1.h"
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <time.h>
#include <sys/socket.h>
#include <unistd.h>
static bool writing(const atto_proxy_ack_socket_v1 *s){return s->gate.active!=ATTO_PROXY_ACK_SLOTS_V1;}
/* All state transitions are under lock; no blocking read/write under lock.
 * Linux close must not be retried, including on EINTR. */
static void drain(atto_proxy_ack_socket_v1 *s){
    if(!s->gate.poisoned||s->reading||writing(s)||s->fd<0)return;
    int fd=s->fd;s->fd=-1;
    if(close(fd)==0)(void)atto_proxy_ack_session_confirm_close_v1(&s->gate);
    else s->close_failed=true;
}
static void stop(atto_proxy_ack_socket_v1 *s){
    atto_proxy_ack_session_poison_v1(&s->gate);
    if(s->fd>=0&&!s->shutdown_attempted){s->shutdown_attempted=true;(void)shutdown(s->fd,SHUT_RDWR);}
    drain(s);
}
bool atto_proxy_ack_socket_init_v1(atto_proxy_ack_socket_v1 *s,int fd,const atto_proxy_ack_keys_v1 *keys,uint8_t role,size_t slots,uint64_t budget){
    if(!s||fd<0||!atto_proxy_ack_session_init_v1(&s->gate,keys,role,slots,budget))return false;
    if(pthread_mutex_init(&s->lock,NULL)!=0){atto_proxy_ack_session_poison_v1(&s->gate);return false;}
    s->fd=fd;s->reading=false;s->shutdown_attempted=false;s->close_failed=false;return true;
}
bool atto_proxy_ack_socket_open_v1(atto_proxy_ack_socket_v1 *s,uint8_t d,uint64_t id,uint64_t inc,uint64_t w,size_t *out){
    pthread_mutex_lock(&s->lock);bool ok=atto_proxy_ack_session_open_v1(&s->gate,d,id,inc,w,out);pthread_mutex_unlock(&s->lock);return ok;
}
bool atto_proxy_ack_socket_now_v1(uint64_t *out){
    struct timespec t;
    if(!out||clock_gettime(CLOCK_MONOTONIC,&t)!=0||t.tv_sec<0||t.tv_nsec<0||t.tv_nsec>=1000000000L||
       (uint64_t)t.tv_sec>(UINT64_MAX-(uint64_t)t.tv_nsec)/UINT64_C(1000000000))return false;
    *out=(uint64_t)t.tv_sec*UINT64_C(1000000000)+(uint64_t)t.tv_nsec;return true;
}
static bool before(uint64_t deadline){uint64_t now;return !deadline||(atto_proxy_ack_socket_now_v1(&now)&&now<deadline);}
static bool wait_ready(int fd,short events,uint64_t deadline){
    for(;;){uint64_t now;if(!atto_proxy_ack_socket_now_v1(&now)||now>=deadline)return false;
        uint64_t left=deadline-now,ms=left/1000000+(left%1000000!=0);
        struct pollfd p={fd,events,0};int r=poll(&p,1,ms>INT_MAX?INT_MAX:(int)ms);
        if(r<0){if(errno==EINTR)continue;return false;}
        if(r==0)continue;
        return !(p.revents&POLLNVAL)&&before(deadline);
    }
}
static bool send_all(int fd,const uint8_t *p,size_t n,uint64_t deadline){
    while(n){if(!before(deadline))return false;ssize_t k=send(fd,p,n,MSG_NOSIGNAL|(deadline?MSG_DONTWAIT:0));
        if(k<0&&errno==EINTR)continue;
        if(k<0&&deadline&&(errno==EAGAIN||errno==EWOULDBLOCK)){if(!wait_ready(fd,POLLOUT,deadline))return false;continue;}
        if(k<=0)return false;
        p+=(size_t)k;n-=(size_t)k;
    }return before(deadline);
}
static bool read_all(int fd,uint8_t *p,size_t n,uint64_t deadline){
    while(n){if(!before(deadline))return false;ssize_t k=recv(fd,p,n,deadline?MSG_DONTWAIT:0);
        if(k<0&&errno==EINTR)continue;
        if(k<0&&deadline&&(errno==EAGAIN||errno==EWOULDBLOCK)){if(!wait_ready(fd,POLLIN,deadline))return false;continue;}
        if(k<=0)return false;
        p+=(size_t)k;n-=(size_t)k;
    }return before(deadline);
}
static atto_socket_result_v1 send_frame(atto_proxy_ack_socket_v1 *s,size_t slot,const uint8_t *p,size_t n,uint64_t deadline){
    if(!p||!n||n>ATTO_PROXY_FRAME_MAX_V1)return ATTO_SOCKET_REJECTED;
    pthread_mutex_lock(&s->lock);
    if(s->gate.poisoned||!before(deadline)){pthread_mutex_unlock(&s->lock);return ATTO_SOCKET_REJECTED;}
    if(writing(s)){pthread_mutex_unlock(&s->lock);return ATTO_SOCKET_BUSY;}
    atto_proxy_ack_send_v1 receipt;
    if(!atto_proxy_ack_session_admit_v1(&s->gate,slot,n,&receipt)){pthread_mutex_unlock(&s->lock);return ATTO_SOCKET_REJECTED;}
    int fd=s->fd;pthread_mutex_unlock(&s->lock);
    uint8_t h[4]={(uint8_t)(n>>24),(uint8_t)(n>>16),(uint8_t)(n>>8),(uint8_t)n};
    bool ok=send_all(fd,h,4,deadline)&&send_all(fd,p,n,deadline);
    pthread_mutex_lock(&s->lock);
    ok=ok&&before(deadline);
    if(!atto_proxy_ack_session_finish_v1(&s->gate,&receipt,ok))ok=false;
    if(!ok)stop(s);else drain(s);
    bool live=!s->gate.poisoned;pthread_mutex_unlock(&s->lock);
    return ok&&live?ATTO_SOCKET_OK:ATTO_SOCKET_IO;
}
static atto_socket_result_v1 read_frame(atto_proxy_ack_socket_v1 *s,uint8_t *p,size_t cap,size_t *out,uint64_t deadline){
    if(!p||!cap||!out)return ATTO_SOCKET_REJECTED;
    pthread_mutex_lock(&s->lock);
    if(s->gate.poisoned||!before(deadline)){pthread_mutex_unlock(&s->lock);return ATTO_SOCKET_REJECTED;}
    if(s->reading){pthread_mutex_unlock(&s->lock);return ATTO_SOCKET_BUSY;}
    s->reading=true;int fd=s->fd;pthread_mutex_unlock(&s->lock);
    uint8_t h[4];uint32_t n=0;bool ok=read_all(fd,h,4,deadline);
    if(ok){n=((uint32_t)h[0]<<24)|((uint32_t)h[1]<<16)|((uint32_t)h[2]<<8)|h[3];ok=n>0&&n<=ATTO_PROXY_FRAME_MAX_V1&&n<=cap&&read_all(fd,p,n,deadline);}
    pthread_mutex_lock(&s->lock);s->reading=false;
    if(!ok||s->gate.poisoned||!before(deadline)){stop(s);ok=false;}else *out=n;
    pthread_mutex_unlock(&s->lock);return ok?ATTO_SOCKET_OK:ATTO_SOCKET_IO;
}
atto_socket_result_v1 atto_proxy_ack_socket_send_v1(atto_proxy_ack_socket_v1 *s,size_t slot,const uint8_t *p,size_t n){return send_frame(s,slot,p,n,0);}
atto_socket_result_v1 atto_proxy_ack_socket_read_v1(atto_proxy_ack_socket_v1 *s,uint8_t *p,size_t cap,size_t *out){return read_frame(s,p,cap,out,0);}
atto_socket_result_v1 atto_proxy_ack_socket_send_until_v1(atto_proxy_ack_socket_v1 *s,size_t slot,const uint8_t *p,size_t n,uint64_t deadline){return deadline?send_frame(s,slot,p,n,deadline):ATTO_SOCKET_REJECTED;}
atto_socket_result_v1 atto_proxy_ack_socket_read_until_v1(atto_proxy_ack_socket_v1 *s,uint8_t *p,size_t cap,size_t *out,uint64_t deadline){return deadline?read_frame(s,p,cap,out,deadline):ATTO_SOCKET_REJECTED;}
bool atto_proxy_ack_socket_apply_v1(atto_proxy_ack_socket_v1 *s,size_t slot,const uint8_t *p,size_t n){
    pthread_mutex_lock(&s->lock);bool ok=atto_proxy_ack_session_apply_v1(&s->gate,slot,p,n);pthread_mutex_unlock(&s->lock);return ok;
}
bool atto_proxy_ack_socket_stop_v1(atto_proxy_ack_socket_v1 *s){pthread_mutex_lock(&s->lock);stop(s);bool ok=s->gate.closed;pthread_mutex_unlock(&s->lock);return ok;}
bool atto_proxy_ack_socket_retire_v1(atto_proxy_ack_socket_v1 *s,size_t slot){pthread_mutex_lock(&s->lock);bool ok=atto_proxy_ack_session_retire_v1(&s->gate,slot);pthread_mutex_unlock(&s->lock);return ok;}
atto_proxy_ack_snapshot_v1 atto_proxy_ack_socket_snapshot_v1(atto_proxy_ack_socket_v1 *s){pthread_mutex_lock(&s->lock);atto_proxy_ack_snapshot_v1 v={s->gate.debt,s->gate.poisoned,s->reading,writing(s),s->gate.closed,s->close_failed};pthread_mutex_unlock(&s->lock);return v;}
bool atto_proxy_ack_socket_destroy_v1(atto_proxy_ack_socket_v1 *s){if(!s->gate.closed||s->reading||writing(s))return false;return pthread_mutex_destroy(&s->lock)==0;}
