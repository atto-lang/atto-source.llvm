#include "callable_metadata_plan_v1.hpp"
#include <cstdlib>
#include <iostream>
using namespace atto::metadata_v1;
static void require(bool v) { if (!v) std::abort(); }
#include "callable_metadata_permutation_v1.hpp"
#include "callable_metadata_schema_v1.hpp"
int main() {
    metadata_schema_v1::run();
    metadata_permutation_v1::run();
    constexpr std::array<std::string_view,cap> labels={"a","b","c","d","e","f","g","h","i","j","k","l","m","n","o","p"};
    std::array<Slot,cap> schema{};
    for(std::size_t j=0;j<cap;++j) schema[j]={labels[j],Type::i64,true};
    constexpr auto all=(std::uint32_t{1}<<cap)-1;
    unsigned checked=0;
    for(std::uint32_t mask=0;mask<=all;++mask) {
        for(bool reverse:{false,true}) {
            std::array<Item,cap> items{};
            std::array<std::size_t,cap> expected{};
            std::size_t n=0;
            for(std::size_t i=0;i<cap;++i) {
                const auto j=reverse?cap-1-i:i;
                if(mask&(std::uint32_t{1}<<j)){items[n]={labels[j],Type::i64};expected[n++]=j;}
            }
            const auto p=build(schema.data(),cap,items.data(),n,nullptr,0);
            require(p.status==Status::ok && p.supplied==n && p.defaults==(all^mask));
            std::uint32_t actual=0;
            for(std::size_t i=0;i<n;++i){require(p.source_to_slot[i]==expected[i]);actual|=std::uint32_t{1}<<p.source_to_slot[i];}
            require(actual==mask && (actual&p.defaults)==0 && (actual|p.defaults)==all);
            ++checked;
        }
    }
    for(std::size_t j=0;j<cap;++j) {
        schema[j].has_default=false;
        require(build(schema.data(),cap,nullptr,0,nullptr,0).status==Status::missing);
        schema[j].has_default=true;
    }
    // Mixed-type schemas: rotate the single required slot with each mask.
    // Even a failure after earlier items/defaults must expose no partial plan.
    constexpr std::array<Type,3> types={Type::i64,Type::boolean,Type::string};
    unsigned mixed=0, denied=0;
    for(std::uint32_t mask=0;mask<=all;++mask) {
        const auto required=std::uint32_t{1}<<(mask%cap);
        for(std::size_t j=0;j<cap;++j) schema[j]={labels[j],types[j%3],(required&(std::uint32_t{1}<<j))==0};
        for(bool reverse:{false,true}) {
            std::array<Item,cap> items{};
            std::array<std::size_t,cap> expected{};
            std::size_t n=0;
            for(std::size_t i=0;i<cap;++i) {
                const auto j=reverse?cap-1-i:i;
                if(mask&(std::uint32_t{1}<<j)){items[n]={labels[j],types[j%3]};expected[n++]=j;}
            }
            const auto p=build(schema.data(),cap,items.data(),n,nullptr,0);
            if((mask&required)==0) {
                require(p.status==Status::missing && p.supplied==0 && p.defaults==0);
                for(auto slot:p.source_to_slot) require(slot==0);
                ++denied;
            } else {
                require(p.status==Status::ok && p.supplied==n && p.defaults==(all^mask));
                for(std::size_t i=0;i<n;++i) require(p.source_to_slot[i]==expected[i]);
            }
            ++mixed;
        }
    }
    require(checked==131072 && mixed==131072 && denied==81920);
    std::cout<<"METADATA_MIXED_HOST_ONLY "<<mixed<<" denied="<<denied<<"\n";
    std::cout<<"METADATA_CAPACITY_HOST_ONLY "<<checked<<" required_negatives=16\n";
}
