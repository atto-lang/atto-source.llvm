#pragma once
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace oreslang::index_facts_v1 {
// Canonical UTF-8 logical path; bounded LLVM pilot, not a filesystem resolver.
inline bool logical_unit(std::string_view s) {
    if (s.size() < 6 || s.size() > 512 || s.substr(s.size()-5) != ".atto") return false;
    for (std::size_t i=0; i<s.size();) {
        const auto lead=static_cast<unsigned char>(s[i++]);
        std::uint32_t cp=0, minimum=0;
        unsigned tail=0;
        if (lead<=0x7f) cp=lead;
        else if (lead>=0xc2 && lead<=0xdf) { cp=lead&0x1f; minimum=0x80; tail=1; }
        else if (lead>=0xe0 && lead<=0xef) { cp=lead&0x0f; minimum=0x800; tail=2; }
        else if (lead>=0xf0 && lead<=0xf4) { cp=lead&0x07; minimum=0x10000; tail=3; }
        else return false;
        if (tail>s.size()-i) return false;
        for (unsigned j=0;j<tail;++j) {
            const auto next=static_cast<unsigned char>(s[i++]);
            if ((next&0xc0)!=0x80) return false;
            cp=(cp<<6)|(next&0x3f);
        }
        if (cp<minimum || cp>0x10ffff || (cp>=0xd800 && cp<=0xdfff) ||
            cp<=0x1f || (cp>=0x7f && cp<=0x9f) || cp==':' || cp=='\\') return false;
    }
    while (true) {
        const auto sep=s.find('/');
        const auto part=s.substr(0,sep);
        if (part.empty() || part=="." || part=="..") return false;
        if (sep==std::string_view::npos) return true;
        s.remove_prefix(sep+1);
    }
}

inline std::string json_unit(std::string_view s) {
    if (!logical_unit(s)) throw std::runtime_error("index pilot invalid logical unit");
    std::string result="\"";
    for (char c:s) {
        if (c=='"') result+='\\';
        result+=c;
    }
    return result+'"';
}
}
