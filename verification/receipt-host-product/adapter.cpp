#include "MultiPoolReservationLedgerV1.hpp"
#include <array>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
using L=atto_multi_pool_v1::Ledger<2,2>;
int main(){
 std::string line;
 constexpr std::array<L::Counts,8> charges{{{1,0},{0,2},{3,0},{0,4},{2,1},{1,2},{4,1},{1,4}}};
 while(std::getline(std::cin,line)){
  L a({8,8}),b({8,8});
  std::array<L*,2> ledgers{&a,&b};
  std::array<std::optional<L::Receipt>,8> handles;
  std::istringstream in(line);unsigned kind,l,h;
  while(in>>kind>>l>>h){
   if(kind>1||l>1||h>7)return 2;
   bool ok=false;
   if(kind==0){auto r=ledgers[l]->reserve({charges[h][0],charges[h][1]});ok=r.has_value();if(ok)handles[h].emplace(std::move(*r));}
   else if(handles[h])ok=ledgers[l]->acknowledge_reclaim(*handles[h]);
   auto x=a.used(),y=b.used();
   std::cout<<ok<<' '<<x[0]<<' '<<x[1]<<' '<<y[0]<<' '<<y[1]<<'\n';
  }
  if(!in.eof())return 3;
 }
}
