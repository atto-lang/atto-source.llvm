#include <array>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// Standalone bounded host-format validator, not an authority or guest compiler.
using S=std::string_view;
using V=std::vector<S>;
using Types=std::map<S,S>;
using Relations=std::map<S,V>;
enum class Status { COMPLETE, INVALID, INDETERMINATE };
static bool alpha(char c){return (c>='A'&&c<='Z')||(c>='a'&&c<='z')||c=='_';}
static bool digit(char c){return c>='0'&&c<='9';}
static bool id(S s){
    if(s.empty()||s.size()>64||(!alpha(s[0])&&!digit(s[0]))) return false;
    for(char c:s) if(!alpha(c)&&!digit(c)&&c!='.'&&c!=':'&&c!='-') return false;
    return true;
}
static bool var(S s){
    if(s.size()<2||s.size()>64||s[0]!='?'||!alpha(s[1])) return false;
    for(char c:s.substr(2)) if(!alpha(c)&&!digit(c)) return false;
    return true;
}
static V split(S s,char sep){
    V out;
    while(true){auto p=s.find(sep);out.push_back(s.substr(0,p));if(p==S::npos)return out;s.remove_prefix(p+1);}
}
static bool atom(const V& a,const Types& constants,const Relations& relations,Types& vars,bool head,bool ground){
    if(a.empty())return false;
    auto rel=relations.find(a[0]);if(rel==relations.end()||a.size()!=rel->second.size()+1)return false;
    for(size_t i=1;i<a.size();++i){S t=a[i],ty=rel->second[i-1];
        if(!ground&&var(t)){auto v=vars.find(t);if(v==vars.end()){if(head)return false;vars.emplace(t,ty);}else if(v->second!=ty)return false;}
        else {auto c=constants.find(t);if(c==constants.end()||c->second!=ty)return false;}
    }return true;
}
static Status validate(S bytes){
    using T=Status;
    if(bytes.size()>65536)return T::INDETERMINATE;
    for(unsigned char c:bytes)if(c!=10&&(c<33||c>126))return T::INVALID;
    if(bytes.empty()||bytes.back()!='\n')return T::INVALID;
    bytes.remove_suffix(1);auto lines=split(bytes,'\n');
    if(lines[0]!="ATTO-ONTOLOGY-FINITE/1")return T::INVALID;
    if(lines.size()-1>512)return T::INDETERMINATE;
    Types constants;Relations relations;std::set<S> rules;
    int section=-1;S prior;
    for(size_t i=1;i<lines.size();++i){S line=lines[i];if(line.size()>1024)return T::INDETERMINATE;
        auto f=split(line,'|');int s=f[0]=="C"?0:f[0]=="R"?1:f[0]=="F"?2:f[0]=="Q"?3:-1;
        if(s<0||s<section||(s==section&&line<=prior))return T::INVALID;
        section=s;prior=line;for(S x:f)if(x.empty())return T::INVALID;
        if(s==0){if(f.size()!=3||!id(f[1])||!id(f[2])||!constants.emplace(f[1],f[2]).second)return T::INVALID;}
        else if(s==1){if(f.size()>10)return T::INDETERMINATE;if(f.size()<2)return T::INVALID;
            for(size_t j=1;j<f.size();++j)if(!id(f[j]))return T::INVALID;
            if(!relations.emplace(f[1],V(f.begin()+2,f.end())).second)return T::INVALID;}
        else if(s==2){Types vars;if(!atom(V(f.begin()+1,f.end()),constants,relations,vars,false,true))return T::INVALID;}
        else {if(f.size()>11)return T::INDETERMINATE;if(f.size()<3||!id(f[1])||!rules.insert(f[1]).second)return T::INVALID;
            Types vars;for(size_t j=3;j<f.size();++j)if(!atom(split(f[j],','),constants,relations,vars,false,false))return T::INVALID;
            if(!atom(split(f[2],','),constants,relations,vars,true,false))return T::INVALID;}
    }return T::COMPLETE;
}
int main(){
    std::array<char,65537> buf{};std::cin.read(buf.data(),static_cast<std::streamsize>(buf.size()));
    if(std::cin.bad())return 2;
    auto r=validate(S(buf.data(),static_cast<size_t>(std::cin.gcount())));
    std::cout<<(r==Status::COMPLETE?"COMPLETE":r==Status::INVALID?"INVALID":"INDETERMINATE")<<'\n';
}
