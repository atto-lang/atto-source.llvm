#include "oreslang/runtime/ManagedRef.hpp"
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
using oreslang::runtime::CompressedActorRef;
static void require(bool condition, const std::string& row) {
    if (!condition) throw std::runtime_error(row);
}
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::ifstream in(argv[1]);
    std::string row;
    require(bool(std::getline(in,row)) && row=="encoding\tword\tregion_bytes\taccess_bytes\texpected\toffset_decimal", "header");
    std::set<std::string> seen;
    unsigned scaled=0, outside=0, admitted=0, rejected=0;
    while (std::getline(in,row)) {
        std::istringstream ss(row); std::vector<std::string> p; std::string field;
        while(std::getline(ss,field,'\t')) p.push_back(field);
        require(p.size()==6,row);
        require(seen.insert(p[0]+"\t"+p[1]+"\t"+p[2]+"\t"+p[3]).second,row);
        if(p[0]=="direct-byte-offset32"){++outside;continue;}
        require(p[0]=="scaled8-plus1-ref32",row);
        const auto word=std::stoll(p[1]); const auto cap=std::stoull(p[2]); const auto width=std::stoull(p[3]);
        std::optional<std::uint64_t> actual;
        if(word>=0 && static_cast<std::uint64_t>(word)<=UINT32_MAX)
            actual=CompressedActorRef::from_storage(static_cast<std::uint32_t>(word)).checked_region_offset(cap,width);
        require(p[4]=="GEOMETRY_OK" || p[4]=="REJECT",row);
        if(p[4]=="GEOMETRY_OK"){require(actual && *actual==std::stoull(p[5]),row);++admitted;}
        else {require(!actual && p[5]=="-",row);++rejected;}
        ++scaled;
    }
    require(seen.size()==2496 && scaled==1248 && outside==1248 && admitted==210 && rejected==1038,"inventory");
    std::cout<<"LLVM_SHARED_REFERENCE_ENCODING_PASS scaled="<<scaled<<" admitted="<<admitted<<" rejected="<<rejected<<" outside_direct_profile="<<outside<<"\n";
}
