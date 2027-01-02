#include "FiniteOntologyCertificate.hpp"
#include <algorithm>
#include <iostream>
#include <stdexcept>

using namespace atto::ontology;
using Rows = std::vector<std::vector<std::string>>;
static const std::string H = "ATTO-ONTOLOGY-FINITE/1\n", T = "ATTO-ONTOLOGY-TRACE/1\n";
static void require(bool ok) { if (!ok) throw std::runtime_error("typed domain oracle mismatch"); }
static void rejected(const std::string& p, const std::string& t, std::size_t f, std::size_t w, Status s) {
  const auto result = verify_trace(p,t,f,w);
  require(result.status==s && result.facts.empty() && result.work==0);
}
int main() {
  std::size_t cases=0, cuts=0, mutants=0, steps=0, max_work=0;
  for (unsigned nx=0;nx<=3;++nx) for (unsigned ny=0;ny<=3;++ny) for (unsigned mask=0;mask<(1u<<(nx*ny));++mask) {
    std::string p=H, a,b,c;
    Rows facts, expected;
    for (unsigned i=0;i<nx;++i) p += "C|"+std::string(1,"abc"[i])+"|X\n";
    for (unsigned j=0;j<ny;++j) p += "C|"+std::string(1,"def"[j])+"|Y\n";
    p += "R|e|X|Y\nR|g|X\nR|h\nR|rev|Y|X\n";
    std::set<std::string> seen;
    for (unsigned i=0;i<nx;++i) for (unsigned j=0;j<ny;++j) if(mask&(1u<<(i*ny+j))) {
      const std::string x(1,"abc"[i]),y(1,"def"[j]);
      p += "F|e|"+x+"|"+y+"\n";
      facts.push_back({"e",x,y});
      if(seen.insert(x).second) { a += "P|a|"+x+"|"+y+"\n"; expected.push_back({"g",x}); }
      if(b.empty()) { b = "P|b|"+x+"|"+y+"\n"; expected.push_back({"h"}); }
      c += "P|c|"+x+"|"+y+"\n"; expected.push_back({"rev",y,x});
    }
    p += "Q|a|g,?x|e,?x,?y\nQ|b|h|e,?x,?y\nQ|c|rev,?y,?x|e,?x,?y\n";
    const std::string t = T+a+b+c;
    const std::size_t n=seen.size()+(!b.empty()?1u:0u)+facts.size();
    expected.insert(expected.end(),facts.begin(),facts.end()); std::sort(expected.begin(),expected.end());
    const std::size_t work=nx+ny+facts.size()+6+n*3+3*(1+nx+nx*ny)+expected.size();
    const auto got=verify_trace(p,t,4096,work);
    require(got.status==Status::complete && got.facts==expected && got.work==work); ++cuts;
    rejected(p,t,4096,work-1,Status::indeterminate); ++cuts;
    if(!expected.empty()) { rejected(p,t,expected.size()-1,1000000,Status::indeterminate); ++cuts; }
    rejected(p,t+"P|unknown\n",4096,1000000,Status::invalid); ++mutants;
    if(n) {
      rejected(p,t.substr(0,t.rfind('\n',t.size()-2)+1),4096,1000000,Status::invalid); ++mutants;
      rejected(p,t+t.substr(T.size()),4096,1000000,Status::invalid); ++mutants;
      auto bad=t; std::swap(bad[T.size()+4],bad[T.size()+6]);
      rejected(p,bad,4096,1000000,Status::invalid); ++mutants;
    }
    ++cases; steps+=n; max_work=std::max(max_work,work);
  }
  require(cases==689 && cuts==2051 && mutants==2708 && steps==5077 && max_work==121);
  std::cout<<"typed domains cases="<<cases<<" budget="<<cuts<<" mutants="<<mutants<<" proof steps="<<steps<<" max work="<<max_work<<'\n';
}
