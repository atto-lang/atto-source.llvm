#pragma once
#include <array>
#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string_view>
#include <string>
#include <variant>
#include <vector>

namespace atto::source_identity {
// Compiler-host encoding of already resolved fields; no guest hashing API.
using Bytes = std::vector<std::uint8_t>;
using Uuid = std::array<std::uint8_t, 16>;
using Digest = std::array<std::uint8_t, 32>;
using ExpansionPath = std::vector<std::uint64_t>;
using Field = std::variant<std::string, Uuid, std::uint64_t, ExpansionPath>;
enum class Domain { Named, NamedNs, File, Routine, Type, TraceSite, TraceSiteExplicit,
                    TraceLabel, TraceLabelExplicit, TraceLabelFile };
inline constexpr std::size_t maxPreimageBytes = 1u << 20;
[[noreturn]] inline void invalidField() { throw std::invalid_argument("invalid source identity field or budget"); }
struct Schema { std::string_view tag, kinds; };
inline Schema schema(Domain domain) {
    switch (domain) {
        case Domain::Named: return {"named", "s"};
        case Domain::NamedNs: return {"named-ns", "ss"};
        case Domain::File: return {"file", "f"};
        case Domain::Routine: return {"routine", "s"};
        case Domain::Type: return {"type", "s"};
        case Domain::TraceSite: return {"trace-site", "fsccp"};
        case Domain::TraceSiteExplicit: return {"trace-site-explicit", "sufccp"};
        case Domain::TraceLabel: return {"trace-label", "ss"};
        case Domain::TraceLabelExplicit: return {"trace-label-explicit", "ss"};
        case Domain::TraceLabelFile: return {"trace-label-file", "sus"};
    }
    invalidField();
}
inline void validateText(std::string_view text) {
    if (text.empty() || text.size() > maxPreimageBytes) invalidField();
    for (std::size_t i=0; i<text.size();) {
        const auto b=static_cast<std::uint8_t>(text[i++]);
        if (b < 0x80) continue;
        std::uint32_t scalar=0, count=0, minimum=0;
        if (b>=0xc2 && b<=0xdf) { scalar=b&31; count=1; minimum=0x80; }
        else if (b>=0xe0 && b<=0xef) { scalar=b&15; count=2; minimum=0x800; }
        else if (b>=0xf0 && b<=0xf4) { scalar=b&7; count=3; minimum=0x10000; }
        else invalidField();
        if (count>text.size()-i) invalidField();
        for (std::uint32_t j=0;j<count;++j) {
            const auto next=static_cast<std::uint8_t>(text[i++]);
            if ((next&0xc0)!=0x80) invalidField();
            scalar=(scalar<<6)|(next&63);
        }
        if (scalar<minimum || scalar>0x10ffff || (scalar>=0xd800 && scalar<=0xdfff)) invalidField();
    }
}
inline void validatePath(std::string_view path) {
    validateText(path);
    const auto letter=[](char c){return (c>='a'&&c<='z')||(c>='A'&&c<='Z');};
    if (path.find('\\')!=path.npos || path.find('\0')!=path.npos ||
        (path.size()>=2 && letter(path[0]) && path[1]==':')) invalidField();
    std::size_t start=0;
    for (std::size_t i=0;i<=path.size();++i) {
        if (i!=path.size() && path[i]!='/') continue;
        auto component=path.substr(start,i-start);
        if (component.empty() || component=="." || component=="..") invalidField();
        start=i+1;
    }
}
inline void appendU32(Bytes& out, std::uint64_t n) {
    if (n>0xffffffffULL) invalidField();
    for (int shift=24;shift>=0;shift-=8) out.push_back(static_cast<std::uint8_t>(n>>shift));
}
inline void startFrame(Bytes& out, std::size_t size) {
    if (out.size()>maxPreimageBytes-4 || size>maxPreimageBytes-out.size()-4) invalidField();
    appendU32(out,size);
}
inline void frameText(Bytes& out, std::string_view text, bool path=false) {
    if (path) validatePath(text); else validateText(text);
    startFrame(out,text.size()); out.insert(out.end(),text.begin(),text.end());
}
inline Bytes encode(Domain domain, std::string_view packageId, const std::vector<Field>& fields) {
    const auto description=schema(domain);
    if (fields.size()!=description.kinds.size()) invalidField();
    constexpr std::string_view prefix("atto.source-id.v1\0",18);
    Bytes out(prefix.begin(),prefix.end());
    frameText(out,description.tag); frameText(out,packageId);
    for (std::size_t i=0;i<fields.size();++i) {
        const auto& value=fields[i];
        switch (description.kinds[i]) {
            case 's': case 'f': {
                auto p=std::get_if<std::string>(&value); if (!p) invalidField();
                frameText(out,*p,description.kinds[i]=='f'); break;
            }
            case 'u': {
                auto p=std::get_if<Uuid>(&value); if (!p) invalidField();
                startFrame(out,p->size()); out.insert(out.end(),p->begin(),p->end()); break;
            }
            case 'c': {
                auto p=std::get_if<std::uint64_t>(&value); if (!p || *p==0 || *p>0xffffffffULL) invalidField();
                startFrame(out,4); appendU32(out,*p); break;
            }
            case 'p': {
                auto p=std::get_if<ExpansionPath>(&value); if (!p || p->size()>maxPreimageBytes/4) invalidField();
                startFrame(out,p->size()*4); for (auto n:*p) appendU32(out,n); break;
            }
            default: invalidField();
        }
    }
    return out;
}
inline Uuid uuidFromDigest(const Digest& digest) {
    Uuid result{}; std::copy_n(digest.begin(),result.size(),result.begin());
    result[6]=static_cast<std::uint8_t>((result[6]&15)|128);
    result[8]=static_cast<std::uint8_t>((result[8]&63)|128);
    return result;
}
} // namespace atto::source_identity
