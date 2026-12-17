// Host-only portable SQL metadata decoder witness. No SQL execution or parsing.
#include <cstddef>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

static void reject_if(bool bad) { if (bad) throw std::invalid_argument("descriptor"); }
static void utf8(std::string_view s) {
    for (std::size_t i=0;i<s.size();) {
        unsigned a=static_cast<unsigned char>(s[i++]);
        reject_if(a==0);
        if (a<128) continue;
        unsigned count=0,cp=0,min=0;
        if (a>=0xc2 && a<=0xdf) {count=1;cp=a&31;min=0x80;}
        else if (a>=0xe0 && a<=0xef) {count=2;cp=a&15;min=0x800;}
        else if (a>=0xf0 && a<=0xf4) {count=3;cp=a&7;min=0x10000;}
        else throw std::invalid_argument("UTF-8 lead");
        reject_if(count>s.size()-i);
        while(count--){unsigned b=static_cast<unsigned char>(s[i++]);reject_if((b&0xc0)!=0x80);cp=(cp<<6)|(b&63);}
        reject_if(cp<min || cp>0x10ffff || (cp>=0xd800 && cp<=0xdfff));
    }
}
static std::size_t decimal(std::string_view s) {
    reject_if(s.empty()||s.size()>6||(s.size()>1&&s.front()=='0'));
    std::size_t n=0;
    for(char c:s){reject_if(c<'0'||c>'9');n=n*10+static_cast<unsigned>(c-'0');}
    return n;
}
struct Reader {
    std::string_view data;
    std::size_t pos=0;
    std::string_view field(){
        auto end=pos;while(end<data.size()&&end-pos<7&&data[end]!=':')++end;
        reject_if(end==data.size()||data[end]!=':'||end-pos>6);
        auto n=decimal(data.substr(pos,end-pos));pos=end+1;
        reject_if(n>262144||n>data.size()-pos);
        auto s=data.substr(pos,n);pos+=n;utf8(s);return s;
    }
    std::string_view flag(){auto s=field();reject_if(s!="0"&&s!="1");return s;}
    void items(std::vector<std::string_view>& out){
        auto n=field();auto count=decimal(n);reject_if(count>(data.size()-pos)/8);out.push_back(n);
        for(std::size_t i=0;i<count;++i){auto name=field(),kind=field(),nullable=flag();
            reject_if(name.empty()||(kind!="INT"&&kind!="TEXT"&&kind!="BOOL"&&kind!="FLOAT"));
            out.push_back(name);out.push_back(kind);out.push_back(nullable);
        }
    }
};
static std::string decode(std::string_view bytes){
    reject_if(bytes.size()>1048576);Reader r{bytes};
    auto domain=r.field();reject_if(domain!="atto.sql.checked-metadata.v1");
    auto sql=r.field();reject_if(sql.empty());
    std::vector<std::string_view> fields{domain,sql,r.flag()};r.items(fields);r.items(fields);
    reject_if(r.pos!=bytes.size());std::string result;
    for(auto s:fields){result+=std::to_string(s.size())+":";result+=s;}
    return result;
}
static unsigned digit(char c){if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;throw std::invalid_argument("hex");}
static std::string unhex(std::string_view s){reject_if(s.size()%2!=0||s.size()>2097152);std::string out;for(std::size_t i=0;i<s.size();i+=2)out.push_back(static_cast<char>((digit(s[i])<<4)|digit(s[i+1])));return out;}
static std::string hex(std::string_view s){std::string out;for(unsigned char c:s){out+="0123456789abcdef"[c>>4];out+="0123456789abcdef"[c&15];}return out;}
int main(){
    std::string line;
    while(std::getline(std::cin,line)){
        try{auto data=unhex(line);auto decoded=decode(data);std::cout<<"ok "<<hex(decoded)<<'\n';}
        catch(const std::invalid_argument&){std::cout<<"reject\n";}
    }
    return std::cin.bad()?1:0;
}
