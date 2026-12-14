#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <stdexcept>
#include <utility>

// Standalone host qualification; not a production actor registry.
using Roster = std::array<std::uint64_t, 2>;
using View = std::shared_ptr<const Roster>;
struct Reservation {
    const std::uint64_t episode;
    const View roster;
    enum State { fresh, staged, cleanup, released, published };
    mutable std::mutex fence;
    mutable State state=fresh;
    bool issue() const {
        std::lock_guard lock(fence);
        if(state!=fresh)return false;
        state=staged; return true;
    }
    bool fence_cleanup() const {
        std::lock_guard lock(fence);
        if(state==published)return false;
        if(state!=released)state=cleanup;
        return true;
    }
    bool confirm_release() const {
        std::lock_guard lock(fence);
        if(state!=cleanup)return false;
        state=released; return true;
    }
    Reservation(std::uint64_t e, Roster r) : episode(e), roster(std::make_shared<const Roster>(r)) {
        if (!e || e > INT64_MAX || !r[0] || !r[1] || r[0] == r[1]) std::abort();
    }
};
using Token = std::shared_ptr<const Reservation>;
class Registry;
class Claim {
    friend class Registry;
    std::mutex lock_;
    Token token_;
    unsigned phase_=2;
public:
    explicit Claim(Token token) : token_(std::move(token)) {
        if (!token_ || !token_->issue()) throw std::logic_error("reservation already claimed");
    }
    Token discard(std::uint64_t episode) {
        std::lock_guard lock(lock_);
        if (phase_!=2 || !token_ || token_->episode != episode) return {};
        auto retained=token_;
        std::lock_guard fence(retained->fence);
        if(retained->state!=Reservation::staged)return {};
        retained->state=Reservation::cleanup;
        phase_=3;
        return retained;
    }
private:
    bool reconcile_locked(std::uint64_t episode) {
        if((phase_!=2 && phase_!=3) || !token_ || token_->episode!=episode)return false;
        auto retained=token_;
        std::lock_guard fence(retained->fence);
        if(retained->state!=Reservation::released)return false;
        token_.reset(); phase_=4; return true;
    }
public:
    bool finish_discard() {
        std::lock_guard lock(lock_);
        return phase_==3 && reconcile_locked(token_->episode);
    }
    bool reconcile_released(std::uint64_t episode) {
        std::lock_guard lock(lock_);
        return reconcile_locked(episode);
    }
    unsigned phase() { std::lock_guard lock(lock_); return phase_; }
};
class Registry {
    std::atomic<View> view_{std::make_shared<const Roster>(Roster{0,0})};
public:
    class Prepared {
        friend class Registry;
        const Registry* registry_;
        Claim* claim_;
        Token token_;
        View before_;
        Prepared(const Registry* r, Claim* c, Token t, View b)
            : registry_(r), claim_(c), token_(std::move(t)), before_(std::move(b)) {}
    };
    View snapshot() const { return view_.load(); }
    std::unique_ptr<Prepared> prepare(Claim& claim, std::uint64_t episode, const Token& token) {
        std::lock_guard lock(claim.lock_);
        auto before = snapshot();
        if (claim.phase_!=2 || !token || token != claim.token_ || token->episode != episode || *before != Roster{0,0}) return {};
        std::lock_guard fence(token->fence);
        if(token->state!=Reservation::staged)return {};
        return std::unique_ptr<Prepared>(new Prepared(this, &claim, token, before));
    }
    bool commit(const Prepared* p, Claim& claim, std::uint64_t episode) {
        if (!p || p->registry_ != this || p->claim_ != &claim || p->token_->episode != episode) return false;
        std::lock_guard lock(claim.lock_);
        if (claim.phase_!=2 || claim.token_ != p->token_) return false;
        std::lock_guard fence(p->token_->fence);
        if(p->token_->state!=Reservation::staged)return false;
        auto before = p->before_;
        if (!view_.compare_exchange_strong(before, p->token_->roster)) return false;
        p->token_->state=Reservation::published;
        claim.token_.reset();
        claim.phase_=4;
        return true;
    }
};
static void check(bool b) { if (!b) std::abort(); }
static Token make_token(std::uint64_t e, Roster r) { return std::make_shared<const Reservation>(e,r); }
int main() {
    constexpr std::uint64_t a = 9007199254740993ULL, b = a + 1;
    unsigned accepted = 0, denied = 0;
    for (unsigned h=0; h<32768; ++h) {
        Registry reg; const auto old=reg.snapshot();
        auto ta=make_token(a,{1,2}), tb=make_token(b,{3,4});
        Claim ca(ta), cb(tb); auto pa=reg.prepare(ca,a,ta), pb=reg.prepare(cb,b,tb);
        check(pa && pb); std::array<int,2> phases{2,2}; int winner=-1; unsigned n=h;
        // Check every disposal completion against the independent phase oracle.
        for(unsigned step=0;step<5;++step,n>>=3) {
            unsigned op=n&7; bool actual=false, expected=false;
            if(op<6) {
                unsigned i=op/3, action=op%3; auto& c=i?cb:ca; auto e=i?b:a;
                if(action==0) { expected=phases[i]==2 && winner==-1;
                    actual=reg.commit(i?pb.get():pa.get(),c,e);
                    if(expected){phases[i]=4;winner=static_cast<int>(i);} }
                else if(action==1) { expected=phases[i]==2; auto t=c.discard(e); actual=bool(t);
                    if(t)check(t==(i?tb:ta));
                    if(expected)phases[i]=3; }
                else { expected=phases[i]==3; if(expected)check((i?tb:ta)->confirm_release()); actual=c.finish_discard(); if(expected)phases[i]=4; }
            } else if(op==6) actual=reg.commit(pa.get(),cb,a);
            else actual=reg.commit(pa.get(),ca,b);
            check(actual==expected); check(ca.phase()==unsigned(phases[0]) && cb.phase()==unsigned(phases[1])); if(actual)++accepted;else ++denied;
            check(reg.snapshot()==(winner<0?old:(winner==0?ta->roster:tb->roster)));
            check(*old==Roster{0,0});
        }
    }
    check(accepted==53208 && denied==110632);
    for(unsigned round=0;round<256;++round) {
        Registry left,right; auto token=make_token(a,{1,2}), foreign=make_token(a,{1,2});
        Claim claim(token);
        bool duplicate_denied=false;
        try { Claim duplicate(token); } catch (const std::logic_error&) { duplicate_denied=true; }
        check(duplicate_denied);
        auto l=left.prepare(claim,a,token), r=right.prepare(claim,a,token);
        check(l && r && !left.prepare(claim,a,foreign) && !left.prepare(claim,b,token));
        check(!right.commit(l.get(),claim,a));
        std::barrier start(3); bool win1=false,win2=false; Token disposed;
        std::thread t1([&]{start.arrive_and_wait();win1=left.commit(l.get(),claim,a);});
        std::thread t2([&]{start.arrive_and_wait();win2=right.commit(r.get(),claim,a);});
        start.arrive_and_wait(); disposed=claim.discard(a); t1.join();t2.join();
        check(unsigned(win1)+unsigned(win2)+unsigned(bool(disposed))==1);
        check(*left.snapshot()==(win1?*token->roster:Roster{0,0}));
        check(*right.snapshot()==(win2?*token->roster:Roster{0,0}));
        check(!left.commit(l.get(),claim,a) && !right.commit(r.get(),claim,a) && !claim.discard(a));
        if(disposed)check(disposed==token && token->confirm_release() && claim.finish_discard());
        check(claim.phase()==4 && !claim.finish_discard());
        duplicate_denied=false;
        try { Claim duplicate(token); } catch (const std::logic_error&) { duplicate_denied=true; }
        check(duplicate_denied);
        Registry stale; auto t=make_token(a,{5,6}), u=make_token(a,{7,8}); Claim first(t), second(u);
        auto p=stale.prepare(first,a,t), q=stale.prepare(second,a,u);
        check(stale.commit(p.get(),first,a)); check(!stale.commit(q.get(),second,a));
        check(second.discard(a)==u && u->confirm_release() && second.finish_discard());
    }
    for(unsigned round=0;round<256;++round) {
        Registry reg; auto token=make_token(a,{1,2}); Claim claim(token);
        auto before=reg.snapshot(); auto prepared=reg.prepare(claim,a,token); check(bool(prepared));
        std::barrier start(2); bool published=false;
        std::thread t([&]{start.arrive_and_wait();published=reg.commit(prepared.get(),claim,a);});
        start.arrive_and_wait(); bool fenced=token->fence_cleanup(); t.join();
        check(published!=fenced && (reg.snapshot()!=before)==published);
        check(!reg.commit(prepared.get(),claim,a) && !claim.discard(a));
        check(token->fence_cleanup()!=published);
        bool denied=false; try { Claim retry(token); } catch(const std::logic_error&) { denied=true; }
        check(denied);
    }
    for(unsigned round=0;round<256;++round) {
        auto token=make_token(a,{1,2}); std::unique_ptr<Claim> claim;
        std::barrier start(2);
        std::thread t([&]{start.arrive_and_wait();try { claim=std::make_unique<Claim>(token); } catch(const std::logic_error&) {}});
        start.arrive_and_wait(); check(token->fence_cleanup()); t.join();
        Registry reg;
        if(claim)check(!reg.prepare(*claim,a,token) && !claim->discard(a));
        bool denied=false; try { Claim retry(token); } catch(const std::logic_error&) { denied=true; }
        check(denied);
    }
    for(unsigned round=0;round<256;++round) {
        Registry reg; auto token=make_token(a,{1,2}); Claim claim(token);
        auto before=reg.snapshot(); auto p=reg.prepare(claim,a,token);
        if(round%2==0){check(reg.commit(p.get(),claim,a));check(!token->fence_cleanup());}
        else {check(claim.discard(a)==token);check(token->fence_cleanup());check(!reg.commit(p.get(),claim,a));check(reg.snapshot()==before);check(token->confirm_release());check(claim.finish_discard());}
    }
    for(unsigned round=0;round<256;++round) {
        auto token=make_token(a,{1,2}); check(!token->confirm_release()); Claim claim(token);
        check(!token->confirm_release());
        if(round%2==0)check(claim.discard(a)==token);else check(token->fence_cleanup());
        check(!claim.finish_discard() && !claim.reconcile_released(a));
        auto foreign=make_token(a,{1,2}); check(foreign->fence_cleanup() && foreign->confirm_release());
        check(!claim.reconcile_released(a));
        check(token->confirm_release() && !claim.reconcile_released(b));
        std::barrier start(2); bool first=false;
        std::thread t([&]{start.arrive_and_wait();first=claim.reconcile_released(a);});
        start.arrive_and_wait(); bool second=claim.reconcile_released(a); t.join();
        check(first!=second && claim.phase()==4);
        check(token->fence_cleanup() && !token->confirm_release());
        bool denied=false; try { Claim retry(token); } catch(const std::logic_error&) { denied=true; }
        check(denied);
        auto live=make_token(a,{3,4}); Claim c(live); Registry reg; auto p=reg.prepare(c,a,live);
        check(reg.commit(p.get(),c,a)); check(!live->fence_cleanup() && !live->confirm_release() && !c.reconcile_released(a));
    }
    std::cout << "PASS RELEASE_RECEIPT reconciliation_races=256 foreign_receipts=256 unconfirmed_rejections=256 published_rejections=256\n";
    std::cout << "PASS CLEANUP_FENCE publish_cleanup_races=256 issue_cleanup_races=256 forced_orderings=256\n";
    std::cout << "PASS OWNED_NATIVE_TRACES histories=32768 transitions=163840 accepted=" << accepted << " denied=" << denied << '\n';
    std::cout << "PASS NATIVE_SHARED_CLAIM races=256 stale_cleanup=256 duplicate_claim_denials=512\n";
}
