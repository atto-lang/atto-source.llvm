// Independent full-width observer for the actual compiler's exported quotient.
// Linux x86_64 native qualification. Do not evaluate undefined C division.
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
extern int64_t quotient(int64_t, int64_t);
int main(void) {
    const int64_t xs[]={INT64_MIN,INT64_MIN+1,-INT64_C(9007199254740993),-7,-2,-1,0,1,2,7,INT64_MAX};
    struct rlimit lim={0,0};
    if(setrlimit(RLIMIT_CORE,&lim)!=0)return 2;
    unsigned values=0,traps=0;
    for(unsigned i=0;i<11;++i)for(unsigned j=0;j<11;++j){
        const int64_t a=xs[i],b=xs[j];
        if(b!=0&&!(a==INT64_MIN&&b==-1)){
            const int64_t expected=a/b, actual=quotient(a,b);
            if(actual!=expected){
                fprintf(stderr,"quotient mismatch %" PRId64 " / %" PRId64 "\n",a,b);
                return 3;
            }
            ++values;
        }else{
            const pid_t pid=fork();
            if(pid<0)return 4;
            if(pid==0){volatile int64_t v=quotient(a,b);(void)v;_exit(91);}
            int status=0;
            if(waitpid(pid,&status,0)!=pid||!WIFSIGNALED(status)||WTERMSIG(status)!=SIGILL){
                fprintf(stderr,"expected terminal trap %" PRId64 " / %" PRId64 "\n",a,b);
                return 5;
            }
            ++traps;
        }
    }
    if(values!=109||traps!=12)return 6;
    printf("LLVM_DIVISION_FULLWIDTH_PASS values=%u traps=%u total=121\n",values,traps);
    return 0;
}
