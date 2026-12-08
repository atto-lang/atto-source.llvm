#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
extern "C" std::uint64_t atto_owner_load_i64_v1(const std::byte*);
extern "C" std::uint64_t atto_owner_load_bool_v1(const std::byte*);
extern "C" std::uint64_t atto_owner_load_f64_v1(const std::byte*);
extern "C" void atto_owner_store_i64_v1(std::byte*,std::uint64_t);
extern "C" void atto_owner_store_bool_v1(std::byte*,std::uint64_t);
extern "C" void atto_owner_store_f64_v1(std::byte*,std::uint64_t);
using Load=std::uint64_t(*)(const std::byte*);
using Store=void(*)(std::byte*,std::uint64_t);
static void check(bool ok){if(!ok){std::fputs("LEAF_ASSERT_FAIL\n",stderr);std::abort();}}
static void verify(Load load,Store store,std::uint64_t bits,unsigned width,unsigned offset){
 alignas(16) std::array<std::byte,32> actual{},expected{};
 actual.fill(std::byte{0xA5});expected=actual;
 if(width==8)std::memcpy(expected.data()+offset,&bits,8);
 else expected[offset]=static_cast<std::byte>(bits&255);
 store(actual.data()+offset,bits);check(actual==expected);
 check(load(actual.data()+offset)==(width==8?bits:bits&255));
 // Independent load source, not just paired store/load round-trip.
 check(load(expected.data()+offset)==(width==8?bits:bits&255));
}
int main(){
 std::uint64_t wide=0,boolean=0;
 constexpr std::array<std::uint64_t,10> special{{0,1,UINT64_MAX,UINT64_C(0x8000000000000000),UINT64_C(0x7ff0000000000000),UINT64_C(0xfff0000000000000),UINT64_C(0x7ff0000000000001),UINT64_C(0x7ff8000000001234),UINT64_C(0x000fffffffffffff),UINT64_C(0x0010000000000000)}};
 for(unsigned offset=0;offset<16;++offset){
  for(unsigned x=0;x<256;++x){verify(atto_owner_load_bool_v1,atto_owner_store_bool_v1,x,1,offset);++boolean;}
  for(auto bits:special){verify(atto_owner_load_i64_v1,atto_owner_store_i64_v1,bits,8,offset);verify(atto_owner_load_f64_v1,atto_owner_store_f64_v1,bits,8,offset);wide+=2;}
  for(std::uint64_t x=0;x<65536;++x){
   const auto bits=x*UINT64_C(0x9e3779b97f4a7c15);
   verify(atto_owner_load_i64_v1,atto_owner_store_i64_v1,bits,8,offset);
   verify(atto_owner_load_f64_v1,atto_owner_store_f64_v1,bits,8,offset);wide+=2;
  }
 }
 std::printf("LEAF_PASS wide=%llu bool=%llu offsets=16\n",static_cast<unsigned long long>(wide),static_cast<unsigned long long>(boolean));
}
