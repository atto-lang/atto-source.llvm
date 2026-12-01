#include "IndexUnitPathV1.hpp"
#include <iostream>
using oreslang::index_facts_v1::logical_unit;
using oreslang::index_facts_v1::json_unit;
std::string encode(unsigned c) {
    std::string s;
    if(c<0x80) s+=char(c);
    else if(c<0x800) {s+=char(0xc0|(c>>6));s+=char(0x80|(c&63));}
    else if(c<0x10000) {s+=char(0xe0|(c>>12));s+=char(0x80|((c>>6)&63));s+=char(0x80|(c&63));}
    else {s+=char(0xf0|(c>>18));s+=char(0x80|((c>>12)&63));s+=char(0x80|((c>>6)&63));s+=char(0x80|(c&63));}
    return s;
}
int main() {
    for(unsigned c=0;c<=0x10ffff;++c) std::cout.put(logical_unit("src/x"+encode(c)+"x.atto")?'1':'0');
    std::cout.put('\n');
    for(unsigned a=0;a<256;++a)for(unsigned b=0;b<256;++b) {
        std::string bytes{char(a),char(b)};
        std::cout.put(logical_unit("src/x"+bytes+"x.atto")?'1':'0');
    }
    std::cout.put('\n');
    for(const std::string s:{"src/日本.atto","src/π.atto","src/\"quote\".atto","src/space name.atto"}) std::cout<<json_unit(s)<<'\n';
    for(const std::string& s:std::initializer_list<std::string>{"", "../main.atto","/main.atto","src//main.atto","src/./main.atto","src/a:b.atto","src/"}) if(logical_unit(s)) return 2;
    if(!logical_unit("main.ores") || !logical_unit(std::string(600,'x'))) return 3;
}
