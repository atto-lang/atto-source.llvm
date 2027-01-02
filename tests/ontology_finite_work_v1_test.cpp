#include "FiniteOntologyInference.hpp"
#include <iostream>
#include <stdexcept>
using namespace atto::ontology;
static unsigned nibble(char c) {
    if (c >= '0' && c <= '9') return static_cast<unsigned>(c-'0');
    if (c >= 'a' && c <= 'f') return static_cast<unsigned>(c-'a'+10);
    throw std::runtime_error("invalid fixture hex");
}
int main() {
    std::string line;
    std::set<std::string> ids;
    while (std::getline(std::cin,line)) {
        const auto f=split(line,'\t');
        if (f.size()!=5 || !ids.emplace(f[0]).second || f[3].size()%2) throw std::runtime_error("fixture shape");
        const auto work=static_cast<std::size_t>(std::stoull(std::string(f[1])));
        const auto facts=static_cast<std::size_t>(std::stoull(std::string(f[2])));
        std::string wire;
        for(std::size_t i=0;i<f[3].size();i+=2) wire.push_back(static_cast<char>(nibble(f[3][i])*16+nibble(f[3][i+1])));
        const auto got=evaluate(wire), exact=evaluate(wire,facts,work), cut=evaluate(wire,4096,work-1);
        std::set<std::string> joined;
        for(const auto& fact:got.facts) {
            std::string key;
            for(const auto& term:fact) {if(!key.empty())key+=',';key+=term;}
            joined.insert(key);
        }
        std::string actual;
        for(const auto& key:joined) {if(!actual.empty())actual+=';';actual+=key;}
        if(got.status!=Status::complete||got.work!=work||got.facts.size()!=facts||actual!=f[4]||
           exact.status!=Status::complete||exact.work!=work||exact.facts!=got.facts||
           cut.status!=Status::indeterminate||!cut.facts.empty()||cut.work!=0)
            throw std::runtime_error(std::string(f[0]));
    }
    if(ids.size()!=1541)throw std::runtime_error("fixture count");
    std::cout<<"Portable logical work: "<<ids.size()<<" comparisons and "<<2*ids.size()<<" budget controls\n";
}
