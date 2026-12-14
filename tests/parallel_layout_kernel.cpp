#include "oreslang/runtime/DopHeterogeneousLayout.hpp"
#include "oreslang/runtime/ParallelPartition.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
using namespace oreslang::dop;
static void require(bool ok) { if (!ok) throw std::runtime_error("parallel layout mismatch"); }
int main() {
    std::size_t cases=0, updates=0, padding=0;
    for (auto kind : {HeterogeneousLayout::AoS,HeterogeneousLayout::SoA,HeterogeneousLayout::AoSoA,HeterogeneousLayout::SoAoS}) {
        for (std::uint32_t lanes=1; lanes<=(kind==HeterogeneousLayout::AoSoA?1024u:1u); lanes*=2) {
            for (std::uint64_t n : {0,1,3,7,8,9,31,32,33,129}) {
                const std::vector<std::vector<std::uint32_t>> groups=kind==HeterogeneousLayout::SoAoS?std::vector<std::vector<std::uint32_t>>{{2,0},{1}}:std::vector<std::vector<std::uint32_t>>{};
                HeterogeneousPlan plan(kind,n,{{8,8},{1,1},{8,8}},lanes,groups);
                for (unsigned workers : {1u,2u,4u,7u}) {
                    std::vector<unsigned char> memory(plan.physical_bytes(),0xA5), expected=memory, live(memory.size(),0);
                    std::vector<std::uint64_t> x(n),v(n),parts(workers,0);
                    std::vector<std::uint64_t> ox(n),ov(n),of(n);
                    for (std::uint64_t i=0;i<n;++i) {
                        ox[i]=plan.absolute_address(i,0);of[i]=plan.absolute_address(i,1);ov[i]=plan.absolute_address(i,2);
                        x[i]=i*17+5;v[i]=i*3+1;
                        std::memcpy(memory.data()+ox[i],&x[i],8);std::memcpy(memory.data()+ov[i],&v[i],8);
                        memory[of[i]]=static_cast<unsigned char>(i%2);
                        for (auto o:{ox[i],ov[i]}) for (unsigned b=0;b<8;++b) {require(!live[o+b]);live[o+b]=1;}
                        require(!live[of[i]]);live[of[i]]=1;
                    }
                    expected=memory;
                    std::uint64_t sum=0;
                    for (std::uint64_t i=0;i<n;++i) {const auto value=x[i]+v[i]*3;std::memcpy(expected.data()+ox[i],&value,8);sum+=value;}
                    std::vector<std::thread> threads;
                    for (unsigned w=0;w<workers;++w) threads.emplace_back([&,w]{
                        const auto range=atto::parallel_partition::split(n,workers,w).value();
                        const auto begin=range.begin,end=range.end;
                        for (auto i=begin;i<end;++i) {
                            std::uint64_t a,b;std::memcpy(&a,memory.data()+ox[i],8);std::memcpy(&b,memory.data()+ov[i],8);
                            a+=b*3;std::memcpy(memory.data()+ox[i],&a,8);parts[w]+=a;
                        }
                    });
                    for (auto& t:threads)t.join();
                    std::uint64_t actual=0;for (auto v:parts)actual+=v;
                    require(actual==sum&&memory==expected);
                    for (std::size_t b=0;b<memory.size();++b)if(!live[b]){require(memory[b]==0xA5);++padding;}
                    ++cases;updates+=n;
                }
            }
        }
    }
    require(cases==560&&updates==14168);
    std::cout<<"PARALLEL_LAYOUT_PASS cases="<<cases<<" updates="<<updates<<" padding_bytes="<<padding<<'\n';
}
