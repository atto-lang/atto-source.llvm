#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <vector>
using I = std::int64_t;
struct Range { I lo, hi; };
using Path = std::optional<Range>;
static void require(bool p) { if (!p) { std::cerr << "reference property failed\n"; std::exit(1); } }
static bool contains(Path r,I x) { return r && r->lo<=x && x<=r->hi; }
static Path hull(Path a,Path b) { if(!a)return b; if(!b)return a; return Range{std::min(a->lo,b->lo),std::max(a->hi,b->hi)}; }
static constexpr std::array<unsigned,6> inverse{3,2,1,0,5,4};
static bool pred(unsigned n,I x,I y) { switch(n) { case 0:return x<y; case 1:return x<=y; case 2:return x>y; case 3:return x>=y; case 4:return x==y; default:return x!=y; } }
static Path restrict_to(Path p,I k,unsigned n) { if(!p)return {}; auto r=*p; switch(n) { case 0:r.hi=std::min(r.hi,k-1);break; case 1:r.hi=std::min(r.hi,k);break; case 2:r.lo=std::max(r.lo,k+1);break; case 3:r.lo=std::max(r.lo,k);break; case 4:r.lo=std::max(r.lo,k);r.hi=std::min(r.hi,k);break; default:if(r.lo==k)++r.lo;else if(r.hi==k)--r.hi; } return r.lo<=r.hi?Path{r}:Path{}; }
static std::array<Range,3> bounds(Range a,Range b) { std::array<I,4> c{a.lo*b.lo,a.lo*b.hi,a.hi*b.lo,a.hi*b.hi}; auto m=std::minmax_element(c.begin(),c.end()); return {{{a.lo+b.lo,a.hi+b.hi},{a.lo-b.hi,a.hi-b.lo},{*m.first,*m.second}}}; }
static std::array<bool,6> possible(Range a,Range b) { return {a.lo<b.hi,a.lo<=b.hi,a.hi>b.lo,a.hi>=b.lo,a.lo<=b.hi&&b.lo<=a.hi,!(a.lo==a.hi&&a.hi==b.lo&&b.lo==b.hi)}; }
static void check(const char* name,const std::vector<I>& points,I minimum,I maximum) {
 std::vector<Range> intervals; for(I a:points)for(I b:points)if(a<=b)intervals.push_back({a,b});
 std::uint64_t arithmetic=0,predicates=0,refinements=0,lazy=0;
 for(auto a:intervals)for(auto b:intervals) { auto bs=bounds(a,b); auto ps=possible(a,b); for(I x:points)if(contains(a,x))for(I y:points)if(contains(b,y)) {
  std::array<I,3> v{x+y,x-y,x*y}; for(unsigned n=0;n<3;++n) {require(contains(bs[n],v[n]));if(minimum<=bs[n].lo&&bs[n].hi<=maximum)require(minimum<=v[n]&&v[n]<=maximum);++arithmetic;}
  for(unsigned n=0;n<6;++n){require(!pred(n,x,y)||ps[n]);++predicates;}
 }}
 for(auto a:intervals)for(I k:points)for(unsigned n=0;n<6;++n) { auto yes=restrict_to(a,k,n),no=restrict_to(a,k,inverse[n]);for(I x:points)if(contains(a,x)){require(contains(pred(n,x,k)?yes:no,x));require(contains(hull(yes,no),x));++refinements;}}
 Range full{minimum,maximum}; for(I k:points)for(I l:points)for(unsigned n=0;n<6;++n)for(unsigned m=0;m<6;++m) { auto a=restrict_to(full,k,n),b=restrict_to(full,k,inverse[n]);for(bool conjunction:{true,false}) {auto entry=conjunction?a:b;auto c=restrict_to(entry,l,m),d=restrict_to(entry,l,inverse[m]);auto yes=conjunction?c:hull(a,c),no=conjunction?hull(b,d):d;for(I x:points){bool actual=conjunction?(pred(n,x,k)&&pred(m,x,l)):(pred(n,x,k)||pred(m,x,l));require(contains(actual?yes:no,x));++lazy;}}}
 std::cout<<name<<" intervals="<<intervals.size()<<" arithmetic="<<arithmetic<<" predicates="<<predicates<<" refinements="<<refinements<<" lazy="<<lazy<<'\n';
}
int main(){
 std::vector<I> small; for(I x=-8;x<=7;++x)small.push_back(x);check("EXHAUSTIVE_SIGNED_4",small,-8,7);
 check("I32_SELECTED_BOUNDARY",{-2147483648LL,-2147483647LL,-65536,-46341,-46340,-2,-1,0,1,2,46340,46341,65536,2147483646LL,2147483647LL},-2147483648LL,2147483647LL);
 // Negative controls: each intentionally unsound candidate must lose a concrete valid witness.
 require(!contains(Range{-2,2},4)); // wrong multiplication bound [-2,2] for [-2,2]^2
 require(!contains(Range{0,0},1)); // exclusive <= bound incorrectly drops equality
 require(!contains(Range{-2,-1},2)); // using intersection/one arm instead of union hull
 require(!contains(Range{0,0},-1)); // removing a whole range instead of one excluded point
 require(!contains(Range{-2147483648LL,2147483646LL},2147483647LL)); // lost upper endpoint
 std::cout<<"NEGATIVE_CONTROLS=5/5\nPASS reference abstraction only\n";
}
