#include "FiniteOntologyInference.hpp"
#include <iostream>
#include <stdexcept>
using namespace atto::ontology;
static std::string val(const std::string& t, const std::string& x, const std::string& y) {
  return t == "?x" ? x : t == "?y" ? y : t;
}
static std::string type(const std::string& v) { return v == "a" ? "A" : "B"; }
int main() {
  const std::vector<std::string> types{"A","B"}, terms{"a","b","?x","?y"}, ids{"a","b"};
  unsigned cases=0, accepted=0;
  for(const auto& a:types)for(const auto& b:types)for(const auto& c:types)
  for(const auto& h:terms)for(const auto& l:terms)for(const auto& r:terms) {
    std::vector<std::pair<std::string,std::string>> assignments;
    for(const auto& x:ids)for(const auto& y:ids)if(type(val(h,x,y))==a&&type(val(l,x,y))==b&&type(val(r,x,y))==c)assignments.emplace_back(x,y);
    const bool legal=(h[0]!='?'||h==l||h==r)&&!assignments.empty();
    for(unsigned mask=0;mask<4;++mask) {
      const std::string p=b=="A"?"a":"b",q=c=="A"?"a":"b";
      std::string wire="ATTO-ONTOLOGY-FINITE/1\nC|a|A\nC|b|B\nR|h|"+a+"\nR|p|"+b+"\nR|q|"+c+'\n';
      if(mask&1u)wire+="F|p|"+p+'\n';
      if(mask&2u)wire+="F|q|"+q+'\n';
      wire+="Q|r|h,"+h+"|p,"+l+"|q,"+r+'\n';
      const auto out=evaluate(wire);
      if(!legal) {
        if(out.status!=Status::invalid||!out.facts.empty())throw std::runtime_error("invalid rule admitted");
      } else {
        std::set<Tuple> expected;
        if(mask&1u)expected.insert({"p",p});
        if(mask&2u)expected.insert({"q",q});
        if(mask==3)for(const auto& v:assignments)if(val(l,v.first,v.second)==p&&val(r,v.first,v.second)==q)expected.insert({"h",val(h,v.first,v.second)});
        if(out.status!=Status::complete||out.facts!=std::vector<Tuple>(expected.begin(),expected.end()))throw std::runtime_error("grounded rule mismatch");
        ++accepted;
      }
      ++cases;
    }
  }
  if(cases!=2048||accepted!=400)throw std::runtime_error("enumeration incomplete");
  std::cout<<"typed="<<cases<<" accepted="<<accepted<<" rejected="<<cases-accepted<<'\n';
}
