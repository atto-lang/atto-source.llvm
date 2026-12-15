#include "FiniteOntologyCertificate.hpp"
#include <algorithm>
#include <iostream>
#include <stdexcept>

using namespace atto::ontology;
using Rows=std::vector<std::vector<std::string>>;
static const std::string T="ATTO-ONTOLOGY-TRACE/1\n";
static void require(bool ok) { if(!ok) throw std::runtime_error("join matrix mismatch"); }
static void reject(const std::string& p,const std::string& t,std::size_t f,std::size_t w,Status s) {
  const auto r=verify_trace(p,t,f,w);
  require(r.status==s && r.facts.empty() && r.work==0);
}
static std::string trace(const std::vector<std::string>& records) {
  std::string t=T; for(const auto& r:records) t+=r+"\n"; return t;
}
int main() {
  std::size_t cases=0,steps=0,cuts=0,mutants=0;
  for(unsigned em=0;em<16;++em) for(unsigned fm=0;fm<16;++fm) for(unsigned dm=0;dm<16;++dm) {
    const auto e=[&](unsigned i,unsigned j){return (em&(1u<<(2*i+j)))!=0;};
    const auto f=[&](unsigned j,unsigned i){return (fm&(1u<<(2*j+i)))!=0;};
    const auto d=[&](unsigned i,unsigned j){return (dm&(1u<<(2*i+j)))!=0;};
    std::string p="ATTO-ONTOLOGY-FINITE/1\nC|a|X\nC|b|X\nC|c|Y\nC|d|Y\n"
      "R|both|X\nR|diag|X\nR|d|X|X\nR|e|X|Y\nR|f|Y|X\nR|hit\nR|mut|X\nR|ok|X\n";
    std::vector<std::string> wire,records;
    Rows expected;
    const auto fact=[&](const std::string& rel,const std::string& x,const std::string& y){
      wire.push_back("F|"+rel+"|"+x+"|"+y+"\n");expected.push_back({rel,x,y});
    };
    for(unsigned i=0;i<2;++i) for(unsigned j=0;j<2;++j) {
      const std::string x(1,"ab"[i]),y(1,"cd"[j]);
      if(e(i,j)) fact("e",x,y);
      if(f(j,i)) fact("f",y,x);
      if(d(i,j)) fact("d",x,std::string(1,"ab"[j]));
    }
    std::sort(wire.begin(),wire.end());for(const auto& r:wire)p+=r;
    p+="Q|a|diag,?x|d,?x,?x\nQ|b|mut,?x|e,?x,?y|f,?y,?x\n"
       "Q|c|hit|e,a,?y|f,?y,b\nQ|d|ok,?x|diag,?x|mut,?x\nQ|e|both,?x|e,?x,?y|e,?x,?y\n";
    const std::size_t initial=expected.size();
    std::size_t bindings=0;
    const auto derive=[&](const std::string& record,std::vector<std::string> row,std::size_t n){
      records.push_back(record);expected.push_back(std::move(row));bindings+=n;
    };
    for(unsigned i=0;i<2;++i){
      const std::string x(1,"ab"[i]);
      if(d(i,i))derive("P|a|"+x,{"diag",x},1);
      for(unsigned j=0;j<2;++j)if(e(i,j)&&f(j,i)){
        derive("P|b|"+x+"|"+std::string(1,"cd"[j]),{"mut",x},2);break;
      }
      if(d(i,i)&&((e(i,0)&&f(0,i))||(e(i,1)&&f(1,i))))derive("P|d|"+x,{"ok",x},1);
      for(unsigned j=0;j<2;++j)if(e(i,j)){
        derive("P|e|"+x+"|"+std::string(1,"cd"[j]),{"both",x},2);break;
      }
    }
    for(unsigned j=0;j<2;++j)if(e(0,j)&&f(j,1)){
      derive("P|c|"+std::string(1,"cd"[j]),{"hit"},1);break;
    }
    std::sort(expected.begin(),expected.end());
    const auto t=trace(records);const std::size_t work=4+initial+10+records.size()+bindings+23+expected.size();
    const auto result=verify_trace(p,t,expected.size(),work);
    require(result.status==Status::complete && result.facts==expected && result.work==work);
    reject(p,t,4096,work-1,Status::indeterminate);++cuts;
    if(!expected.empty()){reject(p,t,expected.size()-1,work,Status::indeterminate);++cuts;}
    for(std::size_t i=0;i<records.size();++i){
      auto bad=records;bad.erase(bad.begin()+static_cast<std::ptrdiff_t>(i));
      reject(p,trace(bad),4096,1000000,Status::invalid);++mutants;
      bad=records;bad[i][4]=bad[i][2]=='c'?'a':'c';
      reject(p,trace(bad),4096,1000000,Status::invalid);++mutants;
    }
    ++cases;steps+=records.size();
  }
  require(cases==4096 && steps==17408 && cuts==8191 && mutants==34816);
  std::cout<<"ONTOLOGY_JOIN_MATRIX_HOST_PASS programs="<<cases<<" steps="<<steps<<" cutoffs="<<cuts<<" mutants="<<mutants<<'\n';
}
