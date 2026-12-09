// Independent native C++17 wire reference; never grants launch authority.
#include <array>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
using S=std::string; using V=std::string_view;
static const std::array<V,8> backends={"rs","java","llvm","forge","wasm","net","cranelift","js"};
static const std::array<V,14> keys={"backend=","lock_sha256=","artifact_sha256=","runtime_abi=","memory_abi=","version=","source_commit=","host=","target=","effective_stack_bytes=","effective_continuation_bytes=","effective_heap32_bytes=","guest_aot=","guest_zero_gc="};
using Fields=std::array<S,14>;
static bool digit(char c){return c>='0'&&c<='9';}
static bool alpha(char c){return c>='a'&&c<='z';}
static bool alnum(char c){return alpha(c)||digit(c);}
static bool digest(V s,size_t n){bool nonzero=false;if(s.size()!=n)return false;for(char c:s){if(!digit(c)&&!(c>='a'&&c<='f'))return false;nonzero|=c!='0';}return nonzero;}
static bool token(V s){if(s.empty()||s.size()>128||!alnum(s.front())||!alnum(s.back()))return false;for(char c:s)if(!alnum(c)&&c!='-'&&c!='_'&&c!='.'&&c!='+')return false;return true;}
static bool number(V s,uint64_t& n){if(s.empty()||s.size()>20||(s.size()>1&&s.front()=='0'))return false;for(char c:s)if(!digit(c))return false;auto x=std::from_chars(s.data(),s.data()+s.size(),n);return x.ec==std::errc{}&&x.ptr==s.data()+s.size();}
static std::optional<Fields> parse(V wire){
 if(wire.empty()||wire.size()>2048||wire.back()!='\n'||wire.find('\r')!=V::npos)return {};
 auto line=[&wire]()->V{auto i=wire.find('\n');if(i==V::npos){wire={};return {};}V v=wire.substr(0,i);wire.remove_prefix(i+1);return v;};
 if(line()!="atto-backend-report-v1")return {};
 Fields f;for(size_t i=0;i<keys.size();++i){V v=line();if(v.substr(0,keys[i].size())!=keys[i])return {};f[i]=S(v.substr(keys[i].size()));}
 if(!wire.empty())return {};
 bool known=false;for(V b:backends)known|=f[0]==b;
 if(!known||!digest(f[1],64)||!digest(f[2],64)||!digest(f[6],40))return {};
 for(size_t i:{3u,4u,5u,7u,8u})if(!token(f[i]))return {};
 uint64_t a=0,b=0,c=0;const auto max=std::numeric_limits<uint64_t>::max();
 if(!number(f[9],a)||!number(f[10],b)||!number(f[11],c)||c>(uint64_t(1)<<32)||a>max-b||a+b>max-c)return {};
 for(size_t i:{12u,13u})if(f[i]!="true"&&f[i]!="false")return {};
 return f;
}
static S compare(const Fields& e,const Fields& a){for(size_t i=0;i<12;++i)if(e[i]!=a[i])return "MISMATCH";for(size_t i=12;i<14;++i)if(e[i]=="true"&&a[i]!="true")return "MISMATCH";return "MATCH";}
static S unhex(V s){if(s.size()%2)throw std::runtime_error("odd fixture hex");S out;for(size_t i=0;i<s.size();i+=2){unsigned n=0;auto r=std::from_chars(s.data()+i,s.data()+i+2,n,16);if(r.ec!=std::errc{}||r.ptr!=s.data()+i+2||n>255)throw std::runtime_error("bad fixture hex");out.push_back(static_cast<char>(n));}return out;}
int main(int argc,char** argv){try{if(argc!=2)throw std::runtime_error("fixture directory required");size_t count=0,matches=0,mismatch=0,invalid=0;for(V b:backends){std::ifstream in(S(argv[1])+"/"+S(b)+".tsv");if(!in)throw std::runtime_error("missing fixture");S row;std::optional<Fields> expected;size_t n=0;while(std::getline(in,row)){auto p=row.find('\t'),q=p==S::npos?S::npos:row.find('\t',p+1);if(p==S::npos||q==S::npos)throw std::runtime_error("bad fixture");S name=row.substr(0,p),verdict=row.substr(p+1,q-p-1);auto actual=parse(unhex(V(row).substr(q+1)));if(n==0){if(name!="exact"||!actual||(*actual)[0]!=b)throw std::runtime_error("invalid baseline");expected=actual;}S got=actual?compare(*expected,*actual):"INVALID";if(got!=verdict)throw std::runtime_error(S(b)+"/"+name+" expected "+verdict+" got "+got);++n;++count;matches+=got=="MATCH";mismatch+=got=="MISMATCH";invalid+=got=="INVALID";}if(n!=34)throw std::runtime_error("fixture count");}if(count!=272||matches!=8||mismatch!=112||invalid!=152)throw std::runtime_error("total mismatch");std::cout<<"CPP cases="<<count<<" match="<<matches<<" mismatch="<<mismatch<<" invalid="<<invalid<<" execution_authority=none\n";return 0;}catch(const std::exception& e){std::cerr<<e.what()<<"\n";return 1;}}
