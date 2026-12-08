// Actual host ledger, same wide-pool scenario as JS/Rust. No allocator claim.
#include "MultiPoolReservationLedgerV1.hpp"
#include <iostream>
#include <stdexcept>
#include <vector>
using L=atto_multi_pool_v1::Ledger<64,8>;
void require(bool x){if(!x)throw std::runtime_error("wide ledger mismatch");}
int main(){
 L::Counts cap{};for(unsigned p=0;p<64;p++)cap[p]=std::array<std::uint64_t,4>{0,1,17,UINT64_MAX}[p%4];
 unsigned checks=0,admits=0,denials=0,releases=0,rejected=0;
 for(unsigned round=0;round<256;round++){
 L l(cap),peer(cap);
 struct Entry{L::Receipt h;L::Request r;bool live;};
 std::vector<Entry> entries;entries.reserve(13);
 auto request=[&](unsigned p,unsigned q,bool zero=false){L::Request r{};r[p]=zero?0:cap[p];r[q]=zero?0:cap[q];return r;};
 auto check=[&]{std::array<__uint128_t,64> expected{};for(auto& e:entries)if(e.live)for(unsigned p=0;p<64;p++)expected[p]+=e.r[p].value_or(0);
 auto got=l.used();for(unsigned p=0;p<64;p++)require(expected[p]==got[p]);require(peer.used()==L::Counts{});++checks;};
 auto admit=[&](L::Request r){auto h=l.reserve(r);require(bool(h));entries.push_back({std::move(*h),r,true});++admits;check();return entries.size()-1;};
 auto deny=[&](L::Request r){require(!l.reserve(r));++denials;check();};
 auto release=[&](std::size_t i){require(entries[i].live&&l.acknowledge_reclaim(entries[i].h));entries[i].live=false;++releases;check();};
 auto reject=[&](L& who,std::size_t i){require(!who.acknowledge_reclaim(entries[i].h));++rejected;check();};
 auto bad=request(1,0,true);bad[0]=1;deny(bad);
 auto probe=admit(request(3,35));deny(request(3,36));release(probe);
 std::array<std::size_t,8> old{};std::array<std::size_t,4> fresh{};
 for(unsigned i=0;i<8;i++){auto p=(round*7+i*5)%64;old[i]=admit(request(p,(p+32)%64));}
 deny(request(0,32,true));for(auto i:old)reject(peer,i);
 for(unsigned i=0;i<8;i+=2)release(old[i]);
 for(unsigned i=0;i<8;i+=2){auto p=(round*7+i*5)%64;fresh[i/2]=admit(request(p,(p+32)%64,i%4==0));reject(l,old[i]);}
 deny(request(0,32,true));for(int i=7;i>=1;i-=2)release(old[i]);for(int i=3;i>=0;i--)release(fresh[i]);
 for(auto i:old)reject(l,i);for(auto i:fresh)reject(l,i);
 for(auto& e:entries)require(!e.live);check();
 }
 require(checks==14080&&admits==3328&&denials==1024&&releases==3328&&rejected==6144);
 std::cout<<"WIDE_LEDGER_PARITY_PASS checks="<<checks<<" admits="<<admits<<" denials="<<denials<<" releases="<<releases<<" rejected="<<rejected<<'\n';
}
