#define _POSIX_C_SOURCE 200809L
#include "oreslang/runtime/NativeStringRegion.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
static int saved_out, saved_err;
static void attach(int target,int p[2]){
    assert(pipe(p)==0);
    assert(dup2(p[1],target)==target);
    close(p[1]);
}
static void restore(void){
    assert(dup2(saved_out,STDOUT_FILENO)==STDOUT_FILENO);
    assert(dup2(saved_err,STDERR_FILENO)==STDERR_FILENO);
}
static void expect(int fd,const char *expected,size_t size){
    char bytes[64];size_t total=0;ssize_t count;
    while(1){
        count=read(fd,bytes,sizeof bytes);
        if(count<0&&errno==EINTR)continue;
        assert(count>=0);if(!count)break;
        assert((size_t)count<=size-total&&memcmp(bytes,expected+total,(size_t)count)==0);
        total+=(size_t)count;
    }
    assert(total==size);close(fd);
}
static int64_t text(const char *value){return ores_string_literal(value,(int64_t)strlen(value));}
int main(void){
    saved_out=dup(STDOUT_FILENO);saved_err=dup(STDERR_FILENO);
    assert(saved_out>=0&&saved_err>=0);
    int out[2],err[2];
    for(int repeat=0;repeat<32;++repeat){
        attach(STDOUT_FILENO,out);attach(STDERR_FILENO,err);
        int flags1=fcntl(STDOUT_FILENO,F_GETFL),flags2=fcntl(STDERR_FILENO,F_GETFL);
        assert(ores_string_region_begin_outputs(3)==0);
        assert(ores_string_print_metadata(text("m"),0)==0);
        assert(ores_string_print(text("out"),1)==0);
        assert(ores_string_print_error(text("e"),0)==0);
        assert(ores_string_print_metadata(ores_string_literal("\0\xc3\xa9",3),1)==0);
        assert(ores_string_region_end()==0);
        assert(fcntl(STDOUT_FILENO,F_GETFL)==flags1&&fcntl(STDERR_FILENO,F_GETFL)==flags2);
        restore();expect(out[0],"out\n",4);expect(err[0],"me\0\xc3\xa9\n",6);
    }
    // Explicit stdout/stderr alias is one physical FIFO, one flag restoration.
    attach(STDOUT_FILENO,out);assert(dup2(STDOUT_FILENO,STDERR_FILENO)==STDERR_FILENO);
    int flags=fcntl(STDOUT_FILENO,F_GETFL);
    assert(ores_string_region_begin_outputs(3)==0);
    assert(ores_string_print_metadata(text("m"),0)==0);
    assert(ores_string_print(text("o"),0)==0);
    assert(ores_string_print_error(text("e"),1)==0);
    assert(ores_string_region_end()==0&&fcntl(STDOUT_FILENO,F_GETFL)==flags);
    restore();expect(out[0],"moe\n",4);
    // Broken sink does not redirect or suppress an already-authorized peer.
    for(int broken=0;broken<2;++broken){
        attach(STDOUT_FILENO,out);attach(STDERR_FILENO,err);
        close(broken?err[0]:out[0]);
        assert(ores_string_region_begin_outputs(3)==0);
        if(broken){
            assert(ores_string_print_metadata(text("lost"),0)==0);
            assert(ores_string_print(text("healthy"),1)==0);
        }else{
            assert(ores_string_print(text("lost"),0)==0);
            assert(ores_string_print_metadata(text("healthy"),1)==0);
        }
        assert(ores_string_region_end()==1);
        restore();expect(broken?out[0]:err[0],"healthy\n",8);
    }
    // Diagnostic-only startup need not inspect or bind stdout.
    attach(STDERR_FILENO,err);close(STDOUT_FILENO);
    assert(ores_string_region_begin_outputs(2)==0);
    assert(ores_string_print_metadata(text("only"),1)==0);
    assert(ores_string_region_end()==0);
    restore();expect(err[0],"only\n",5);
    // Invalid grant does not alter the healthy peer's flags.
    attach(STDOUT_FILENO,out);
    assert(pipe(err)==0);assert(dup2(err[0],STDERR_FILENO)==STDERR_FILENO);
    close(err[0]);close(err[1]);
    flags=fcntl(STDOUT_FILENO,F_GETFL);
    assert(ores_string_region_begin_outputs(3)==1&&fcntl(STDOUT_FILENO,F_GETFL)==flags);
    restore();expect(out[0],"",0);
    assert(ores_string_region_begin_outputs(4)==1);
    close(saved_out);close(saved_err);return 0;
}
