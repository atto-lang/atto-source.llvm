// HOST_ONLY independent C++ codec for atto-spec#718; not compiler admission.
#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <memory>
#include <openssl/evp.h>
#include <stdexcept>
#include <string>
#include <vector>
using Bytes = std::vector<std::uint8_t>;
struct Signature { std::string name; Bytes params; std::uint8_t result; };
static constexpr std::array<std::uint8_t,8> magic{'A','T','T','O','A','B','I','1'};
static constexpr char domain[] = "atto.scalar-interface.host.v1";
static void check(bool ok) { if (!ok) throw std::runtime_error("check failed"); }
static bool name_byte(unsigned b, std::size_t i) {
    return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || b == '_' ||
        (i != 0 && b >= '0' && b <= '9');
}
static Bytes encode(const Signature& s) {
    check(!s.name.empty() && s.name.size() <= 64 && s.params.size() <= 2 && s.result <= 3);
    Bytes b(magic.begin(), magic.end());
    b.push_back(1); b.push_back(1); b.push_back(static_cast<std::uint8_t>(s.name.size()));
    for (std::size_t i=0;i<s.name.size();++i) {
        auto c=static_cast<unsigned char>(s.name[i]); check(name_byte(c,i)); b.push_back(c);
    }
    b.push_back(static_cast<std::uint8_t>(s.params.size()));
    for (auto t:s.params) {check(t>=1 && t<=3); b.push_back(t);}
    b.push_back(s.result); return b;
}
static bool decode(const Bytes& b, Signature& out) {
    if (b.size()<14 || b.size()>79 || !std::equal(magic.begin(),magic.end(),b.begin()) || b[8]!=1 || b[9]!=1) return false;
    const std::size_t n=b[10];
    if (n<1 || n>64 || b.size()<13+n) return false;
    for(std::size_t i=0;i<n;++i) if(!name_byte(b[11+i],i)) return false;
    const std::size_t k=b[11+n];
    if(k>2 || b.size()!=13+n+k || b.back()>3) return false;
    for(std::size_t i=0;i<k;++i) if(b[12+n+i]<1 || b[12+n+i]>3) return false;
    out={std::string(b.begin()+11,b.begin()+11+n),Bytes(b.begin()+12+n,b.begin()+12+n+k),b.back()};
    return true;
}
static bool accepted(const Bytes& b) {
    Signature s{}; if(!decode(b,s)) return false;
    check(encode(s)==b); return true;
}
class Hash {
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> ctx{EVP_MD_CTX_new(),EVP_MD_CTX_free};
public:
    Hash(){check(ctx && EVP_DigestInit_ex(ctx.get(),EVP_sha256(),nullptr)==1);}
    void add(const void* data,std::size_t n){check(EVP_DigestUpdate(ctx.get(),data,n)==1);}
    void add(const Bytes& b){add(b.data(),b.size());}
    Bytes finish(){Bytes b(32); unsigned n=0; check(EVP_DigestFinal_ex(ctx.get(),b.data(),&n)==1 && n==32); return b;}
};
static Bytes fingerprint(const Bytes& b){check(accepted(b));Hash h;h.add(domain,sizeof(domain));h.add(b);return h.finish();}
static std::string hex(const Bytes& b){const char* digits="0123456789abcdef";std::string s;for(auto v:b){s+=digits[v>>4];s+=digits[v&15];}return s;}
static void frame_boundaries() {
    unsigned roundtrips=0,prefixes=0,suffixes=0,headers=0;
    for (std::size_t n=1;n<=64;++n) {
        const std::string symbol(n,'x');
        for(unsigned a=0;a<=3;++a)for(unsigned c=0;c<=3;++c){
            if(a==0 && c!=0)continue;
            Bytes p;if(a)p.push_back(static_cast<std::uint8_t>(a));if(c)p.push_back(static_cast<std::uint8_t>(c));
            for(unsigned r=0;r<=3;++r){
                const auto b=encode({symbol,p,static_cast<std::uint8_t>(r)});
                check(b.size()==13+n+p.size() && accepted(b));++roundtrips;
                for(std::size_t len=0;len<b.size();++len){check(!accepted(Bytes(b.begin(),b.begin()+len)));++prefixes;}
                auto extended=b;extended.push_back(0);check(!accepted(extended));++suffixes;
            }
        }
        for(std::size_t k=0;k<=2;++k){
            const auto b=encode({symbol,Bytes(k,1),2});
            for(auto offset:std::array<std::size_t,2>{10,11+n}){
                for(unsigned value=0;value<256;++value){
                    if(value==b[offset])continue;
                    auto changed=b;changed[offset]=static_cast<std::uint8_t>(value);
                    check(!accepted(changed));++headers;
                }
            }
        }
    }
    check(roundtrips==3328 && prefixes==156800 && suffixes==3328 && headers==97920);
    std::cout<<"SCALAR_FRAME_BOUNDARIES_PASS roundtrips="<<roundtrips<<" prefixes="<<prefixes<<" suffixes="<<suffixes<<" headers="<<headers<<'\n';
    const auto b=encode({std::string(64,'x'),{1,2},3});
    unsigned cases=0,valid=0;
    for(std::size_t i=0;i<64;++i)for(unsigned value=0;value<256;++value){
        auto changed=b;changed[11+i]=static_cast<std::uint8_t>(value);
        const bool alpha=(value>=65 && value<=90)||(value>=97 && value<=122);
        const bool expected=alpha||value==95||(i>0 && value>=48 && value<=57);
        Signature s{};
        check(decode(changed,s)==expected);
        if(expected){
            check(static_cast<unsigned char>(s.name[i])==value && encode(s)==changed);++valid;
        }
        ++cases;
    }
    check(cases==16384 && valid==4022);
    std::cout<<"SCALAR_NAME_ALPHABET_PASS cases="<<cases<<" accepted="<<valid<<" rejected="<<cases-valid<<'\n';
}
int main(){
    frame_boundaries();
    auto golden=encode({"f",{1,2},3});
    check(hex(golden)=="4154544f414249310101016602010203");
    check(hex(fingerprint(golden))=="577a7c9f5756166a5093d149875506485450d80e14fa539e8d386fd370343cb5");
    Hash vectors,outcomes; unsigned cases=0, mutations=0, valid=0, prefixes=0,suffixes=0;
    for(unsigned a=0;a<=3;++a)for(unsigned c=0;c<=3;++c){
        if(a==0 && c!=0)continue;
        Bytes p;if(a)p.push_back(static_cast<std::uint8_t>(a));if(c)p.push_back(static_cast<std::uint8_t>(c));
        for(unsigned r=0;r<=3;++r){
            auto b=encode({"atto_scalar_probe",p,static_cast<std::uint8_t>(r)});++cases;
            vectors.add(b);vectors.add(fingerprint(b));
            for(std::size_t n=0;n<b.size();++n){check(!accepted(Bytes(b.begin(),b.begin()+n)));++prefixes;}
            for(unsigned n=0;n<256;++n){auto t=b;t.push_back(static_cast<std::uint8_t>(n));check(!accepted(t));++suffixes;}
            for(std::size_t i=0;i<b.size();++i)for(unsigned n=0;n<256;++n){
                auto t=b;t[i]=static_cast<std::uint8_t>(n);std::uint8_t ok=accepted(t)?1:0;outcomes.add(&ok,1);++mutations;valid+=ok;
            }
        }
    }
    check(cases==52 && mutations==420864 && valid==56256 && prefixes==1644 && suffixes==13312);
    check(accepted(encode({std::string(64,'x'),{1,3},2})));
    auto vd=hex(vectors.finish()),od=hex(outcomes.finish());
    check(vd=="629d1fb38f24e71a760a6960b7b91362772616e68c6fee257b168e8b6e980329");
    check(od=="01428de1dd0491bd8dee5c1a63187c8d0a58ac1ef9917077139bebf2e603796a");
    std::cout<<"HOST_ONLY signatures="<<cases<<" mutations="<<mutations<<" accepted="<<valid<<" prefixes="<<prefixes<<" suffixes="<<suffixes<<"\nvectors="<<vd<<"\noutcomes="<<od<<"\n";
}
