// Candidate scalar-full-v1 kernel; host verification only, not guest admission.
#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

class Dfa {
    using U = std::uint32_t;
    using Interval = std::array<U,2>;
    const std::vector<Interval> classes;
    const std::vector<U> rows;
    const std::vector<U> accept;
    const U start;
    static bool scalar(U x) { return x <= 0x10ffff && !(x >= 0xd800 && x <= 0xdfff); }
public:
    enum class Outcome { match, no_match, budget, invalid_input };
    struct Result { Outcome kind; std::uint64_t used; };
    Dfa(const std::vector<Interval>& c, const std::vector<U>& r,
        const std::vector<U>& a, U s)
        : classes([&] {
            if (a.empty() || a.size()>4096 || c.size()<2 || c.size()>4096 ||
                a.size()*c.size()>1048576 || r.size()!=a.size()*c.size() || s>=a.size())
                throw std::invalid_argument("shape");
            U next=0;
            for (auto i:c) {
                if (i[0]!=next || i[1]<i[0] || !scalar(i[0]) || !scalar(i[1]) ||
                    (i[0]<0xd800 && i[1]>=0xe000)) throw std::invalid_argument("alphabet");
                next=i[1]==0xd7ff ? 0xe000 : i[1]+1;
            }
            if(next!=0x110000) throw std::invalid_argument("alphabet end");
            for(auto q:r) if(q>=a.size()) throw std::invalid_argument("target");
            for(auto f:a) if(f>1) throw std::invalid_argument("flag");
            return c;
        }()), rows(r), accept(a), start(s) {}
    Result run(std::u32string_view input, std::uint64_t limit) const {
        U q=start; std::uint64_t used=0;
        for(auto ch:input) {
            U cp=static_cast<U>(ch);
            if(!scalar(cp)) return {Outcome::invalid_input,used};
            if(used==limit) return {Outcome::budget,used};
            ++used;
            std::size_t lo=0,hi=classes.size();
            while(lo<hi) {
                auto mid=lo+(hi-lo)/2;
                if(cp>classes[mid][1]) lo=mid+1; else hi=mid;
            }
            q=rows[static_cast<std::size_t>(q)*classes.size()+lo];
        }
        return {accept[q]?Outcome::match:Outcome::no_match,used};
    }
};
static void require(bool ok) { if(!ok) throw std::runtime_error("verification failed"); }
int main() {
    using U=std::uint32_t; using O=Dfa::Outcome;
    std::vector<std::array<U,2>> c={{0,96},{97,97},{98,0xd7ff},{0xe000,0x10ffff}};
    std::vector<std::u32string> words={U""};
    for(unsigned n=0;n<3;++n) {
        auto count=words.size();
        for(std::size_t i=0;i<count;++i) if(words[i].size()==n)
            for(char32_t ch:std::u32string(U"ab😀")) words.push_back(words[i]+ch);
    }
    unsigned outcomes=0,budgets=0,rejected=0;
    for(U m=0;m<16;++m) for(U f=0;f<4;++f) {
        U d[2][2]={{m&1,(m>>1)&1},{(m>>2)&1,(m>>3)&1}};
        std::vector<U> a={f&1,(f>>1)&1},r;
        for(auto& row:d) for(U x:{row[1],row[0],row[1],row[1]}) r.push_back(x);
        Dfa p(c,r,a,0);
        for(auto& w:words) {
            U q=0; for(auto ch:w) q=d[q][ch==U'a'?0:1];
            auto got=p.run(w,w.size());
            require(got.kind==(a[q]?O::match:O::no_match)&&got.used==w.size()); ++outcomes;
            for(std::size_t b=0;b<w.size();++b) { auto x=p.run(w,b); require(x.kind==O::budget&&x.used==b); ++budgets; }
        }
    }
    std::vector<U> r={0,1,0,0,1,1,1,1},a={0,1};
    Dfa p(c,r,a,0); r[1]=0; a[1]=0;
    require(p.run(U"a",1).kind==O::match);
    require(p.run(std::u32string(1,static_cast<char32_t>(0xd800)),1).kind==O::invalid_input);
    for(unsigned i=0;i<8;++i) {
        auto cc=c; auto rr=r; auto aa=a; U s=0;
        switch(i){case 0:cc[0][0]=1;break;case 1:cc[1][0]=96;break;case 2:cc[2][1]=0xe000;break;case 3:cc.pop_back();break;case 4:rr.pop_back();break;case 5:rr[0]=2;break;case 6:aa[0]=2;break;case 7:s=2;break;}
        try { Dfa bad(cc,rr,aa,s); } catch(const std::invalid_argument&) { ++rejected; continue; }
        throw std::runtime_error("malformed program admitted");
    }
    std::cout<<"outcomes="<<outcomes<<" budgets="<<budgets<<" rejected="<<rejected<<"\n";
}
