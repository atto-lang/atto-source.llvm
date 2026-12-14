#include "ActorIoExecutionV1.hpp"
#include <atomic>
#include <iostream>
#include <optional>
#include <thread>
using namespace atto::host;
void check(bool b){if(!b)throw std::logic_error("submission invariant");}
int main(){
 const auto error=std::make_exception_ptr(std::runtime_error("submission rejected"));
 for(unsigned i=0;i<256;++i){
  ActorRetirementLedgerV1 l(2);auto h=l.begin_handler();ActorIoExecutionV1 w(l,h,{7});
  bool denied=false;try{w.fail_submission(nullptr);}catch(const std::invalid_argument&){denied=true;}check(denied&&l.stats().io==1);
  l.close();l.finish_handler(h);if(i%2)check(w.request_cancel());
  auto c=w.fail_submission(error);check(c.error==error&&c.buffer[0]==7&&!l.try_retire());
  denied=false;try{w.run([](auto&){throw std::runtime_error("must not execute");});}catch(const std::logic_error&){denied=true;}check(denied);
  l.start_callback(c.ticket);l.finish_handler(c.ticket);check(l.try_retire());
 }
 for(unsigned i=0;i<256;++i){
  ActorRetirementLedgerV1 l(2);auto h=l.begin_handler();ActorIoExecutionV1 w(l,h,{7});l.close();l.finish_handler(h);
  std::atomic<bool> go{false};std::atomic<unsigned> ran{0},denied{0};
  std::optional<ActorIoExecutionV1::Completion> a,b;
  std::thread x([&]{while(!go.load())std::this_thread::yield();try{a=w.run([&](auto& bytes){++ran;bytes[0]=9;});}catch(const std::logic_error&){++denied;}});
  std::thread y([&]{while(!go.load())std::this_thread::yield();try{b=w.fail_submission(error);}catch(const std::logic_error&){++denied;}});
  go=true;x.join();y.join();check(a.has_value()!=b.has_value()&&denied==1);
  auto& c=a?*a:*b;check(a?(ran==1&&!c.error&&c.buffer[0]==9):(ran==0&&c.error==error&&c.buffer[0]==7));
  check(l.stats().callbacks==1&&!l.try_retire());l.start_callback(c.ticket);l.finish_handler(c.ticket);check(l.try_retire());
 }
 std::cout<<"SUBMISSION_PASS|rejected=256|races=256\n";
}
