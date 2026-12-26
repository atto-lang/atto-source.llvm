#include "../src/main/cpp/oreslang/DirectPair.hpp"
#include <iostream>
using namespace atto::direct_pair;
int main() {
    for (auto target : {Target::ms64, Target::unknown}) {
        for (unsigned i = 0; i <= 9; ++i) {
            try { (void)Plan::classify(target, i); return 1; }
            catch (const std::invalid_argument&) {}
        }
    }
    std::cout << "target triple = \"x86_64-unknown-linux-gnu\"\n%Pair = type { i64, i64 }\n";
    for (unsigned i = 0; i <= 9; ++i) {
        auto p = Plan::classify(Target::sysv64, i);
        auto args = p.operands(true);
        std::cout << "declare i64 @peer" << i << "(" << args << ")\n"
                  << "define i64 @out" << i << "(i64 %x, i64 %y) {\n";
        if (p.stack()) std::cout <<
            " %p = alloca %Pair, align 8\n"
            " %q = getelementptr %Pair, ptr %p, i32 0, i32 1\n"
            " store i64 %x, ptr %p\n store i64 %y, ptr %q\n";
        std::cout << " %r = call i64 @peer" << i << "(" << p.operands(false)
                  << ")\n ret i64 %r\n}\n"
                  << "define i64 @in" << i << "(" << args << ") {\n";
        if (p.stack()) std::cout <<
            " %q = getelementptr %Pair, ptr %p, i32 0, i32 1\n"
            " %x = load i64, ptr %p\n %y = load i64, ptr %q\n";
        std::cout << " %t = mul i64 %x, 3\n %z = add i64 %t, %y\n";
        for (unsigned j=0; j<i; ++j)
            std::cout << " %z" << j << " = add i64 %z" << (j ? std::to_string(j-1) : "")
                      << ", %a" << j << "\n";
        std::cout << " ret i64 %z" << (i ? std::to_string(i-1) : "") << "\n}\n";
    }
}
