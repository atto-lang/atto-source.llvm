#include <cassert>
#include <cstdlib>
#include <string>
#include <type_traits>
#include <unistd.h>
extern "C" {
#include "sqlite_scheduled_snapshot.h"
}
class Driver final {
 atto_sqlite_snapshot_driver* p_=nullptr;
public:
 Driver()=default;
 Driver(const Driver&)=delete;
 Driver& operator=(const Driver&)=delete;
 ~Driver(){atto_snapshot_driver_close(p_);}
 atto_sqlite_status open(const char* path){
  if(p_)return ATTO_SQLITE_INVALID;
  const atto_sqlite_snapshot_policy p={10,2,3,8,128,128*4096};
  return atto_snapshot_driver_open_exclusive(path,p,0,&p_);
 }
 atto_sqlite_status put(const char* id){
  const uint8_t digest[32]={};
  return atto_snapshot_driver_put(p_,1,id,digest,id,0,"x",1).status;
 }
 atto_sqlite_status drain(){return atto_snapshot_driver_begin_shutdown(p_,1);}
 atto_snapshot_tick flush(){return atto_snapshot_driver_tick(p_,1,0,128);}
 atto_sqlite_status finish(){return atto_snapshot_driver_finish_shutdown(&p_);}
 bool live() const noexcept{return p_!=nullptr;}
};
static_assert(!std::is_copy_constructible_v<Driver>);
int main(){
 char dir[]="/tmp/atto-cpp-owner-XXXXXX";assert(mkdtemp(dir));
 std::string path=std::string(dir)+"/db",alias=std::string(dir)+"/./db";
 {
  Driver a,b;assert(a.open(path.c_str())==ATTO_SQLITE_OK);
  assert(b.open(alias.c_str())==ATTO_SQLITE_BACKPRESSURE&&!b.live());
  assert(a.put("a")==ATTO_SQLITE_OK);
  assert(a.drain()==ATTO_SQLITE_BACKPRESSURE);
  assert(a.finish()==ATTO_SQLITE_BACKPRESSURE&&a.live());
  assert(b.open(path.c_str())==ATTO_SQLITE_BACKPRESSURE&&!b.live());
  assert(a.flush()==SNAP_PUBLISHED);
  assert(a.finish()==ATTO_SQLITE_OK&&!a.live());
  assert(b.open(alias.c_str())==ATTO_SQLITE_OK);
  assert(b.put("a")==ATTO_SQLITE_REPLAYED);
  assert(b.drain()==ATTO_SQLITE_OK);
  assert(b.finish()==ATTO_SQLITE_OK);
 }
 assert(unlink(path.c_str())==0);assert(rmdir(dir)==0);
}
