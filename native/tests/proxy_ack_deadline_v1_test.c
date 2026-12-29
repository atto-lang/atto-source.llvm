#define _POSIX_C_SOURCE 200809L
#include "atto/proxy_ack_socket_v1.h"
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static const atto_proxy_ack_keys_v1 keys={{1},{9},{2}};
static int fake,mode,target=-1,calls,polls,clock_calls,fail_clock_at,expire_clock_at;
static uint64_t tick,deadline;
int __real_clock_gettime(clockid_t,struct timespec*);
ssize_t __real_recv(int,void*,size_t,int);
ssize_t __real_send(int,const void*,size_t,int);
int __real_poll(struct pollfd*,nfds_t,int);
int __wrap_clock_gettime(clockid_t c,struct timespec *t){
 if(!fake)return __real_clock_gettime(c,t);
 assert(c==CLOCK_MONOTONIC);++clock_calls;
 if(clock_calls==fail_clock_at){errno=EIO;return -1;}
 if(clock_calls==expire_clock_at)tick=deadline;
 t->tv_sec=(time_t)(tick/1000000000);t->tv_nsec=(long)(tick%1000000000);return 0;
}
static ssize_t fault(int fd,int flags,size_t *n){
 if(!fake||fd!=target)return 0;
 assert(flags&MSG_DONTWAIT);++calls;
 if(mode==1){*n=1;tick+=1000000;}
 if(mode==2){tick+=1000000;errno=EINTR;return -1;}
 if(mode==3||mode==4){errno=EAGAIN;return -1;}
 return 0;
}
ssize_t __wrap_recv(int fd,void *p,size_t n,int flags){if(fault(fd,flags,&n)<0)return -1;return __real_recv(fd,p,n,flags);}
ssize_t __wrap_send(int fd,const void *p,size_t n,int flags){if(fault(fd,flags,&n)<0)return -1;return __real_send(fd,p,n,flags);}
int __wrap_poll(struct pollfd *p,nfds_t n,int ms){if(!fake)return __real_poll(p,n,ms);assert(n==1&&p->fd==target&&ms>0);++polls;
 uint64_t left=deadline-tick,expected=left/1000000+(left%1000000!=0);assert(ms==(expected>INT_MAX?INT_MAX:(int)expected));
 if(mode==4){p->revents=POLLNVAL;return 1;}
 tick+=1000000;errno=EINTR;return -1;
}
/* Fortified glibc may lower poll and recv to checked symbols at -O1.
 * Route those through the same simulated clock. Otherwise a real poll can
 * block while the test clock is frozen. Preserve object-size checks. */
#ifdef ATTO_WRAP_FORTIFY
int __real___poll_chk(struct pollfd *,nfds_t,int,size_t);
ssize_t __real___recv_chk(int,void *,size_t,size_t,int);
int __wrap___poll_chk(struct pollfd *p,nfds_t n,int ms,size_t bytes) {
 if (!fake || n > bytes / sizeof(*p)) return __real___poll_chk(p,n,ms,bytes);
 return __wrap_poll(p,n,ms);
}
ssize_t __wrap___recv_chk(int fd,void *p,size_t n,size_t bytes,int flags) {
 if (!fake || fd != target || n > bytes) return __real___recv_chk(fd,p,n,bytes,flags);
 return __wrap_recv(fd,p,n,flags);
}
#endif
static void setup(atto_proxy_ack_socket_v1 *s,int fd[2],size_t *slot){assert(socketpair(AF_UNIX,SOCK_STREAM,0,fd)==0);assert(atto_proxy_ack_socket_init_v1(s,fd[0],&keys,0,1,8));assert(atto_proxy_ack_socket_open_v1(s,0,1,1,8,slot));}
static void finish(atto_proxy_ack_socket_v1 *s,int peer,size_t slot){fake=0;assert(atto_proxy_ack_socket_stop_v1(s));assert(atto_proxy_ack_socket_retire_v1(s,slot));assert(atto_proxy_ack_socket_destroy_v1(s));assert(close(peer)==0);}
static void start(int fd,int m,uint64_t duration){fake=1;target=fd;mode=m;tick=1000000000;deadline=tick+duration;calls=polls=clock_calls=fail_clock_at=expire_clock_at=0;}
static void expired(void){atto_proxy_ack_socket_v1 s;int fd[2];size_t h,n=77;uint8_t b[8]={1};setup(&s,fd,&h);start(fd[0],0,0);
 assert(atto_proxy_ack_socket_send_until_v1(&s,h,b,1,deadline)==ATTO_SOCKET_REJECTED);
 assert(atto_proxy_ack_socket_read_until_v1(&s,b,8,&n,deadline)==ATTO_SOCKET_REJECTED&&n==77);
 assert(atto_proxy_ack_socket_read_until_v1(&s,b,8,&n,0)==ATTO_SOCKET_REJECTED);
 fail_clock_at=clock_calls+1;assert(atto_proxy_ack_socket_send_until_v1(&s,h,b,1,deadline+100)==ATTO_SOCKET_REJECTED);assert(!s.gate.poisoned&&!s.gate.debt&&!calls);finish(&s,fd[1],h);}
