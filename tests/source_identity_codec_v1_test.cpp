#include "oreslang/frontend/SourceIdentityRegistryV1.h"
#ifdef ATTO_TEST_LLVM_SHA256
#include "oreslang/frontend/SourceIdentityLlvmSha256V1.h"
#else
#include <openssl/evp.h>
#endif
#include <iostream>
#include <set>
#include <string>
using namespace atto::source_identity;
static void require(bool ok) { if (!ok) throw std::runtime_error("source identity check failed"); }
#ifndef ATTO_TEST_LLVM_SHA256
static Digest referenceDigest(const Bytes& data) {
    Digest digest{}; unsigned n=0;
    require(EVP_Digest(data.data(),data.size(),digest.data(),&n,EVP_sha256(),nullptr)==1 && n==digest.size());
    return digest;
}
#endif
static Uuid compute(Domain domain, const std::string& pkg, const std::vector<Field>& fields) {
#ifdef ATTO_TEST_LLVM_SHA256
    return generate(domain,pkg,fields);
#else
    return uuidFromDigest(referenceDigest(encode(domain,pkg,fields)));
#endif
}
static auto makeRegistry(std::size_t entries, std::size_t bytes) {
#ifdef ATTO_TEST_LLVM_SHA256
    return LlvmRegistryV1(entries,bytes);
#else
    return RegistryV1(entries,bytes,referenceDigest);
#endif
}
static std::string hex(const Uuid& uuid) {
    constexpr std::string_view digits="0123456789abcdef"; std::string out;
    for(std::size_t i=0;i<uuid.size();++i) {
        if(i==4||i==6||i==8||i==10) out+='-';
        out+=digits[uuid[i]>>4]; out+=digits[uuid[i]&15];
    }
    return out;
}
static const std::string P="org.example/payments", R="payments::process(int)", F="src/pay.atto";
static const Uuid U={0x00,0x11,0x22,0x33,0x44,0x55,0x86,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
static Field s(std::string t) { return Field(std::move(t)); }
static Field c(std::uint64_t n) { return Field(n); }
static Field p(ExpansionPath path) { return Field(std::move(path)); }
static void kat(Domain d, std::vector<Field> fields, std::string_view expected) {
    auto v=compute(d,P,fields); require(hex(v)==expected && (v[6]>>4)==8 && (v[8]>>6)==2);
    const bool labeled=d==Domain::TraceLabel || d==Domain::TraceLabelExplicit || d==Domain::TraceLabelFile;
    const std::optional<std::string> site=labeled ? std::optional<std::string>("fixture-site") : std::nullopt;
    auto registry=makeRegistry(1,maxPreimageBytes);
    require(registry.admit(d,P,site,fields)==v);
    const auto bytes=registry.retainedPayloadBytes();
    require(registry.admit(d,P,site,fields)==v && registry.size()==1 && registry.retainedPayloadBytes()==bytes);
}
template<class F> static void reject(F action) {
    try { action(); } catch(const std::invalid_argument&) { return; }
    throw std::runtime_error("invalid field admitted");
}
int main() {
    using D=Domain;
    kat(D::Named,{s("payment-service")},"9fd6bb63-2df4-8bfb-b422-f118b04c466d");
    kat(D::NamedNs,{s("ab"),s("c")},"e231a104-7da9-8e91-aea8-28571a236324");
    kat(D::NamedNs,{s("a"),s("bc")},"62ed4e22-7529-8b95-bc01-af36ca9e4853");
    kat(D::File,{s(F)},"573406fc-0622-813b-86d0-874dd2cabd15");
    kat(D::Routine,{s(R)},"b6cea729-7a41-822b-bc21-a4668d0d131e");
    kat(D::Type,{s("payments::Payment")},"eda960af-0a78-8fb9-9ff6-612d60992bc6");
    kat(D::TraceSite,{s(F),s(R),c(42),c(16),p({})},"80c20539-e7e3-8dc8-a9e1-e2bf3320bc9c");
    kat(D::TraceSite,{s(F),s(R),c(42),c(17),p({})},"5897533f-9314-84a7-8deb-7cc698ae124d");
    kat(D::TraceSite,{s(F),s(R),c(42),c(16),p({0,1})},"5a47160c-140a-8c28-b170-799708f1f2d4");
    kat(D::TraceSiteExplicit,{s("pay.atto"),U,s(F),c(42),c(16),p({})},"0791b872-a10a-8fd9-91ac-4d52d77bf889");
    kat(D::TraceLabel,{s(R),s("\xc3\xa9" "chec")},"6b183502-7e64-8369-80c1-2e0c50460a7e");
    kat(D::TraceLabelExplicit,{s("payments.process"),s("payment-failed")},"af397159-6896-82f2-93f6-5e8b1c720966");
    kat(D::TraceLabelFile,{s("pay.atto"),U,s("payment-failed")},"2269e4e9-8cc0-8ba7-9435-2c5d6e0209fe");
    kat(D::TraceLabel,{s(R),s("e\xcc\x81" "chec")},"b1b27f51-7b6c-86d0-b48f-39d99f2850eb");
    for(const std::string& path:std::vector<std::string>{"","/a.atto","a/","a//b","./a","a/./b","../a","a/../b","a\\b","C:/a","c:a",std::string("a\0b",3),"a/\xed\xa0\x80"}) {
        reject([&]{(void)encode(D::File,P,{s(path)});});
        reject([&]{(void)encode(D::TraceSite,P,{s(path),s(R),c(42),c(16),p({})});});
        reject([&]{(void)encode(D::TraceSiteExplicit,P,{s("a.atto"),U,s(path),c(42),c(16),p({})});});
    }
    reject([]{(void)encode(D::Named,"",{s("x")});});
    reject([]{(void)encode(D::Named,P,{s("\xc0\x80")});});
    reject([]{(void)encode(D::Named,P,{s("")});});
    reject([]{(void)encode(D::Named,P,{c(1)});});
    reject([]{(void)encode(D::Named,P,{});});
    reject([]{(void)encode(D::TraceSite,P,{s(F),s(R),c(0),c(16),p({})});});
    reject([]{(void)encode(D::TraceSite,P,{s(F),s(R),c(42),c(0x100000000ULL),p({})});});
    reject([]{(void)encode(D::TraceSite,P,{s(F),s(R),c(42),c(16),p({0x100000000ULL})});});
    reject([]{(void)encode(D::Named,P,{s(std::string(maxPreimageBytes,'x'))});});
    reject([]{(void)encode(D::TraceLabelFile,P,{s("a"),s("not-uuid"),s("b")});});
    std::set<Bytes> observed;
    for(std::uint64_t line=1;line<=16;++line) for(std::uint64_t col=1;col<=16;++col)
        for(std::uint64_t child=0;child<16;++child) {
            const std::vector<Field> fields{s(F),s(R),c(line),c(col),p({child})};
            require(observed.insert(encode(D::TraceSite,P,fields)).second);
            require(compute(D::TraceSite,P,fields)==compute(D::TraceSite,P,fields));
        }
    require(observed.size()==4096);
    require(encode(D::Named,P,{s(std::string(maxPreimageBytes-18-4-5-4-P.size()-4,'x'))}).size()==maxPreimageBytes);
    auto inventory=makeRegistry(1024,maxPreimageBytes);
    std::size_t expectedBytes=0;
    for (unsigned i=0;i<1024;++i) {
        const auto label=std::to_string(i), site="site-"+label;
        const std::vector<Field> fields{s(R),s(label)};
        const auto expected=compute(D::TraceLabel,P,fields);
        expectedBytes+=encode(D::TraceLabel,P,fields).size()+site.size();
        require(inventory.admit(D::TraceLabel,P,site,fields)==expected);
        require(inventory.admit(D::TraceLabel,P,site,fields)==expected);
        reject([&]{(void)inventory.admit(D::TraceLabel,P,"different-site",fields);});
        require(inventory.size()==i+1 && inventory.retainedPayloadBytes()==expectedBytes);
    }
    reject([&]{(void)inventory.admit(D::Named,P,std::nullopt,{s("over-cap")});});
    require(inventory.size()==1024 && inventory.retainedPayloadBytes()==expectedBytes);
    std::cout<<"14 registry KATs; 1024 SHA-256 admissions, replays and duplicate rejections; full-cap rejection passed\n";
    std::cout<<"14 UUID vectors; 39 path and 10 field controls; 4096 distinct canonical preimages and repeatable UUIDs; exact budget boundary passed\n";
}
