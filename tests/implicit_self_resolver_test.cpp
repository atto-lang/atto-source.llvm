#include "oreslang/frontend/MethodResolver.hpp"
#include <iostream>
#include <stdexcept>
#include <string>

using namespace oreslang;

namespace {
Program sample(bool mut = false) {
    Program p;
    auto& cls = p.classes.emplace_back();
    cls.name = "Counter";
    for (const auto* name : {"helper", "answer"}) {
        auto& slot = cls.methods.emplace_back();
        slot.name = name;
        slot.public_member = slot.name == "answer";
        slot.mutable_receiver = mut;
        auto& fn = p.functions.emplace_back();
        fn.method_owner = cls.name;
        fn.name = cls.name + "." + name;
        fn.exported = slot.public_member;
        auto& self = fn.parameters.emplace_back();
        self.name = "self";
        self.class_name = cls.name;
        self.mode = mut ? Parameter::Mode::BorrowMut : Parameter::Mode::Borrow;
    }
    auto& call = p.functions.back().result;
    call = std::make_unique<Expression>();
    call->kind = Expression::Kind::Call;
    call->name = "helper";
    p.functions.emplace_back().name = "helper";
    return p;
}
void check_call(const Expression& e, bool mut) {
    if (e.name != "Counter.helper" || e.arguments.size() != 1 ||
        e.arguments[0]->kind != (mut ? Expression::Kind::BorrowMut : Expression::Kind::Borrow) ||
        !e.arguments[0]->left || e.arguments[0]->left->name != "self")
        throw std::runtime_error("missing typed lexical receiver");
}
template<class Edit>
void reject(Edit edit, const std::string& reason) {
    auto p = sample();
    edit(p);
    try { resolve_native_methods(p); }
    catch (const std::runtime_error& ex) {
        if (std::string(ex.what()).find(reason) != std::string::npos) return;
        throw;
    }
    throw std::runtime_error("accepted malformed method: " + reason);
}
}
int main() {
    for (bool mut : {false,true}) {
        auto p = sample(mut);
        resolve_native_methods(p);
        check_call(*p.functions[1].result, mut);
        resolve_native_methods(p);
        check_call(*p.functions[1].result, mut);
    }
    auto p = sample();
    auto& f = p.functions[1];
    auto& local = f.locals.emplace_back();
    local.name = "helper";
    local.initializer = std::move(f.result);
    resolve_native_methods(p);
    check_call(*local.initializer, false);
    auto free_call = sample();
    free_call.functions[1].result->name = "outside";
    free_call.functions.back().name = "outside";
    resolve_native_methods(free_call);
    const auto& call = *free_call.functions[1].result;
    if (call.name != "outside" || !call.arguments.empty())
        throw std::runtime_error("free function acquired a receiver");
    reject([](Program& x){ x.functions[0].parameters[0].mode = Parameter::Mode::Value; }, "invalid compiler-owned method receiver");
    reject([](Program& x){ x.functions[0].exported = true; }, "signature/visibility mismatch");
    reject([](Program& x){ x.functions[0].parameters[0].mode = Parameter::Mode::BorrowMut; }, "signature/visibility mismatch");
    reject([](Program& x){ x.functions.erase(x.functions.begin()); }, "has no body");
    reject([](Program& x){ x.classes[0].methods.erase(x.classes[0].methods.begin()); }, "no declared slot");
    reject([](Program& x){ x.functions[1].locals.emplace_back().name = "helper"; }, "shadowed");
    reject([](Program& x){ x.functions[1].result->arguments.push_back(std::make_unique<Expression>()); }, "wrong implicit call arity");
    reject([](Program& x){
        resolve_native_methods(x);
        x.functions.back().result = std::move(x.functions[1].result);
    }, "private instance method");
    std::cout << "PASS implicit receiver resolution and method authority\n";
}
