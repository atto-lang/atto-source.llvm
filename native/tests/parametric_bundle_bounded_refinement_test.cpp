#include "parametric_bundle_refinement.hpp"
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
using namespace atto::parametric;
using A = Argument<int>;
using Args = std::vector<A>;
using Map = std::map<std::string,int>;
using Names = std::vector<std::string>;
static const std::vector<Formal<int>> schema{
    {"b", [](int n){ return n==0 || n==1; }},
    {"a", [](int n){ return n==0 || n==1; }}
};
static void require(bool b) { if(!b) std::abort(); }
static std::optional<Map> oracle_map(const Args& args) {
    Map m;
    for (const auto& [k,v]: args) {
        if ((k!="a" && k!="b") || (v!=0 && v!=1) || !m.emplace(k,v).second) return std::nullopt;
    }
    return m;
}
static Args canonical(const Map& m) {
    Args r;
    for(const std::string k: {"b","a"}) if(m.count(k)) r.emplace_back(k,m.at(k));
    return r;
}
static std::optional<Args> oracle_bind(const Args& a,const Args& b,bool refine) {
    auto x=oracle_map(a), y=oracle_map(b);
    if(!x || !y) return std::nullopt;
    for(const auto& [k,v]:*y) {
        if(!refine && x->count(k)) return std::nullopt;
        x->insert_or_assign(k,v);
    }
    return canonical(*x);
}
static std::optional<Args> oracle_infer(const Args& a,const Args& b,const Names& holes,const Args& e) {
    auto x=oracle_map(a), y=oracle_map(b), z=oracle_map(e);
    if(!x || !y || !z) return std::nullopt;
    const std::set<std::string> h(holes.begin(),holes.end());
    if(h.size()!=holes.size() || h.size()!=z->size()) return std::nullopt;
    for(const auto& k:h) if(!x->count(k)||y->count(k)||!z->count(k)) return std::nullopt;
    for(const auto& [k,v]:*y) x->insert_or_assign(k,v);
    for(const auto& [k,v]:*z) x->insert_or_assign(k,v);
    return canonical(*x);
}
template<class F> static void check(const std::optional<Args>& expected,F actual) {
    try { const auto result=actual(); require(expected && *expected==result); }
    catch(const std::invalid_argument&) { require(!expected); }
}
static std::vector<Args> sequences(const Args& alphabet) {
    std::vector<Args> s(1);
    for(const auto& a:alphabet) { s.push_back({a}); for(const auto& b:alphabet) s.push_back({a,b}); }
    return s;
}
int main() {
    const auto all=sequences({{"a",0},{"a",1},{"b",0},{"b",1},{"a",-1},{"b",-1},{"c",0}});
    const auto small=sequences({{"a",0},{"a",1},{"b",0},{"b",1}});
    const std::vector<Names> holes={{},{"a"},{"b"},{"a","b"},{"b","a"},{"a","a"},{"b","b"},{"c"}};
    std::size_t bcount=0,icount=0;
    for(const auto& a:all) for(const auto& b:all) for(bool refine:{false,true}) {
        const auto saved_a=a, saved_b=b;
        check(oracle_bind(a,b,refine),[&]{return bind(schema,a,b,refine?Mode::refinement:Mode::application);});
        require(a==saved_a && b==saved_b); ++bcount;
    }
    for(const auto& a:small) for(const auto& b:small) for(const auto& e:small) for(const auto& h:holes) {
        const auto saved_a=a, saved_b=b, saved_e=e; const auto saved_h=h;
        check(oracle_infer(a,b,h,e),[&]{return refine_inferred(schema,a,b,h,e);});
        require(a==saved_a && b==saved_b && e==saved_e && h==saved_h); ++icount;
    }
    require(bcount==6498 && icount==74088);
    std::cout<<"BUNDLE_BOUNDED_REFINEMENT bind="<<bcount<<" infer="<<icount<<" total="<<(bcount+icount)<<'\n';
}
