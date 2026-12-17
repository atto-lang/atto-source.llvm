#include "RawStringFenceV1.hpp"
#include <cstdlib>
#include <iostream>
#include <string>
using namespace oreslang::frontend;
static void require(bool ok) { if (!ok) std::abort(); }
static std::size_t total=0, accept=0, reject=0, mutants=0;
static void compare(const std::string& body) {
    for (char q : std::string("'\"`")) for (std::size_t n=1; n<=3; ++n) {
        const auto delimiter = std::string(1,q)+std::string(n,'|');
        auto expected = body.find(delimiter);
        auto mutant = expected;
        while (expected != std::string::npos && expected+delimiter.size()<body.size() && body[expected+delimiter.size()]=='|')
            expected = body.find(delimiter,expected+1);
        const auto prefix=std::string(n,'|')+q;
        const auto result=raw_fence_scan_v1(prefix+body,0);
        if (expected==std::string::npos) { require(result.status==RawFenceStatusV1::Unterminated); ++reject; }
        else { require(result.status==RawFenceStatusV1::Accepted && result.begin==prefix.size() && result.end==prefix.size()+expected && result.next==result.end+delimiter.size()); ++accept; }
        ++total;
        if (mutant!=expected) ++mutants;
    }
}
static void visit(std::string body, int depth) {
    compare(body);
    if (depth) for (char c : std::string("'\"`|\\a\n")) visit(body+c,depth-1);
}
int main() {
    visit("",6);
    require(total==1235313 && accept==39753 && reject==1195560 && mutants==5067);
    for (char q : std::string("'\"`")) for (std::size_t n : {1u,2u,31u,32u}) {
        const auto fence=std::string(n,'|');
        const auto body=std::string(1,q)+fence+"|\r\n\xC3\xA9\xF0\x9F\x98\x80\\${x}";
        const auto src="prefix "+fence+q+body+q+fence+" suffix";
        const auto span=raw_fence_scan_v1(src,7);
        require(span.status==RawFenceStatusV1::Accepted && src.substr(span.begin,span.end-span.begin)==body && src.substr(span.next)==" suffix");
    }
    require(raw_fence_scan_v1(std::string(33,'|')+"'x'",0).status==RawFenceStatusV1::Limit);
    require(raw_fence_scan_v1("|>",0).status==RawFenceStatusV1::NotOpener);
    require(raw_fence_scan_v1("|x|",0).status==RawFenceStatusV1::NotOpener);
    require(raw_fence_scan_v1("",0).status==RawFenceStatusV1::NotOpener);
    require(raw_fence_scan_v1("x",99).status==RawFenceStatusV1::NotOpener);
    std::cout<<"RAW_FENCE_CPP_PASS cases="<<total<<" accept="<<accept<<" reject="<<reject<<" mutants="<<mutants<<" boundary=17\n";
}
