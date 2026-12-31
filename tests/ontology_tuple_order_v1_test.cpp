#include "FiniteOntologyCertificate.hpp"
#include <algorithm>
#include <array>
#include <iostream>
#include <stdexcept>

using namespace atto::ontology;
using Rows = std::vector<std::vector<std::string>>;
static void require(bool ok) {
  if (!ok) throw std::runtime_error("portable tuple order mismatch");
}
int main() {
  // The list itself is in independently specified ordinal identifier order.
  const std::array<std::string,9> names={"a","a-","a.","a0","a:","aA","a_","aa","b"};
  const std::string T="ATTO-ONTOLOGY-TRACE/1\n";
  unsigned disagreements=0;
  for(unsigned mask=0;mask<512;++mask) {
    std::string p="ATTO-ONTOLOGY-FINITE/1\n";
    std::vector<std::string> constants, relations, wire;
    Rows expected;
    for(const auto& name:names) {
      constants.push_back("C|"+name+"|N\n");
      relations.push_back("R|"+name+"|N\n");
    }
    for(unsigned i=0;i<names.size();++i) if(mask&(1u<<i)) {
      for(unsigned j=0;j<names.size();++j) if((mask+j)%3==0) {
        expected.push_back({names[i],names[j]});
        wire.push_back("F|"+names[i]+"|"+names[j]+"\n");
      }
    }
    const auto original=wire;
    std::sort(constants.begin(),constants.end());
    std::sort(relations.begin(),relations.end());
    std::sort(wire.begin(),wire.end());
    if(wire!=original) ++disagreements;
    for(const auto& x:constants) p+=x;
    for(const auto& x:relations) p+=x;
    for(const auto& x:wire) p+=x;
    const std::size_t work=9+2*expected.size();
    const auto result=verify_trace(p,T,expected.size(),work);
    require(result.status==Status::complete && result.facts==expected && result.work==work);
    const auto cut=verify_trace(p,T,4096,work-1);
    require(cut.status==Status::indeterminate && cut.facts.empty() && cut.work==0);
    if(!expected.empty()) {
      const auto low=verify_trace(p,T,expected.size()-1,work);
      require(low.status==Status::indeterminate && low.facts.empty() && low.work==0);
    }
  }
  require(disagreements==254);
  std::cout<<"ONTOLOGY_TUPLE_ORDER_HOST_PASS cases=512 pipe_order_disagreements="<<disagreements<<" exact_work=512 work_cutoffs=512 fact_cutoffs=511\n";
}
