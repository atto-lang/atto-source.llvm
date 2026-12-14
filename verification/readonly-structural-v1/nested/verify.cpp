#include "loan_stack.hpp"
#include <cassert>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
using atto::loan_reference::Loans;
int main(){
    std::ifstream in("cases.tsv");assert(in);
    std::string line;std::size_t checks=0;
    while(std::getline(in,line)){
        std::istringstream row(line);std::string ops;unsigned want,snapshot;
        assert(std::getline(row,ops,'\t'));assert(row>>want>>snapshot);
        Loans state;bool ok=false;std::istringstream seq(ops);std::string op;
        while(std::getline(seq,op,',')){
            if(op=="E")ok=state.enter();else if(op=="X"||op=="A")ok=state.leave();else ok=state.use(unsigned(op.at(1)-'0'),op.at(0));
        }
        assert(ok==bool(want)&&state.snapshot()==snapshot);++checks;
    }
    assert(checks>0);
    Loans s;
    {Loans::Scope outer(s);assert(outer);assert(s.use(0,'P'));
        try{Loans::Scope inner(s);assert(inner);assert(!s.use(2,'M'));assert(s.use(1,'M'));throw std::runtime_error("unwind");}catch(const std::runtime_error&){}
        assert(s.use(1,'R'));assert(!s.use(2,'T'));
    }
    {Loans::Scope next(s);assert(next);assert(s.use(2,'T'));}
    {Loans::Scope next(s);assert(next);assert(!s.use(0,'P'));assert(s.use(1,'P'));}
    Loans t;
    try{Loans::Scope a(t);assert(a);Loans::Scope b(t);assert(b);assert(t.use(1,'T'));throw std::runtime_error("unwind both");}catch(const std::runtime_error&){}
    {Loans::Scope a(t);assert(a);assert(!t.use(1,'R'));assert(t.use(0,'M'));}
    std::cout<<"C++ transition comparisons="<<checks<<"; nested exception scenarios=2 PASS\n";
}
