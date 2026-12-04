#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>
#include <deque>
#include <stdexcept>

// Host planner only. Typed producer must bind independent affine loan IDs,
// fixed type/range, complete effects and edges; no runtime authority.
namespace atto::temporal {
enum class Op : std::uint8_t { Read, Write, AcquireR, AcquireW, Release, Pure, Unknown, Suspend, Stop };
struct Edge { std::size_t to; bool exceptional; };
struct Node { Op op; int id; std::vector<Edge> edges; };
struct Decision { int facts; bool omit; }; // -1 means unreachable
inline bool local(Op op) { return op<=Op::Release; }
inline int transfer(int facts,const Node& v){
    if(v.op==Op::Unknown||v.op==Op::Suspend)return 0;
    if(!local(v.op))return facts;
    const int shift=2*v.id,old=(facts>>shift)&3;
    const int next=v.op==Op::Release?0:v.op==Op::AcquireR?1:v.op==Op::Read?old|1:3;
    return (facts&~(3<<shift))|(next<<shift);
}
inline std::vector<Decision> plan(int count,const std::vector<Node>& nodes){
    const auto n=nodes.size();
    auto bad=[](){throw std::invalid_argument("E_TEMPORAL_CFG_V2_INPUT");};
    if(count<1||count>8||n<1||n>64)bad();
    for(const auto& v:nodes){
        if(v.op>Op::Stop||v.edges.size()>2*n||(local(v.op)?v.id<0||v.id>=count:v.id!=-1))bad();
        std::vector<bool> seen(2*n,false);
        for(const auto& e:v.edges){
            if(e.to>=n)bad();
            const auto key=2*e.to+static_cast<std::size_t>(e.exceptional);
            if(seen[key])bad();
            seen[key]=true;
        }
    }
    std::vector<int> facts(n,-1);facts[0]=0;
    std::vector<bool> queued(n,false);queued[0]=true;
    std::deque<std::size_t> q{0};std::size_t enqueues=1;
    while(!q.empty()){
        const auto p=q.front();q.pop_front();queued[p]=false;
        const int normal=transfer(facts[p],nodes[p]);
        for(const auto& e:nodes[p].edges){
            const auto v=e.to;const int out=e.exceptional?0:normal,next=facts[v]<0?out:facts[v]&out;
            if(next!=facts[v]){
                facts[v]=next;
                if(!queued[v]){
                    queued[v]=true;q.push_back(v);
                    if(++enqueues>static_cast<std::size_t>(2*count+1)*n+1)throw std::logic_error("E_TEMPORAL_CFG_V2_NONCONVERGENT");
                }
            }
        }
    }
    std::vector<Decision> result;result.reserve(n);
    for(std::size_t i=0;i<n;i++){
        const auto& v=nodes[i];const int need=v.op==Op::Read?1:v.op==Op::Write?2:0;
        result.push_back({facts[i],facts[i]>=0&&need!=0&&(facts[i]&(need<<(2*v.id)))!=0});
    }
    return result;
}
}
