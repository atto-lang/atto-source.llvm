// Fixture-only LLVM C API experiment. Never used by the production compiler.
// Input is the closed, existing borrow-tail-forward.atto fixture (or the
// source-free harness control). No general pointer/ownership admission.
#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/IRReader.h>
#include <cstdio>

static bool plain(LLVMValueRef value, unsigned n, bool call) {
    for (unsigned i = 0; i <= n; ++i) {
        if (call ? LLVMGetCallSiteAttributeCount(value, i)
                 : LLVMGetAttributeCountAtIndex(value, i)) return false;
    }
    return !(call ? LLVMGetCallSiteAttributeCount(value, LLVMAttributeFunctionIndex)
                  : LLVMGetAttributeCountAtIndex(value, LLVMAttributeFunctionIndex));
}

static bool direct(LLVMValueRef c, LLVMValueRef f) {
    return c && LLVMIsACallInst(c) && LLVMGetCalledValue(c) == f &&
        LLVMGetNumOperandBundles(c) == 0 && LLVMGetNumArgOperands(c) == 1 &&
        LLVMGetNumOperands(c) == 2 && LLVMGetOperand(c, 1) == f &&
        LLVMGetCalledFunctionType(c) == LLVMGlobalGetValueType(f) &&
        LLVMGetInstructionCallConv(c) == LLVMGetFunctionCallConv(f) &&
        plain(c, 1, true);
}

// A fixture leaf must be a single non-atomic, non-volatile scalar load
// directly from its incoming pointer, returned unchanged. A general terminal
// could observe a frame, call back into the wrapper or perform cleanup.
static bool simple_leaf(LLVMValueRef f) {
    if (LLVMCountBasicBlocks(f) != 1 || LLVMHasPersonalityFn(f)) return false;
    auto load = LLVMGetFirstInstruction(LLVMGetFirstBasicBlock(f));
    if (!load || !LLVMIsALoadInst(load) || LLVMGetNumOperands(load) != 1 ||
        LLVMGetOperand(load, 0) != LLVMGetParam(f, 0) ||
        LLVMGetVolatile(load) || LLVMGetOrdering(load) != LLVMAtomicOrderingNotAtomic ||
        LLVMGetTypeKind(LLVMTypeOf(load)) != LLVMIntegerTypeKind ||
        LLVMGetIntTypeWidth(LLVMTypeOf(load)) != 64) return false;
    auto ret = LLVMGetNextInstruction(load);
    return ret && LLVMIsAReturnInst(ret) && LLVMGetNumOperands(ret) == 1 &&
        LLVMGetOperand(ret, 0) == load && !LLVMGetNextInstruction(ret);
}

static bool rewrite(LLVMModuleRef m) {
    auto wrapper = LLVMGetNamedFunction(m, "forward");
    auto leaf = LLVMGetNamedFunction(m, "inspect");
    auto owner = LLVMGetNamedFunction(m, "local_owner");
    if (!wrapper || !leaf || !owner || LLVMCountParams(wrapper) != 1 ||
        LLVMCountParams(leaf) != 1 || LLVMCountBasicBlocks(wrapper) != 1 ||
        !LLVMCountBasicBlocks(leaf) || !LLVMCountBasicBlocks(owner) ||
        LLVMGlobalGetValueType(wrapper) != LLVMGlobalGetValueType(leaf) ||
        LLVMIsFunctionVarArg(LLVMGlobalGetValueType(wrapper)) ||
        LLVMGetTypeKind(LLVMTypeOf(LLVMGetParam(wrapper, 0))) != LLVMPointerTypeKind ||
        LLVMGetFunctionCallConv(wrapper) != LLVMGetFunctionCallConv(leaf) ||
        LLVMHasPersonalityFn(wrapper) || !plain(wrapper, 1, false) ||
        !plain(leaf, 1, false) || !simple_leaf(leaf)) return false;
    auto body = LLVMGetFirstInstruction(LLVMGetFirstBasicBlock(wrapper));
    if (!direct(body, leaf) || !LLVMIsTailCall(body) ||
        LLVMGetOperand(body, 0) != LLVMGetParam(wrapper, 0)) return false;
    auto ret = LLVMGetNextInstruction(body);
    if (!ret || !LLVMIsAReturnInst(ret) || LLVMGetNumOperands(ret) != 1 ||
        LLVMGetOperand(ret, 0) != body || LLVMGetNextInstruction(ret)) return false;

    LLVMValueRef selected = nullptr;
    for (auto block = LLVMGetFirstBasicBlock(owner); block; block = LLVMGetNextBasicBlock(block))
        for (auto i = LLVMGetFirstInstruction(block); i; i = LLVMGetNextInstruction(i))
            if (LLVMIsACallInst(i) && LLVMGetCalledValue(i) == wrapper) {
                if (selected || !direct(i, wrapper) || LLVMIsTailCall(i)) return false;
                selected = i;
            }
    if (!selected) return false;
    // Change only the callee operand. Keep the owner slot, argument, return
    // uses, metadata and all symbols. This is not authorization to ship it.
    const auto arg = LLVMGetOperand(selected, 0);
    LLVMSetOperand(selected, 1, leaf);
    return direct(selected, leaf) && LLVMGetOperand(selected, 0) == arg;
}

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    auto ctx = LLVMContextCreate();
    LLVMMemoryBufferRef buffer = nullptr;
    LLVMModuleRef m = nullptr;
    char* err = nullptr;
    auto fail = [&]() {
        if (err) { std::fprintf(stderr, "%s\n", err); LLVMDisposeMessage(err); }
        if (m) LLVMDisposeModule(m);
        LLVMContextDispose(ctx);
        return 1;
    };
    if (LLVMCreateMemoryBufferWithContentsOfFile(argv[1], &buffer, &err) ||
        LLVMParseIRInContext(ctx, buffer, &m, &err)) return fail();
    if (LLVMVerifyModule(m, LLVMReturnStatusAction, &err)) return fail();
    LLVMDisposeMessage(err); err = nullptr;
    if (!rewrite(m)) { std::fputs("fixture forwarding rejected\n", stderr); return fail(); }
    if (LLVMVerifyModule(m, LLVMReturnStatusAction, &err)) return fail();
    LLVMDisposeMessage(err); err = nullptr;
    if (LLVMPrintModuleToFile(m, argv[2], &err)) return fail();
    LLVMDisposeModule(m); LLVMContextDispose(ctx);
    return 0;
}
