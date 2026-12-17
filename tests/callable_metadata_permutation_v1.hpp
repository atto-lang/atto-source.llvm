#pragma once
#include "callable_metadata_plan_v1.hpp"
#include <iostream>
#include <cstdlib>
namespace metadata_permutation_v1 {
using namespace atto::metadata_v1;
constexpr std::array<std::string_view,16> labels={"s0","s1","s2","s3","s4","s5","s6","s7","s8","s9","s10","s11","s12","s13","s14","s15"};
constexpr std::array<std::size_t,8> active={0,2,4,6,9,11,13,15};
constexpr std::array<Type,3> types={Type::i64,Type::boolean,Type::string};
std::array<Slot,cap> schema{};
std::array<Item,cap> items{};
std::array<std::size_t,8> order{};
std::size_t checked=0,paths=0,denied=0;
void check(bool ok){if(!ok)std::abort();}
void verify(const Plan& p, Status expected,std::size_t n,std::uint32_t mask){
    ++checked;check(p.status==expected);
    if(expected!=Status::ok){++denied;check(p.supplied==0&&p.defaults==0);for(auto s:p.source_to_slot)check(s==0);return;}
    check(p.supplied==n&&p.defaults==(65535u^mask));
    for(std::size_t i=0;i<n;++i)check(p.source_to_slot[i]==order[i]);
}
void visit(std::size_t n,std::uint32_t mask){
    ++paths;
    auto run=[&](std::size_t size,Status expected){verify(build(schema.data(),cap,items.data(),size,nullptr,0),expected,n,mask);};
    run(n,Status::ok);
    schema[0].has_default=false;schema[15].has_default=false;
    run(n,(mask&0x8001u)==0x8001u?Status::ok:Status::missing);
    schema[0].has_default=true;schema[15].has_default=true;
    items[n]={"unknown",Type::i64};run(n+1,Status::unknown);
    if(n){items[n]=items[0];run(n+1,Status::duplicate);auto old=items[n-1];items[n-1].type=types[(order[n-1]+1)%3];run(n,Status::type);items[n-1]=old;}
    for(auto j:active){auto bit=std::uint32_t{1}<<j;if(mask&bit)continue;order[n]=j;items[n]={labels[j],types[j%3]};visit(n+1,mask|bit);}
}
inline void run(){for(std::size_t j=0;j<cap;++j)schema[j]={labels[j],types[j%3],true};visit(0,0);check(paths==109601&&checked==548003);std::cout<<"paths="<<paths<<" checks="<<checked<<" denied="<<denied<<"\n";}
}
