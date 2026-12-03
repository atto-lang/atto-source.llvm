// Trusted test driver for the actual compiler-emitted private scalar helper.
// The separate IR observer exposes only the helper's signed i64 calling ABI.
// Compare native results against mathematical widened arithmetic; traps must
// be actual SIGILL from the checked native target, never a host simulation.
#include <array>
#include <bit>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string_view>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <unistd.h>

extern "C" std::int64_t atto_test_probe(std::int64_t, std::int64_t);
using I = std::int64_t;
using W = __int128_t;
constexpr I lo = std::numeric_limits<I>::min(), hi = std::numeric_limits<I>::max();

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    // Linux can route core dumps to a userspace collector even with RLIMIT_CORE=0.
    // Disable dumpability for this test process and its children, preserving
    // real SIGILL/waitpid observation without invoking a core collector.
    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) return 5;
    const std::string_view op(argv[1]);
    if (op != "add" && op != "sub" && op != "mul") return 2;
    std::size_t checked=0, traps=0;
    auto check = [&](I a, I b) {
        const W x=a, y=b;
        const W wanted=op=="add"?x+y:op=="sub"?x-y:x*y;
        if (wanted<lo || wanted>hi) {
            // Isolate only the expected trap; no recovery or signal handler
            // inside compiler-generated code. A return or different signal
            // is a failure. The runner disables core dumps.
            const pid_t child=fork();
            if(child<0) std::abort();
            if(child==0) {
                volatile I unexpected=atto_test_probe(a,b);
                (void)unexpected;
                _exit(99);
            }
            int status=0;
            pid_t done;
            do { done=waitpid(child,&status,0); } while(done<0&&errno==EINTR);
            if(done!=child || !WIFSIGNALED(status) || WTERMSIG(status)!=SIGILL) {
                std::cerr<<"expected checked trap op="<<op<<" a="<<a<<" b="<<b<<" status="<<status<<"\n";
                std::abort();
            }
            ++traps;
        } else {
            const I actual=atto_test_probe(a,b);
            if(actual!=static_cast<I>(wanted)) {
                std::cerr<<"native mismatch op="<<op<<" a="<<a<<" b="<<b<<" got="<<actual<<"\n";
                std::abort();
            }
        }
        ++checked;
    };
    for(I a=-128;a<=127;++a) for(I b=-128;b<=127;++b) check(a,b);
    const std::array<I,11> edges={lo,lo+1,-3037000500LL,-2,-1,0,1,2,3037000500LL,hi-1,hi};
    for(I a:edges) for(I b:edges) check(a,b);
    std::uint64_t state=0x8ef0d5721a67c931ULL;
    auto next=[&]() { state^=state<<13;state^=state>>7;state^=state<<17;return std::bit_cast<I>(state); };
    for(int i=0;i<256;++i) {const I a=next(),b=next();check(a,b);}
    if(checked!=65913 || traps==0) return 3;
    std::cout<<"LLVM_NATIVE_HELPER_PASS op="<<op<<" comparisons="<<checked<<" traps="<<traps<<"\n";
}
