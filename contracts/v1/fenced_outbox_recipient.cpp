#include <algorithm>
#include <string_view>
#include <sqlite3.h>
#include <openssl/sha.h>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <span>
#include <vector>
using Bytes=std::vector<unsigned char>;
static void ok(int n){if(n!=SQLITE_OK)throw std::runtime_error("sqlite error");}
static void exec(sqlite3* db,const char* q){ok(sqlite3_exec(db,q,nullptr,nullptr,nullptr));}
using Stmt=std::unique_ptr<sqlite3_stmt,decltype(&sqlite3_finalize)>;
static Stmt prepare(sqlite3* db,const char* sql){sqlite3_stmt* s=nullptr;ok(sqlite3_prepare_v2(db,sql,-1,&s,nullptr));return Stmt(s,sqlite3_finalize);}
static void bind(sqlite3_stmt* s,int i,std::span<const unsigned char> b){ok(sqlite3_bind_blob(s,i,b.data(),static_cast<int>(b.size()),SQLITE_TRANSIENT));}
static void done(sqlite3_stmt* s){if(sqlite3_step(s)!=SQLITE_DONE)throw std::runtime_error("step");}
static Bytes digest(const Bytes& payload){Bytes d(32);if(!SHA256(payload.data(),payload.size(),d.data()))throw std::runtime_error("digest");return d;}
static bool equal(sqlite3_stmt* s,int i,const Bytes& b){const auto n=sqlite3_column_bytes(s,i);const auto p=static_cast<const unsigned char*>(sqlite3_column_blob(s,i));return n==static_cast<int>(b.size())&&p&&std::equal(b.begin(),b.end(),p);}
// Trusted relay only. Receipt and modeled effect commit together; repeat deliveries are idempotent.
static bool receive(sqlite3* db,const Bytes& id,const Bytes& payload,const Bytes& d){
 if(id.size()!=32||d.size()!=32||payload.empty()||payload.size()>4096||digest(payload)!=d)return false;
 exec(db,"BEGIN IMMEDIATE");try{
  auto s=prepare(db,"SELECT digest,payload FROM received WHERE id=?");bind(s.get(),1,id);const auto rc=sqlite3_step(s.get());
  if(rc==SQLITE_ROW){const bool match=equal(s.get(),0,d)&&equal(s.get(),1,payload);s.reset();exec(db,"COMMIT");return match;}
  if(rc!=SQLITE_DONE)throw std::runtime_error("read");
  s.reset();s=prepare(db,"INSERT INTO received VALUES(?,?,?)");bind(s.get(),1,id);bind(s.get(),2,d);bind(s.get(),3,payload);done(s.get());s.reset();
  s=prepare(db,"INSERT INTO applied VALUES(?,?)");bind(s.get(),1,id);bind(s.get(),2,payload);done(s.get());s.reset();exec(db,"COMMIT");return true;
 }catch(...){sqlite3_exec(db,"ROLLBACK",nullptr,nullptr,nullptr);throw;}
}
static Bytes hex(const char* str){std::string_view s(str);if(s.size()%2||s.size()>8192)throw std::runtime_error("hex length");Bytes b(s.size()/2);auto n=[](char x)->unsigned{if(x>='0'&&x<='9')return x-'0';if(x>='a'&&x<='f')return x-'a'+10;throw std::runtime_error("hex digit");};for(std::size_t i=0;i<b.size();++i)b[i]=static_cast<unsigned char>(16*n(s[2*i])+n(s[2*i+1]));return b;}
int main(int argc,char** argv){
 if(argc!=1&&argc!=5)return 2;
 sqlite3* raw=nullptr;const auto rc=sqlite3_open_v2(argc==1?":memory:":argv[1],&raw,SQLITE_OPEN_READWRITE|(argc==1?SQLITE_OPEN_CREATE:0),nullptr);std::unique_ptr<sqlite3,decltype(&sqlite3_close)> db(raw,sqlite3_close);ok(rc);
 exec(db.get(),"PRAGMA synchronous=FULL; PRAGMA busy_timeout=0");
 if(argc==5)return receive(db.get(),hex(argv[2]),hex(argv[3]),hex(argv[4]))?0:3;
 exec(db.get(),"CREATE TABLE received(id BLOB PRIMARY KEY,digest BLOB NOT NULL,payload BLOB NOT NULL) STRICT; CREATE TABLE applied(id BLOB PRIMARY KEY,payload BLOB NOT NULL) STRICT;");
 const Bytes id(32,1),other(32,2),body{'e','f','f','e','c','t'},changed{'x'};const auto d=digest(body);unsigned checks=0;auto require=[&](bool b){++checks;if(!b)std::abort();};
 require(receive(db.get(),id,body,d));require(receive(db.get(),id,body,d));require(!receive(db.get(),id,changed,d));require(!receive(db.get(),id,changed,digest(changed)));require(!receive(db.get(),other,body,Bytes(32,0)));require(!receive(db.get(),other,{},digest({})));require(!receive(db.get(),other,Bytes(4097,1),Bytes(32,0)));require(receive(db.get(),other,body,d));
 auto s=prepare(db.get(),"SELECT count(*) FROM applied");require(sqlite3_step(s.get())==SQLITE_ROW);require(sqlite3_column_int(s.get(),0)==2);
 std::cout<<"NATIVE_OUTBOX_RECIPIENT_PASS checks="<<checks<<'\n';
}
