// Serialized host-only route models; not compiler, migration or concurrency proof.
#include <cstdint>
#include <deque>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
using Mail = std::pair<unsigned, int>;
static void require(bool ok, const char* msg) { if (!ok) throw std::logic_error(msg); }
static unsigned rng(std::uint32_t& s) { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
struct Actor {
    unsigned id = 1, code = 1, pins = 1;
    int state = 0;
    bool sealed = false, alive = true;
    std::deque<Mail> queue;
};
struct Router {
    Actor active;
    std::vector<Actor> retired;
    std::deque<Mail> waiting;
    std::set<unsigned> accepted, processed;
    unsigned incarnation = 1, epoch = 1, next = 1, commits = 0, aborts = 0, stale = 0;
    unsigned last_admitted = 0, last_processed = 0, denials = 0;
    int expected = 0, checkpoint = 0;
    bool upgrading = false;
    void admit(Mail m) {
        require(active.alive && !active.sealed, "admitted to sealed or dead route");
        require(m.first > last_admitted && accepted.insert(m.first).second, "admission order or duplication");
        last_admitted = m.first; active.queue.push_back(m);
    }
    void send(int delta) {
        Mail m{next++, delta};
        if (upgrading) waiting.push_back(m); else admit(m);
    }
    void process() {
        if (active.queue.empty()) return;
        auto [ticket, delta] = active.queue.front(); active.queue.pop_front();
        require(ticket == last_processed + 1 && accepted.count(ticket) && processed.insert(ticket).second, "delivery order or duplication");
        last_processed = ticket;
        active.state += active.code == 1 ? delta : (delta < 0 ? -delta : delta);
        expected += (active.code == 2 && delta < 0) ? -delta : delta;
    }
    bool begin(bool cross) {
        if (upgrading || (cross && !active.queue.empty())) return false;
        upgrading = true; active.sealed = true; checkpoint = active.state; return true;
    }
    bool finish(bool compatible, bool restore, bool publish) {
        require(upgrading, "finish without upgrade");
        const bool commit = active.queue.empty() && compatible && restore && publish;
        if (commit) {
            Actor candidate;
            candidate.id = active.id + 1; candidate.code = 3 - active.code;
            candidate.state = active.state;
            active.alive = false; retired.push_back(std::move(active));
            active = std::move(candidate); ++epoch; ++commits;
        } else { ++aborts; active.sealed = false; }
        upgrading = false;
        while (!waiting.empty()) { admit(waiting.front()); waiting.pop_front(); }
        return commit;
    }
    bool can_retire(const Actor& a) const { return a.pins == 0 && !a.alive && a.queue.empty(); }
    void reap() {
        for (auto& a : retired) {
            require(!a.alive && a.sealed && a.queue.empty(), "old route remains writable");
            if (a.pins) { require(!can_retire(a), "retirement allowed before pin release"); --a.pins; }
            require(can_retire(a), "retirement denied after drain");
        }
    }
    void stale_send() { if (!retired.empty()) { require(!retired.back().alive && retired.back().sealed, "stale ref admitted"); ++stale; } }
    void verify() {
        require(incarnation == 1 && epoch == commits + 1 && active.id == epoch, "identity or epoch drift");
        require(active.alive && active.pins == 1 && !can_retire(active), "active route lost pin"); ++denials;
        require(active.sealed == upgrading && (upgrading || waiting.empty()), "freeze or waiter leak");
        require(accepted.size() == processed.size() + active.queue.size(), "accepted conservation");
        require(next - 1 == accepted.size() + waiting.size(), "issued conservation");
        require(active.state == expected, "state drift");
        for (const auto& a : retired) require(!a.alive && a.sealed && a.queue.empty(), "retired route invalid");
    }
    void drain() {
        if (upgrading) finish(false, false, false);
        while (!active.queue.empty()) { process(); verify(); }
        reap(); verify(); require(accepted == processed && last_processed == next - 1, "final loss");
    }
};
int main(int argc, char** argv) {
    require(argc == 2, "expected route or cross");
    const std::string mode = argv[1]; require(mode == "route" || mode == "cross", "unknown mode");
    const bool cross = mode == "cross";
    unsigned transitions = 0, commits = 0, aborts = 0, stale = 0, denials = 0;
    for (unsigned seed = 0; seed < 64; ++seed) {
        std::uint32_t s = (cross ? 0xC0A57u : 0xA6705000u) + seed;
        Router r;
        for (unsigned i = 0; i < (cross ? 2500u : 5000u); ++i) {
            unsigned a = rng(s) % (cross ? 7 : 10);
            if (a <= (cross ? 2u : 3u)) r.send(static_cast<int>(rng(s) % 11) - 5);
            else if (a <= (cross ? 4u : 5u)) r.process();
            else if (cross) {
                if (r.begin(true)) {
                    for (unsigned n = rng(s) % 4; n; --n) r.send(static_cast<int>(rng(s) % 11) - 5);
                    const bool c = rng(s) % 7 != 0, t = rng(s) % 6 != 0, p = rng(s) % 9 != 0;
                    require(r.active.state == r.checkpoint, "cross-context checkpoint changed");
                    r.finish(c, t, p);
                }
            } else if (a == 6) { r.begin(false); }
            else if (a == 7 && r.upgrading) {
                const bool c = rng(s) % 7 != 0, t = rng(s) % 9 != 0; r.finish(c, t, true);
            } else if (a == 8) r.stale_send();
            else if (a == 9 && r.upgrading) r.finish(false, true, true);
            r.reap(); r.verify(); ++transitions;
        }
        r.drain(); commits += r.commits; aborts += r.aborts; stale += r.stale; denials += r.denials;
    }
    Router r; r.send(40); r.process(); require(r.begin(cross), "begin"); r.send(-2);
    require(r.finish(true, true, true), "upgrade"); r.process(); require(r.active.state == 42, "v2 state");
    require(r.begin(cross), "rollback begin"); r.send(-3);
    require(!r.finish(true, true, false), "failed publication"); r.process(); require(r.active.state == 45, "rollback route");
    require(r.begin(cross) && r.finish(true, true, true), "downgrade"); r.send(-5); r.process();
    require(r.active.state == 40 && r.epoch == 3, "downgrade lost state"); r.stale_send(); r.drain();
    require(commits && aborts && denials >= transitions && (cross || stale), "missing coverage");
    std::cout << "HOST_MODEL PASS " << mode << " transitions=" << transitions << " commits=" << commits << " aborts=" << aborts << " stale=" << stale << " retirement_denials=" << denials << " drains=64\n";
}
