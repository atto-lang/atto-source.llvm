#include "oreslang/frontend/SourceIdentityRegistryV1.h"
#ifdef ATTO_TEST_LLVM_SHA256
#include "oreslang/frontend/SourceIdentityLlvmSha256V1.h"
#else
#include <openssl/evp.h>
#endif
#include <iostream>
using namespace atto::source_identity;
static void require(bool ok) { if (!ok) throw std::runtime_error("identity transcript mismatch"); }
static Digest digest(const Bytes& data) {
#ifdef ATTO_TEST_LLVM_SHA256
    return llvmSha256(data);
#else
    Digest result{}; unsigned n=0;
    require(EVP_Digest(data.data(),data.size(),result.data(),&n,EVP_sha256(),nullptr)==1 && n==result.size());
    return result;
#endif
}
static auto inventory() {
#ifdef ATTO_TEST_LLVM_SHA256
    return LlvmRegistryV1(2,4096);
#else
    return RegistryV1(2,4096,digest);
#endif
}
template<class T> static std::string hex(const T& value, bool uuid=false) {
    constexpr char digits[]="0123456789abcdef"; std::string out;
    for(std::size_t i=0;i<value.size();++i) {
        if(uuid && (i==4||i==6||i==8||i==10)) out+='-';
        out+=digits[value[i]>>4]; out+=digits[value[i]&15];
    }
    return out;
}
int main() {
    using D=Domain; const std::string pkg="pkg", routine="routine";
    std::string transcript; unsigned admitted=0,rejected=0;
    for(unsigned h=0;h<7776;++h) {
        auto r=inventory(); unsigned v=h;
        for(unsigned step=0;step<5;++step) {
            const auto op=v%6; v/=6; std::string outcome;
            const auto count=r.size(), bytes=r.retainedPayloadBytes();
            try {
                Uuid id{};
                switch(op) {
                    case 0: id=r.admit(D::TraceLabel,pkg,"site1",{routine,std::string("a")}); break;
                    case 1: id=r.admit(D::TraceLabel,pkg,"site2",{routine,std::string("a")}); break;
                    case 2: id=r.admit(D::Named,pkg,std::nullopt,{std::string("b")}); break;
                    case 3: id=r.admit(D::Named,pkg,std::nullopt,{std::string("c")}); break;
                    case 4: id=r.admit(D::Named,pkg,std::nullopt,{std::string("d")}); break;
                    case 5: id=r.admit(D::TraceLabel,pkg,std::nullopt,{routine,std::string("a")}); break;
                    default: throw std::runtime_error("bad operation");
                }
                outcome=hex(id,true); ++admitted;
            } catch(const std::invalid_argument&) {
                require(r.size()==count && r.retainedPayloadBytes()==bytes);
                outcome="reject"; ++rejected;
            }
            transcript+=std::to_string(h)+":"+std::to_string(step)+":"+std::to_string(op)+":"+outcome+":"+std::to_string(r.size())+"\n";
        }
    }
    const auto receipt=hex(digest(Bytes(transcript.begin(),transcript.end())));
    require(admitted==22966 && rejected==15914 && receipt=="22a089a0ad2d9cff415978ce7bdb2ec530e9460839714da4a0a9acaf93bc10da");
    std::cout<<admitted<<" admitted, "<<rejected<<" rejected, transcript "<<receipt<<"\n";
}
