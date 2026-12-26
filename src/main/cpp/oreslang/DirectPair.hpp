#pragma once
#include <stdexcept>
#include <string>

// Experimental, deliberately narrow. Input is an already checked read loan
// of {u64,u64} at offsets 0,8, alignment 8, with a scalar return.
// Only a prefix of u64 operands and a final Pair are representable here.
namespace atto::direct_pair {
enum class Target { sysv64, ms64, unknown };

class Plan {
    unsigned prefix_;
    explicit Plan(unsigned n) : prefix_(n) {}
public:
    static Plan classify(Target target, unsigned prefix) {
        if (target != Target::sysv64)
            throw std::invalid_argument("byval Pair: indirect or unverified ABI");
        if (prefix > 9)
            throw std::invalid_argument("byval Pair: unsupported prefix");
        return Plan(prefix);
    }
    bool stack() const { return prefix_ > 4; }

    // LLVM byval on a pointer requests an outgoing stack copy here.
    // The machine boundary must still be checked against an independent peer.
    std::string operands(bool declaration) const {
        std::string out;
        for (unsigned i = 0; i < prefix_; ++i)
            out += "i64 " + (declaration ? "%a" + std::to_string(i)
                                         : std::to_string(i+1)) + ", ";
        if (stack()) return out + "ptr byval(%Pair) align 8 %p";
        return out + "i64 %x, i64 %y";
    }
};
}
