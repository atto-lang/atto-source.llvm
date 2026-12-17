#include <cassert>
#include <cstdlib>
#include <string>
#include <type_traits>
#include <unistd.h>
extern "C" {
#include "sqlite_scheduled_snapshot.h"
}
constexpr uint64_t unit=128ULL*4096;
class Pool{
 atto_snapshot_budget* p_=nullptr;
public:
 Pool(){assert(atto_snapshot_budget_create(2*unit,&p_)==ATTO_SQLITE_OK);}
 Pool(const Pool&)=delete;
 Pool& operator=(const Pool&)=delete;
 ~Pool(){assert(atto_snapshot_budget_destroy(&p_)==ATTO_SQLITE_OK);}
 atto_snapshot_budget* raw(){return p_;}
 uint64_t usage(){uint64_t u=0;assert(atto_snapshot_budget_usage(p_,&u)==ATTO_SQLITE_OK);return u;}
};
class Driver{
 atto_sqlite_snapshot_driver* p_=nullptr;
public:
 Driver()=default;
 Driver(const Driver&)=delete;
 Driver& operator=(const Driver&)=delete;
 ~Driver(){atto_snapshot_driver_close(p_);}
 atto_sqlite_status open(Pool&pool,const char*path){
  if(p_)return ATTO_SQLITE_INVALID;
  const atto_sqlite_snapshot_policy policy={10,2,3,8,128,unit};
  return atto_snapshot_driver_open_budgeted(path,policy,0,pool.raw(),unit,&p_);
 }
 atto_sqlite_status put(){const uint8_t d[32]={};return atto_snapshot_driver_put(p_,1,"a",d,"a",0,"x",1).status;}
 atto_snapshot_tick tick(uint64_t t,uint64_t bytes){return atto_snapshot_driver_tick_isolated(p_,t,1,1,bytes);}
 atto_snapshot_tick cancel(){return atto_snapshot_driver_cancel_copy(p_,1);}
};
static_assert(!std::is_copy_constructible_v<Pool> && !std::is_copy_constructible_v<Driver>);
int main(){
 char a[]="/tmp/atto-budget-cpp-a-XXXXXX",b[]="/tmp/atto-budget-cpp-b-XXXXXX";assert(mkdtemp(a)&&mkdtemp(b));
 std::string pa=std::string(a)+"/db",pb=std::string(b)+"/db";
 Pool pool;
 {Driver x,y;assert(x.open(pool,pa.c_str())==ATTO_SQLITE_OK);assert(pool.usage()==2*unit);
  assert(y.open(pool,pb.c_str())==ATTO_SQLITE_BACKPRESSURE);
  assert(x.put()==ATTO_SQLITE_OK);assert(x.tick(1,unit+1)==SNAP_INVALID);
  assert(x.tick(1,unit)==SNAP_COPYING);assert(x.cancel()==SNAP_RETRY);assert(pool.usage()==2*unit);}
 assert(pool.usage()==0);
 {Driver y;assert(y.open(pool,pb.c_str())==ATTO_SQLITE_OK);}
 assert(pool.usage()==0);
 assert(unlink(pa.c_str())==0&&unlink(pb.c_str())==0);assert(rmdir(a)==0&&rmdir(b)==0);
}
