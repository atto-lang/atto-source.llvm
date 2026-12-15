// HOST_ONLY bounded model, not a compiler, linker, or authorization service.
// Three ordered units (0,1,2); edges point from provider to consumer.
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>

enum Change { None, Body, Semantic, Abi, Embedded, Unknown };
enum Edge { Absent, Shared, Static, SharedEmbedded, StaticEmbedded, Unclassified };
struct Work { bool compile=false, link=false, deploy=false, uncertain=false; };
using Changes = std::array<Change,3>;
using Edges = std::array<Edge,3>; // 0->1, 0->2, 1->2
using Plan = std::array<Work,3>;
constexpr std::array<int,3> provider{0,0,1}, consumer{1,2,2};
static bool same(Work a, Work b) {
    return a.compile==b.compile && a.link==b.link && a.deploy==b.deploy && a.uncertain==b.uncertain;
}
static Plan initial(const Changes& c) {
    Plan p{};
    for (int i=0;i<3;++i) if (c[i]!=None) p[i]={true,true,true,c[i]==Unknown};
    return p;
}
// Ordered planner. A recompiled importer has unclassified outgoing witnesses
// until measured; conservatively propagate. Relink-only changes do not invent
// a changed public interface. Deploy means re-admit/repackage closure, not launch.
static Plan plan(const Changes& c, const Edges& e) {
    auto p=initial(c);
    for (int k=0;k<3;++k) {
        if (e[k]==Absent) continue;
        const auto a=provider[k], b=consumer[k];
        const auto upstream=p[a];
        const bool embedded=e[k]==SharedEmbedded || e[k]==StaticEmbedded;
        const bool is_static=e[k]==Static || e[k]==StaticEmbedded;
        const bool retype=upstream.uncertain || c[a]==Semantic || c[a]==Abi ||
            (embedded && c[a]==Embedded) || (e[k]==Unclassified && upstream.link);
        if (retype) p[b]={true,true,true,true};
        if (is_static && upstream.link) p[b].link=true;
        if (upstream.deploy || p[b].link) p[b].deploy=true;
    }
    return p;
}
// Independent monotonic closure oracle: repeatedly evaluate all rules in
// reverse order until a fixed point. No reliance on the planner's edge order.
static Plan oracle(const Changes& c, const Edges& e) {
    auto p=initial(c);
    for (;;) {
        auto old=p;
        for (int k=2;k>=0;--k) {
            if (e[k]==Absent) continue;
            const int a=provider[k], b=consumer[k];
            if (p[a].deploy) p[b].deploy=true;
            if (p[a].link && (e[k]==Static || e[k]==StaticEmbedded)) p[b].link=true;
            switch (c[a]) {
                case Semantic: case Abi: case Unknown: p[b].compile=true; p[b].uncertain=true; break;
                case Embedded:
                    if (e[k]==SharedEmbedded || e[k]==StaticEmbedded) { p[b].compile=true; p[b].uncertain=true; }
                    break;
                default: break;
            }
            if (p[a].uncertain || (e[k]==Unclassified && p[a].link)) {
                p[b].compile=true; p[b].uncertain=true;
            }
            if (p[b].compile) p[b].link=true;
            if (p[b].link) p[b].deploy=true;
        }
        if (same(p[0],old[0]) && same(p[1],old[1]) && same(p[2],old[2])) return p;
    }
}
static void require(bool ok, const char* msg) {
    if (!ok) { std::cerr << "FAIL " << msg << '\n'; std::exit(1); }
}
int main() {
    std::uint64_t cases=0, comparisons=0, admission_cases=0;
    for (int x=0;x<216;++x) for (int y=0;y<216;++y) {
        Changes c{Change(x%6),Change((x/6)%6),Change(x/36)};
        Edges e{Edge(y%6),Edge((y/6)%6),Edge(y/36)};
        auto p=plan(c,e), q=oracle(c,e);
        ++cases;
        for (int i=0;i<3;++i) {
            require(same(p[i],q[i]),"planner differs from closure oracle");
            require(!p[i].compile || p[i].link,"compile implies link");
            require(!p[i].link || p[i].deploy,"link implies closure readmission");
            ++comparisons;
        }
        // A deployment decision is independent of reuse: a changed closure
        // cannot publish without fresh approval for each affected unit.
        for (unsigned mask=0;mask<8;++mask) {
            bool allowed=true;
            for (int i=0;i<3;++i) if (p[i].deploy && !(mask & (1u<<i))) allowed=false;
            unsigned needed=0;
            for (int i=0;i<3;++i) if (q[i].deploy) needed|=1u<<i;
            require(allowed == ((needed & mask)==needed),"closure authorization mismatch");
            ++admission_cases;
        }
    }
    auto p=plan({Body,None,None},{Shared,Absent,Shared});
    require(!p[1].compile && !p[1].link && p[1].deploy && p[2].deploy,"shared transitive closure only");
    p=plan({Body,None,None},{Static,Absent,Static});
    require(!p[1].compile && p[1].link && !p[2].compile && p[2].link,"static transitive relink");
    p=plan({Embedded,None,None},{SharedEmbedded,Absent,Shared});
    require(p[1].compile && p[2].compile,"embedded change propagates conservatively");
    p=plan({Semantic,None,None},{Shared,Absent,Absent});
    require(p[1].compile && !p[2].deploy,"semantic change and independent unit");
    p=plan({Body,None,None},{Unclassified,Absent,Absent});
    require(p[1].compile,"unclassified dependency cannot reuse");
    std::cout << "HOST_ONLY cases=" << cases << " unit_comparisons=" << comparisons
              << " admission_cases=" << admission_cases << " named_controls=5 PASS\n";
}
