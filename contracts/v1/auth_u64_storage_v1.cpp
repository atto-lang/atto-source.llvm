#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <span>
#include <string_view>
using Bytes=std::array<std::uint8_t,8>;
Bytes encode(std::uint64_t n) {
    Bytes out{};
    for(unsigned i=0;i<8;++i) out[i]=static_cast<std::uint8_t>(n>>(56-8*i));
    return out;
}
std::optional<std::uint64_t> decode(std::span<const std::uint8_t> bytes) {
    if(bytes.size()!=8) return std::nullopt;
    std::uint64_t n=0;
    for(auto b:bytes) n=(n<<8)|b;
    return n;
}
int main() {
    auto require=[](bool ok){if(!ok)std::abort();};
    const std::array<std::uint64_t,6> values{0,1,INT64_MAX,std::uint64_t{1}<<63,UINT64_MAX-1,UINT64_MAX};
    const std::array<std::string_view,6> hex{"0000000000000000","0000000000000001","7fffffffffffffff","8000000000000000","fffffffffffffffe","ffffffffffffffff"};
    for(unsigned i=0;i<values.size();++i) {
        auto bytes=encode(values[i]);
        std::array<char,16> text{};
        for(unsigned j=0;j<8;++j){text[2*j]="0123456789abcdef"[bytes[j]>>4];text[2*j+1]="0123456789abcdef"[bytes[j]&15];}
        require(std::string_view(text.data(),text.size())==hex[i]);
        require(decode(bytes)==values[i]);
        for(auto b:values)require((bytes<=>encode(b))==(values[i]<=>b));
    }
    require(!decode(std::array<std::uint8_t,0>{}));
    require(!decode(std::array<std::uint8_t,7>{}));
    require(!decode(std::array<std::uint8_t,9>{}));
    std::cout<<"AUTH_U64_STORAGE_PASS checks=51\n";
}
