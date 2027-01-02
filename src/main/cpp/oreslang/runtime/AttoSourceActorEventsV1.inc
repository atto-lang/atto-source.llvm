// What general actors did, for atto-debugger (docs/ACTOR_EVENTS_V1.md).
// Included by NativeSourceRootV1.cpp. Only a runtime that is built with
// ATTO_SOURCE_ACTOR_EVENTS has any of this.
//
// Every actor has one buffer of fixed size, which only its own lane writes.
// Code that runs on no general actor, such as main, shares the root's buffer
// and holds mailbox_mutex. Recording does not allocate, lock, wait or fail; a
// full buffer forgets its oldest event, and the file says how many it forgot.
//
// A guest that was compiled for debugging says which statement is about to
// spawn or send: atto_source_mail_site_v1(SITES, ROW), right before the call.
// And which statement failed, and why: atto_source_mail_fault_v1(SITES, ROW, REASON).
// And which statement went on from a failure: atto_source_mail_caught_v1(SITES, ROW).
// And which one is about to wait: atto_source_mail_wait_v1(SITES, ROW), right before it suspends.
enum class MailEventKind : uint8_t { spawn, send, receive, panic_notice, restart, stop, cancel, mailbox_pressure, caught, suspend, resume };
// What a guest said about the failure of a turn or a hook. Empty in a runtime
// that records nothing.
struct MailFault {
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    const uint8_t *sites = nullptr;
    uint64_t row = 0, reason = 0; // no reason: it said nothing
#endif
};
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
#define ATTO_MAIL_SITE_USE() const MailSiteUse mail_site_use
constexpr size_t mail_event_buffer = 256;
// The digest that names the compiler's list of statements.
using MailSitesId = std::array<uint8_t, 32>;
std::string mail_hex(const MailSitesId &digest) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    for (const auto byte : digest)
        (text += digits[byte >> 4]) += digits[byte & 15];
    return text;
}
struct MailSite {
    const uint8_t *sites = nullptr;
    uint64_t row = 0;
};
thread_local MailSite mail_site;
// The wait of a receive, a hook or main. Only its own turns use it.
struct MailWait {
    MailSite said;     // by the guest, for the wait that begins
    uint64_t site = 0; // as MailEvent::site
    uint64_t mail = 0; // one more than the number of the message that it received
    bool open = false; // it has a `suspend` and no `resume` yet
};
// The reasons of atto_source_mail_fault_v1, by number.
constexpr const char *mail_fault_reasons[] = {"-", "throw", "raise", "panic", "overflow", "division_by_zero", "shift_count", "out_of_bounds", "other"};
// The statement belongs to one call, whatever comes of it.
struct MailSiteUse {
    ~MailSiteUse() { mail_site = {}; }
};
struct MailEvent {
    uint64_t sequence = 0, incarnation = 0, image = 0;
    uint64_t value = 0; // the number of a message, and one more for suspend and resume, where 0 is none
    int64_t peer = 0;
    uint64_t site = 0; // one more than the row, 0 for none
    MailEventKind kind = MailEventKind::spawn;
    uint8_t reason = 0;  // of a panic_notice or a caught one, as an index of mail_fault_reasons
    uint32_t origin = 0; // where a caught failure began, as `site`
};
class MailEvents {
    std::array<MailEvent, mail_event_buffer> ring_{};
    uint64_t recorded_ = 0;

  public:
    uint64_t incarnation = 1;
    void add(std::atomic<uint64_t> &sequence, uint64_t image, MailEventKind kind, int64_t peer, uint64_t value, uint64_t site, uint8_t reason = 0,
             uint64_t origin = 0) noexcept {
        ring_[recorded_++ % ring_.size()] = {sequence.fetch_add(1, std::memory_order_relaxed), incarnation, image, value, peer, site, kind, reason, static_cast<uint32_t>(origin)};
    }
    uint64_t dropped() const { return recorded_ > ring_.size() ? recorded_ - ring_.size() : 0; }
    size_t kept() const { return static_cast<size_t>(recorded_ - dropped()); }
    const MailEvent &at(size_t index) const { return ring_[(dropped() + index) % ring_.size()]; }
};
// The digest of this program's own file, for the reader to tell which build ran.
std::string mail_program_sha256() {
#if defined(__APPLE__)
    uint32_t size = 0;
    (void)_NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    const bool known = _NSGetExecutablePath(path.data(), &size) == 0;
#else
    const std::string path = "/proc/self/exe";
    const bool known = true;
#endif
    MailSitesId digest;
    if (!known || !atto_file_sha256_v1(path.c_str(), digest.data()))
        throw std::runtime_error("--actor-events cannot read this program's own file");
    return mail_hex(digest);
}
// A code image that is gone.
struct MailUnloadedImage {
    uint64_t id = 0;
    std::string sha256;
    std::optional<MailSitesId> sites;
};
// All buffers as text. Call it when no lane runs any more.
class MailEventFile {
    std::string images_, actors_;
    std::vector<std::pair<MailEvent, int64_t>> events_;

  public:
    void image(uint64_t id, std::string sha256, const std::optional<MailSitesId> &sites) {
        // An operator may have written it in capitals.
        std::transform(sha256.begin(), sha256.end(), sha256.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        images_ += "image\t" + std::to_string(id) + '\t' + sha256 + '\t' + (sites ? mail_hex(*sites) : "-") + '\n';
    }
    void add(int64_t id, std::string_view name, const MailEvents &events) {
        std::string shown(name);
        for (char &c : shown)
            if (static_cast<unsigned char>(c) < ' ' || c == 127)
                c = '?';
        actors_ += "actor\t" + std::to_string(id) + '\t' + shown + '\t' + std::to_string(events.kept()) + '\t' +
            std::to_string(events.dropped()) + '\n';
        for (size_t i = 0; i < events.kept(); ++i)
            events_.emplace_back(events.at(i), id);
    }
    bool write(int fd) {
        static constexpr const char *names[] = {"spawn", "send", "receive", "panic_notice", "restart", "stop", "cancel", "mailbox_pressure", "catch", "suspend", "resume"};
        std::sort(events_.begin(), events_.end(), [](const auto &a, const auto &b) { return a.first.sequence < b.first.sequence; });
        std::string text = "atto-actor-events-v5\n" + images_ + actors_;
        for (const auto &[event, actor] : events_) {
            text += "event";
            for (const auto value : {event.sequence, static_cast<uint64_t>(actor), event.incarnation, event.image})
                text += '\t' + std::to_string(value);
            text += std::string("\t") + names[static_cast<size_t>(event.kind)];
            const bool waits = event.kind == MailEventKind::suspend || event.kind == MailEventKind::resume;
            const bool mail = waits ? event.value != 0 : event.kind == MailEventKind::send || event.kind == MailEventKind::receive;
            text += '\t' + (event.peer ? std::to_string(event.peer) : "-") + '\t' + (mail ? std::to_string(event.value - waits) : "-");
            text += '\t' + (event.site ? std::to_string(event.site - 1) : "-");
            text += std::string("\t") + mail_fault_reasons[event.reason];
            text += '\t' + (event.origin ? std::to_string(event.origin - 1) : "-") + '\n';
        }
        // A file without this line is not complete.
        text += "end\t" + std::to_string(events_.size()) + '\n';
        for (size_t done = 0; done < text.size();) {
            const auto count = ::write(fd, text.data() + done, text.size() - done);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
                return false;
            done += static_cast<size_t>(count);
        }
        return true;
    }
};
#else
#define ATTO_MAIL_SITE_USE() ((void)0)
#endif
