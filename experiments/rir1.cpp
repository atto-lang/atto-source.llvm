// Standalone build-time native source emission. No guest interpreter.
#include <array>
#include <cstdio>
#include <iostream>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
#include <string_view>

struct Step {char op, dst, src;};

static void emit_c(Step step) {
    const auto [op, i, j] = step;
    if (op == 'w') {
        std::cout << "{uint64_t t=r[" << i << "];r[" << i << "]=r[" << j
                  << "];r[" << j << "]=t;}\n";
    } else {
        const char sign = op == 'a' ? '+' : op == 's' ? '-' : '^';
        std::cout << "r[" << i << "]" << sign << "=r[" << j << "];\n";
    }
}

// ELF x86-64 System V, GNU assembler syntax. rdi points at four private
// uint64_t slots. Only caller-saved rax, rcx and status flags may change.
static void emit_x86(Step step) {
    const int i=8*(step.dst-'0'), j=8*(step.src-'0');
    std::cout << "  movq " << j << "(%rdi),%rax\n";
    if (step.op=='w') {
        std::cout << "  movq " << i << "(%rdi),%rcx\n"
                  << "  movq %rax," << i << "(%rdi)\n"
                  << "  movq %rcx," << j << "(%rdi)\n";
    } else {
        const char* op=step.op=='a' ? "addq" : step.op=='s' ? "subq" : "xorq";
        std::cout << "  " << op << " %rax," << i << "(%rdi)\n";
    }
}

// AAPCS64 and RV64I leaf functions. Both use the first argument as the
// base of four aligned private u64 slots and two caller-saved scratch registers.
static void emit_aarch64(Step step) {
    const int d=8*(step.dst-'0'), s=8*(step.src-'0');
    std::cout << "  ldr x1,[x0,#" << d << "]\n"
              << "  ldr x2,[x0,#" << s << "]\n";
    if (step.op=='w') {
        std::cout << "  str x2,[x0,#" << d << "]\n"
                  << "  str x1,[x0,#" << s << "]\n";
    } else {
        const char* op=step.op=='a' ? "add" : step.op=='s' ? "sub" : "eor";
        std::cout << "  " << op << " x1,x1,x2\n"
                  << "  str x1,[x0,#" << d << "]\n";
    }
}

static void emit_rv64(Step step) {
    const int d=8*(step.dst-'0'), s=8*(step.src-'0');
    std::cout << "  ld t0," << d << "(a0)\n"
              << "  ld t1," << s << "(a0)\n";
    if (step.op=='w') {
        std::cout << "  sd t1," << d << "(a0)\n"
                  << "  sd t0," << s << "(a0)\n";
    } else {
        const char* op=step.op=='a' ? "add" : step.op=='s' ? "sub" : "xor";
        std::cout << "  " << op << " t0,t0,t1\n"
                  << "  sd t0," << d << "(a0)\n";
    }
}

int main(int argc, char** argv) {
    auto emit=emit_c;
    if (argc==2) {
        const std::string_view flag(argv[1]);
        if (flag=="--x86-64") emit=emit_x86;
        else if (flag=="--aarch64") emit=emit_aarch64;
        else if (flag=="--rv64") emit=emit_rv64;
        else return 1;
    } else if (argc!=1) return 1;
#ifdef _WIN32
    if (_setmode(_fileno(stdin), _O_BINARY)==-1 ||
        _setmode(_fileno(stdout), _O_BINARY)==-1) return 1;
#endif
    std::array<Step,256> program{};
    char header[5];
    if (std::fread(header,1,5,stdin)!=5 || std::string_view(header,5)!="RIR1\n") return 1;
    std::size_t n=0;
    for (;;) {
        char line[4];
        const auto count=std::fread(line,1,4,stdin);
        // A read error after a complete row must never certify a prefix.
        if (std::ferror(stdin)) return 1;
        if (!count && std::feof(stdin)) break;
        if (n==program.size() || count!=4 || line[3]!='\n' ||
            std::string_view("asxw").find(line[0])==std::string_view::npos ||
            line[1]<'0' || line[1]>'3' || line[2]<'0' || line[2]>'3' || line[1]==line[2])
            return 1;
        program[n++]={line[0],line[1],line[2]};
    }
    if (!n) return 1;
    const bool assembly=emit!=emit_c;
    if (emit==emit_rv64) std::cout << ".option norvc\n";
    std::cout << (assembly ? ".text\n.globl forward\n.type forward,@function\nforward:\n"
                      : "#include <stdint.h>\nvoid forward(uint64_t r[4]){\n");
    for (std::size_t i=0;i<n;i++) emit(program[i]);
    std::cout << (assembly ? "  ret\n.size forward,.-forward\n.globl inverse\n.type inverse,@function\ninverse:\n"
                      : "}\nvoid inverse(uint64_t r[4]){\n");
    while (n) {
        Step s=program[--n];
        if (s.op=='a') s.op='s';
        else if (s.op=='s') s.op='a';
        emit(s);
    }
    std::cout << (assembly ? "  ret\n.size inverse,.-inverse\n.section .note.GNU-stack,\"\",@progbits\n"
                      : "}\n") << std::flush;
    return std::cout.good() ? 0 : 1;
}
