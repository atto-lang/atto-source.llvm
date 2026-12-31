#include "FiniteOntologyCertificate.hpp"
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

using namespace atto::ontology;
static const std::string H="ATTO-ONTOLOGY-FINITE/1\n", T="ATTO-ONTOLOGY-TRACE/1\n", A="abcdefghijklmnopqrstuvwxyz0";
static int valid=0, mutants=0, cuts=0;
static void require(bool ok) { if(!ok) throw std::runtime_error("portable trace case "+std::to_string(valid)); }
static CertificateResult verify(const std::string& p,const std::string& t,std::size_t f,std::size_t w) {
  auto r=verify_trace(p,t,f,w);if(r.status!=Status::complete)require(r.facts.empty() && r.work==0);return r;
}
static void replay(const std::string& p,const std::string& t,const std::vector<std::vector<std::string>>& expected,std::size_t work) {
  auto r=verify(p,t,4096,1000000);require(r.status==Status::complete && r.facts==expected && r.work==work);++valid;
  auto exact=verify(p,t,4096,work);require(exact.status==Status::complete && exact.facts==r.facts && exact.work==r.work);++cuts;
  if(work>0){require(verify(p,t,4096,work-1).status==Status::indeterminate);++cuts;}
  if(!expected.empty()){require(verify(p,t,expected.size()-1,1000000).status==Status::indeterminate);++cuts;}
  require(verify(p,t+"P|unknown\n",4096,1000000).status==Status::invalid);++mutants;
  if(t!=T){require(verify(p,t.substr(0,t.rfind('\n',t.size()-2)+1),4096,1000000).status==Status::invalid);++mutants;
    require(verify(p,t+t.substr(T.size()),4096,1000000).status==Status::invalid);++mutants;}
}
static std::size_t pop(unsigned x) { std::size_t n=0;while(x){n+=x&1u;x>>=1u;}return n; }
static unsigned round(unsigned rules,unsigned state) {
  unsigned next=state;for(unsigned i=0;i<8;++i)if((rules&(1u<<i)) && (state&(i%4))==i%4)next|=1u<<(i/4);return next;
}
static std::vector<std::string> tokens(const std::string& line){std::istringstream in(line);std::vector<std::string> out;std::string s;while(in>>s)out.push_back(s);return out;}
int main(int argc,char** argv) {
  require(argc==2);std::ifstream in(argv[1]);std::string h,gs,qs,extra;
  require(static_cast<bool>(std::getline(in,h)) && h=="ATTO-ONTOLOGY-JS-TRACE-CORPUS/1" && static_cast<bool>(std::getline(in,gs)) && static_cast<bool>(std::getline(in,qs)) && !std::getline(in,extra));
  const auto g=tokens(gs),q=tokens(qs);require(g.size()==512 && q.size()==64);
  for(unsigned m=0;m<512;++m){
    std::string p=H+"C|a|N\nC|b|N\nC|c|N\nR|p|N|N\n",t=T;
    for(unsigned i=0;i<9;++i)if(m&(1u<<i)){p+="F|p|";p+=A[i/3];p+='|';p+=A[i%3];p+='\n';}
    p+="Q|r|p,?x,?z|p,?x,?y|p,?y,?z\n";
    if(g[m]!="-"){require(!g[m].empty() && g[m].size()<=9);for(char c:g[m]){auto n=A.find(c);require(n!=std::string::npos);t+="P|r|";t+=A[n/9];t+='|';t+=A[n/3%3];t+='|';t+=A[n%3];t+='\n';}}
    unsigned closure=m;for(unsigned k=0;k<3;++k)for(unsigned i=0;i<3;++i)for(unsigned j=0;j<3;++j)if((closure&(1u<<(3*i+k))) && (closure&(1u<<(3*k+j))))closure|=1u<<(3*i+j);
    std::vector<std::vector<std::string>> expected;for(unsigned i=0;i<9;++i)if(closure&(1u<<i))expected.push_back({"p",A.substr(i/3,1),A.substr(i%3,1)});
    replay(p,t,expected,45+pop(m)+4*(g[m]=="-"?0:g[m].size())+pop(closure));
  }
  for(unsigned r=0;r<256;++r)for(unsigned s=0;s<4;++s){
    std::string p=H+"R|a\nR|b\n",t=T;
    for(unsigned i=0;i<2;++i)if(s&(1u<<i)){p+="F|";p+=A[i];p+='\n';}
    for(unsigned i=0;i<8;++i)if(r&(1u<<i)){p+="Q|r"+std::to_string(i)+"|";p+=A[i/4];for(unsigned j=0;j<2;++j)if((i%4)&(1u<<j)){p+='|';p+=A[j];}p+='\n';}
    const auto& packed=q[((r&1)|((r&4)>>1)|((r&16)>>2)|((r&32)>>2))*4+s];
    if(packed!="-"){require(!packed.empty() && packed.size()<=2);for(char c:packed){require(c>='0' && c<='7');t+="P|r";t+=c;t+='\n';}}
    unsigned least=3;for(unsigned model=0;model<4;++model)if((model&s)==s && round(r,model)==model)least&=model;
    std::vector<std::vector<std::string>> expected;for(unsigned i=0;i<2;++i)if(least&(1u<<i))expected.push_back({A.substr(i,1)});
    replay(p,t,expected,3*pop(r)+2*pop(least));
  }
  require(valid==1536);std::cout<<"JS portable traces accepted="<<valid<<" mutations rejected="<<mutants<<" budget boundaries="<<cuts<<'\n';
}
