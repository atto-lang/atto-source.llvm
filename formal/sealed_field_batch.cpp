#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Typed static metadata reference, not parser, manifest or runtime admission.
enum class Scalar { Int, Bool };
enum class Binding { Let, Val };
struct Identity { std::string_view package, ns, actor; bool operator==(const Identity&) const = default; };
struct Req { std::string_view name; Scalar type; Binding binding; bool borrowed, generic, mut; };
struct Field { std::string_view name; Scalar type; Binding binding; bool init; };
using Proof = std::optional<std::vector<std::string>>;
static bool blank(std::string_view s) {
    constexpr std::array<std::string_view,15> spaces{"\xE1\x9A\x80","\xE2\x80\x80","\xE2\x80\x81","\xE2\x80\x82","\xE2\x80\x83","\xE2\x80\x84","\xE2\x80\x85","\xE2\x80\x86","\xE2\x80\x88","\xE2\x80\x89","\xE2\x80\x8A","\xE2\x80\xA8","\xE2\x80\xA9","\xE2\x81\x9F","\xE3\x80\x80"};
    while (!s.empty()) {
        auto c=static_cast<unsigned char>(s.front());
        if ((c>=9&&c<=13)||(c>=28&&c<=32)) { s.remove_prefix(1); continue; }
        auto it=std::find_if(spaces.begin(),spaces.end(),[&](auto x){return s.starts_with(x);});
        if(it==spaces.end()) return false;
        s.remove_prefix(it->size());
    }
    return true;
}
static bool shape(std::string_view n, Scalar t, Binding b) {
    return !blank(n)&&(t==Scalar::Int||t==Scalar::Bool)&&(b==Binding::Let||b==Binding::Val);
}
static bool legal(const Req& r) { return shape(r.name,r.type,r.binding)&&!r.borrowed&&!r.generic&&!(r.binding==Binding::Let&&r.mut); }
static bool exact(const Req& r,const Field& f) { return f.init&&f.name==r.name&&f.type==r.type&&f.binding==r.binding; }
static Proof verify(Identity a,Identity b,bool actor,bool sealed,const std::vector<Req>& rs,const std::vector<Field>& ss,const std::vector<std::string_view>& ms) {
    if(a!=b||blank(a.package)||blank(a.ns)||blank(a.actor)||!actor||!sealed||rs.empty()) return std::nullopt;
    std::unordered_set<std::string_view> methods,seen;
    for(auto m:ms) { if(blank(m)) return std::nullopt; methods.insert(m); }
    std::unordered_map<std::string_view,const Field*> storage;
    for(const auto& s:ss) if(!shape(s.name,s.type,s.binding)||!storage.emplace(s.name,&s).second) return std::nullopt;
    std::vector<std::string> result;
    for(const auto& r:rs) {
        if(!legal(r)||!seen.insert(r.name).second||methods.contains(r.name)) return std::nullopt;
        auto it=storage.find(r.name);
        if(it==storage.end()||!exact(r,*it->second)) return std::nullopt;
        result.emplace_back(r.name);
    }
    return result; // owned names; no runtime capability
}
static constexpr Identity owner{"pkg","billing","Worker"};
static Proof oracle(Identity b,bool actor,bool sealed,const std::vector<Req>& rs,const std::vector<Field>& ss,const std::vector<std::string_view>& ms) {
    if(b!=owner||!actor||!sealed||rs.empty()) return std::nullopt;
    for(const auto& s:ss) if(std::count_if(ss.begin(),ss.end(),[&](auto t){return s.name==t.name;})!=1) return std::nullopt;
    std::vector<std::string> result;
    for(const auto& r:rs) {
        if(r.borrowed||r.generic||(r.binding==Binding::Let&&r.mut)||std::count_if(rs.begin(),rs.end(),[&](auto t){return r.name==t.name;})!=1||std::find(ms.begin(),ms.end(),r.name)!=ms.end()||std::count_if(ss.begin(),ss.end(),[&](auto s){return s.name==r.name&&s.type==r.type&&s.binding==r.binding&&s.init;})!=1) return std::nullopt;
        result.emplace_back(r.name);
    }
    return result;
}
template<class T> static std::vector<std::vector<T>> sequences(const std::vector<T>& alphabet,unsigned depth) {
    std::vector<std::vector<T>> all{{}};
    if(depth>0) for(const auto& x:alphabet) for(auto tail:sequences(alphabet,depth-1)) { tail.insert(tail.begin(),x); all.push_back(std::move(tail)); }
    return all;
}
static void require(bool b) { if(!b) throw std::runtime_error("sealed-field batch mismatch"); }
int main() {
    std::vector<Req> reqs; std::vector<Field> fields;
    for(auto n:{"x","y"}) for(auto t:{Scalar::Int,Scalar::Bool}) for(auto b:{Binding::Let,Binding::Val}) {
        reqs.push_back({n,t,b,false,false,false}); for(bool init:{false,true}) fields.push_back({n,t,b,init});
    }
    std::uint64_t cases=0,accepted=0;
    auto check=[&](Identity a,bool actor,bool sealed,const std::vector<Req>& rs,const std::vector<Field>& ss,const std::vector<std::string_view>& ms){
        const auto actual=verify(owner,a,actor,sealed,rs,ss,ms); require(actual==oracle(a,actor,sealed,rs,ss,ms)); ++cases; if(actual) ++accepted;
    };
    const auto schemas=sequences(fields,2);
    for(const auto& rs:sequences(reqs,3)) for(const auto& ss:schemas) check(owner,true,true,rs,ss,{});
    const Req x{"x",Scalar::Int,Binding::Let,false,false,false},y{"y",Scalar::Bool,Binding::Val,false,false,false};
    auto borrow=y; borrow.borrowed=true; auto generic=y; generic.generic=true; auto mut=x; mut.mut=true;
    const std::vector<Field> good{{"x",Scalar::Int,Binding::Let,true},{"y",Scalar::Bool,Binding::Val,true}};
    for(const auto& rs:std::vector<std::vector<Req>>{{x,y},{y,x},{x,x},{x,borrow},{x,generic},{mut,y}})
        for(const auto& ms:std::vector<std::vector<std::string_view>>{{},{"x"},{"y"}}) for(bool actor:{true,false}) for(bool sealed:{true,false})
            for(auto a:{owner,Identity{"foreign","billing","Worker"},Identity{"pkg","foreign","Worker"},Identity{"pkg","billing","Other"}}) check(a,actor,sealed,rs,good,ms);
    require(cases==159993&&accepted==202);
    require(verify(owner,owner,true,true,{x,y},good,{})==Proof(std::vector<std::string>{"x","y"}));
    require(!verify(owner,owner,true,true,{x,y},{good[0]},{}));
    Proof owned;
    { std::string name(100,'q'); owned=verify(owner,owner,true,true,{{name,Scalar::Int,Binding::Let,false,false,false}},{{name,Scalar::Int,Binding::Let,true}},{}); }
    require(owned==Proof(std::vector<std::string>{std::string(100,'q')}));
    require(!verify(owner,owner,true,true,{x},good,{" "}));
    require(!verify(owner,owner,true,true,{x},{good[0],Field{"y",static_cast<Scalar>(99),Binding::Val,true}},{}));
    for(auto s:{""," ","\t\r\n","\x1c","\xE1\x9A\x80","\xE2\x80\xA8","\xE3\x80\x80"}) {
        Identity bad{s,owner.ns,owner.actor}; require(!verify(bad,bad,true,true,{x},good,{}));
        require(!verify(owner,owner,true,true,{x},{good[0],Field{s,Scalar::Bool,Binding::Val,true}},{}));
    }
    std::cout<<"SEALED_FIELD_CPP_BATCH cases="<<cases<<" accepted="<<accepted<<" rejected="<<cases-accepted<<'\n';
}
