// Standalone fixed storage reference; arena-local tokens, no compiler integration.
#include <array>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string_view>

static bool utf8(std::string_view s) {
    for (std::size_t i=0;i<s.size();) {
        auto b=static_cast<unsigned char>(s[i++]);
        if(b<128) continue;
        unsigned n=0, lo=128, hi=191;
        if(b>=194&&b<=223) n=1;
        else if(b>=224&&b<=239) { n=2; if(b==224)lo=160; if(b==237)hi=159; }
        else if(b>=240&&b<=244) { n=3; if(b==240)lo=144; if(b==244)hi=143; }
        else return false;
        if(s.size()-i<n) return false;
        for(unsigned j=0;j<n;++j) {
            auto c=static_cast<unsigned char>(s[i++]);
            if(c<(j?128:lo)||c>(j?191:hi))return false;
        }
    }
    return true;
}
struct Token { unsigned root; std::uint64_t gen; bool operator==(const Token&) const=default; };
struct Root { std::uint64_t gen=0; int cell=-1; bool operator==(const Root&) const=default; };
struct Cell { unsigned refs=0,len=0; std::array<char,8> bytes{}; bool operator==(const Cell&) const=default; };
struct Arena {
    std::array<Root,4> roots{};
    std::array<Cell,2> cells{};
    bool operator==(const Arena&) const=default;
    bool live(Token t) const { return t.root<roots.size()&&roots[t.root].cell>=0&&roots[t.root].gen==t.gen; }
    bool free(unsigned r) const { return r<roots.size()&&roots[r].cell<0&&roots[r].gen<UINT64_MAX; }
    Token publish(unsigned r,int c){auto& x=roots[r];++x.gen;x.cell=c;return {r,x.gen};}
    std::optional<Token> allocate(unsigned r,std::string_view msg){
        if(!free(r)||msg.size()>8||!utf8(msg))return {};
        for(unsigned i=0;i<cells.size();++i)if(!cells[i].refs){
            auto& c=cells[i];c.refs=1;c.len=unsigned(msg.size());
            for(unsigned j=0;j<c.len;++j)c.bytes[j]=msg[j];
            return publish(r,int(i));
        }
        return {};
    }
    std::optional<Token> pin(Token t,unsigned r){if(!live(t)||!free(r))return {};int c=roots[t.root].cell;++cells[c].refs;return publish(r,c);}
    std::optional<std::array<char,8>> read(Token t)const {if(!live(t))return {};return cells[roots[t.root].cell].bytes;}
    bool equals(Token t,std::string_view msg)const{if(!live(t))return false;const auto& c=cells[roots[t.root].cell];return std::string_view(c.bytes.data(),c.len)==msg;}
    void release_known(Token t){auto& r=roots[t.root];auto& c=cells[r.cell];r.cell=-1;if(--c.refs==0){c.len=0;c.bytes.fill(0);}}
    bool release(Token t){if(!live(t))return false;release_known(t);return true;}
    std::optional<Token> settle(Token t,unsigned dst,const std::array<Token,4>& cleanup,unsigned n){
        if(!live(t)||!free(dst)||n>cleanup.size())return {};
        unsigned seen=0;
        for(unsigned i=0;i<n;++i){auto x=cleanup[i];if(!live(x)||x==t)return {};unsigned bit=1U<<x.root;if(seen&bit)return {};seen|=bit;}
        auto out=publish(dst,roots[t.root].cell);roots[t.root].cell=-1;
        for(unsigned i=n;i>0;--i)release_known(cleanup[i-1]);
        return out;
    }
    bool zeroed() const {for(auto c:cells)if(c.refs||c.len||c.bytes!=std::array<char,8>{})return false;return true;}
};
int main(){
    unsigned accepted=0,rejected=0;
    for(unsigned x=0;x<256;++x)for(unsigned y=0;y<256;++y){
        char raw[]={char(x),char(y)};std::string_view msg(raw,2);
        bool expected=(x<128&&y<128)||(x>=194&&x<=223&&y>=128&&y<=191);
        Arena a;auto before=a;auto t=a.allocate(0,msg);assert(bool(t)==expected);
        if(t){++accepted;assert(a.equals(*t,msg));assert(a.release(*t));assert(a.zeroed());}
        else{++rejected;assert(a==before);}
    }
    const std::array<std::string_view,8> good{"", "a", "\xc3\xa9", "\xf0\x9f\x99\x82", std::string_view("a\0b",3), "\xed\x9f\xbf", "\xf4\x8f\xbf\xbf", "12345678"};
    for(auto msg:good){Arena a;auto t=*a.allocate(0,msg);assert(a.equals(t,msg));assert(a.release(t));assert(a.zeroed());}
    const std::array<std::string_view,7> bad{"\xc0\x80","\xed\xa0\x80","\xf4\x90\x80\x80","\xe0\x80\x80","\xf0\x80\x80\x80","\xe2\x82","123456789"};
    for(auto msg:bad){Arena a;auto before=a;assert(!a.allocate(0,msg));assert(a==before);}
    Arena a;std::array<char,4> input{'a','b','c','d'};auto owner=*a.allocate(0,{input.data(),input.size()});input.fill('z');
    auto pending=*a.pin(owner,1);auto sibling=*a.allocate(2,"same");
    assert(a.equals(pending,"abcd"));auto before=a;
    assert(!a.settle(pending,3,{owner,owner},2));assert(a==before);
    assert(!a.settle(pending,3,{pending},1));assert(a==before);
    auto out=*a.settle(pending,3,{owner,sibling},2);assert(a.equals(out,"abcd"));assert(!a.read(owner));assert(!a.read(sibling));assert((a.cells[1].bytes==std::array<char,8>{}));
    assert(a.release(out));assert(a.zeroed());
    std::optional<Token> old;
    for(unsigned i=0;i<10000;++i){auto t=*a.allocate(0,i%2?"x":"12345678");auto p=*a.pin(t,1);assert(a.release(t));assert(a.equals(p,i%2?"x":"12345678"));if(old)assert(!a.read(*old));assert(a.release(p));assert(a.zeroed());old=p;}
    std::cout<<"PASS accepted="<<accepted<<" rejected="<<rejected<<" reuse=10000\n";
}
