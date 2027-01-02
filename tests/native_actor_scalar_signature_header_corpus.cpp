#include "oreslang/frontend/ActorScalarSignatureHeaderAdmission.hpp"
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

using namespace oreslang::frontend;
static void require(bool ok, const char* msg) { if (!ok) throw std::runtime_error(msg); }
template<class F> static void rejects(F run) {
    bool denied = false;
    try { (void)run(); } catch (const std::runtime_error&) { denied = true; }
    require(denied, "expected header rejection");
}
static void controls() {
    const std::string a = "namespace billing; declare pub actor Worker implements Api;";
    const std::string c = "namespace billing; define pub contract Api for actor as mtd ping(int mut x, bool y): int; end";
    const std::string m = "namespace billing; pub mtd (Worker self) ping(int mut a, bool b): int { return true; }";
    require(verify_scalar_actor_headers_only(a,c,m)==ScalarHeaderAdmission::MetadataOnly,
            "body must remain opaque and parameter names irrelevant");
    require(verify_scalar_actor_headers_only(a,c,"namespace billing; pub mtd (Worker self) ping(int a, bool b): int { return 1; }")==ScalarHeaderAdmission::SignatureMismatch,"mutability");
    require(verify_scalar_actor_headers_only(a,c,"namespace billing; pub mtd (Worker self) ping(bool b, int mut a): int { return 1; }")==ScalarHeaderAdmission::SignatureMismatch,"order");
    rejects([&]{return verify_scalar_actor_headers_only("namespace billing; define pub actor Worker implements Api;",c,m);});
    rejects([&]{return verify_scalar_actor_headers_only(a,c,"namespace foreign; pub mtd (Worker self) ping(int mut a, bool b): int { return 1; }");});
    rejects([&]{return verify_scalar_actor_headers_only(a,c,"namespace billing; pub mtd (Other self) ping(int mut a, bool b): int { return 1; }");});
    rejects([&]{return verify_scalar_actor_headers_only(a,c,"namespace billing; pub mtd (Worker self) ping(int mut a, bool a): int { return 1; }");});
    rejects([&]{return verify_scalar_actor_headers_only(a,c,m+" extra");});
    rejects([&]{return verify_scalar_actor_headers_only(a,c,"namespace billing; pub mtd (Worker self) ping(rebind int a, bool b): int { return 1; }");});
    rejects([&]{return verify_scalar_actor_headers_only(a,c,"namespace billing; private mtd (Worker self) ping(int mut a, bool b): int { return 1; }");});
}
int main() {
    try {
        controls();
        std::string sizes;
        std::size_t cases = 0;
        while (std::getline(std::cin,sizes)) {
            std::istringstream header(sizes);
            std::size_t n[3]{}; std::string extra;
            require(bool(header>>n[0]>>n[1]>>n[2]) && !(header>>extra),"bad frame");
            std::string sources[3];
            for (int i=0;i<3;++i) {
                require(n[i]>0 && n[i]<=65536,"frame byte budget");
                sources[i].resize(n[i]);
                require(bool(std::cin.read(sources[i].data(),static_cast<std::streamsize>(n[i]))),"truncated frame");
            }
            auto result=verify_scalar_actor_headers_only(sources[0],sources[1],sources[2]);
            std::cout<<(result==ScalarHeaderAdmission::MetadataOnly?"accept_metadata_only":"reject")<<"\n";
            require(++cases<=3969,"case budget");
        }
        require(cases==3969,"incomplete corpus");
        return 0;
    } catch(const std::exception& e) { std::cerr<<e.what()<<"\n"; return 1; }
}
