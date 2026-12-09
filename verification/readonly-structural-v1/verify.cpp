#include "readonly_projection.hpp"
#include <algorithm>
#include <cassert>
#include <string>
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
  // Full width, shuffled physical declaration order, and a failure at the
  // final requirement. A rejected projection must expose no partial values.
  std::array<std::string,64> names;
  std::array<Field,64> wide;
  std::array<Requirement,16> req;
  for(std::size_t i=0;i<wide.size();++i){
    names[i]="field_"+std::to_string(i);
    wide[i]={names[i],Type::i64,true,false,static_cast<std::int64_t>(i+1)};
  }
  wide[63].type=Type::boolean;wide[63].value=1;
  for(std::size_t i=0;i<req.size();++i){
    const auto j=i*4+3;req[i]={names[j],wide[j].type};
  }
  std::size_t wide_checks=0;
  auto empty=[](const Projection& p){
    assert(!p.ok && p.size==0);
    for(auto v:p.values)assert(v==0);
  };
  for(std::size_t rotation=0;rotation<wide.size();++rotation){
    Source source{wide.data(),wide.size(),true,true,false,true};
    const auto ok=project(source,req.data(),req.size());
    assert(ok.ok&&ok.size==req.size());
    for(std::size_t i=0;i<req.size();++i)
      assert(ok.values[i]==(i==15?1:static_cast<std::int64_t>(i*4+4)));
    ++wide_checks;
    auto last=std::find_if(wide.begin(),wide.end(),[&](const Field& field){return field.name==req.back().name;});
    assert(last!=wide.end());
    const auto saved=*last;
    last->public_member=false;empty(project(source,req.data(),req.size()));*last=saved;++wide_checks;
    last->moved=true;empty(project(source,req.data(),req.size()));*last=saved;++wide_checks;
    last->type=Type::i64;empty(project(source,req.data(),req.size()));*last=saved;++wide_checks;
    last->value=2;empty(project(source,req.data(),req.size()));*last=saved;++wide_checks;
    last->name="missing";empty(project(source,req.data(),req.size()));*last=saved;++wide_checks;
    const auto qlast=req.back();req.back()=req.front();empty(project(source,req.data(),req.size()));req.back()=qlast;++wide_checks;
    std::rotate(wide.begin(),wide.begin()+1,wide.end());
  }
  assert(wide_checks==448);
  std::cout<<"PROJECTION_WIDE_ATOMIC_PASS cases="<<wide_checks<<" width=16 source_fields=64\\n";
  for(auto n:mutations)assert(n>0);
  std::cout<<"projection comparisons="<<checks<<" mutations=";
  for(auto n:mutations)std::cout<<n<<",";
  std::cout<<" boundary/order checks=8\n";
}
