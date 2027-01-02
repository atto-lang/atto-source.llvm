#pragma once
#include <stdexcept>
#include <string>

// Experimental, deliberately narrow. Input is an already checked read loan
// of two to eight complete integer eightbytes, aligned to 8, with a scalar return.
// Only a prefix of u64 operands and one or two final Pairs are representable here.
namespace atto::direct_pair {
enum class Target { sysv64, ms64, unknown };

class Plan {
    unsigned prefix_;
    unsigned words_;
    Plan(unsigned n, unsigned words) : prefix_(n), words_(words) {}
public:
    static Plan classify(Target target, unsigned prefix, unsigned words=2) {
        if (target != Target::sysv64)
            throw std::invalid_argument("byval Pair: indirect or unverified ABI");
        if (prefix > 9)
            throw std::invalid_argument("byval Pair: unsupported prefix");
        if (words<2 || words>8)
            throw std::invalid_argument("byval: unsupported integer layout");
        return Plan(prefix,words);
    }
    // More than two integer eightbytes classifies the whole argument
    // as MEMORY even when the register bank is empty.
    bool stack() const { return words_>2 || prefix_ > 4; }

    bool second_stack() const { return words_>2 || prefix_ > 2; }

    static std::string pair_operand(bool indirect_ir, bool live) {
        if (indirect_ir)
            return live ? "ptr byval(%Pair) align 8 %p" : "ptr byval(%Pair) align 8 %unused";
        return live ? "i64 %x, i64 %y" : "i64 %ux, i64 %uy";
    }

    // LLVM byval on a pointer requests an outgoing stack copy here.
    // The machine boundary must still be checked against an independent peer.
    std::string prefix(bool declaration) const {
        std::string out;
        for (unsigned i = 0; i < prefix_; ++i)
            out += "i64 " + (declaration ? "%a" + std::to_string(i)
                                         : std::to_string(i+1)) + ", ";
        return out;
    }
    std::string operands(bool declaration) const {
        return prefix(declaration) + pair_operand(stack(),true);
    }
    // Conditional assignment has two simultaneously live inputs. Preserve
    // the existing ABI and expose the chosen value as %p or (%x,%y).
    std::string conditional_formals() const {
        return prefix(true) +
            (stack() ? "ptr byval(%Pair) align 8 %left" : "i64 %lx, i64 %ly") +
            (second_stack() ? ", ptr byval(%Pair) align 8 %right" : ", i64 %rx, i64 %ry");
    }
    std::string select_pair() const {
        if (stack())
            return " %p = select i1 %change, ptr %right, ptr %left\n";
        std::string ir;
        if (second_stack()) {
            ir+=" %ryaddr = getelementptr %Pair, ptr %right, i32 0, i32 1\n";
            ir+=" %rx = load i64, ptr %right, align 8\n %ry = load i64, ptr %ryaddr, align 8\n";
        }
        ir+=" %x = select i1 %change, i64 %rx, i64 %lx\n";
        ir+=" %y = select i1 %change, i64 %ry, i64 %ly\n";
        return ir;
    }
    std::string two_pair_formals(bool switched) const {
        return prefix(true) + pair_operand(stack(), !switched) + ", " +
               pair_operand(second_stack(), switched);
    }
};
}
