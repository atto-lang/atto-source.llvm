// Host-only v2 metadata-bound obligation framing; not compiler extraction.
#include <array>
#include <cassert>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <openssl/sha.h>
using Fields = std::map<std::string, std::string>;
static const std::array<std::string,10> names{"literal","payload","metadata","schema","options","provider","engine","engine_version","policy","level"};
static const std::array<std::string,4> levels{"parse","prepare","plan","execute"};
std::string key(const Fields& fields) {
    if (fields.size()!=names.size()) throw std::invalid_argument("fields");
    std::string frame="atto.checked-string.obligation.v2\n";
    for (std::size_t i=0;i<names.size();++i) {
        auto it=fields.find(names[i]);
        if (it==fields.end()) throw std::invalid_argument("missing");
        const auto& value=it->second;
        bool valid=false;
        if (i==9) { for (const auto& level:levels) valid |= value==level; }
        else valid=value.size()==64 && value.find_first_not_of("0123456789abcdef")==std::string::npos;
        if (!valid) throw std::invalid_argument("value");
        frame+=value+'\n';
    }
    unsigned char out[SHA256_DIGEST_LENGTH];
    if (!SHA256(reinterpret_cast<const unsigned char*>(frame.data()),frame.size(),out)) throw std::runtime_error("sha256");
    std::string hex;
    for (unsigned char b:out) { hex+="0123456789abcdef"[b>>4]; hex+="0123456789abcdef"[b&15]; }
    return hex;
}
static void require(bool ok) { if (!ok) throw std::runtime_error("witness failed"); }
static void reject(const Fields& value) { try { (void)key(value); } catch (const std::invalid_argument&) { return; } throw std::runtime_error("bad input accepted"); }
int main() {
    Fields base;
    for (std::size_t i=0;i<9;++i) base[names[i]]=std::string(64,static_cast<char>('0'+i));
    base["level"]="prepare";
    require(key(base)=="6bf67b0995a6faf403702b3f5a9cbac7a580af8df381324d602546d1021d210f");
    std::set<std::string> keys;
    unsigned changes=0;
    for (unsigned mask=0;mask<512;++mask) for (const auto& level:levels) {
        auto value=base; value["level"]=level;
        for (unsigned i=0;i<9;++i) if (mask&(1u<<i)) value[names[i]]=std::string(64,'f');
        auto k=key(value); require(keys.insert(k).second);
        for (unsigned i=0;i<10;++i) {
            auto changed=value;
            changed[names[i]]=i==9?(level=="parse"?"plan":"parse"):std::string(64,'e');
            require(key(changed)!=k); ++changes;
        }
    }
    for (const auto& bad: {std::string(64,'A'),std::string(63,'a'),std::string(64,'a')+"\n",std::string()}) { auto value=base; value["payload"]=bad; reject(value); }
    auto bad=base; bad["level"]="unknown"; reject(bad);
    bad=base; bad["extra"]="x"; reject(bad);
    bad=base; bad.erase("level"); reject(bad);
    bad=base; bad.erase("metadata"); reject(bad);
    std::cout<<keys.size()<<" distinct keys, "<<changes<<" context changes, eight negative controls\n";
}
