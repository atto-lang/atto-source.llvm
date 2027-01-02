// Independent ORESAS01 host reference; not guest execution or authentication.
#include <openssl/evp.h>
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>
using Bytes=std::vector<std::uint8_t>;
using Value=std::variant<std::int64_t,bool,std::string>;
using Fields=std::vector<std::pair<std::string,Value>>;
constexpr std::size_t Max=1048576;
static void require(bool ok,const char* msg){if(!ok)throw std::logic_error(msg);}
static void valid(bool ok){if(!ok)throw std::invalid_argument("invalid scalar wire");}
static bool utf8(const std::string& s){
    std::size_t p=0;
    while(p<s.size()){
        unsigned c=static_cast<unsigned char>(s[p++]); if(c<128)continue;
        unsigned n=0,cp=0,min=0;
        if(c>=0xc2&&c<=0xdf){n=1;cp=c&31;min=0x80;}
        else if(c>=0xe0&&c<=0xef){n=2;cp=c&15;min=0x800;}
        else if(c>=0xf0&&c<=0xf4){n=3;cp=c&7;min=0x10000;}
        else return false;
        if(n>s.size()-p)return false;
        while(n--){unsigned x=static_cast<unsigned char>(s[p++]);if((x&0xc0)!=0x80)return false;cp=(cp<<6)|(x&63);}
        if(cp<min||cp>0x10ffff||(cp>=0xd800&&cp<=0xdfff))return false;
    }
    return true;
}
static void put(Bytes& b,std::uint64_t x,unsigned n){while(n){--n;b.push_back(static_cast<std::uint8_t>(x>>(n*8)));}}
static std::uint64_t get(const Bytes& b,std::size_t& p,unsigned n){valid(p<=b.size()&&n<=b.size()-p);std::uint64_t v=0;while(n--)v=(v<<8)|b[p++];return v;}
static std::string read_text(const Bytes& b,std::size_t& p,std::size_t n){valid(p<=b.size()&&n<=b.size()-p);std::string s(b.begin()+p,b.begin()+p+n);p+=n;valid(utf8(s));return s;}
static void text(Bytes& b,const std::string& s,unsigned width){valid(utf8(s)&&s.size()<=(width==2?65535:Max));put(b,s.size(),width);b.insert(b.end(),s.begin(),s.end());}
static Bytes encode(const Fields& f){
    valid(f.size()<=Max);Bytes b{'O','R','E','S','A','S','0','1'};put(b,f.size(),4);
    for(const auto& [name,v]:f){text(b,name,2);b.push_back(static_cast<std::uint8_t>(v.index()+1));
        if(auto p=std::get_if<std::int64_t>(&v))put(b,static_cast<std::uint64_t>(*p),8);
        else if(auto q=std::get_if<bool>(&v))put(b,*q?1:0,1);
        else text(b,std::get<std::string>(v),4);
        valid(b.size()<=Max);
    }return b;
}
static Fields decode(const Fields& spec,const Bytes& b){
    valid(b.size()>=12&&b.size()<=Max&&std::equal(b.begin(),b.begin()+8,"ORESAS01"));std::size_t p=8;
    valid(get(b,p,4)==spec.size());Fields out;
    for(const auto& [name,v]:spec){auto n=get(b,p,2);valid(read_text(b,p,n)==name);valid(get(b,p,1)==v.index()+1);
        if(v.index()==0){auto x=get(b,p,8);auto value=x<=INT64_MAX?static_cast<std::int64_t>(x):-1-static_cast<std::int64_t>(~x);out.emplace_back(name,value);}
        else if(v.index()==1){auto x=get(b,p,1);valid(x<=1);out.emplace_back(name,x!=0);}
        else {auto len=get(b,p,4);out.emplace_back(name,read_text(b,p,len));}
    }valid(p==b.size());return out;
}
template<class F>static void negative(F f){try{f();}catch(const std::invalid_argument&){return;}throw std::logic_error("negative accepted");}
static std::string hash(const Bytes& b){unsigned char d[32];unsigned n=0;require(EVP_Digest(b.data(),b.size(),d,&n,EVP_sha256(),nullptr)==1&&n==32,"digest");std::string s;for(auto x:d){s+="0123456789abcdef"[x>>4];s+="0123456789abcdef"[x&15];}return s;}
int main(){
    Fields f{{"count",std::int64_t(42)},{"ready",true},{"name",std::string("worker-\xcf\x80")}};const auto golden=encode(f);
    require(golden.size()==57,"golden length");require(hash(golden)=="eab52d5bea5c2b873c925edf9f4d1905cded85daac3ca0f6b920b97da22d5b40","golden digest");require(decode(f,golden)==f,"golden roundtrip");unsigned checks=3;
    for(auto v:{INT64_MIN,std::int64_t(-1),std::int64_t(0),std::int64_t(1),INT64_MAX}){Fields c{{"count",v},{"ready",v>=0},{"name",std::string("\xc2\xb5-\xf0\x9f\x99\x82-")+std::to_string(v)}};require(decode(c,encode(c))==c,"boundary roundtrip");++checks;}
    for(std::size_t i=0;i<golden.size();++i){auto b=golden;b[i]^=1;bool structural=i<20||(i>=28&&i<36)||(i>=37&&i<48);
        if(structural)negative([&]{decode(f,b);});else{try{require(decode(f,b)!=f,"payload mutation unchanged");}catch(const std::invalid_argument&){require(i>=48,"non-string payload rejected");}}++checks;}
    for(std::size_t i=0;i<golden.size();++i){Bytes b(golden.begin(),golden.begin()+i);negative([&]{decode(f,b);});++checks;}
    auto extra=golden;extra.push_back(0);negative([&]{decode(f,extra);});++checks;
    for(const std::string bad:{"\xc0\xaf","\xed\xa0\x80","\xf4\x90\x80\x80","\xe2\x82"}){Fields c{{"name",bad}};negative([&]{encode(c);});++checks;}
    Fields max{{"x",std::string(Max-20,'a')}};require(encode(max).size()==Max,"max payload length");require(decode(max,encode(max))==max,"max payload roundtrip");++checks;
    Fields over{{"x",std::string(Max-19,'a')}};negative([&]{encode(over);});++checks;
    std::cout<<"HOST_MODEL scalar wire PASS checks="<<checks<<'\n';
}
