// Standalone single-owner host reference; not the LLVM runtime or guest ABI.
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <algorithm>
#include <limits>
#include <optional>
using U=std::uint32_t;
using V=std::uint64_t;
static void check(bool b){if(!b) std::abort();}
struct Receipt { V arena=0; int id=-1; U gen=0; };
class Arena {
    struct Slot { U off=0,n=0,req=0,gen=0; int p=-1,q=-1,fp=-1,fq=-1; bool indexed=false; };
    std::array<Slot,64> a{};
    std::array<int,64> vacant{};
    std::array<int,17> heads{};
    std::array<unsigned char,8+64*184> bytes{};
    U limit,tail=8,live=0,requested=0,gen=0,mask=0;
    int cap,empty,first=-1,last=-1;
    V identity;
    static int cls(U n){check(n>=56&&n<=184&&n%8==0);return int((n-56)/8);}
    void insert(int i){auto &e=a[i];check(e.n&&!e.req&&!e.indexed);int k=cls(e.n);e.fp=-1;e.fq=heads[k];if(e.fq>=0)a[e.fq].fp=i;heads[k]=i;e.indexed=true;mask|=U(1)<<k;}
    void remove(int i){auto &e=a[i];check(e.indexed);int k=cls(e.n);if(e.fp>=0)a[e.fp].fq=e.fq;else heads[k]=e.fq;if(e.fq>=0)a[e.fq].fp=e.fp;e.fp=e.fq=-1;e.indexed=false;if(heads[k]<0)mask&=~(U(1)<<k);}
    int link(int p,U off,U n){check(empty>0);int i=vacant[--empty];auto &e=a[i];check(!e.n);e=Slot{};e.off=off;e.n=n;e.p=p;e.q=p<0?first:a[p].q;if(e.q>=0)a[e.q].p=i;else last=i;if(p>=0)a[p].q=i;else first=i;return i;}
    void unlink(int i){auto e=a[i];check(e.n&&!e.indexed&&!e.req&&empty<cap);if(e.p>=0)a[e.p].q=e.q;else first=e.q;if(e.q>=0)a[e.q].p=e.p;else last=e.p;a[i]=Slot{};vacant[empty++]=i;}
    void merge(int l,int r){check(a[l].q==r&&!a[l].req&&!a[r].req&&!a[l].indexed&&!a[r].indexed);a[l].n+=a[r].n;check(a[l].n<=184);unlink(r);}
    int resolve(Receipt r)const {if(r.arena!=identity||r.id<0||r.id>=cap||!r.gen)return -1;auto e=a[r.id];return e.req&&e.gen==r.gen?r.id:-1;}
public:
    Arena(U lim,int c,V id):limit(lim),cap(c),empty(c),identity(id){check(lim>=8&&lim<=bytes.size()&&lim%8==0&&c>=0&&c<=64&&id);heads.fill(-1);for(int i=0;i<c;i++)vacant[i]=c-i-1;}
    Arena(const Arena&)=delete;
    Arena& operator=(const Arena&)=delete;
    Arena(Arena&&)=delete;
    Arena& operator=(Arena&&)=delete;
#ifdef ATTO_STABLE_ARENA_TEST
    void seed_generation_for_test(U value){check(gen==0&&tail==8&&live==0&&requested==0);gen=value;}
#endif
    Receipt alloc(U c){if(c>16||gen==std::numeric_limits<U>::max())return {};U n=56+8*c;U eligible=mask&(~U(0)<<c);int i;
        if(eligible){i=heads[std::countr_zero(eligible)];remove(i);}else{if(!empty||n>limit-tail)return {};i=link(last,tail,n);tail+=n;}
        auto &e=a[i];U rem=e.n-n;if(rem>=56&&empty){e.n=n;int r=link(i,e.off+n,rem);int q=a[r].q;if(q>=0&&!a[q].req&&a[q].n+rem<=184){remove(q);merge(r,q);}insert(r);}
        e.req=n;e.gen=++gen;live+=e.n;requested+=n;return {identity,i,gen};}
    bool close(Receipt r){int i=resolve(r);if(i<0)return false;auto &e=a[i];std::fill_n(bytes.begin()+e.off,e.n,0);live-=e.n;requested-=e.req;e.req=e.gen=0;int p=e.p;if(p>=0&&!a[p].req&&a[p].n+e.n<=184){remove(p);merge(p,i);i=p;}int q=a[i].q;if(q>=0&&!a[q].req&&a[i].n+a[q].n<=184){remove(q);merge(i,q);}insert(i);return true;}
    bool write(Receipt r,U s,V v){int i=resolve(r);if(i<0||s>=(a[i].req-56)/8)return false;U off=a[i].off+56+8*s;for(U j=0;j<8;j++)bytes[off+j]=static_cast<unsigned char>(v>>(8*j));return true;}
    bool read(Receipt r,U s,V &v)const{int i=resolve(r);if(i<0||s>=(a[i].req-56)/8)return false;U off=a[i].off+56+8*s;v=0;for(U j=0;j<8;j++)v|=V(bytes[off+j])<<(8*j);return true;}
    U trim(){if(last<0||a[last].req)return 0;int i=last;U n=a[i].n;tail=a[i].off;remove(i);unlink(i);return n;}
    std::array<U,4> usage()const{return {requested,live,tail-8-live,tail-8};}
    void audit()const{std::array<int,64> physical{},indexed{},vac{};U off=8,l=0,r=0,m=0;int p=-1;
        for(int i=first;i>=0;i=a[i].q){check(i<cap&&!physical[i]++);auto e=a[i];check(e.p==p&&e.off==off&&e.n>=56&&e.n<=184&&e.n%8==0&&e.n<=tail-off);if(e.req){check(e.req>=56&&e.req<=e.n&&e.req%8==0&&e.gen&&e.gen<=gen&&!e.indexed);for(int j=0;j<cap;j++)if(j!=i&&a[j].req)check(a[j].gen!=e.gen);l+=e.n;r+=e.req;}else{check(e.indexed&&!e.gen);if(p>=0&&!a[p].req)check(a[p].n+e.n>184);for(U j=off;j<off+e.n;j++)check(bytes[j]==0);}off+=e.n;p=i;}
        check(p==last&&off==tail&&tail<=limit&&l==live&&r==requested);
        for(int k=0;k<17;k++){p=-1;if(heads[k]>=0)m|=U(1)<<k;for(int i=heads[k];i>=0;i=a[i].fq){check(i<cap&&!indexed[i]++);auto e=a[i];check(e.indexed&&!e.req&&cls(e.n)==k&&e.fp==p);p=i;}}
        check(m==mask&&empty>=0&&empty<=cap);for(int j=0;j<empty;j++){int i=vacant[j];check(i>=0&&i<cap&&!vac[i]++);}for(int i=0;i<cap;i++){auto e=a[i];check(physical[i]+vac[i]==1&&physical[i]==int(e.n!=0)&&indexed[i]==int(e.indexed));}}
};
#ifndef ATTO_STABLE_ARENA_TEST
int main(int argc,char**argv){check(argc==2);std::ifstream in(argv[1]);check(bool(in));std::optional<Arena> holder;holder.emplace(8,0,1);Arena foreign(64,1,2);Receipt f=foreign.alloc(0);check(f.gen!=0);std::vector<Receipt> receipts;std::string line;U count=0,profiles=0;
    while(std::getline(in,line)){Arena& arena=*holder;if(line.empty()||line[0]=='#')continue;std::istringstream s(line);std::string op,expected,actual;s>>op;if(op=="arena"){check(arena.usage()==std::array<U,4>{});U lim;int cap;s>>lim>>cap;check(bool(s));holder.emplace(lim,cap,3+profiles++);receipts.clear();continue;}U id=0,c=0;V v=0;auto get=[&](U j){return j<receipts.size()?receipts[j]:Receipt{};};
        if(op=="alloc"){s>>id>>c;check(id==receipts.size());auto r=arena.alloc(c);receipts.push_back(r);actual=r.gen?"1":"0";}
        else if(op=="close"){s>>id;actual=arena.close(get(id))?"1":"0";}
        else if(op=="write"){s>>id>>c>>v;actual=arena.write(get(id),c,v)?"1":"0";}
        else if(op=="read"){s>>id>>c;actual=arena.read(get(id),c,v)?std::to_string(v):"-";}
        else if(op=="trim")actual=std::to_string(arena.trim());else if(op=="foreign")actual=arena.close(f)?"1":"0";else check(false);
        std::array<U,4> usage{};s>>expected>>usage[0]>>usage[1]>>usage[2]>>usage[3];check(bool(s));if(actual!=expected||arena.usage()!=usage){std::cerr<<"mismatch operation "<<count<<": "<<line<<" actual="<<actual<<'\n';return 1;}arena.audit();count++;
    }check(count==10421&&profiles==5&&holder->usage()==std::array<U,4>{});check(foreign.close(f)&&foreign.trim()==56);foreign.audit();std::cout<<"STABLE_ARENA_REPLAY_PASS profiles="<<profiles<<" operations="<<count<<'\n';}
#endif
