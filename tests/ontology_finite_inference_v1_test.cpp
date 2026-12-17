#include "FiniteOntologyInference.hpp"
#include <iostream>
#include <stdexcept>
using namespace atto::ontology;
static void require(bool ok) { if (!ok) throw std::runtime_error("closure mismatch"); }
static std::string graph(unsigned mask) {
  std::string s="ATTO-ONTOLOGY-FINITE/1\nC|a|N\nC|b|N\nC|c|N\nR|e|N|N\nR|r|N|N\n";
  for(unsigned i=0;i<9;++i) if(mask&(1u<<i)) s+=std::string("F|e|")+"abc"[i/3]+'|'+"abc"[i%3]+'\n';
  return s+"Q|b|r,?x,?y|e,?x,?y\nQ|t|r,?x,?z|r,?x,?y|e,?y,?z\n";
}
int main() {
  unsigned checks=0, mono=0, models=0, cases=0;
  for(unsigned m=0;m<512;++m) {
    bool reach[3][3]{};
    for(unsigned i=0;i<3;++i)for(unsigned j=0;j<3;++j)reach[i][j]=(m&(1u<<(i*3+j)))!=0;
    for(unsigned k=0;k<3;++k)for(unsigned i=0;i<3;++i)for(unsigned j=0;j<3;++j)reach[i][j]|=reach[i][k]&&reach[k][j];
    auto out=evaluate(graph(m)); require(out.status==Status::complete);
    for(unsigned i=0;i<3;++i)for(unsigned j=0;j<3;++j)for(auto rel:{"e","r"}) {
      Tuple t{rel,std::string(1,"abc"[i]),std::string(1,"abc"[j])};
      require(std::binary_search(out.facts.begin(),out.facts.end(),t)==(rel[0]=='r'?reach[i][j]:(m&(1u<<(i*3+j)))!=0)); ++checks;
    }
    for(unsigned i=0;i<9;++i)if(!(m&(1u<<i))){auto next=evaluate(graph(m|(1u<<i)));require(next.status==Status::complete&&std::includes(next.facts.begin(),next.facts.end(),out.facts.begin(),out.facts.end()));++mono;}
    auto exact=evaluate(graph(m),out.facts.size(),out.work);require(exact.status==Status::complete&&exact.facts==out.facts);
    auto cut=evaluate(graph(m),4096,out.work-1);require(cut.status==Status::indeterminate&&cut.facts.empty());
    if(!out.facts.empty()){cut=evaluate(graph(m),out.facts.size()-1);require(cut.status==Status::indeterminate&&cut.facts.empty());}
  }
  for(unsigned program=0;program<256;++program)for(unsigned asserted=0;asserted<4;++asserted){
    unsigned least=3;
    for(unsigned model=0;model<4;++model){if((model&asserted)!=asserted)continue;bool closed=true;
      for(unsigned i=0;i<8;++i)if((program&(1u<<i))&&(model&(i&3u))==(i&3u)&&!(model&(1u<<(i/4))))closed=false;
      if(closed){least&=model;++models;}}
    std::string wire="ATTO-ONTOLOGY-FINITE/1\nR|a\nR|b\n";
    for(unsigned i=0;i<2;++i)if(asserted&(1u<<i))wire+=std::string("F|")+"ab"[i]+'\n';
    for(unsigned i=0;i<8;++i)if(program&(1u<<i)){wire+="Q|r"+std::to_string(i)+'|'+"ab"[i/4];for(unsigned j=0;j<2;++j)if(i&(1u<<j))wire+=std::string("|")+"ab"[j];wire+='\n';}
    auto out=evaluate(wire);std::vector<Tuple> expected;for(unsigned i=0;i<2;++i)if(least&(1u<<i))expected.push_back({std::string(1,"ab"[i])});require(out.status==Status::complete&&out.facts==expected);++cases;
  }
  auto full=evaluate(graph(10));for(std::size_t n=0;n<full.work;++n){auto cut=evaluate(graph(10),4096,n);require(cut.status==Status::indeterminate&&cut.facts.empty());}
  require(evaluate("ATTO-ONTOLOGY-FINITE/1\nR|a\nQ|r|a,?x\n").status==Status::invalid);
  std::cout<<"membership="<<checks<<" monotonic="<<mono<<" leastness="<<cases<<" models="<<models<<" cutoffs="<<full.work<<'\n';
}
