#include <sqlite3.h>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
using U=std::uint64_t;
using B=std::array<unsigned char,8>;
using DB=std::unique_ptr<sqlite3,decltype(&sqlite3_close)>;
using Stmt=std::unique_ptr<sqlite3_stmt,decltype(&sqlite3_finalize)>;
static void ok(int n){if(n!=SQLITE_OK)throw std::runtime_error("sqlite");}
static void exec(sqlite3* d,const char* q){ok(sqlite3_exec(d,q,nullptr,nullptr,nullptr));}
static Stmt prep(sqlite3* d,const char* q){sqlite3_stmt* s=nullptr;ok(sqlite3_prepare_v2(d,q,-1,&s,nullptr));return Stmt(s,sqlite3_finalize);}
static B enc(U n){B b{};for(unsigned i=0;i<8;++i)b[i]=static_cast<unsigned char>(n>>(56-8*i));return b;}
static U dec(sqlite3_stmt* s,int i){if(sqlite3_column_bytes(s,i)!=8||sqlite3_column_type(s,i)!=SQLITE_BLOB)throw std::runtime_error("u64");auto p=static_cast<const unsigned char*>(sqlite3_column_blob(s,i));U n=0;for(unsigned j=0;j<8;++j)n=(n<<8)|p[j];return n;}
static void bind(sqlite3_stmt* s,int i,U n){auto b=enc(n);ok(sqlite3_bind_blob(s,i,b.data(),8,SQLITE_TRANSIENT));}
static void done(sqlite3_stmt* s){if(sqlite3_step(s)!=SQLITE_DONE)throw std::runtime_error("step");}
static std::array<U,2> state(sqlite3* d){auto s=prep(d,"SELECT high,retired FROM stream WHERE singleton=1");if(sqlite3_step(s.get())!=SQLITE_ROW)throw std::runtime_error("state");return {dec(s.get(),0),dec(s.get(),1)};}
// Trusted acknowledged prefix, one durable stream. Caller authenticates acknowledgement.
static bool reclaim(sqlite3* d,U target){exec(d,"BEGIN IMMEDIATE");try{const auto [high,retired]=state(d);if(target<=retired||target>high){exec(d,"COMMIT");return false;}auto s=prep(d,"SELECT seq,acked FROM receipts WHERE seq>? AND seq<=? ORDER BY seq");bind(s.get(),1,retired);bind(s.get(),2,target);U last=retired;int rc;while((rc=sqlite3_step(s.get()))==SQLITE_ROW){if(last==UINT64_MAX||dec(s.get(),0)!=last+1||sqlite3_column_int(s.get(),1)!=1){s.reset();exec(d,"COMMIT");return false;}++last;}if(rc!=SQLITE_DONE)throw std::runtime_error("read");s.reset();if(last!=target){exec(d,"COMMIT");return false;}s=prep(d,"DELETE FROM receipts WHERE seq>? AND seq<=?");bind(s.get(),1,retired);bind(s.get(),2,target);done(s.get());s.reset();s=prep(d,"UPDATE stream SET retired=? WHERE singleton=1");bind(s.get(),1,target);done(s.get());s.reset();exec(d,"COMMIT");return true;}catch(...){sqlite3_exec(d,"ROLLBACK",nullptr,nullptr,nullptr);throw;}}
static DB open(const char* p,int flags){sqlite3* d=nullptr;const auto rc=sqlite3_open_v2(p,&d,flags,nullptr);DB b(d,sqlite3_close);ok(rc);exec(d,"PRAGMA synchronous=FULL; PRAGMA busy_timeout=0");return b;}
static void init(sqlite3* d,U h,U r){exec(d,"CREATE TABLE stream(singleton INTEGER PRIMARY KEY,high BLOB,retired BLOB,revision BLOB,effects INTEGER) STRICT; CREATE TABLE receipts(seq BLOB PRIMARY KEY,payload BLOB,acked INTEGER) STRICT;");auto s=prep(d,"INSERT INTO stream VALUES(1,?,?,zeroblob(8),0)");bind(s.get(),1,h);bind(s.get(),2,r);done(s.get());}
static void insert(sqlite3* d,U n,bool acked){auto s=prep(d,"INSERT INTO receipts VALUES(?,X'01',?)");bind(s.get(),1,n);ok(sqlite3_bind_int(s.get(),2,acked));done(s.get());}
static int count(sqlite3* d){auto s=prep(d,"SELECT count(*) FROM receipts");if(sqlite3_step(s.get())!=SQLITE_ROW)throw std::runtime_error("count");return sqlite3_column_int(s.get(),0);}
int main(int argc,char** argv){if(argc==3){auto d=open(argv[1],SQLITE_OPEN_READWRITE);return reclaim(d.get(),std::stoull(argv[2]))?0:3;}if(argc!=1)return 2;unsigned checks=0,cases=0;auto require=[&](bool b){++checks;if(!b)std::abort();};for(unsigned mask=0;mask<16;++mask)for(unsigned target=1;target<=4;++target){auto db=open(":memory:",SQLITE_OPEN_READWRITE|SQLITE_OPEN_CREATE);auto d=db.get();init(d,4,0);for(unsigned i=1;i<=4;++i)insert(d,i,mask&(1u<<(i-1)));const bool yes=(mask&((1u<<target)-1))==((1u<<target)-1);require(reclaim(d,target)==yes);require(state(d)==std::array<U,2>{4,yes?target:0});require(count(d)==static_cast<int>(yes?4-target:4));require(!reclaim(d,0));++cases;}auto db=open(":memory:",SQLITE_OPEN_READWRITE|SQLITE_OPEN_CREATE);init(db.get(),UINT64_MAX,UINT64_MAX-1);insert(db.get(),UINT64_MAX,true);require(reclaim(db.get(),UINT64_MAX));require(state(db.get())==std::array<U,2>{UINT64_MAX,UINT64_MAX});require(count(db.get())==0);require(!reclaim(db.get(),UINT64_MAX));std::cout<<"NATIVE_RECLAIM_PASS checks="<<checks<<" cases="<<cases<<'\n';}
