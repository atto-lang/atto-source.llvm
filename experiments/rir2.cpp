// Standalone LLVM IR generation for bounded RIR2 modular regions.
// %r addresses a private, initialized, contiguous array of width-bit words
// in native byte order. The caller supplies at least slots * width/8 bytes.
#include <array>
#include <cstdio>
#include <iostream>
#include <string_view>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

struct Step { char op; int dst, src; };
struct Program {
    int width, slots;
    std::size_t size=0;
    std::array<Step,256> steps;
};

static int decimal(const char* p) {
    if (p[0]<'0' || p[0]>'9' || p[1]<'0' || p[1]>'9') return -1;
    return 10*(p[0]-'0')+(p[1]-'0');
}

static bool parse(Program& p) {
    char header[11];
    if (std::fread(header,1,sizeof header,stdin)!=sizeof header ||
        std::string_view(header,5)!="RIR2 " || header[7]!=' ' || header[10]!='\n')
        return false;
    p.width=decimal(header+5);
    p.slots=decimal(header+8);
    if ((p.width!=8 && p.width!=16 && p.width!=32 && p.width!=64) ||
        p.slots<2 || p.slots>16) return false;
    for (;;) {
        char line[6];
        const auto count=std::fread(line,1,sizeof line,stdin);
        if (std::ferror(stdin)) return false;
        if (!count && std::feof(stdin)) return p.size!=0;
        if (p.size==p.steps.size() || count!=sizeof line || line[5]!='\n' ||
            std::string_view("asxw").find(line[0])==std::string_view::npos)
            return false;
        const int d=decimal(line+1), s=decimal(line+3);
        if (d<0 || s<0 || d>=p.slots || s>=p.slots || d==s) return false;
        p.steps[p.size++]={line[0],d,s};
    }
}

static void emit(const Program& p, bool inverse) {
    const int w=p.width;
    std::cout << "define void @" << (inverse?"inverse":"forward") << "(ptr %r) {\nentry:\n";
    for (int k=0;k<p.slots;k++)
        std::cout << "  %p" << k << " = getelementptr i" << w << ", ptr %r, i32 " << k << '\n';
    for (std::size_t n=0;n<p.size;n++) {
        const auto [op,d,s]=p.steps[inverse ? p.size-1-n : n];
        std::cout << "  %d" << n << " = load i" << w << ", ptr %p" << d << ", align 1\n"
                  << "  %s" << n << " = load i" << w << ", ptr %p" << s << ", align 1\n";
        if (op=='w') {
            std::cout << "  store i" << w << " %s" << n << ", ptr %p" << d << ", align 1\n"
                      << "  store i" << w << " %d" << n << ", ptr %p" << s << ", align 1\n";
        } else {
            // No nsw/nuw. Overflow must wrap in the original slot width.
            const char* inst=op=='x' ? "xor" : ((op=='a')!=inverse ? "add" : "sub");
            std::cout << "  %v" << n << " = " << inst << " i" << w << " %d" << n << ", %s" << n << '\n'
                      << "  store i" << w << " %v" << n << ", ptr %p" << d << ", align 1\n";
        }
    }
    std::cout << "  ret void\n}\n";
}

int main(int argc, char**) {
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY)==-1 ||
        _setmode(_fileno(stdout), _O_BINARY)==-1) return 1;
#endif
    Program p{};
    if (argc!=1 || !parse(p)) return 1;
    emit(p,false);
    emit(p,true);
    return std::cout.flush().good() ? 0 : 1;
}
