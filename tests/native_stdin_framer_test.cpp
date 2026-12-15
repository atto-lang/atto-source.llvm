#include "native_stdin_framer.hpp"
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>
using F=atto::io::NativeStdinFramer;
using S=F::Status;
static void require(bool yes){if(!yes){std::cerr<<"framing invariant failed\n";std::abort();}}
struct Result {std::vector<std::string> records; S terminal; bool operator==(const Result&)const=default;};
static Result oracle(const std::string& bytes,std::size_t limit){
    Result r{{},S::Eof};std::size_t start=0;
    for(std::size_t i=0;i<=bytes.size();++i){
        const bool lf=i<bytes.size()&&bytes[i]=='\n';
        if(!lf&&i!=bytes.size())continue;
        if(!lf&&i==start)break;
        const auto end=i-(lf&&i>start&&bytes[i-1]=='\r'?1:0);
        if(end-start>limit){r.terminal=S::Quota;return r;}
        r.records.push_back(bytes.substr(start,end-start));start=i+1;
    }
    return r;
}
static void accept(F& f,Result& r){
    require(f.has_record());r.records.emplace_back(f.record());
    auto busy=f.feed("ignored");require(busy.status==S::Busy&&busy.consumed==0);
    require(f.finish()==S::Busy);require(f.acknowledge());require(!f.acknowledge());
}
static S chunk(F& f,Result& r,std::string_view bytes){
    while(!bytes.empty()){
        auto step=f.feed(bytes);require(step.consumed>0&&step.consumed<=bytes.size());
        bytes.remove_prefix(step.consumed);
        if(step.status==S::Quota)return S::Quota;
        if(step.status==S::Record)accept(f,r);
        else require(step.status==S::NeedInput&&bytes.empty());
    }
    return S::NeedInput;
}
static Result run(const std::string& bytes,std::size_t limit,unsigned mask){
    F f(limit);Result r{{},S::Eof};std::size_t start=0;
    require(f.feed("").status==S::NeedInput);
    for(std::size_t i=1;i<=bytes.size();++i){
        if(i!=bytes.size()&&!(mask&(1u<<(i-1))))continue;
        if(chunk(f,r,std::string_view(bytes).substr(start,i-start))==S::Quota){
            require(f.finish()==S::Quota&&f.feed("\n").consumed==0);
            r.terminal=S::Quota;return r;
        }
        start=i;
    }
    auto end=f.finish();if(end==S::Record){accept(f,r);end=f.finish();}
    require(end==S::Eof||end==S::Quota);require(f.finish()==end);
    auto after=f.feed("x");require(after.status==end&&after.consumed==0);
    r.terminal=end;return r;
}
static unsigned long cases=0;
static void walk(std::string bytes,int remaining){
    for(std::size_t limit=1;limit<=3;++limit){
        const auto expected=oracle(bytes,limit);
        for(unsigned mask=0;mask<(1u<<(bytes.empty()?0:bytes.size()-1));++mask){
            require(run(bytes,limit,mask)==expected);++cases;
        }
    }
    if(remaining)for(unsigned char b:{0,10,13,65,194,162,255})walk(bytes+static_cast<char>(b),remaining-1);
}
int main(int argc,char**){
    if(argc==2){
        F f(8);Result r{{},S::Eof};char bytes[2];
        while(std::cin.read(bytes,sizeof bytes)||std::cin.gcount())
            require(chunk(f,r,std::string_view(bytes,static_cast<std::size_t>(std::cin.gcount())))==S::NeedInput);
        require(std::cin.eof());auto end=f.finish();if(end==S::Record){accept(f,r);end=f.finish();}
        require(end==S::Eof);require(r.records==std::vector<std::string>({"\xf0\x9f\x98\x80","","x\r"}));
        std::cout<<"PASS actual OS pipe byte framing\n";return 0;
    }
    walk("",4);require(cases==62058);
    F large(65536);Result r{{},S::Eof};
    require(chunk(large,r,std::string(65536,'a')+"\r\n")==S::NeedInput);
    require(r.records.size()==1&&r.records[0].size()==65536&&large.finish()==S::Eof);
    std::cout<<"PASS "<<cases<<" bounded byte framing cases\n";
}