static void valid(void){atto_proxy_ack_socket_v1 s;int fd[2];size_t h,n=0;uint8_t b[8]={1,2,3},wire[7]={0,0,0,3,1,2,3};setup(&s,fd,&h);start(fd[0],1,20000000);
 assert(atto_proxy_ack_socket_send_until_v1(&s,h,b,3,deadline)==ATTO_SOCKET_OK&&calls==7);
 fake=0;assert(recv(fd[1],b,7,MSG_WAITALL)==7);assert(send(fd[1],wire,7,0)==7);start(fd[0],1,20000000);
 assert(atto_proxy_ack_socket_read_until_v1(&s,b,8,&n,deadline)==ATTO_SOCKET_OK&&n==3&&calls==7);finish(&s,fd[1],h);}
static void interrupted(int m,int sending){atto_proxy_ack_socket_v1 s;int fd[2];size_t h,n=77;uint8_t b[8]={1,2,3},wire[7]={0,0,0,3,1,2,3};setup(&s,fd,&h);if(!sending&&m==1)assert(send(fd[1],wire,7,0)==7);
 start(fd[0],m,5000000);atto_socket_result_v1 r=sending?atto_proxy_ack_socket_send_until_v1(&s,h,b,3,deadline):atto_proxy_ack_socket_read_until_v1(&s,b,8,&n,deadline);
 assert(r==ATTO_SOCKET_IO&&n==77&&s.gate.poisoned&&s.gate.closed&&s.gate.debt==(sending?3u:0u));
 if(m==1||m==2)assert(calls==5);else assert(calls==1&&polls==5);
 finish(&s,fd[1],h);}
static void boundary(int sending,int failure){atto_proxy_ack_socket_v1 s;int fd[2];size_t h,n=77;uint8_t b[8]={1,2,3},wire[7]={0,0,0,3,1,2,3};setup(&s,fd,&h);if(!sending)assert(send(fd[1],wire,7,0)==7);
 start(fd[0],0,50000000);/* preadmit, before header, after header, before body, after body, locked completion */
 if(failure)fail_clock_at=6;else expire_clock_at=6;
 atto_socket_result_v1 r=sending?atto_proxy_ack_socket_send_until_v1(&s,h,b,3,deadline):atto_proxy_ack_socket_read_until_v1(&s,b,8,&n,deadline);
 assert(r==ATTO_SOCKET_IO&&n==77&&s.gate.poisoned&&s.gate.closed&&s.gate.debt==(sending?3u:0u));finish(&s,fd[1],h);}
static void idle(void){atto_proxy_ack_socket_v1 s;int fd[2];size_t h,n=77;uint8_t b[8];setup(&s,fd,&h);fake=0;uint64_t now,end;assert(atto_proxy_ack_socket_now_v1(&now));assert(atto_proxy_ack_socket_read_until_v1(&s,b,8,&n,now+2000000)==ATTO_SOCKET_IO);assert(atto_proxy_ack_socket_now_v1(&end)&&end>=now+2000000&&n==77&&s.gate.closed);finish(&s,fd[1],h);}
static void poll_bounds(uint64_t duration){atto_proxy_ack_socket_v1 s;int fd[2];size_t h,n=77;uint8_t b[8];setup(&s,fd,&h);start(fd[0],4,duration);assert(atto_proxy_ack_socket_read_until_v1(&s,b,8,&n,deadline)==ATTO_SOCKET_IO&&n==77&&polls==1&&calls==1&&s.gate.closed);finish(&s,fd[1],h);}
static void blocked_write(void){atto_proxy_ack_socket_v1 s;int fd[2],bufsize=4096;size_t h;assert(socketpair(AF_UNIX,SOCK_STREAM,0,fd)==0);assert(setsockopt(fd[0],SOL_SOCKET,SO_SNDBUF,&bufsize,sizeof bufsize)==0);assert(atto_proxy_ack_socket_init_v1(&s,fd[0],&keys,0,1,ATTO_PROXY_FRAME_MAX_V1));assert(atto_proxy_ack_socket_open_v1(&s,0,1,1,ATTO_PROXY_FRAME_MAX_V1,&h));uint8_t *b=calloc(ATTO_PROXY_FRAME_MAX_V1,1);assert(b);uint64_t now,end;assert(atto_proxy_ack_socket_now_v1(&now));assert(atto_proxy_ack_socket_send_until_v1(&s,h,b,ATTO_PROXY_FRAME_MAX_V1,now+2000000)==ATTO_SOCKET_IO);assert(atto_proxy_ack_socket_now_v1(&end)&&end>=now+2000000&&s.gate.closed&&s.gate.debt==ATTO_PROXY_FRAME_MAX_V1);free(b);finish(&s,fd[1],h);}
int main(void){for(int i=0;i<100;i++){expired();valid();for(int m=1;m<=3;m++){interrupted(m,0);interrupted(m,1);}for(int s=0;s<=1;s++)for(int f=0;f<=1;f++)boundary(s,f);idle();blocked_write();poll_bounds(1);poll_bounds((uint64_t)INT_MAX*1000000+1);}puts("1600 deadline scenarios PASS (100 cycles of 16, real socketpair plus deterministic monotonic-clock/IO/poll hooks)");}
