#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
namespace atto::projection_v1 {
enum class Type { i64, boolean, unsupported };
struct Field { std::string_view name; Type type; bool public_member; bool moved; std::int64_t value; };
struct Requirement { std::string_view name; Type type; };
struct Source { const Field* fields; std::size_t size; bool named; bool live; bool exclusive; bool synchronous; };
struct Projection { bool ok=false; std::size_t size=0; std::array<std::int64_t,16> values{}; };
inline bool scalar(Type t) noexcept { return t==Type::i64 || t==Type::boolean; }
// A pure, bounded admission/projection primitive. The caller must establish
// authoritative metadata and retain the owner loan across argument evaluation.
inline Projection project(Source s,const Requirement* required,std::size_t count) noexcept {
    if (!s.named || !s.live || s.exclusive || !s.synchronous || !s.fields || !required ||
        count==0 || count>16 || s.size>64 || count>s.size) return {};
    for (std::size_t i=0;i<s.size;++i) {
        if (s.fields[i].name.empty()) return {};
        for (std::size_t j=0;j<i;++j) if(s.fields[i].name==s.fields[j].name) return {};
    }
    Projection out;
    for (std::size_t i=0;i<count;++i) {
        const auto& q=required[i];
        if(q.name.empty() || !scalar(q.type)) return {};
        for(std::size_t j=0;j<i;++j) if(q.name==required[j].name) return {};
        const Field* match=nullptr;
        for(std::size_t j=0;j<s.size;++j) if(s.fields[j].name==q.name) match=&s.fields[j];
        if(!match || !match->public_member || match->moved || match->type!=q.type) return {};
        if(q.type==Type::boolean && match->value!=0 && match->value!=1) return {};
        out.values[i]=match->value;
    }
    out.ok=true; out.size=count; return out;
}
}
