// Production Atto source -> parser AST -> typed inverted MIR -> LLVM IR.
#include "oreslang/frontend/Parser.hpp"
#include "oreslang/types/InvertedProductionSourceMir.hpp"

#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

int main(int argc, char** argv) {
    try {
        if (argc != 2)
            throw std::invalid_argument("usage: emitter <valid|uninitialized|capacity-oob>");
        const std::string_view mode(argv[1]);
        const std::string_view terminal_read =
            mode == "valid" ? "return rows.get(0, left);"
          : mode == "uninitialized" ? "return rows.get(1, left);"
          : mode == "capacity-oob" ? "return rows.get(3, left);"
          : throw std::invalid_argument("unknown production source fixture");

        const std::string source =
            "define inverted struct Pair as\n"
            "    let left: i64;\n"
            "    let right: i64;\n"
            "end\n"
            "fnc main(): int {\n"
            "    let rows = InvertedArray<Pair>.with_capacity(3);\n"
            "    rows.push(10, 20);\n"
            "    rows.set(0, left, 42);\n" +
            std::string(terminal_read) + "\n"
            "}\n";

        const auto program = oreslang::parse_unresolved_program(source);
        if (program.inverted_structs.size() != 1 || !program.inverted_main ||
            program.inverted_main->operations.size() != 3)
            throw std::logic_error("production parser did not preserve the complete inverted main AST");
        if (!program.functions.empty() || !program.classes.empty() ||
            !program.actors.empty() || !program.imports.empty())
            throw std::logic_error("production inverted source unexpectedly admitted unrelated declarations");

        const auto verified = oreslang::dop::mir::verify_production_inverted_i64(program);
        const auto ir = oreslang::dop::mir::emit_native_i64_pair_ir(
            verified.mir, verified.operands);
        if (ir.find("store i64 42") == std::string::npos ||
            ir.find("icmp ult i64") == std::string::npos ||
            ir.find("call void @llvm.trap()") == std::string::npos ||
            ir.find("load i64") == std::string::npos)
            throw std::logic_error("production inverted MIR LLVM IR missed field access or bounds guards");
        std::cout << ir;
        return std::cout.good() ? 0 : 74;
    } catch (const std::exception& error) {
        std::cerr << "INVERTED_PRODUCTION_SOURCE_MIR_REJECTED: " << error.what() << "\n";
        return 2;
    }
}
