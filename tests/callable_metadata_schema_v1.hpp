#pragma once
#include "callable_metadata_plan_v1.hpp"
#include <cstdlib>
#include <iostream>
#include <string>
namespace metadata_schema_v1 {
using namespace atto::metadata_v1;
inline void run() {
    unsigned checks=0;
    auto check=[&](std::string_view name,Status expected){
        const Slot slot{name,Type::i64,true};
        const auto p=build(&slot,1,nullptr,0,nullptr,0);
        if(p.status!=expected||p.supplied!=0||p.defaults!=(expected==Status::ok?1u:0u))std::abort();
        ++checks;
    };
    for(unsigned c=0;c<256;++c){
        const bool alpha=(c>=65&&c<=90)||(c>=97&&c<=122)||c==95;
        const bool digit=c>=48&&c<=57;
        const char ch=static_cast<char>(c);
        check(std::string(1,ch),alpha?Status::ok:Status::schema);
        check(std::string("x")+ch,alpha||digit?Status::ok:Status::schema);
    }
    for(auto n:{127u,128u,129u})check(std::string(n,'a'),n<=128?Status::ok:Status::schema);
    for(auto n:{"","self","this"})check(n,Status::schema);
    for(auto n:{"Self","This","self_","this1"})check(n,Status::ok);
    if(checks!=522)std::abort();
    std::cout<<"METADATA_SCHEMA_HOST_ONLY "<<checks<<'\n';
}
}
