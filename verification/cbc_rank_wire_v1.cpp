// Host-only CBCRANK1 codec. Identity bytes are supplied by a trusted caller.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <span>
#include <vector>
#include <algorithm>
using Bytes=std::vector<uint8_t>;
using Id=std::array<uint8_t,128>;
using Ranks=std::vector<int32_t>;
constexpr size_t header=140,max_nodes=4097;
constexpr std::array<uint8_t,8> magic{'C','B','C','R','A','N','K','1'};
static void put(Bytes& b,uint32_t v){for(int s=24;s>=0;s-=8)b.push_back(static_cast<uint8_t>(v>>s));}
static uint32_t get(std::span<const uint8_t> b,size_t pos){uint32_t v=0;for(size_t i=0;i<4;++i)v=(v<<8)|b[pos+i];return v;}
static std::optional<Bytes> encode(const Id& id,std::span<const int32_t> ranks){
    if(ranks.size()>max_nodes)return std::nullopt;
    Bytes b;b.reserve(header+4*ranks.size());
    for(auto v:magic)b.push_back(v);
    for(auto v:id)b.push_back(v);
    put(b,static_cast<uint32_t>(ranks.size()));
    for(auto r:ranks){if(r< -1||r>=static_cast<int32_t>(ranks.size()))return std::nullopt;put(b,static_cast<uint32_t>(r));}
    return b;
}
static std::optional<Ranks> decode(const Id& expected,size_t n,std::span<const uint8_t> b){
    if(n>max_nodes||b.size()!=header+4*n)return std::nullopt;
    if(!std::equal(magic.begin(),magic.end(),b.begin())||!std::equal(expected.begin(),expected.end(),b.begin()+8)||get(b,136)!=n)return std::nullopt;
    Ranks out;out.reserve(n);
    for(size_t i=0;i<n;++i){auto v=get(b,header+4*i);if(v==UINT32_MAX)out.push_back(-1);else if(v<n)out.push_back(static_cast<int32_t>(v));else return std::nullopt;}
    return out;
}
static void need(bool b){if(!b)std::abort();}
static void emit(const Bytes& b){need(std::fwrite(b.data(),1,b.size(),stdout)==b.size());}
int main(){
    Id id{};for(size_t i=0;i<id.size();++i)id[i]=static_cast<uint8_t>(i*37+11);
    unsigned cases=0,negative=0;
    for(size_t n=0;n<=5;++n){unsigned count=1;for(size_t i=0;i<n;++i)count*=n+1;
        for(unsigned k=0;k<count;++k){Ranks ranks(n);unsigned v=k;for(auto& r:ranks){r=static_cast<int32_t>(v%(n+1))-1;v/=n+1;}
            auto wire=encode(id,ranks);need(wire.has_value());need(decode(id,n,*wire)==ranks);emit(*wire);++cases;}}
    Ranks max(max_nodes,4096);auto big=encode(id,max);need(big.has_value());need(decode(id,max_nodes,*big)==max);emit(*big);
    const auto wire=*encode(id,Ranks{-1,1,0});
    for(size_t i=0;i<header;++i)for(unsigned bit=0;bit<8;++bit){auto b=wire;b[i]^=static_cast<uint8_t>(1u<<bit);need(!decode(id,3,b));++negative;}
    for(size_t n=0;n<wire.size();++n){need(!decode(id,3,std::span(wire).first(n)));++negative;}
    auto b=wire;b.push_back(0);need(!decode(id,3,b));++negative;
    need(!decode(id,4,wire));++negative;
    auto changed=id;changed[127]^=1;need(!decode(changed,3,wire));++negative;
    for(uint32_t v:{0x80000000u,0xfffffffeu,3u,0x7fffffffu}){b=wire;Bytes x;put(x,v);std::copy(x.begin(),x.end(),b.begin()+140);need(!decode(id,3,b));++negative;}
    need(!encode(id,Ranks{-2}));++negative;need(!encode(id,Ranks{1}));++negative;need(!encode(id,Ranks(max_nodes+1,0)));++negative;
    std::fprintf(stderr,"CBC_NATIVE_WIRE_PASS cases=%u max=1 negative=%u bytes=%zu\n",cases,negative,big->size());
    need(cases==8477&&negative==1282);
}
