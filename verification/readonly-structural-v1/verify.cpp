#include "readonly_projection.hpp"
#include <cassert>
#include <iostream>
#include <limits>
using namespace atto::projection_v1;
int main(){
  const std::array<std::int64_t,5> vals{std::numeric_limits<std::int64_t>::min(),-1,0,1,std::numeric_limits<std::int64_t>::max()};
  const std::array<Type,3> types{Type::i64,Type::boolean,Type::unsupported};
  std::size_t checks=0; std::array<std::size_t,5> mutations{};
  for(auto t:types)for(auto actual:types)for(auto v:vals)for(unsigned flags=0;flags<64;++flags)for(unsigned name=0;name<2;++name) {
    Field f{name?"x":"y",actual,bool(flags&1),bool(flags&2),v};
    Requirement q{"x",t};
    Source s{&f,1,bool(flags&4),bool(flags&8),bool(flags&16),bool(flags&32)};
    auto expected=[&](unsigned mutant){return name && (t==Type::i64||t==Type::boolean) && (actual==t||mutant==1) && (f.public_member||mutant==2) && (!f.moved||mutant==3) && s.named && s.live && (!s.exclusive||mutant==4) && s.synchronous && (t!=Type::boolean||v==0||v==1||mutant==5);};
    auto got=project(s,&q,1);assert(got.ok==expected(0));
    assert(got.ok?(got.size==1&&got.values[0]==v):(got.size==0&&got.values[0]==0));
    for(unsigned m=1;m<=5;++m)mutations[m-1]+=expected(m)!=got.ok;
    ++checks;
  }
  Field f[]={{"extra",Type::unsupported,false,true,99},{"y",Type::boolean,true,false,1},{"x",Type::i64,true,false,-42}};
  Requirement q[]={{"x",Type::i64},{"y",Type::boolean}};
  Source s{f,3,true,true,false,true};
  auto got=project(s,q,2);assert(got.ok&&got.size==2&&got.values[0]==-42&&got.values[1]==1);
  std::swap(f[0],f[2]);auto swapped=project(s,q,2);assert(swapped.ok&&swapped.values==got.values);
  q[1]=q[0];assert(!project(s,q,2).ok);q[1]={"y",Type::boolean};
  f[2].name=f[0].name;assert(!project(s,q,2).ok);f[2].name="extra";
  assert(!project(s,q,0).ok&&!project(s,q,17).ok&&!project(s,nullptr,1).ok);
  assert(!project(Source{f,65,true,true,false,true},q,2).ok);
  for(auto n:mutations)assert(n>0);
  std::cout<<"projection comparisons="<<checks<<" mutations=";
  for(auto n:mutations)std::cout<<n<<",";
  std::cout<<" boundary/order checks=8\n";
}
