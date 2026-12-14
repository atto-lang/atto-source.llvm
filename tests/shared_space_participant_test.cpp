#include "SharedSpaceDispatch.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>
using namespace oreslang::runtime;
static void check(bool b){if(!b)std::abort();}
template<class F> static void rejected(F&& f){try{f();check(false);}catch(const std::logic_error&) {}}
int main(){
    for(unsigned i=0;i<10000;++i){
        auto root=SharedSpaceGate::create_root_on_owner();
        SharedSpaceDispatch a(root),b(root);
        a.attach_participant();b.attach_participant();
        check(root.participants()==2&&!root.seal());
        rejected([&]{a.attach_participant();});
        a.run([&]{rejected([&]{a.retire_participant();});rejected([&]{b.retire_participant();});check(!root.seal());});
        a.retire_participant();check(root.participants()==1&&!root.seal());
        rejected([&]{a.run([]{});});rejected([&]{a.attach_participant();});
        b.run([]{});b.retire_participant();check(root.participants()==0&&root.seal()&&root.retired());
        rejected([&]{b.run([]{});});check(!root.try_register());
    }
    // Registration and sealing linearize even if a foreign closer races.
    for(unsigned i=0;i<1000;++i){
        auto root=SharedSpaceGate::create_root_on_owner();
        std::atomic<bool> go{false};bool sealed=false;
        std::thread closer([&]{while(!go.load())std::this_thread::yield();sealed=root.seal();});
        go.store(true);auto p=root.try_register();closer.join();
        check(sealed!=p.has_value());
        if(p){check(!root.seal());check(p->retire());check(!p->retire());check(root.seal());}
        check(root.retired()&&root.participants()==0);
    }
    auto root=SharedSpaceGate::create_root_on_owner();
    auto p=root.try_register();check(p.has_value());
    std::thread foreign([&]{check(!root.try_register());check(!p->retire());check(!root.seal());});foreign.join();
    check(root.participants()==1);p.reset(); // abandoned receipt fails closed
    check(!root.seal()&&root.participants()==1);
    auto full=SharedSpaceGate::create_root_on_owner();
    std::vector<SharedSpaceGate::Participant> participants;participants.reserve(65536);
    for(unsigned i=0;i<65536;++i){auto t=full.try_register();check(t.has_value());participants.push_back(std::move(*t));}
    check(full.participants()==65536&&!full.try_register()&&!full.seal());
    for(auto& t:participants)check(t.retire());
    check(full.participants()==0&&full.seal()&&full.retired());
    std::cout<<"SPACE_PARTICIPANT_PASS lifecycle=10000 race=1000 capacity=65536\n";
}
