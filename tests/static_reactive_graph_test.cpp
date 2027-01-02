#ifdef NDEBUG
#error Static reactive tests require assertions
#endif
#include "oreslang/runtime/StaticReactiveGraph.hpp"
#include <cassert>
#include <cstdio>
using Graph = atto::reactive::StaticGraph<6, 6, std::uint8_t>;
using V = Graph::Value;
using S = Graph::Status;
using C = Graph::Change;
static bool twice(V a,V,V& out) noexcept { return !__builtin_mul_overflow(a,2,&out); }
static bool triple(V a,V,V& out) noexcept { return !__builtin_mul_overflow(a,3,&out); }
static bool sum(V a,V b,V& out) noexcept { return !__builtin_add_overflow(a,b,&out); }
static bool parity(V a,V,V& out) noexcept { out = a % 2; return true; }
static Graph* current;
static Graph::Write target;
static bool increment(V old, V& next) noexcept {
    assert(current->commit(std::array{C{target,99}})==S::busy);
    return !__builtin_add_overflow(old,1,&next);
}
static void updates() {
    Graph graph;
    current = &graph;
    Graph::Read count, doubled, second;
    Graph::Write other;
    assert(graph.source(10,count,target)==S::ok);
    assert(graph.source(INT64_MAX,second,other)==S::ok);
    assert(graph.derive(count,count,twice,doubled)==S::ok);
    assert(graph.update(count,other,increment)==S::invalid);
    assert(graph.update(count,target,nullptr)==S::invalid);
    assert(graph.update(second,other,increment)==S::evaluation);
    assert(graph.commit(std::array{C{target,20}})==S::ok);
    assert(graph.update(count,target,increment)==S::ok);
    V v{}; std::uint8_t version{};
    assert(graph.read(doubled,v,version)==S::ok && v==42 && version==2);
    assert(graph.read(second,v,version)==S::ok && v==INT64_MAX && version==0);
    current = nullptr;
    target = {};
}
static void derived_exhaustion() {
    Graph graph;
    Graph::Read a,b,total;
    Graph::Write wa,wb;
    assert(graph.source(0,a,wa)==S::ok && graph.source(0,b,wb)==S::ok);
    assert(graph.derive(a,b,sum,total)==S::ok);
    for (int i=1;i<=255;++i)
        assert(graph.commit(std::array{C{i%2 ? wa : wb,i}})==S::ok);
    assert(graph.commit(std::array{C{wb,256}})==S::exhausted);
    V v{}; std::uint8_t version{};
    assert(graph.read(total,v,version)==S::ok && v==509 && version==255);
    assert(graph.read(b,v,version)==S::ok && v==254 && version==127);
}
int main() {
    updates();
    derived_exhaustion();
    Graph g, other;
    Graph::Read x,a,b,total,bit,extra,foreign;
    Graph::Write w,other_w;
    auto check = [&](Graph::Read r, V v, unsigned n) {
        V value{}; std::uint8_t version{};
        assert(g.read(r,value,version)==S::ok && value==v && version==n);
    };
    assert(g.source(1,x,w)==S::ok);
    assert(other.source(2,foreign,other_w)==S::ok);
    assert(g.derive(x,foreign,sum,a)==S::invalid);
    assert(g.derive(x,x,twice,a)==S::ok);
    assert(g.derive(x,x,triple,b)==S::ok);
    assert(g.derive(a,b,sum,total)==S::ok);
    assert(g.derive(x,x,parity,bit)==S::ok);
    assert(g.derive(a,b,sum,extra)==S::capacity);
    assert(g.derive(bit,bit,twice,extra)==S::ok);
    assert(g.source(9,x,w)==S::capacity);
    check(total,5,0); check(bit,1,0);
    assert(g.commit(std::array{C{w,2},C{w,3}})==S::ok);
    check(total,15,1); check(bit,1,0); check(extra,2,0);
    assert(g.commit(std::array{C{w,4}})==S::ok);
    check(total,20,2); check(bit,0,1); check(extra,0,1);
    assert(g.commit(std::array{C{w,5},C{other_w,6}})==S::invalid);
    assert(g.commit(std::array{C{w,INT64_MAX}})==S::evaluation);
    assert(g.commit(std::array{C{w,INT64_MAX/4}})==S::evaluation);
    static_assert(!std::is_constructible_v<Graph::Write, Graph::Read>);
    static_assert(!std::is_constructible_v<Graph::Write, Graph*, std::size_t>);
    assert(g.commit(std::array{C{Graph::Write{},6}})==S::invalid);
    check(x,4,3); check(total,20,2);
    for (int i=5;i<=256;++i) {
        assert(g.commit(std::array{C{w,i}})==S::ok);
        check(total,5*i,i-2);
    }
    assert(g.commit(std::array{C{w,256}})==S::ok);
    assert(g.commit(std::array{C{w,257}})==S::exhausted);
    check(x,256,255); check(total,1280,254);
    // Exhaust all 4096 six-write histories over a four-value domain.
    for (unsigned history=0;history<4096;++history) {
        Graph model;
        assert(model.source(0,x,w)==S::ok);
        assert(model.derive(x,x,twice,a)==S::ok);
        assert(model.derive(x,x,triple,b)==S::ok);
        assert(model.derive(a,b,sum,total)==S::ok);
        V last=0;
        unsigned expected=0, source_version=0;
        for (unsigned i=0;i<12;i+=4) {
            V first=(history>>i)&3, second=(history>>(i+2))&3;
            assert(model.commit(std::array{C{w,first},C{w,second}})==S::ok);
            // Each distinct source write advances the staged source version.
            // Derived nodes observe only the value at publication.
            source_version += (first!=last) + (second!=first);
            expected += last!=second;
            last=second;
            auto snapshot = [&] {
                auto verify = [&](Graph::Read node, V wanted, unsigned revision) {
                    V value{}; std::uint8_t version{};
                    assert(model.read(node,value,version)==S::ok);
                    assert(value==wanted && version==revision);
                };
                verify(x,last,source_version);
                verify(a,2*last,expected);
                verify(b,3*last,expected);
                verify(total,5*last,expected);
            };
            snapshot();
            // Fail after a staged write and after both intermediate nodes
            // have been evaluated. Neither failure can publish any of them.
            assert(model.commit(std::array{C{w,7},C{other_w,9}})==S::invalid);
            snapshot();
            assert(model.commit(std::array{C{w,8},C{w,INT64_MAX/4}})==S::evaluation);
            snapshot();
        }
    }
    std::puts("static graph passed (4096 histories, 12288 publications, 24576 rollbacks)");
}
