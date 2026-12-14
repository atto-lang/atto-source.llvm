#include "callable_metadata_plan_v1.hpp"
#include <cstdlib>
#include <iostream>
using namespace atto::metadata_v1;
static void require(bool v) { if (!v) std::abort(); }
int main() {
    const Slot schema[] = {{"prefix",Type::string,true},{"sep",Type::string,true},{"tag",Type::i64,false}};
    const std::string_view ordinary[] = {"args"};
    const Item alphabet[] = {{"prefix",Type::string},{"sep",Type::string},{"tag",Type::i64},
        {"prefix",Type::i64},{"sep",Type::boolean},{"tag",Type::string},{"args",Type::string},
        {"self",Type::string},{"other",Type::string},{"",Type::string}};
    unsigned total=0, accepted=0, rejected=0;
    for (std::size_t n=0, combinations=1;n<=4;++n,combinations*=10) {
        for (std::size_t code=0;code<combinations;++code) {
            std::array<Item,4> items{};
            auto digits=code;
            std::array<unsigned,3> counts{};
            bool bad=false;
            for (std::size_t i=0;i<n;++i) {
                const auto d=digits%10; digits/=10; items[i]=alphabet[d];
                if (d>=3) bad=true; else ++counts[d];
            }
            const bool expected=!bad && counts[0]<=1 && counts[1]<=1 && counts[2]==1;
            const auto p=build(schema,3,items.data(),n,ordinary,1);
            require((p.status==Status::ok)==expected);
            if (expected) {
                ++accepted; require(p.supplied==n);
                require(p.defaults==((counts[0]?0u:1u)|(counts[1]?0u:2u)));
                for(std::size_t i=0;i<n;++i) require(schema[p.source_to_slot[i]].name==items[i].name);
            } else {
                ++rejected; require(p.supplied==0 && p.defaults==0);
                for(auto slot:p.source_to_slot) require(slot==0);
            }
            ++total;
        }
    }
    const Slot duplicate[]={{"x",Type::i64,true},{"x",Type::i64,true}};
    const Slot collision[]={{"args",Type::i64,true}};
    const Slot receiver[]={{"self",Type::i64,true}};
    const Slot wrong_type[]={{"x",static_cast<Type>(255),true}};
    require(build(duplicate,2,nullptr,0,nullptr,0).status==Status::schema);
    require(build(collision,1,nullptr,0,ordinary,1).status==Status::schema);
    require(build(receiver,1,nullptr,0,nullptr,0).status==Status::schema);
    require(build(wrong_type,1,nullptr,0,nullptr,0).status==Status::schema);
    require(build(nullptr,0,nullptr,0,nullptr,0).status==Status::schema);
    require(build(nullptr,17,nullptr,0,nullptr,0).status==Status::limit);
    require(build(schema,3,nullptr,1,ordinary,1).status==Status::schema);
    require(build(schema,3,nullptr,0,nullptr,1).status==Status::schema);
    std::cout<<"METADATA_PLAN_HOST_ONLY "<<total<<" accepted="<<accepted<<" rejected="<<rejected<<" explicit_negatives=8\n";
}
