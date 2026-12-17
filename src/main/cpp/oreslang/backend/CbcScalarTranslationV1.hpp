#pragma once
#include <cstddef>
#include <optional>
#include <vector>
namespace oreslang::cbc_v1 {
// Bounded signed-i8 reference only; not an LLVM instruction validator.
enum class Op { constant, add, sub, effect };
struct Inst { Op op; int a; int b; };
struct Program { std::vector<Inst> code; std::size_t result; };
struct Outcome { int value; bool overflow; std::vector<int> effects; };
inline bool equal(const Outcome& a,const Outcome& b){return a.value==b.value&&a.overflow==b.overflow&&a.effects==b.effects;}
inline bool valid(const Program& p){
  if(p.code.size()>256)return false;
  std::size_t count=1;
  for(const auto& i:p.code){
    auto reg=[&](int r){return r>=0&&static_cast<std::size_t>(r)<count;};
    switch(i.op){
      case Op::constant: if(i.a < -128 || i.a > 127 || i.b!=0) return false; ++count; break;
      case Op::add: case Op::sub: if(!reg(i.a)||!reg(i.b))return false; ++count; break;
      case Op::effect: if(!reg(i.a)||i.b!=0)return false; break;
      default:return false;
    }
  }
  return p.result<count;
}
inline std::optional<Outcome> run(const Program& p,int x){
  if(!valid(p)||x < -128||x>127)return std::nullopt;
  std::vector<int> r{x}, effects;
  for(const auto& i:p.code){
    if(i.op==Op::effect){effects.push_back(r[static_cast<std::size_t>(i.a)]);continue;}
    int v=i.a;
    if(i.op==Op::add||i.op==Op::sub){const int a=r[static_cast<std::size_t>(i.a)],b=r[static_cast<std::size_t>(i.b)];v=i.op==Op::add?a+b:a-b;}
    if(v < -128||v>127)return Outcome{0,true,effects};
    r.push_back(v);
  }
  return Outcome{r[p.result],false,effects};
}
inline bool validates(const Program& source,const Program& target){
  if(!valid(source)||!valid(target))return false;
  for(int x=-128;x<=127;++x){const auto a=run(source,x),b=run(target,x);if(!a||!b||!equal(*a,*b))return false;}
  return true;
}
}
