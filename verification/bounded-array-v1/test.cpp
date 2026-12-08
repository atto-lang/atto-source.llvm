#include "bounded_array_v1.hpp"
#include <cstdlib>
#include <iostream>
#include <limits>
#include <vector>
using atto::bounded_array_v1::Array;
using S=Array::Status;
static void require(bool v){if(!v)std::abort();}
int main(){
  std::size_t attempts=0,denials=0,checks=0;
  for(int budget=-1;budget<=249;++budget){
    for(int history=0;history<32;++history){
      Array a(budget);std::vector<std::int64_t> oracle;
      const bool valid=budget>=8&&budget<=248;
      std::size_t cap=valid?1:0,used=cap;
      for(int i=0;i<20;++i){
        const auto value=i%3==0?std::numeric_limits<std::int64_t>::min():std::int64_t(history*100+i);
        bool ok=valid;
        if(ok&&oracle.size()==cap){
          if(cap==16||(used+2*cap)*8>static_cast<std::size_t>(budget))ok=false;
          else {used+=2*cap;cap*=2;}
        }
        require(a.add(value)==(ok?S::ok:S::budget));++attempts;
        if(ok)oracle.push_back(value);else ++denials;
        require(a.size()==oracle.size()&&a.capacity()==cap&&a.charged_bytes()==used*8);
        if(!oracle.empty()){
          const auto slot=static_cast<std::size_t>(history+i)%oracle.size();
          require(a.set(static_cast<std::int64_t>(slot),-42)==S::ok);oracle[slot]=-42;
        }
        for(std::size_t k=0;k<oracle.size();++k){require(a.get(static_cast<std::int64_t>(k))==oracle[k]);++checks;}
        for(auto k:{std::int64_t(-1),std::int64_t(4294967296LL),std::numeric_limits<std::int64_t>::min(),std::numeric_limits<std::int64_t>::max(),static_cast<std::int64_t>(oracle.size())}){
          require(!a.get(k));require(a.set(k,99)==S::index);checks+=2;
        }
        for(std::size_t k=0;k<oracle.size();++k){require(a.get(static_cast<std::int64_t>(k))==oracle[k]);++checks;}
      }
      a.reset();require(a.size()==0&&a.capacity()==(valid?1u:0u)&&a.charged_bytes()==(valid?8u:0u));
      require(a.add(42)==(valid?S::ok:S::budget));
      if(valid)require(a.get(0)==42);
    }
  }
  require(attempts==160640&&denials>0);
  std::cout<<"NATIVE_BOUNDED_ARRAY_PASS attempts="<<attempts<<" denials="<<denials<<" checks="<<checks<<"\n";
}
