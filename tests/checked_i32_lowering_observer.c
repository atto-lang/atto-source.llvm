// Independent widened arithmetic observer of real LLVM-emitted machine code.
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <unistd.h>
extern int32_t checked_add(int32_t,int32_t);
extern int32_t checked_sub(int32_t,int32_t);
extern int32_t checked_mul(int32_t,int32_t);
extern int32_t checked_neg(int32_t);
static int32_t actual(int op,int32_t a,int32_t b) {
    switch(op) {case 0:return checked_add(a,b);case 1:return checked_sub(a,b);
        case 2:return checked_mul(a,b);default:return checked_neg(a);}
}
static void check(int op,int32_t a,int32_t b,unsigned* values,unsigned* traps) {
    int64_t x=a,y=b,expected=op==0?x+y:op==1?x-y:op==2?x*y:-x;
    if(expected>=INT32_MIN&&expected<=INT32_MAX) {
        if(actual(op,a,b)!=(int32_t)expected) {fprintf(stderr,"value mismatch %d %" PRId32 " %" PRId32 "\n",op,a,b);exit(1);}
        ++*values;
    } else {
        pid_t child=fork();
        if(child<0)exit(2);
        if(child==0) { volatile int32_t sink=actual(op,a,b);(void)sink;_exit(91); }
        int status=0;
        if(waitpid(child,&status,0)!=child||!WIFSIGNALED(status)||WTERMSIG(status)!=SIGILL) {
            fprintf(stderr,"missing overflow trap %d %" PRId32 " %" PRId32 "\n",op,a,b);exit(3);
        }
        ++*traps;
    }
}
int main(void) {
    struct rlimit limit={0,0};if(setrlimit(RLIMIT_CORE,&limit)!=0)return 4;
    int32_t xs[]={INT32_MIN,INT32_MIN+1,-46341,-46340,-1,0,1,46340,46341,INT32_MAX-1,INT32_MAX};
    unsigned values=0,traps=0;
    for(int op=0;op<3;++op)for(unsigned i=0;i<11;++i)for(unsigned j=0;j<11;++j)check(op,xs[i],xs[j],&values,&traps);
    for(unsigned i=0;i<11;++i)check(3,xs[i],0,&values,&traps);
    if(values+traps!=374)return 5;
    printf("LLVM_I32_KERNEL_NATIVE_PASS values=%u traps=%u total=374\n",values,traps);
    return 0;
}
