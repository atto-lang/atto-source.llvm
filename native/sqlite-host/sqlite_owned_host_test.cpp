#include "sqlite_owned_host.hpp"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <unistd.h>
using namespace atto::sqlite;
static_assert(!std::is_copy_constructible_v<Event> && std::is_nothrow_move_constructible_v<Event>);
static_assert(!std::is_copy_constructible_v<Host> && !std::is_move_constructible_v<Host>);
int main() {
 char path[]="/tmp/atto-cpp-gate-XXXXXX"; int fd=mkstemp(path);assert(fd>=0);close(fd);
 Host old({1,2,3,4}), next({1,2,4,5});
 assert(old.open(10,path)==GATE_OK);
 const uint8_t digest[32]={1};atto_sqlite_result r{};atto_sqlite_status ack{};
 assert(old.put("op",digest,"k",0,"abc",3,2,8,r)==GATE_OK&&r.status==ATTO_SQLITE_OK);
 Event e;atto_sqlite_ticket a{},b{};
 assert(old.begin(3,a,e)==GATE_OK);
 Event moved(std::move(e));assert(e.identity().payload==nullptr&&moved.identity().payload_length==3);
 assert(next.open(11,path)==GATE_OK);
 assert(old.finish(a,&moved,7,ack)==GATE_STALE&&ack==ATTO_SQLITE_FENCED);
 assert(old.close()==GATE_OK);
 assert(next.begin(3,b,e)==GATE_OK&&std::memcmp(e.identity().payload,"abc",3)==0);
 auto saved=b;assert(next.begin(3,b,e)==GATE_BUSY);
 assert(b.gate_id==saved.gate_id&&b.serial==saved.serial&&e.identity().payload_length==3);
 assert(next.cancel(b)==GATE_OK);
 assert(next.close()==GATE_BUSY);
 assert(next.finish(b,&e,7,ack)==GATE_CANCELLED);
 assert(next.close()==GATE_OK);
 Host last({1,2,5,6});assert(last.open(12,path)==GATE_OK);
 assert(last.begin(3,b,e)==GATE_OK);
 assert(last.finish(b,&e,7,ack)==GATE_OK&&ack==ATTO_SQLITE_OK);
 assert(last.begin(3,b,e)==GATE_IDLE);
 assert(last.close()==GATE_OK);unlink(path);
 std::puts("PASS C++ move-only SQLite host binding: takeover, cancellation, drain, durable ACK");
}
