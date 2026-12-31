#include "FiniteOntologyCertificate.hpp"
#include <iostream>
#include <stdexcept>
using namespace atto::ontology;
using Facts = std::vector<std::vector<std::string>>;
static const std::string H = "ATTO-ONTOLOGY-FINITE/1\n", T = "ATTO-ONTOLOGY-TRACE/1\n";
static void require(bool ok) { if (!ok) throw std::runtime_error("certificate mismatch"); }
static unsigned mutants=0, cuts=0;
static void verify_case(const std::string& wire, const std::string& proof, const Facts& expected) {
  auto got=verify_trace(wire,proof); require(got.status==Status::complete && got.facts==expected);
  require(verify_trace(wire,proof,expected.size(),got.work).status==Status::complete);
  if(got.work){auto cut=verify_trace(wire,proof,4096,got.work-1);require(cut.status==Status::indeterminate&&cut.facts.empty());++cuts;}
  if(proof.size()>T.size()){
    auto last=proof.rfind('\n',proof.size()-2);
    require(verify_trace(wire,proof.substr(0,last+1)).status==Status::invalid);++mutants;
    require(verify_trace(wire,proof+proof.substr(last+1)).status==Status::invalid);++mutants;
    auto bad=proof;bad.replace(T.size()+2,bad.find_first_of("|\n",T.size()+2)-(T.size()+2),"unknown");
    require(verify_trace(wire,bad).status==Status::invalid);++mutants;
  }
}
static std::string val(const std::string& t,const std::string& x,const std::string& y){return t=="?x"?x:t=="?y"?y:t;}
static std::string ty(const std::string& t){return t=="a"?"A":"B";}
int main(){
  for(unsigned mask=0;mask<512;++mask){
    bool e[3][3]{},r[3][3]{},oracle[3][3]{};Facts expected;
    std::string wire=H+"C|a|N\nC|b|N\nC|c|N\nR|e|N|N\nR|r|N|N\n",proof=T;
    for(unsigned i=0;i<3;++i)for(unsigned j=0;j<3;++j)if(mask&(1u<<(3*i+j))){
      e[i][j]=r[i][j]=oracle[i][j]=true;
      wire+=std::string("F|e|")+"abc"[i]+'|'+"abc"[j]+'\n';
      proof+=std::string("P|b|")+"abc"[i]+'|'+"abc"[j]+'\n';expected.push_back({"e",std::string(1,"abc"[i]),std::string(1,"abc"[j])});
    }
    wire+="Q|b|r,?x,?y|e,?x,?y\nQ|t|r,?x,?z|r,?x,?y|e,?y,?z\n";
    bool changed;
    do{changed=false;for(unsigned i=0;i<3;++i)for(unsigned k=0;k<3;++k)for(unsigned j=0;j<3;++j)
      if(r[i][k]&&e[k][j]&&!r[i][j]){r[i][j]=true;changed=true;proof+=std::string("P|t|")+"abc"[i]+'|'+"abc"[k]+'|'+"abc"[j]+'\n';}}while(changed);
    for(unsigned k=0;k<3;++k)for(unsigned i=0;i<3;++i)for(unsigned j=0;j<3;++j)oracle[i][j]|=oracle[i][k]&&oracle[k][j];
    for(unsigned i=0;i<3;++i)for(unsigned j=0;j<3;++j)if(oracle[i][j])expected.push_back({"r",std::string(1,"abc"[i]),std::string(1,"abc"[j])});
    verify_case(wire,proof,expected);
  }
  for(unsigned p=0;p<256;++p)for(unsigned initial=0;initial<4;++initial){
    unsigned least=3,known=initial;std::string wire=H+"R|a\nR|b\n",proof=T;
    for(unsigned m=0;m<4;++m){if((m&initial)!=initial)continue;bool closed=true;
      for(unsigned i=0;i<8;++i)if((p&(1u<<i))&&(m&(i&3u))==(i&3u)&&!(m&(1u<<(i/4))))closed=false;
      if(closed)least&=m;}
    for(unsigned i=0;i<2;++i)if(initial&(1u<<i))wire+=std::string("F|")+"ab"[i]+'\n';
    for(unsigned i=0;i<8;++i)if(p&(1u<<i)){wire+="Q|r"+std::to_string(i)+'|'+"ab"[i/4];for(unsigned j=0;j<2;++j)if(i&(1u<<j))wire+=std::string("|")+"ab"[j];wire+='\n';}
    bool changed;do{changed=false;for(unsigned i=0;i<8;++i)if((p&(1u<<i))&&(known&(i&3u))==(i&3u)&&!(known&(1u<<(i/4)))){
      known|=1u<<(i/4);changed=true;proof+="P|r"+std::to_string(i)+'\n';}}while(changed);
    Facts expected;for(unsigned i=0;i<2;++i)if(least&(1u<<i))expected.push_back({std::string(1,"ab"[i])});verify_case(wire,proof,expected);
  }
  unsigned typed=0,accepted=0;
  const std::vector<std::string> types{"A","B"},terms{"a","b","?x","?y"},ids{"a","b"};
  for(const auto& a:types)for(const auto& b:types)for(const auto& c:types)
  for(const auto& h:terms)for(const auto& l:terms)for(const auto& r:terms){
    std::vector<std::pair<std::string,std::string>> envs;
    for(const auto& x:ids)for(const auto& y:ids)if(ty(val(h,x,y))==a&&ty(val(l,x,y))==b&&ty(val(r,x,y))==c)envs.emplace_back(x,y);
    bool legal=(h[0]!='?'||h==l||h==r)&&!envs.empty();
    for(unsigned m=0;m<4;++m){
      std::string p=b=="A"?"a":"b",q=c=="A"?"a":"b";
      std::string wire=H+"C|a|A\nC|b|B\nR|h|"+a+"\nR|p|"+b+"\nR|q|"+c+'\n',proof=T;Facts expected;
      if(m&1u)wire+="F|p|"+p+'\n';
      if(m&2u)wire+="F|q|"+q+'\n';
      wire+="Q|r|h,"+h+"|p,"+l+"|q,"+r+'\n';
      if(!legal)require(verify_trace(wire,proof).status==Status::invalid);
      else{
        if(m==3)for(const auto& v:envs)if(val(l,v.first,v.second)==p&&val(r,v.first,v.second)==q){
          expected.push_back({"h",val(h,v.first,v.second)});proof+="P|r";
          if(l=="?x"||r=="?x")proof+='|'+v.first;
          if(l=="?y"||r=="?y")proof+='|'+v.second;
          proof+='\n';break;}
        if(m&1u)expected.push_back({"p",p});
        if(m&2u)expected.push_back({"q",q});
        verify_case(wire,proof,expected);++accepted;
      }++typed;
    }
  }
  require(typed==2048&&accepted==400);
  require(verify_trace(H+"R|a\nR|b\nQ|r|a|b\nQ|s|b|a\n",T+"P|r\nP|s\n").status==Status::invalid);
  const auto wire=H+"C|a|A\nC|b|B\nR|p|A\nR|q|A\nF|p|a\nQ|r|q,?x|p,?x\n";
  for(const auto& bad:{T+"P|r|b\n",T+"P|r|x\n",T+"P|r\n",T+"P|r|a|a\n",T+"P|r|a",T+"P|r|a\r\n",T+"\n",T+"P|r|\xff\n",std::string("ATTO-ONTOLOGY-TRACE/2\n")}){require(verify_trace(wire,bad).status==Status::invalid);++mutants;}
  require(verify_trace(wire,std::string(262145,'x')).status==Status::indeterminate);
  verify_case(H+"R|p|Missing\nR|q|Missing\nQ|r|q,?x|p,?x\n",T,{});
  std::cout<<"graphs=512 programs=1024 typed="<<typed<<" mutations="<<mutants<<" cutoffs="<<cuts<<'\n';
}
