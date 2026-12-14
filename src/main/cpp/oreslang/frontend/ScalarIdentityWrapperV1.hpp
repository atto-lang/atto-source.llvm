#pragma once
#include "oreslang/frontend/AttoIndexDeclarationsV1.hpp"
#include <map>
#include <set>
#include <stdexcept>
namespace oreslang::scalar_identity_wrapper_v1 {
// Closed-world experimental scalar source, after original verified lowering.
// No default mode change, external interposition, frame observation or certificates.
inline std::size_t elide(Program& p,std::string_view source) {
    using K=Expression::Kind;
    const auto need=[](bool ok){if(!ok)throw std::runtime_error("E_WRAPPER_PROFILE");};
    (void)index_facts_v1::declarations(p,source,"wrapper.atto",true);
    need(!p.native_continuation && !p.foreign_i64_granted && p.functions.size()<=32);
    std::map<std::string,std::size_t> ids;
    for(std::size_t i=0;i<p.functions.size();++i){
        const auto& f=p.functions[i];
        need(ids.emplace(f.name,i).second && f.parameters.size()<=8 &&
             f.exported==(f.name=="main") && !f.returns_void &&
             f.return_type==ScalarType::I64 && f.result &&
             f.locals.empty() && f.statements.empty() && f.early_returns.empty() &&
             !f.bounded_actor_churn && !f.has_declared_effects &&
             !f.caught_throw_value && f.catch_binding.empty() &&
             f.caught_throw_defers.empty() && f.actor_field_writes.empty() &&
             f.ready_future_actor.empty() && f.ready_await_form==NativeAwaitForm::None);
        for(const auto& a:f.parameters)need(a.scalar_type==ScalarType::I64);
    }
    need(ids.count("main") && p.functions.at(ids.at("main")).parameters.empty());
    std::vector<std::set<std::size_t>> edges(p.functions.size());
    std::size_t nodes=0;
    const auto positional=[](const Expression& e){
        return e.argument_names.empty() ||
            (e.argument_names.size()==e.arguments.size() &&
             std::all_of(e.argument_names.begin(),e.argument_names.end(),
                         [](const auto& n){return n.empty();}));
    };
    const auto scan=[&](auto&& self,const Expression& e,const Function& f,
                       std::set<std::size_t>& outgoing,unsigned depth)->void{
        need(depth<=32 && ++nodes<=4096 && index_facts_v1::plain(e) &&
             e.resolved_type==ScalarType::I64);
        if(e.kind==K::Call){
            need(!e.left && !e.right && ids.count(e.name) && e.name!="main");
            const auto i=ids.at(e.name);
            need(e.arguments.size()==p.functions[i].parameters.size() &&
                 (e.argument_names.empty() || e.argument_names.size()==e.arguments.size()));
            outgoing.insert(i);
            for(const auto& a:e.arguments){need(bool(a));self(self,*a,f,outgoing,depth+1);}
            return;
        }
        need(e.arguments.empty() && e.argument_names.empty());
        if(e.kind==K::Integer){need(!e.left && !e.right && e.name.empty());return;}
        if(e.kind==K::Variable){
            need(!e.left && !e.right &&
                 std::any_of(f.parameters.begin(),f.parameters.end(),[&](const auto& a){return a.name==e.name;}));
            return;
        }
        need(e.name.empty() && bool(e.left));
        if(e.kind==K::Negate)need(!e.right);
        else need((e.kind==K::Add || e.kind==K::Subtract || e.kind==K::Multiply) && bool(e.right));
        self(self,*e.left,f,outgoing,depth+1);
        if(e.right)self(self,*e.right,f,outgoing,depth+1);
    };
    for(std::size_t i=0;i<p.functions.size();++i)scan(scan,*p.functions[i].result,p.functions[i],edges[i],0);
    std::vector<unsigned> state(p.functions.size());
    const auto visit=[&](auto&& self,std::size_t i)->void{
        need(state[i]!=1);if(state[i]==2)return;state[i]=1;
        for(auto j:edges[i])self(self,j);
        state[i]=2;
    };
    for(std::size_t i=0;i<state.size();++i)visit(visit,i);
    std::map<std::string,std::string> targets;
    for(const auto& f:p.functions){
        const auto& e=*f.result;
        if(f.exported || e.kind!=K::Call || !positional(e) ||
           !edges[ids.at(e.name)].empty() || e.arguments.size()!=f.parameters.size())continue;
        bool identity=true;
        for(std::size_t i=0;i<e.arguments.size();++i)
            identity &= e.arguments[i]->kind==K::Variable && e.arguments[i]->name==f.parameters[i].name;
        if(identity)targets.emplace(f.name,e.name);
    }
    std::size_t count=0;
    const auto rewrite=[&](auto&& self,Expression& e)->void{
        if(e.left)self(self,*e.left);
        if(e.right)self(self,*e.right);
        for(auto& a:e.arguments)self(self,*a);
        if(e.kind==K::Call && positional(e)){
            const auto it=targets.find(e.name);
            if(it!=targets.end()){e.name=it->second;++count;}
        }
    };
    for(auto& f:p.functions)rewrite(rewrite,*f.result);
    return count;
}
}
