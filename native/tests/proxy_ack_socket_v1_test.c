#define _POSIX_C_SOURCE 200809L
#include "atto/proxy_ack_socket_v1.h"
#include <assert.h>
#include <errno.h>
#include <openssl/hmac.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
static const atto_proxy_ack_keys_v1 keys={{1},{9},{2}};
static atomic_int held_fd=-1, hold_kind=0, entered=0, release=0, fail_close=-1, hold_count=0, tracked_close=-1, close_calls=0;
static void pause_ms(void){struct timespec ts={0,1000000};nanosleep(&ts,NULL);}
static void wait_for(atomic_int *p){for(int i=0;i<3000;i++){if(atomic_load(p))return;pause_ms();}assert(0&&"callback timeout");}
ssize_t __real_recv(int,void *,size_t,int);
ssize_t __real_send(int,const void *,size_t,int);
int __real_close(int);
static void hold(int fd,int kind){if(fd==atomic_load(&held_fd)&&kind==atomic_load(&hold_kind)&&atomic_fetch_sub(&hold_count,1)==1){atomic_store(&entered,1);wait_for(&release);}}
ssize_t __wrap_recv(int fd,void *p,size_t n,int flags){ssize_t r=__real_recv(fd,p,n,flags);int e=errno;hold(fd,1);errno=e;return r;}
ssize_t __wrap_send(int fd,const void *p,size_t n,int flags){ssize_t r=__real_send(fd,p,n,flags);int e=errno;hold(fd,2);errno=e;return r;}
int __wrap_close(int fd){if(fd==atomic_load(&tracked_close))atomic_fetch_add(&close_calls,1);int r=__real_close(fd);if(fd==atomic_load(&fail_close)){errno=EIO;return -1;}return r;}
static void start_hold(int fd,int kind,int count){atomic_store(&hold_count,count);atomic_store(&entered,0);atomic_store(&release,0);atomic_store(&held_fd,fd);atomic_store(&hold_kind,kind);}
static void end_hold(void){atomic_store(&release,1);atomic_store(&hold_kind,0);atomic_store(&held_fd,-1);}
static void setup(atto_proxy_ack_socket_v1 *s,int fd[2],size_t *slot){assert(socketpair(AF_UNIX,SOCK_STREAM,0,fd)==0);struct timeval tv={3,0};for(int i=0;i<2;i++){assert(setsockopt(fd[i],SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof tv)==0);assert(setsockopt(fd[i],SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof tv)==0);}assert(atto_proxy_ack_socket_init_v1(s,fd[0],&keys,0,2,32));assert(atto_proxy_ack_socket_open_v1(s,0,1,1,32,slot));}
static void finish(atto_proxy_ack_socket_v1 *s,int peer,size_t slot){assert(atto_proxy_ack_socket_stop_v1(s));assert(atto_proxy_ack_socket_retire_v1(s,slot));assert(!atto_proxy_ack_socket_retire_v1(s,slot));assert(atto_proxy_ack_socket_destroy_v1(s));assert(close(peer)==0);}
static void put64(uint8_t *p,uint64_t v){for(int i=7;i>=0;i--){p[i]=(uint8_t)v;v>>=8;}}
static void ack(uint8_t f[81],uint64_t off){memset(f,0,81);memcpy(f,"ATTOACK1",8);memcpy(f+8,keys.session,16);put64(f+25,1);put64(f+33,1);put64(f+41,off);unsigned n=0;assert(HMAC(EVP_sha256(),keys.responder_key,32,f,49,f+49,&n)&&n==32);}
static void peer_write(int fd,const uint8_t *p,size_t n){while(n){ssize_t k=send(fd,p,n,MSG_NOSIGNAL);assert(k>0);p+=(size_t)k;n-=(size_t)k;}}
static void peer_read(int fd,uint8_t *p,size_t n){while(n){ssize_t k=recv(fd,p,n,0);assert(k>0);p+=(size_t)k;n-=(size_t)k;}}
typedef struct {atto_proxy_ack_socket_v1 *s;size_t slot,n;atto_socket_result_v1 result;uint8_t data[81];} job;
static void *reader(void *arg){job *j=arg;j->result=atto_proxy_ack_socket_read_v1(j->s,j->data,sizeof j->data,&j->n);return NULL;}
static void *writer(void *arg){job *j=arg;j->result=atto_proxy_ack_socket_send_v1(j->s,j->slot,j->data,3);return NULL;}
static void valid(void){atto_proxy_ack_socket_v1 s;int fd[2];size_t slot;setup(&s,fd,&slot);uint8_t p[3]={1,2,3},wire[7],f[81];assert(atto_proxy_ack_socket_send_v1(&s,slot,p,3)==ATTO_SOCKET_OK);peer_read(fd[1],wire,7);assert(!memcmp(wire,(uint8_t[]){0,0,0,3,1,2,3},7));ack(f,4);assert(!atto_proxy_ack_socket_apply_v1(&s,slot,f,81));ack(f,3);uint8_t h[4]={0,0,0,81};peer_write(fd[1],h,4);peer_write(fd[1],f,81);size_t n=0;uint8_t b[81];assert(atto_proxy_ack_socket_read_v1(&s,b,81,&n)==ATTO_SOCKET_OK&&n==81);assert(atto_proxy_ack_socket_apply_v1(&s,slot,b,n)&&atto_proxy_ack_socket_apply_v1(&s,slot,b,n));assert(atto_proxy_ack_socket_snapshot_v1(&s).debt==0);finish(&s,fd[1],slot);}
static void invalid(const uint8_t *wire,size_t len){atto_proxy_ack_socket_v1 s;int fd[2];size_t slot;setup(&s,fd,&slot);peer_write(fd[1],wire,len);assert(shutdown(fd[1],SHUT_WR)==0);uint8_t b[8];size_t n=123;assert(atto_proxy_ack_socket_read_v1(&s,b,8,&n)==ATTO_SOCKET_IO&&n==123);atto_proxy_ack_snapshot_v1 v=atto_proxy_ack_socket_snapshot_v1(&s);assert(v.poisoned&&v.closed&&!v.reading&&!v.writing);finish(&s,fd[1],slot);}
static void delayed_reader(void){atto_proxy_ack_socket_v1 s;int fd[2];size_t slot;setup(&s,fd,&slot);uint8_t wire[5]={0,0,0,1,42};peer_write(fd[1],wire,5);start_hold(fd[0],1,2);job j={.s=&s,.n=123};pthread_t t;assert(!pthread_create(&t,NULL,reader,&j));wait_for(&entered);uint8_t b[8];size_t n=99;assert(atto_proxy_ack_socket_read_v1(&s,b,8,&n)==ATTO_SOCKET_BUSY&&n==99);assert(atto_proxy_ack_socket_send_v1(&s,slot,wire,1)==ATTO_SOCKET_OK);uint8_t sent[5];peer_read(fd[1],sent,5);assert(sent[3]==1);assert(!atto_proxy_ack_socket_stop_v1(&s));assert(!atto_proxy_ack_socket_retire_v1(&s,slot));atto_proxy_ack_snapshot_v1 v=atto_proxy_ack_socket_snapshot_v1(&s);assert(v.poisoned&&v.reading&&!v.closed);end_hold();assert(!pthread_join(t,NULL));assert(j.result==ATTO_SOCKET_IO&&j.n==123);finish(&s,fd[1],slot);}
static void delayed_writer(void){atto_proxy_ack_socket_v1 s;int fd[2];size_t slot;setup(&s,fd,&slot);start_hold(fd[0],2,1);job j={.s=&s,.slot=slot,.data={1,2,3}};pthread_t t;assert(!pthread_create(&t,NULL,writer,&j));wait_for(&entered);uint8_t f[81];ack(f,3);assert(!atto_proxy_ack_socket_apply_v1(&s,slot,f,81));assert(atto_proxy_ack_socket_send_v1(&s,slot,f,1)==ATTO_SOCKET_BUSY);assert(!atto_proxy_ack_socket_stop_v1(&s));assert(!atto_proxy_ack_socket_retire_v1(&s,slot));atto_proxy_ack_snapshot_v1 v=atto_proxy_ack_socket_snapshot_v1(&s);assert(v.poisoned&&v.writing&&!v.closed&&v.debt==3);end_hold();assert(!pthread_join(t,NULL));assert(j.result==ATTO_SOCKET_IO);finish(&s,fd[1],slot);}
static void close_failure(void){atto_proxy_ack_socket_v1 s;int fd[2];size_t slot;setup(&s,fd,&slot);atomic_store(&tracked_close,fd[0]);atomic_store(&close_calls,0);atomic_store(&fail_close,fd[0]);assert(!atto_proxy_ack_socket_stop_v1(&s));atomic_store(&fail_close,-1);assert(!atto_proxy_ack_socket_stop_v1(&s));assert(atomic_load(&close_calls)==1);atomic_store(&tracked_close,-1);assert(!atto_proxy_ack_socket_retire_v1(&s,slot));assert(atto_proxy_ack_socket_snapshot_v1(&s).close_failed);assert(!atto_proxy_ack_socket_destroy_v1(&s));/* test-only cleanup after all callers joined */assert(!pthread_mutex_destroy(&s.lock));assert(close(fd[1])==0);}
/* Fork before any test threads. The remote process gets only its socket
 * endpoint. Fixed test keys model an already established session. */
