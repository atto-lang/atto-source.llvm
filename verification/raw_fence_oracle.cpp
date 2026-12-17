// Host reference for the raw-fence delimiter rule, not a native compiler lexer.
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <regex>
#include <array>
#include <functional>
struct Span { std::size_t start,end,next; bool operator==(const Span&) const = default; };
static std::optional<Span> scan(std::string_view s) {
    std::size_t n=0; while(n<s.size() && s[n]=='|') ++n;
    if(!n || n>32 || n==s.size() || std::string_view("'\"`").find(s[n])==std::string_view::npos) return {};
    for(std::size_t i=n+1;i<s.size();) {
        if(s[i]!=s[n]) { ++i; continue; }
        auto j=i+1; while(j<s.size() && s[j]=='|') ++j;
        if(j-i-1==n) return Span{n+1,i,j};
        i=j;
    }
    return {};
}
static void require(bool ok) { if(!ok) throw std::runtime_error("raw fence disagreement"); }
int main() {
    const std::string alphabet="'\"`|\\a\n";
    unsigned compared=0,accepted=0;
    std::array<std::array<std::regex,3>,3> regexes;
    for(unsigned q=0;q<3;q++) for(unsigned n=1;n<=3;n++) {
        std::string pattern(1,alphabet[q]); for(unsigned i=0;i<n;i++) pattern+="\\|";
        regexes[q][n-1]=std::regex(pattern+"(?!\\|)");
    }
    std::function<void(std::string,unsigned)> visit=[&](std::string body,unsigned depth){
        for(unsigned q=0;q<3;q++) for(unsigned n=1;n<=3;n++) {
            auto prefix=std::string(n,'|')+alphabet[q];
            std::smatch m; auto found=std::regex_search(body,m,regexes[q][n-1]);
            auto got=scan(prefix+body);
            require(got.has_value()==found);
            if(found){ auto at=prefix.size()+static_cast<std::size_t>(m.position()); require(*got==Span{prefix.size(),at,at+static_cast<std::size_t>(m.length())}); ++accepted; }
            ++compared;
        }
        if(depth) for(char ch:alphabet) visit(body+ch,depth-1);
    };
    visit("",5);
    require(compared==176472);
    for(char q:std::string("'\"`")) for(unsigned n:{1u,2u,31u,32u}) {
        auto p=std::string(n,'|'); auto payload=std::string(1,q)+p+"|\r\n\xc3\xa9\\${x}";
        auto s=p+q+payload+q+p+" suffix"; auto span=scan(s);
        require(span && s.substr(span->start,span->end-span->start)==payload && s.substr(span->next)==" suffix");
    }
    require(!scan(std::string(33,'|')+"'x'"+std::string(33,'|')));require(!scan("|>"));require(!scan("|x|"));
    std::cout<<compared<<" comparisons, "<<accepted<<" accepted, "<<compared-accepted<<" rejected; 15 boundaries\n";
}
