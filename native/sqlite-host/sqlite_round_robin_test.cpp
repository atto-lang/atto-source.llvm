#include <cassert>
#include <cstdlib>
#include <string>
#include <type_traits>
#include <unistd.h>
extern "C" {
#include "sqlite_scheduled_snapshot.h"
}
constexpr uint64_t unit=128ULL*4096;
class Supervisor {
 atto_snapshot_budget* pool_=nullptr;
 atto_snapshot_scheduler* scheduler_=nullptr;
public:
 Supervisor(){assert(atto_snapshot_budget_create_headroom(3*unit,unit,&pool_)==ATTO_SQLITE_OK);assert(atto_snapshot_scheduler_create(2,1,0,&scheduler_)==ATTO_SQLITE_OK);}
 Supervisor(const Supervisor&)=delete;
 Supervisor& operator=(const Supervisor&)=delete;
 ~Supervisor(){atto_snapshot_scheduler_destroy(scheduler_);assert(atto_snapshot_budget_destroy(&pool_)==ATTO_SQLITE_OK);}
 uint64_t attach(const char*path){
  atto_sqlite_snapshot_driver*d=nullptr;const atto_sqlite_snapshot_policy p={10,1,3,8,128,unit};
  assert(atto_snapshot_driver_open_dynamic(path,p,0,pool_,unit,&d)==ATTO_SQLITE_OK);
  uint64_t id=0;const auto rc=atto_snapshot_scheduler_attach(scheduler_,&d,&id);
  if(rc!=ATTO_SQLITE_OK)atto_snapshot_driver_close(d);
  assert(rc==ATTO_SQLITE_OK&&!d&&id);return id;
 }
 atto_sqlite_status put(uint64_t id,const char*op){const uint8_t dg[32]={};return atto_snapshot_scheduler_put(scheduler_,id,1,op,dg,op,0,"x",1).status;}
 atto_snapshot_turn turn(){atto_snapshot_turn r{};assert(atto_snapshot_scheduler_turn(scheduler_,1,&r)==ATTO_SQLITE_OK);return r;}
 atto_sqlite_status drain(uint64_t id){return atto_snapshot_scheduler_drain(scheduler_,id,1);}
 atto_sqlite_status finish(uint64_t id){return atto_snapshot_scheduler_finish(scheduler_,id);}
 uint64_t used(){uint64_t u=0;assert(atto_snapshot_budget_usage(pool_,&u)==ATTO_SQLITE_OK);return u;}
};
static_assert(!std::is_copy_constructible_v<Supervisor>);
int main(){
 char a[]="/tmp/atto-fair-cpp-a-XXXXXX",b[]="/tmp/atto-fair-cpp-b-XXXXXX";assert(mkdtemp(a)&&mkdtemp(b));
 std::string pa=std::string(a)+"/db",pb=std::string(b)+"/db";
 {Supervisor s;uint64_t x=s.attach(pa.c_str()),y=s.attach(pb.c_str());assert(s.used()==2*unit);
  assert(s.put(x,"a")==ATTO_SQLITE_OK&&s.put(y,"b")==ATTO_SQLITE_OK);
  auto r=s.turn();assert(r.id==x&&r.tick==SNAP_COPYING);
  r=s.turn();assert(r.id==y&&r.tick==SNAP_COPYING);
  assert(s.put(x,"later")==ATTO_SQLITE_OK&&s.put(y,"blocked")==ATTO_SQLITE_BACKPRESSURE);
  assert(s.drain(x)==ATTO_SQLITE_BACKPRESSURE&&s.drain(y)==ATTO_SQLITE_BACKPRESSURE);
  bool doneX=false,doneY=false;
  for(int i=0;i<512&&!(doneX&&doneY);i++){
   r=s.turn();assert(r.tick==SNAP_COPYING||r.tick==SNAP_PUBLISHED);
   if(!doneX){auto z=s.finish(x);assert(z==ATTO_SQLITE_OK||z==ATTO_SQLITE_BACKPRESSURE);doneX=z==ATTO_SQLITE_OK;}
   if(!doneY){auto z=s.finish(y);assert(z==ATTO_SQLITE_OK||z==ATTO_SQLITE_BACKPRESSURE);doneY=z==ATTO_SQLITE_OK;}
  }
  assert(doneX&&doneY&&s.used()==0);
  uint64_t fresh=s.attach(pa.c_str());assert(fresh>y&&s.put(x,"stale")==ATTO_SQLITE_INVALID);
  assert(s.put(fresh,"later")==ATTO_SQLITE_REPLAYED);
  assert(s.drain(fresh)==ATTO_SQLITE_OK&&s.finish(fresh)==ATTO_SQLITE_OK);
 }
 assert(unlink(pa.c_str())==0&&unlink(pb.c_str())==0);assert(rmdir(a)==0&&rmdir(b)==0);
}
