// Source-free host model, not guest compiler or runtime qualification.
#include <array>
#include <cstdint>
#include <deque>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <utility>

static void require(bool ok, const char* message) {
    if (!ok) throw std::logic_error(message);
}
struct Model {
    unsigned actor_id = 1, epoch = 1, code = 1;
    int state = 0;
    unsigned accepted = 0, delivered = 0, published = 0, rolled_back = 0;
    bool frozen = false;
    std::deque<std::pair<unsigned, int>> mail;
    std::optional<std::pair<unsigned, int>> in_flight;
    unsigned pins = 0;
    void send(int delta) {
        require(!frozen, "send during freeze");
        mail.emplace_back(++accepted, delta);
    }
    void start() {
        if (in_flight || mail.empty()) return;
        in_flight = mail.front(); mail.pop_front(); ++pins;
    }
    void finish() {
        if (!in_flight) return;
        const auto [ticket, delta] = *in_flight;
        require(ticket == delivered + 1, "lost or duplicated ticket");
        state += code == 1 ? delta : (delta < 0 ? -delta : delta);
        ++delivered; in_flight.reset(); --pins;
    }
    bool attempt(bool compatible, bool restore_ok) {
        require(!frozen, "nested freeze");
        frozen = true;
        const auto old_id = actor_id, old_epoch = epoch, old_code = code;
        const int old_state = state;
        const bool ready = !pins && mail.empty() && !in_flight && compatible && restore_ok;
        if (ready) { ++epoch; code = 3 - code; ++published; }
        else ++rolled_back;
        frozen = false;
        require(actor_id == old_id && state == old_state, "state or identity changed");
        require(ready ? epoch == old_epoch + 1 && code != old_code
                      : epoch == old_epoch && code == old_code, "publication or abort drift");
        return ready;
    }
    void verify() const {
        require(actor_id == 1 && epoch >= 1, "identity or epoch");
        require(pins == static_cast<unsigned>(in_flight.has_value()), "pin invariant");
        require(accepted == delivered + mail.size() + pins, "message conservation");
        require(!frozen && published + 1 == epoch, "freeze or epoch drift");
        unsigned next = delivered + 1;
        if (in_flight) require(in_flight->first == next++, "in-flight order");
        for (const auto& item : mail) require(item.first == next++, "queue order");
    }
    void drain() {
        while (in_flight || !mail.empty()) { if (in_flight) finish(); else start(); verify(); }
        require(accepted == delivered && !pins, "incomplete final drain");
    }
};
static unsigned step_rng(std::uint32_t& rng) {
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng;
}
int main() {
    unsigned transitions = 0, commits = 0, aborts = 0;
    for (unsigned seed = 0; seed < 32; ++seed) {
        std::uint32_t rng = 0xA6700u + seed;
        Model m;
        for (unsigned i = 0; i < 3000; ++i) {
            const unsigned action = step_rng(rng) % 8;
            if (action <= 2) m.send(static_cast<int>(step_rng(rng) % 9) - 4);
            else if (action == 3) m.start();
            else if (action == 4) m.finish();
            else {
                const bool compatible = step_rng(rng) % 6 != 0;
                const bool restore_ok = step_rng(rng) % 5 != 0;
                if (m.attempt(compatible, restore_ok)) ++commits; else ++aborts;
            }
            m.verify(); ++transitions;
        }
        m.drain();
    }
    // Directed witnesses ensure success, rollback, and downgrade are not left to chance.
    Model m;
    m.send(40); m.start();
    require(!m.attempt(true, true), "published with live pin");
    m.finish();
    require(!m.attempt(false, true) && !m.attempt(true, false), "invalid candidate admitted");
    require(m.attempt(true, true) && m.state == 40 && m.epoch == 2, "upgrade lost state");
    m.send(-2); m.start(); m.finish();
    require(m.state == 42, "v2 code did not execute");
    require(m.attempt(true, true) && m.state == 42 && m.epoch == 3, "downgrade lost acknowledged state");
    m.send(-2); m.start(); m.finish();
    require(m.state == 40, "restored v1 code did not execute");
    m.verify(); m.drain();
    require(transitions == 96000 && commits && aborts, "missing random path coverage");
    std::cout << "HOST_MODEL PASS transitions=" << transitions << " commits=" << commits
              << " aborts=" << aborts << " drains=32 directed=7\n";
}
