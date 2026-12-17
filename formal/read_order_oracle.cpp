#include <algorithm>
#include <cassert>
#include <iostream>
#include <set>
#include <string>
#include <vector>
// Facts v1 argument reads preserve first traversal occurrence, not key order.
using Reads = std::vector<std::string>;
inline void remember_read(Reads& reads, const std::string& key) {
    if (std::find(reads.begin(), reads.end(), key) == reads.end())
        reads.push_back(key);
}
int main() {
    size_t count=0, sorted_wrong=0;
    for (unsigned len=0, n=1; len<=8; ++len,n*=4) {
        for(unsigned code=0;code<n;++code) {
            Reads actual, expected; std::set<std::string> sorted;
            unsigned v=code;
            std::vector<std::string> seq;
            for(unsigned i=0;i<len;++i){seq.push_back(std::string(1,'a'+v%4));v/=4;}
            for(unsigned i=0;i<len;++i){
                remember_read(actual,seq[i]);
                if(std::find(seq.begin(),seq.begin()+i,seq[i])==seq.begin()+i)expected.push_back(seq[i]);
                sorted.insert(seq[i]);
            }
            assert(actual==expected);
            if(actual!=Reads(sorted.begin(),sorted.end())) ++sorted_wrong;
            ++count;
        }
    }
    std::cout << count << " sequences passed; " << sorted_wrong << " counterexamples to sorted projection\n";
}
