#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <typeindex>
#include <utility>
#include <vector>

namespace oreslang::runtime {
// Host-only authority ledger. Trusted caller supplies commit and reply type.
// Not actor-state atomicity, authenticated transport, or hard real time.
class ProtocolSessionLedgerV1 final {
public:
    struct Rule { std::string from, request, to; std::type_index reply; };
    class Handle final {
        friend class ProtocolSessionLedgerV1;
        const std::uint64_t session_, generation_;
        const std::string state_;
        Handle(std::uint64_t s, std::uint64_t g, std::string state)
            : session_(s), generation_(g), state_(std::move(state)) {}
    public:
        const std::string& state() const noexcept { return state_; }
    };
    class Pending final {
        friend class ProtocolSessionLedgerV1;
        const std::uint64_t session_, generation_, ordinal_;
        const Rule rule_;
        Pending(std::uint64_t s, std::uint64_t g, std::uint64_t o, Rule rule)
            : session_(s), generation_(g), ordinal_(o), rule_(std::move(rule)) {}
    };
    using H = std::shared_ptr<const Handle>;
    using P = std::shared_ptr<const Pending>;
    enum class Cancellation { rejected, not_admitted, outcome_unknown, committed };
private:
#ifdef ATTO_PROTOCOL_LEDGER_BOUNDARY_TEST
    // Single-translation-unit host regression only; no production setter.
    friend struct ProtocolSessionLedgerBoundaryProbe;
#endif
    enum class Phase { owned, prepared, admitted, committed };
    struct Slot { H handle; P pending; Phase phase = Phase::owned; std::uint64_t ordinal = 0; };
    std::mutex gate_;
    std::map<std::pair<std::string, std::string>, Rule> rules_;
    std::map<std::uint64_t, Slot> slots_;
    const std::string initial_, terminal_;
    const std::size_t capacity_;
    const std::uint64_t limit_;
    std::uint64_t generation_ = 1, last_session_ = 0;
    bool retired_ = false;
    Slot* live(const H& h) {
        if (!h || retired_ || h->generation_ != generation_) return nullptr;
        auto it = slots_.find(h->session_);
        return it != slots_.end() && it->second.phase == Phase::owned && it->second.handle == h ? &it->second : nullptr;
    }
    Slot* live(const P& p) {
        if (!p || retired_ || p->generation_ != generation_) return nullptr;
        auto it = slots_.find(p->session_);
        return it != slots_.end() && it->second.pending == p && it->second.ordinal == p->ordinal_ ? &it->second : nullptr;
    }
    bool advance(const P& p, Phase from, Phase to) {
        std::lock_guard<std::mutex> lock(gate_);
        auto* s = live(p);
        if (!s || s->phase != from) return false;
        s->phase = to; return true;
    }
public:
    ProtocolSessionLedgerV1(std::string initial, std::string terminal, std::size_t capacity,
                            std::uint64_t limit, const std::vector<Rule>& graph)
        : initial_(std::move(initial)), terminal_(std::move(terminal)), capacity_(capacity), limit_(limit) {
        if (initial_.empty() || terminal_.empty() || initial_ == terminal_ || !capacity_ || capacity_ > 256 || !limit_ || graph.size() > 256)
            throw std::invalid_argument("invalid bounds");
        for (const auto& r : graph)
            if (r.from.empty() || r.request.empty() || r.to.empty() || r.from == terminal_ || !rules_.emplace(std::make_pair(r.from, r.request), r).second)
                throw std::invalid_argument("invalid transition");
    }
    H open() {
        std::lock_guard<std::mutex> lock(gate_);
        if (retired_ || slots_.size() == capacity_ || last_session_ == limit_) return {};
        H h(new Handle(last_session_ + 1, generation_, initial_));
        slots_.emplace(h->session_, Slot{h, {}, Phase::owned, 0});
        ++last_session_; return h;
    }
    P prepare(const H& h, const std::string& request) {
        std::lock_guard<std::mutex> lock(gate_);
        auto* s = live(h);
        if (!s) return {};
        auto rule = rules_.find({h->state_, request});
        if (rule == rules_.end()) return {};
        if (s->ordinal == limit_) { slots_.erase(h->session_); return {}; }
        P p(new Pending(h->session_, generation_, s->ordinal + 1, rule->second));
        ++s->ordinal; s->handle.reset(); s->pending = p; s->phase = Phase::prepared;
        return p;
    }
    bool admit(const P& p) { return advance(p, Phase::prepared, Phase::admitted); }
    bool commit(const P& p) { return advance(p, Phase::admitted, Phase::committed); }
    H reply(const P& p, std::type_index reply_type) {
        std::lock_guard<std::mutex> lock(gate_);
        auto* s = live(p);
        if (!s || s->phase != Phase::committed || reply_type != p->rule_.reply) return {};
        H h(new Handle(p->session_, generation_, p->rule_.to));
        s->pending.reset(); s->handle = h; s->phase = Phase::owned; return h;
    }
    Cancellation cancel_outcome(const P& p) {
        std::lock_guard<std::mutex> lock(gate_);
        auto* s = live(p);
        if (!s) return Cancellation::rejected;
        const auto outcome = s->phase == Phase::prepared ? Cancellation::not_admitted :
            s->phase == Phase::committed ? Cancellation::committed : Cancellation::outcome_unknown;
        slots_.erase(p->session_); return outcome;
    }
    bool cancel(const P& p) { return cancel_outcome(p) != Cancellation::rejected; }
    bool abort(const H& h) {
        std::lock_guard<std::mutex> lock(gate_);
        if (!live(h)) return false;
        slots_.erase(h->session_); return true;
    }
    bool complete(const H& h) {
        std::lock_guard<std::mutex> lock(gate_);
        if (!live(h) || h->state_ != terminal_) return false;
        slots_.erase(h->session_); return true;
    }
    bool restart() {
        std::lock_guard<std::mutex> lock(gate_);
        slots_.clear();
        if (retired_ || generation_ == limit_) { retired_ = true; return false; }
        ++generation_; last_session_ = 0; return true;
    }
};
} // namespace oreslang::runtime
