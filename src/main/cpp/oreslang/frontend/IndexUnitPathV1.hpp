#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <stdexcept>

namespace oreslang::index_facts_v1 {
// Strict UTF-8 scalar decoding: reject overlong sequences, surrogates,
// truncation, invalid continuations and values above U+10FFFF.
inline bool logical_unit(std::string_view s) {
    if (s.empty()) return false;
    for (std::size_t i=0; i<s.size();) {
        const auto lead=static_cast<unsigned char>(s[i++]);
        std::uint32_t cp=lead, minimum=0;
        unsigned tail=0;
        if (lead>=0xc2 && lead<=0xdf) {cp=lead&0x1f;tail=1;minimum=0x80;}
        else if (lead>=0xe0 && lead<=0xef) {cp=lead&0x0f;tail=2;minimum=0x800;}
        else if (lead>=0xf0 && lead<=0xf4) {cp=lead&7;tail=3;minimum=0x10000;}
        else if (lead>=0x80) return false;
        if (tail>s.size()-i) return false;
        for (unsigned n=0;n<tail;++n) {
            const auto b=static_cast<unsigned char>(s[i++]);
            if ((b&0xc0)!=0x80) return false;
            cp=(cp<<6)|(b&0x3f);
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
    if (!logical_unit(s)) throw std::runtime_error("invalid logical unit path");
    std::string out="\"";
    for (char c:s) {
        if (c=='"') out+='\\';
        out+=c;
    }
    out+='"';
    return out;
}
} // namespace oreslang::index_facts_v1
