#pragma once
#include <array>
#include <bit>
#include <cstdint>
#include <optional>

// Fixed-size trusted host index; caller serializes all operations. No allocation.
template<unsigned A> class PendingIndex {
    static_assert(A>0 && A<=4096);
    static constexpr unsigned W=(A+63)/64;
    std::array<uint64_t,W> words{};
    uint64_t summary=0;
    unsigned cursor=0;
public:
    bool insert(unsigned id) {
        if(id>=A)return false;
        const unsigned w=id/64;const uint64_t bit=uint64_t{1}<<(id%64);
        if(words[w]&bit)return false;
        words[w]|=bit;summary|=uint64_t{1}<<w;return true;
    }
    bool remove(unsigned id) {
        if(id>=A)return false;
        const unsigned w=id/64;const uint64_t bit=uint64_t{1}<<(id%64);
        if(!(words[w]&bit))return false;
        words[w]&=~bit;if(!words[w])summary&=~(uint64_t{1}<<w);return true;
    }
    std::optional<unsigned> candidate() const {
        if(!summary)return std::nullopt;
        const unsigned w=cursor/64;
        const uint64_t upper=words[w]&(UINT64_MAX<<(cursor%64));
        if(upper)return w*64+std::countr_zero(upper);
        const uint64_t later=w==63?0:summary&(UINT64_MAX<<(w+1));
        const unsigned j=std::countr_zero(later?later:summary);
        return j*64+std::countr_zero(words[j]);
    }
    bool commit(unsigned id) {
        if(candidate()!=std::optional<unsigned>{id}||!remove(id))return false;
        cursor=(id+1)%A;return true;
    }
    bool invariant() const {
        uint64_t actual=0;
        for(unsigned w=0;w<W;++w)if(words[w])actual|=uint64_t{1}<<w;
        if constexpr(A%64!=0)if(words.back()>>(A%64))return false;
        return actual==summary&&cursor<A;
    }
    bool membership_matches(const PendingIndex& other) const {
        return words==other.words&&invariant()&&other.invariant();
    }
};
