// Standalone logical layout candidate; not production LLVM source lowering.
// Corresponding Java #2767 lifetime / alignment / budget contract.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <optional>
#include <span>
#include <vector>
struct Life { int begin,end,bytes,align; };
struct Layout { std::vector<int> offsets; int bytes=0,align=1; bool operator==(const Layout&)const=default; };
static int aligned(int n,int a){return (n+a-1)&-a;}
static bool live(Life a,Life b){return a.begin<b.end&&b.begin<a.end;}
static bool overlap(int a,int an,int b,int bn){return a<b+bn&&b<a+an;}
static void check(bool v){if(!v){std::fputs("layout mismatch\n",stderr);std::abort();}}
static std::optional<Layout> plan(std::span<const Life> v,int budget) {
    if(budget<0||budget>65536||v.size()>256)return {};
    Layout result;result.offsets.resize(v.size(),-1);
    std::vector<size_t> order(v.size());std::iota(order.begin(),order.end(),0);
    for(auto x:v){
        if(x.begin<0||x.end<=x.begin||x.bytes<=0||x.bytes>65536||x.align<=0||x.align>64||(x.align&(x.align-1)))return {};
        result.align=std::max(result.align,x.align);
    }
    std::stable_sort(order.begin(),order.end(),[&](auto a,auto b){return v[a].begin<v[b].begin;});
    std::vector<size_t> active;
    for(auto id:order){
        auto x=v[id];
        std::erase_if(active,[&](auto i){return v[i].end<=x.begin;});
        std::sort(active.begin(),active.end(),[&](auto a,auto b){return result.offsets[a]<result.offsets[b];});
        int p=0;
        for(auto i:active){
            p=aligned(p,x.align);
            if(p<=result.offsets[i]&&x.bytes<=result.offsets[i]-p)break;
            p=std::max(p,result.offsets[i]+v[i].bytes);
        }
        p=aligned(p,x.align);
        if(p>budget||x.bytes>budget-p)return {};
        result.bytes=std::max(result.bytes,p+x.bytes);
        if(aligned(result.bytes,result.align)>budget)return {};
        result.offsets[id]=p;active.push_back(id);
    }
    result.bytes=aligned(result.bytes,result.align);return result;
}
static std::optional<Layout> oracle(std::span<const Life> v,int budget){
    Layout r;r.offsets.resize(v.size(),-1);
    std::vector<size_t> order(v.size());std::iota(order.begin(),order.end(),0);
    std::stable_sort(order.begin(),order.end(),[&](auto a,auto b){return v[a].begin<v[b].begin;});
    for(auto x:v)r.align=std::max(r.align,x.align);
    for(auto i:order){
        auto x=v[i];int found=-1;
        for(int p=0;p<=budget-x.bytes;p++){
            if(p%x.align)continue;
            bool ok=true;
            for(size_t j=0;j<v.size();j++)if(r.offsets[j]>=0&&live(x,v[j])&&overlap(p,x.bytes,r.offsets[j],v[j].bytes))ok=false;
            if(ok){found=p;break;}
        }
        if(found<0)return {};
        r.bytes=std::max(r.bytes,found+x.bytes);
        if(((r.bytes+r.align-1)/r.align)*r.align>budget)return {};
        r.offsets[i]=found;
    }
    r.bytes=((r.bytes+r.align-1)/r.align)*r.align;return r;
}
int main(){
    std::vector<Life> options;
    for(int b=0;b<3;b++)for(int e=b+1;e<=3;e++)for(int n:{1,3,8})for(int a:{1,2,4})options.push_back({b,e,n,a});
    int cases=0,accepted=0,rejected=0;
    for(auto a:options)for(auto b:options)for(auto c:options)for(int budget:{0,8,16,32}){
        std::array v{a,b,c};
        auto p=plan(v,budget);check(p==oracle(v,budget));++cases;
        if(!p){++rejected;continue;}++accepted;
        for(size_t i=0;i<v.size();i++){
            check(p->offsets[i]%v[i].align==0&&p->offsets[i]+v[i].bytes<=p->bytes);
            for(size_t j=0;j<i;j++)if(live(v[i],v[j]))check(!overlap(p->offsets[i],v[i].bytes,p->offsets[j],v[j].bytes));
        }
    }
    check(plan(std::array{Life{0,1,65536,64}},65536)->bytes==65536);
    check(plan(std::array{Life{0,1,32,16},Life{1,2,32,16}},32)->bytes==32);
    check(!plan(std::array{Life{0,2,32,16},Life{1,2,32,16}},32));
    for(auto x:{Life{0,0,1,1},Life{-1,1,1,1},Life{0,1,0,1},Life{0,1,1,3},Life{0,1,2147483647,1}})check(!plan(std::array{x},65536));
    check(!plan(std::array{Life{0,1,1,64}},63));check(!plan({},65537));
    std::printf("AGGREGATE_STACK_LAYOUT_PASS cases=%d accepted=%d rejected=%d negatives=8\n",cases,accepted,rejected);
}
