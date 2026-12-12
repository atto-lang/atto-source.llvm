// Independent oracle for the typed-schema adapter to canonical DOP layouts.
// Host planning test only: no LLVM IR or guest execution is claimed.
#include "oreslang/types/InvertedPhysicalLayoutV1.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using oreslang::InvertedScalarKind;
using oreslang::InvertedStructDecl;
using oreslang::InvertedStructField;
using oreslang::dop::mir::InvertedPhysicalLayoutPlanV1;
using oreslang::dop::physical_v1::LayoutKind;
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
void pad(std::size_t& cursor, std::size_t a) { while (cursor % a) ++cursor; }
struct Oracle { std::vector<std::vector<std::size_t>> offsets; std::size_t bytes=0; };
Oracle enumerate(const std::vector<std::size_t>& widths, std::size_t rows,
                 LayoutKind kind, std::size_t lanes,
                 const std::vector<std::vector<std::uint32_t>>& groups = {}) {
    Oracle out; out.offsets.assign(rows, std::vector<std::size_t>(widths.size()));
    auto& cursor=out.bytes;
    const auto max_align=*std::max_element(widths.begin(),widths.end());
    if(kind==LayoutKind::aos) {
        for(std::size_t r=0;r<rows;++r) {
            for(std::size_t c=0;c<widths.size();++c) {
                pad(cursor,widths[c]);out.offsets[r][c]=cursor;cursor+=widths[c];
            }
            pad(cursor,max_align);
        }
    } else if(kind==LayoutKind::soa) {
        for(std::size_t c=0;c<widths.size();++c) {
            pad(cursor,widths[c]);
            for(std::size_t r=0;r<rows;++r) {out.offsets[r][c]=cursor;cursor+=widths[c];}
        }
    } else if(kind==LayoutKind::aosoa) {
        for(std::size_t block=0;block<rows;block+=lanes) {
            for(std::size_t c=0;c<widths.size();++c) {
                pad(cursor,widths[c]);
                for(std::size_t lane=0;lane<lanes;++lane) {
                    if(block+lane<rows)out.offsets[block+lane][c]=cursor;
                    cursor+=widths[c];
                }
            }
            pad(cursor,max_align);
        }
    } else {
        for(const auto& group:groups) {
            std::size_t a=1;for(auto c:group)a=std::max(a,widths.at(c));
            for(std::size_t r=0;r<rows;++r) {
                for(auto c:group){pad(cursor,widths.at(c));out.offsets[r][c]=cursor;cursor+=widths[c];}
                pad(cursor,a);
            }
        }
    }
    return out;
}
InvertedPhysicalLayoutPlanV1 make_plan(const std::vector<InvertedScalarKind>& kinds,
    std::size_t rows,LayoutKind kind,std::size_t lanes,
    const std::vector<std::vector<std::uint32_t>>& groups={},std::uint64_t budget=16u*1024u*1024u) {
    InvertedStructDecl d;d.name="Particle";
    for(std::size_t i=0;i<kinds.size();++i)
        d.fields.push_back(InvertedStructField{"field_"+std::to_string(i),kinds[i],true,0});
    return InvertedPhysicalLayoutPlanV1(
        oreslang::dop::hir::Layout::from_decl(d),kind,rows,
        static_cast<std::uint32_t>(lanes),groups,budget);
}
template<class F>void reject(F&& f,const char* message){
    try{f();}catch(const std::exception&){return;}
    throw std::runtime_error(message);
}
void check(const std::vector<InvertedScalarKind>& kinds,std::size_t rows,
           LayoutKind kind,std::size_t lanes,
           const std::vector<std::vector<std::uint32_t>>& groups={}) {
    std::vector<std::size_t>w;
    for(auto t:kinds)w.push_back(t==InvertedScalarKind::Bool?1:8);
    const auto expected=enumerate(w,rows,kind,lanes,groups);
    const auto actual=make_plan(kinds,rows,kind,lanes,groups);
    require(actual.physical_bytes()==expected.bytes,"total byte count mismatch");
    std::vector<std::pair<std::size_t,std::size_t>> occupied;
    for(std::size_t r=0;r<rows;++r)for(std::size_t c=0;c<kinds.size();++c){
        const auto cell=actual.cell(r,static_cast<std::uint32_t>(c));
        require(cell.absolute_offset==expected.offsets[r][c],"offset differs from independent oracle");
        const auto width=w[c];
        require(cell.absolute_offset%width==0,"misaligned scalar");
        const auto& seg=actual.segments().at(cell.segment);
        require(cell.relative_offset<=seg.bytes&&width<=seg.bytes-cell.relative_offset,
                "cell escapes segment");
        require(cell.absolute_offset<=actual.physical_bytes()&&width<=actual.physical_bytes()-cell.absolute_offset,
                "cell escapes allocation");
        occupied.emplace_back(cell.absolute_offset,cell.absolute_offset+width);
    }
    std::sort(occupied.begin(),occupied.end());
    for(std::size_t i=1;i<occupied.size();++i)
        require(occupied[i-1].second<=occupied[i].first,"live scalar cells overlap");
    reject([&]{(void)actual.cell(rows,0);},"padded logical row was admitted");
    reject([&]{(void)actual.cell(0,static_cast<std::uint32_t>(kinds.size()));},
           "out-of-range column was admitted");
}
}
int main(){
    const std::vector<std::vector<InvertedScalarKind>> schemas={
        {InvertedScalarKind::I64,InvertedScalarKind::Bool,InvertedScalarKind::F64},
        {InvertedScalarKind::Bool,InvertedScalarKind::F64,InvertedScalarKind::I64,InvertedScalarKind::Bool},
        {InvertedScalarKind::F64},{InvertedScalarKind::Bool},
        {InvertedScalarKind::I64,InvertedScalarKind::I64,InvertedScalarKind::Bool,
         InvertedScalarKind::F64,InvertedScalarKind::Bool}};
    std::size_t configurations=0,cells=0;
    for(const auto& schema:schemas)for(std::size_t rows:{1u,2u,3u,7u,9u,17u}){
        check(schema,rows,LayoutKind::aos,1);++configurations;
        check(schema,rows,LayoutKind::soa,1);++configurations;
        for(std::size_t lanes:{1u,2u,4u,8u,16u,32u}){
            check(schema,rows,LayoutKind::aosoa,lanes);++configurations;
        }
        if(schema.size()==3){
            check(schema,rows,LayoutKind::soaos,1,{{0,2},{1}});++configurations;
        }
        cells+=rows*schema.size()*(schema.size()==3?9u:8u);
    }
    const std::vector<InvertedScalarKind> mixed{
        InvertedScalarKind::I64,InvertedScalarKind::Bool,InvertedScalarKind::F64};
    for(std::size_t lanes=0;lanes<=1025;++lanes){
        const bool legal=lanes==1||lanes==2||lanes==4||lanes==8||lanes==16||
            lanes==32||lanes==64||lanes==128||lanes==256||lanes==512||lanes==1024;
        if(legal)(void)make_plan(mixed,3,LayoutKind::aosoa,lanes);
        else reject([&]{(void)make_plan(mixed,3,LayoutKind::aosoa,lanes);},
                    "noncanonical AoSoA lane width was admitted");
    }
    reject([&]{(void)make_plan(mixed,0,LayoutKind::soa,1);},"zero capacity was admitted");
    reject([&]{(void)make_plan(mixed,3,LayoutKind::aos,2);},"tile width on AoS was admitted");
    reject([&]{(void)make_plan(mixed,17,LayoutKind::aosoa,16,{},128);},
           "partial AoSoA tile exceeded byte quota");
    reject([&]{(void)make_plan(mixed,3,LayoutKind::soa,1,{},0);},
           "zero physical byte quota was admitted");
    reject([&]{(void)make_plan(mixed,3,LayoutKind::soa,1,{},16u*1024u*1024u+1u);},
           "caller expanded fixed ABI v1 quota");
    std::cout<<"INVERTED_TYPED_PHYSICAL_LAYOUT_V1_PASS configurations="<<configurations
             <<" live_cells="<<cells<<" lane_widths=1026 guest_execution=NOT_CLAIMED\n";
    return 0;
}
