#pragma once
// Experimental bounded scalar metadata source profile. No runtime captures,
// effects, variadics, receiver or general source admission. All output names
// are compiler-owned and the result must enter the existing checked compiler.
#include "PrimitiveSpelling.hpp"
#include "MetadataPlanV1.hpp"
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

namespace atto::metadata_scalar_v1 {
using namespace atto::metadata_v1;
[[noreturn]] inline void deny(){throw std::runtime_error("E_METADATA_CLOSED");}
inline bool digit(char c){return c>='0'&&c<='9';}
inline constexpr std::string_view prefix="__atto_metadata_wrapper_v1_";
enum class TokenKind {name,integer,punct,end};
struct Token {TokenKind kind;std::string_view text;};
inline std::vector<Token> lex(std::string_view s){
    if(s.size()>4096)deny();
    // Intentionally ASCII-only for this isolated profile, including trivia.
    for(unsigned char c:s)if(c>=127||(c<32&&c!=9&&c!=10&&c!=13))deny();
    std::vector<Token> out;
    std::size_t i=0;
    while(i<s.size()){
        char c=s[i];
        if(c==' '||c=='\t'||c=='\n'||c=='\r'){++i;continue;}
        if(s.substr(i,2)=="//"){while(i<s.size()&&s[i]!='\n'&&s[i]!='\r')++i;continue;}
        if(s.substr(i,2)=="/*"){
            i+=2;unsigned depth=1;
            while(depth){
                if(i==s.size())deny();
                if(s.substr(i,2)=="/*"){if(++depth>128)deny();i+=2;}
                else if(s.substr(i,2)=="*/"){--depth;i+=2;}
                else ++i;
            }
            continue;
        }
        const auto begin=i++;
        TokenKind kind=TokenKind::punct;
        if(alpha(c)){kind=TokenKind::name;while(i<s.size()&&(alpha(s[i])||digit(s[i])))++i;}
        else if(digit(c)){kind=TokenKind::integer;while(i<s.size()&&(digit(s[i])||s[i]=='_'))++i;}
        else if(s.substr(begin,2)=="::"||s.substr(begin,2)=="->"||s.substr(begin,2)=="?=")++i;
        else if(std::string_view("@(){},;=+-*?").find(c)==std::string_view::npos)deny();
        out.push_back({kind,oreslang::frontend::canonical_primitive(s.substr(begin,i-begin))});
        if(out.size()>4096)deny();
    }
    out.push_back({TokenKind::end,{}});return out;
}
struct Field {std::string_view name;std::optional<std::int64_t> value;};
struct Value {std::string_view name;std::int64_t value;};
struct Site {std::array<std::int64_t,cap> values{};bool used=false;};
enum class Mode {body,entry,argument};
enum class Op {literal,param,meta,neg,add,sub,mul,call};
struct Node {Op op;std::int64_t value;std::vector<std::size_t> children;unsigned depth;};
class Lowerer {
    std::vector<Token> tokens;
    std::size_t pos=0,arity_limit;
    std::vector<Field> fields;
    std::vector<std::string_view> params;
    std::vector<Site> sites;
    std::vector<std::pair<std::string_view,std::size_t>> aliases;
    std::vector<Node> nodes;
    std::string_view target;
    unsigned calls=0;
    const Token& token()const{return tokens.at(pos);}
    bool at(std::string_view s)const{return token().text==s;}
    bool take(std::string_view s){if(!at(s)||token().kind==TokenKind::end)return false;++pos;return true;}
    void need(std::string_view s){if(!take(s))deny();}
    std::string_view name(){
        const auto n=token().text;
        constexpr std::string_view reserved[]={"bind","main","int","bool","string","self","this","fnc","return","const","let","val","define","pub","private","class","actor","module","import","export","new","if","else","while","for","await","spawn","task","suspends","susp","panic","raise","throw","trap","try","catch","recover","defer","rt","take","borrow","copy","share","unsafe","true","false","None","Some","Ok","Err"};
        if(token().kind!=TokenKind::name||!valid_name(n)||n.substr(0,prefix.size())==prefix||
            std::find(std::begin(reserved),std::end(reserved),n)!=std::end(reserved))deny();
        ++pos;return n;
    }
    std::int64_t number(bool negative){
        if(token().kind!=TokenKind::integer)deny();
        std::string digits;
        const auto s=token().text;++pos;
        for(std::size_t j=0;j<s.size();++j){
            if(s[j]=='_'){if(j==0||j+1==s.size()||!digit(s[j-1])||!digit(s[j+1]))deny();}
            else digits+=s[j];
        }
        if(negative)digits.insert(digits.begin(),'-');
        std::int64_t v=0;
        const auto r=std::from_chars(digits.data(),digits.data()+digits.size(),v);
        if(r.ec!=std::errc{}||r.ptr!=digits.data()+digits.size())deny();
        return v;
    }
    std::int64_t literal(){return number(take("-"));}
    template<class F> auto list(F read,std::size_t limit=cap){
        std::vector<decltype(read())> result;
        if(take(")"))return result;
        do{if(result.size()==limit)deny();result.push_back(read());}while(take(","));
        need(")");return result;
    }
    std::size_t node(Op op,std::int64_t v=0,std::vector<std::size_t> children={}){
        if(nodes.size()==2048)deny();
        unsigned depth=1;
        for(auto i:children)depth=std::max(depth,nodes.at(i).depth+1);
        if(depth>32)deny();
        nodes.push_back({op,v,std::move(children),depth});return nodes.size()-1;
    }
    std::vector<Value> binding(){
        need("::");take("bind");need("(");
        return list([&]{const auto n=name();need("=");return Value{n,literal()};});
    }
    std::size_t site(const std::vector<Value>& values){
        if(sites.size()==8)deny();
        std::vector<Slot> schema;std::vector<Item> items;
        for(const auto& f:fields)schema.push_back({f.name,Type::i64,f.value.has_value()});
        for(const auto& v:values)items.push_back({v.name,Type::i64});
        const auto plan=build(schema.data(),schema.size(),items.data(),items.size(),params.data(),params.size());
        if(plan.status!=Status::ok)deny();
        Site s;
        for(std::size_t j=0;j<values.size();++j)s.values[plan.source_to_slot[j]]=values[j].value;
        for(std::size_t j=0;j<fields.size();++j)if(plan.defaults&(std::uint32_t{1}<<j))s.values[j]=fields[j].value.value();
        sites.push_back(s);return sites.size()-1;
    }
    bool collision(std::string_view n)const{
        return std::find(params.begin(),params.end(),n)!=params.end()||
            std::any_of(fields.begin(),fields.end(),[&](const Field& f){return f.name==n;});
    }
    std::size_t expr(Mode mode,unsigned depth=0,int minprec=0){
        if(depth>=32)deny();
        std::size_t left=0;
        if(take("-")){
            if(token().kind==TokenKind::integer)left=node(Op::literal,number(true));
            else left=node(Op::neg,0,{expr(mode,depth+1,3)});
        }else if(token().kind==TokenKind::integer)left=node(Op::literal,number(false));
        else if(take("(")){left=expr(mode,depth+1);need(")");}
        else if(mode==Mode::body){
            const auto n=name();
            const auto p=std::find(params.begin(),params.end(),n);
            if(p!=params.end())left=node(Op::param,static_cast<std::int64_t>(p-params.begin()));
            else{
                const auto m=std::find_if(fields.begin(),fields.end(),[&](const Field& f){return f.name==n;});
                if(m==fields.end())deny();
                left=node(Op::meta,static_cast<std::int64_t>(m-fields.begin()));
            }
        }else if(mode==Mode::entry){
            const auto n=name();std::size_t j;
            if(n==target)j=site(at("::")?binding():std::vector<Value>{});
            else{
                const auto a=std::find_if(aliases.begin(),aliases.end(),[&](const auto& p){return p.first==n;});
                if(a==aliases.end())deny();
                j=a->second;
            }
            if(++calls>32)deny();
            need("(");auto args=list([&]{return expr(Mode::argument,depth+1);},arity_limit);
            if(args.size()!=params.size())deny();
            sites[j].used=true;left=node(Op::call,static_cast<std::int64_t>(j),std::move(args));
        }else deny();
        for(;;){
            Op op;int p;
            if(at("*")){op=Op::mul;p=2;}
            else if(at("+")){op=Op::add;p=1;}
            else if(at("-")){op=Op::sub;p=1;}
            else break;
            if(p<minprec)break;
            ++pos;const auto right=expr(mode,depth+1,p+1);left=node(op,0,{left,right});
        }
        return left;
    }
    static std::string num(std::int64_t n){
        if(n==std::numeric_limits<std::int64_t>::min())return "(-9223372036854775807 - 1)";
        return std::to_string(n);
    }
    std::string emit(std::size_t id,const Site& site)const{
        const auto& n=nodes.at(id);
        switch(n.op){
        case Op::literal:return num(n.value);
        case Op::param:return "p"+std::to_string(n.value);
        case Op::meta:return num(site.values.at(static_cast<std::size_t>(n.value)));
        case Op::neg:return "(-("+emit(n.children.at(0),site)+"))";
        case Op::add:case Op::sub:case Op::mul:
            return "("+emit(n.children.at(0),site)+(n.op==Op::add?" + ":n.op==Op::sub?" - ":" * ")+emit(n.children.at(1),site)+")";
        case Op::call:{
            std::string s=std::string(prefix)+std::to_string(n.value)+"(";
            for(std::size_t i=0;i<n.children.size();++i){if(i)s+=",";s+=emit(n.children[i],site);}
            return s+")";
        }}
        deny();
    }
public:
    explicit Lowerer(std::string_view s,std::size_t limit):tokens(lex(s)),arity_limit(limit){if(limit>cap)deny();}
    std::string lower(bool forge){
        need("@");need("bind");need("(");
        fields=list([&]{need("int");auto n=name();std::optional<std::int64_t> d;
            if(take("?="))d=literal();else if(take("?")){need("=");d=literal();}
            return Field{n,d};});
        if(fields.empty())deny();
        for(std::size_t i=0;i<fields.size();++i)for(std::size_t j=0;j<i;++j)if(fields[i].name==fields[j].name)deny();
        need("fnc");target=name();need("(");
        params=list([&]{need("int");return name();},arity_limit);
        for(std::size_t i=0;i<params.size();++i){
            for(std::size_t j=0;j<i;++j)if(params[i]==params[j])deny();
            for(const auto& f:fields)if(f.name==params[i])deny();
        }
        need("->");need("int");need("{");need("return");
        const auto body=expr(Mode::body);need(";");need("}");
        need("fnc");need("main");need("(");need(")");need("->");need("int");need("{");
        while(take("const")){
            const auto n=name();
            if(n==target||collision(n)||std::any_of(aliases.begin(),aliases.end(),[&](const auto& a){return a.first==n;}))deny();
            need("=");need(target);const auto j=site(binding());need(";");aliases.push_back({n,j});
        }
        need("return");const auto entry=expr(Mode::entry);need(";");need("}");
        if(token().kind!=TokenKind::end||sites.empty()||std::any_of(sites.begin(),sites.end(),[](const Site& s){return !s.used;}))deny();
        std::string out;
        for(std::size_t j=0;j<sites.size();++j){
            out+="fnc "+std::string(prefix)+std::to_string(j)+"(";
            for(std::size_t i=0;i<params.size();++i){if(i)out+=",";out+="int p"+std::to_string(i);}
            out+="): int { return "+emit(body,sites[j])+"; }\n";
        }
        out+=std::string(forge?"pub fnc main(): int { return ":"pub fnc atto_metadata_entry(): int { return ")+emit(entry,Site{})+"; }\n";
        if(out.size()>65536)deny();
        return out;
    }
};
inline std::string lower(std::string_view source,bool forge){return Lowerer(source,forge?8u:16u).lower(forge);}
}