static void process_peer(int cut) {
    atto_proxy_ack_socket_v1 s;
    int fd[2], status;
    size_t slot, n = 123;
    uint8_t payload[32] = {42}, frame[81];
    setup(&s, fd, &slot);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        assert(close(fd[0]) == 0);
        uint8_t wire[36], header[4] = {0,0,0,81};
        peer_read(fd[1], wire, sizeof wire);
        assert(!memcmp(wire, (uint8_t[]){0,0,0,32}, 4));
        assert(!memcmp(wire+4, payload, sizeof payload));
        if (cut == 1) raise(SIGKILL);
        ack(frame, 32);
        peer_write(fd[1], header, sizeof header);
        if (cut == 2) {
            peer_write(fd[1], frame, 40);
            raise(SIGKILL);
        }
        peer_write(fd[1], frame, sizeof frame);
        assert(close(fd[1]) == 0);
        _exit(0);
    }
    assert(close(fd[1]) == 0);
    assert(atto_proxy_ack_socket_send_v1(&s, slot, payload, 32) == ATTO_SOCKET_OK);
    assert(atto_proxy_ack_socket_send_v1(&s, slot, payload, 1) == ATTO_SOCKET_REJECTED);
    assert(waitpid(pid, &status, 0) == pid);
    atto_socket_result_v1 result = atto_proxy_ack_socket_read_v1(&s, frame, sizeof frame, &n);
    if (cut) {
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        assert(result == ATTO_SOCKET_IO && n == 123);
        atto_proxy_ack_snapshot_v1 v = atto_proxy_ack_socket_snapshot_v1(&s);
        assert(v.closed && v.poisoned && v.debt == 32);
        ack(frame, 32);
        assert(!atto_proxy_ack_socket_apply_v1(&s, slot, frame, 81));
    } else {
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        assert(result == ATTO_SOCKET_OK && n == 81);
        assert(atto_proxy_ack_socket_apply_v1(&s, slot, frame, n));
        assert(atto_proxy_ack_socket_apply_v1(&s, slot, frame, n));
        assert(atto_proxy_ack_socket_snapshot_v1(&s).debt == 0);
    }
    assert(atto_proxy_ack_socket_stop_v1(&s));
    assert(atto_proxy_ack_socket_retire_v1(&s, slot));
    assert(atto_proxy_ack_socket_snapshot_v1(&s).debt == 0);
    assert(atto_proxy_ack_socket_destroy_v1(&s));
}
int main(void){
    for (int cut = 0; cut < 3; ++cut) process_peer(cut);
    puts("process ACK, death before ACK and partial ACK PASS");
    for(int i=0;i<100;i++){valid();invalid((uint8_t[]){0,0,0,0},4);invalid((uint8_t[]){0,0,0,9},4);invalid((uint8_t[]){0,16,0,1},4);invalid((uint8_t[]){255,255,255,255},4);invalid((uint8_t[]){0},1);invalid((uint8_t[]){0,0,0,2,1},5);delayed_reader();delayed_writer();close_failure();}puts("1000 socket scenarios PASS (100 loops of 10; real socketpair with controlled return/close fault hooks)");}
