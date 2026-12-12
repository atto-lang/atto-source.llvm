#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>
#include <type_traits>
#include <unistd.h>
extern "C" {
#include "sqlite_local_store.h"
}
namespace {
class Store {
 atto_sqlite_store* p_=nullptr;
public:
 Store()=default;
 Store(const Store&)=delete;
 Store& operator=(const Store&)=delete;
 ~Store(){atto_sqlite_close(p_);}
 atto_sqlite_status open(const char* path){if(p_)return ATTO_SQLITE_INVALID;return atto_sqlite_open(path,&p_);}
 atto_sqlite_status restore(Store& source,int pages,uint64_t bytes){if(p_)return ATTO_SQLITE_INVALID;return atto_sqlite_restore_memory_limited(source.p_,pages,bytes,&p_);}
 atto_sqlite_result put(const char* id,const char* key,const void* data,size_t bytes){uint8_t d[32]={};return atto_sqlite_put(p_,id,d,key,0,data,bytes);}
 bool present() const noexcept{return p_!=nullptr;}
};
static_assert(!std::is_copy_constructible_v<Store>);
}
int main(){
 char dir[]="/tmp/atto-cpp-restore-XXXXXX";assert(mkdtemp(dir));
 std::string path=std::string(dir)+"/db";
 {
  Store disk;assert(disk.open(path.c_str())==ATTO_SQLITE_OK);
  assert(disk.put("op","k","a",1).status==ATTO_SQLITE_OK);
  Store memory;assert(memory.restore(disk,1,1)==ATTO_SQLITE_BACKPRESSURE&&!memory.present());
  assert(memory.restore(disk,64,64*4096)==ATTO_SQLITE_OK&&memory.present());
  assert(memory.put("op","k","a",1).status==ATTO_SQLITE_REPLAYED);
  std::string big(1048576,'x');
  assert(memory.put("large","overflow",big.data(),big.size()).status==ATTO_SQLITE_BACKPRESSURE);
  assert(memory.put("small","after","b",1).status==ATTO_SQLITE_OK);
  assert(memory.restore(disk,64,64*4096)==ATTO_SQLITE_INVALID);
 }
 assert(unlink(path.c_str())==0);assert(rmdir(dir)==0);
}
