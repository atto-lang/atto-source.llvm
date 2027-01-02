#include "oreslang/runtime/NativeHttpActorUpgradeV1.hpp"
#include "oreslang/runtime/AttoImageFileV1.h"
#include "oreslang/runtime/AttoSourceActorUpgradeV1.h"
#include "oreslang/runtime/NativeSourceHttpDescriptorsV1.hpp"
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <dlfcn.h>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

namespace oreslang::runtime {
namespace {
using Descriptor = OresSourceHttpActorDescriptorV1;
constexpr uint64_t whole = 10000;
constexpr size_t most_images = 64, most_rollouts = 4096, most_request = 8192;

// deploy_route in atto-common-source, as in AttoSourceActorUpgradeV1.inc.
uint64_t bucket(uint64_t salt, uint64_t key) {
    uint64_t z = (key ^ salt) + UINT64_C(0x9e3779b97f4a7c15);
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return (z ^ (z >> 31)) % whole;
}
std::string_view name_of(const Descriptor &d) { return {d.name_utf8, static_cast<size_t>(d.name_bytes)}; }
bool number(const std::string &text, uint64_t &out) {
    const auto [end, code] = std::from_chars(text.data(), text.data() + text.size(), out);
    return !text.empty() && code == std::errc{} && end == text.data() + text.size();
}
std::string failure(int status) {
    const char *name = "INVALID_ARGUMENT";
    switch (status) {
    case ATTO_UPGRADE_INVALID_ARTIFACT: name = "INVALID_ARTIFACT"; break;
    case ATTO_UPGRADE_INCOMPATIBLE: name = "INCOMPATIBLE"; break;
    case ATTO_UPGRADE_STALE_GENERATION: name = "STALE_GENERATION"; break;
    case ATTO_UPGRADE_BAD_MEMBER: name = "BAD_MEMBER"; break;
    case ATTO_UPGRADE_RESOURCE_LIMIT: name = "RESOURCE_LIMIT"; break;
    default: break;
    }
    return "error " + std::to_string(status) + " " + name + "\n";
}
std::vector<std::string_view> state_texts(const AttoSourceHttpStateV1 *table, size_t count) {
    std::vector<std::string_view> result;
    for (size_t i = 0; i < count; ++i)
        result.emplace_back(table[i].text, static_cast<size_t>(table[i].bytes));
    return result;
}
} // namespace

const Descriptor *HttpActorRollout::code(uint64_t actor) const noexcept {
    return share >= whole || bucket(salt, actor) < share ? candidate : stable;
}
// The numbers of ATTO_UPGRADE_* are those of AttoDeployStatusV1. All of this
// runs on the operator's thread.
class HttpActorUpgrades::Deploy final {
    HttpActorUpgrades &owner_;
    HttpActorType &type_;
    uint64_t stable_ = 1, candidate_ = 0; // images; no candidate most of the time
    uint64_t epoch_ = 1;
    uint32_t share_ = 0; // of 10000
    const char *reason_ = "";
    AttoDeployReceiptsV1 receipts_{};

    static Deploy &self(void *target) { return *static_cast<Deploy *>(target); }
    AttoDeployStatusV1 refuse(AttoDeployStatusV1 status, const char *reason) {
        reason_ = reason;
        return status;
    }
    const Image *image(uint64_t id) const {
        for (const auto &each : owner_.images_)
            if (each.id == id)
                return &each;
        return nullptr;
    }
    // Which workers try a version follows from the version, as for general actors.
    AttoDeployStatusV1 route(uint64_t stable, uint64_t candidate, uint32_t share) {
        uint64_t salt = 0;
        const auto &sha = image(candidate)->sha256;
        (void)std::from_chars(sha.data(), sha.data() + 16, salt, 16);
        return static_cast<AttoDeployStatusV1>(owner_.rollout(type_, stable, candidate, share, salt));
    }
    template <class Visit> void members(Visit visit) const {
        for (size_t i = 0; i < owner_.slots_.size(); ++i)
            if (owner_.slots_[i]->type.load(std::memory_order_acquire) == &type_)
                visit(i, owner_.slots_[i]->code.load(std::memory_order_acquire));
    }
    const HttpActorRollout &current() const { return *type_.rollout.load(std::memory_order_acquire); }
    AttoDeployStatusV1 settled() {
        candidate_ = 0;
        share_ = 0;
        ++epoch_;
        return ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 stage(const AttoDeployRequestV1 &request) {
        const auto *wanted = image(request.candidate_id);
        if (!wanted || handle(*wanted) != request.candidate)
            return ATTO_DEPLOY_INVALID_ARGUMENT;
        if (candidate_)
            return ATTO_DEPLOY_BUSY;
        if (request.key_argument || request.drain_policy != ATTO_DEPLOY_DRAIN_DEFAULT)
            return refuse(ATTO_DEPLOY_INVALID_ARGUMENT, "an HTTP actor has no constructor argument to choose by, and no drain limit");
        bool fits = false;
        if (!owner_.code(type_, wanted->id, fits) || !fits)
            return refuse(ATTO_DEPLOY_INCOMPATIBLE, "the new code declares another state or another way to run this actor");
        candidate_ = wanted->id;
        return ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 traffic(uint32_t share, AttoDeployRoutingReceiptV1 &routing) {
        if (share > whole)
            return ATTO_DEPLOY_INVALID_ARGUMENT;
        if (share && !candidate_)
            return ATTO_DEPLOY_NO_CANDIDATE;
        if (candidate_) {
            const auto &before = current();
            if (const auto status = route(stable_, candidate_, share); status != ATTO_DEPLOY_OK)
                return status;
            const auto &after = current();
            members([&](size_t i, const Descriptor *) {
                if (before.code(i) != after.code(i))
                    ++(after.code(i) == after.candidate ? routing.moved_to_candidate : routing.moved_to_stable);
            });
        }
        share_ = share;
        ++epoch_;
        return ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 promote() {
        if (!candidate_)
            return ATTO_DEPLOY_NO_CANDIDATE;
        if (share_ != whole)
            return ATTO_DEPLOY_BUSY;
        if (const auto status = route(candidate_, candidate_, 0); status != ATTO_DEPLOY_OK)
            return status;
        stable_ = candidate_;
        return settled();
    }
    AttoDeployStatusV1 abort() {
        return !candidate_ ? ATTO_DEPLOY_NO_CANDIDATE : share_ ? ATTO_DEPLOY_BUSY : settled();
    }
    AttoDeployStatusV1 run(const AttoDeployRequestV1 &request, AttoDeployRoutingReceiptV1 &routing) {
        switch (request.kind) {
        case ATTO_DEPLOY_OP_CANARY_START:
            return refuse(ATTO_DEPLOY_INVALID_ARGUMENT, "an HTTP actor counts no failures yet, so nothing could stop the canary: use traffic");
        case ATTO_DEPLOY_OP_CANARY_CANCEL:
        case ATTO_DEPLOY_OP_CANARY_CONTINUE:
            return ATTO_DEPLOY_NO_CANDIDATE;
        default:
            break;
        }
        if (request.expected_epoch != epoch_)
            return ATTO_DEPLOY_STALE_EPOCH;
        return request.kind == ATTO_DEPLOY_OP_STAGE         ? stage(request)
               : request.kind == ATTO_DEPLOY_OP_SET_TRAFFIC ? traffic(request.candidate_bps, routing)
               : request.kind == ATTO_DEPLOY_OP_PROMOTE     ? promote()
                                                            : abort();
    }
    // The callers are C, so nothing may be thrown through them.
    static AttoDeployStatusV1 run(void *target, const AttoDeployRequestV1 *request, AttoDeployRoutingReceiptV1 *routing) {
        auto &deploy = self(target);
        auto status = ATTO_DEPLOY_RESOURCE_LIMIT;
        try {
            status = deploy.run(*request, *routing);
        } catch (const std::exception &) {
        }
        AttoDeployHealthReportV1 now;
        (void)health(target, &now);
        routing->routing_epoch = deploy.epoch_;
        routing->candidate_bps = deploy.share_;
        routing->members = now.stable_members + now.candidate_members;
        routing->on_candidate = now.candidate_members;
        return status;
    }
    static AttoActorImageV1 *handle(const Image &image) {
        return reinterpret_cast<AttoActorImageV1 *>(const_cast<Image *>(&image));
    }
    static AttoDeployStatusV1 load(void *target, const char *path, const uint8_t sha256[32], const char *, AttoActorImageV1 **image,
                                   uint64_t *id) {
        auto &deploy = self(target);
        deploy.reason_ = "";
        try {
            constexpr char digits[] = "0123456789abcdef";
            std::string text;
            for (size_t i = 0; i < 32; ++i)
                (text += digits[sha256[i] >> 4]) += digits[sha256[i] & 15];
            // Images stay loaded, so going back and forth takes each of them once.
            bool fits = false;
            *id = 0;
            for (const auto &each : deploy.owner_.images_)
                if (each.sha256 == text && deploy.owner_.code(deploy.type_, each.id, fits))
                    *id = each.id;
            if (!*id)
                if (const int status = deploy.owner_.load(text, path, *id, &deploy.type_.name); status != ATTO_UPGRADE_OK)
                    return static_cast<AttoDeployStatusV1>(status);
            *image = handle(*deploy.image(*id));
            return ATTO_DEPLOY_OK;
        } catch (const std::exception &) {
            return ATTO_DEPLOY_RESOURCE_LIMIT;
        }
    }
    static AttoDeployStatusV1 retire(void *, AttoActorImageV1 *) { return ATTO_DEPLOY_BUSY; }
    static uint64_t epoch(void *target) { return self(target).epoch_; }
    static AttoDeployStatusV1 health(void *target, AttoDeployHealthReportV1 *out) {
        const auto &deploy = self(target);
        const auto &wanted = deploy.current();
        *out = {};
        deploy.members([&](size_t i, const Descriptor *) {
            ++(deploy.share_ && wanted.code(i) == wanted.candidate ? out->candidate_members : out->stable_members);
        });
        return ATTO_DEPLOY_OK;
    }
    static AttoDeployStatusV1 tick(void *, uint64_t, AttoCanaryReportV1 *out) {
        *out = {};
        return ATTO_DEPLOY_NO_CANDIDATE;
    }
    static void drain(void *target, AttoDeployDrainReportV1 *out) {
        const auto &wanted = self(target).current();
        *out = {};
        self(target).members([&](size_t i, const Descriptor *code) { out->draining += code && code != wanted.code(i); });
    }
    static const char *reason(void *target) { return self(target).reason_; }
    static AttoDeployStatusV1 issue(void *target, AttoDeployOperationIdV1 *out) {
        return atto_deploy_receipts_issue_v1(&self(target).receipts_, out);
    }
    static AttoDeployStatusV1 submit(void *target, AttoDeployOperationIdV1 id, const AttoDeployRequestV1 *request,
                                     AttoDeployOperationReceiptV1 *out) {
        self(target).reason_ = "";
        return atto_deploy_receipts_submit_v1(&self(target).receipts_, id, request, run, target, out);
    }
    static AttoDeployStatusV1 status(void *target, AttoDeployOperationIdV1 id, AttoDeployOperationReceiptV1 *out) {
        self(target).reason_ = "";
        return atto_deploy_receipts_status_v1(&self(target).receipts_, id, out);
    }

  public:
    // By name: an entry that the interface gains later stays NULL, "not offered here".
    static constexpr AttoDeployTargetV1 operations = [] {
        AttoDeployTargetV1 target{};
        target.load = load;
        target.retire = retire;
        target.epoch = epoch;
        target.health = health;
        target.canary_tick = tick;
        target.issue = issue;
        target.submit = submit;
        target.status = status;
        target.reason = reason;
        target.drain = drain;
        return target;
    }();
    Deploy(HttpActorUpgrades &owner, HttpActorType &type) : owner_(owner), type_(type) {
        if (atto_deploy_receipts_open_v1(&receipts_) != ATTO_DEPLOY_OK)
            throw std::runtime_error("no random number for the actor control socket");
    }
};
HttpActorUpgrades::HttpActorUpgrades(std::vector<Descriptor> program) {
    const auto count = program.size();
    images_.push_back({1, std::string(64, '0'), std::move(program), state_texts(atto_source_http_state_table_v1, count)});
    for (const auto &d : images_.front().descriptors) {
        rollouts_.push_back({&d, &d, 1, 1, 0, 0, 0});
        auto &type = types_.emplace_back();
        type.name = name_of(d);
        type.rollout.store(&rollouts_.back(), std::memory_order_release);
    }
}
HttpActorUpgrades::~HttpActorUpgrades() { stop(); }
HttpActorType *HttpActorUpgrades::type(std::string_view name) noexcept {
    for (auto &each : types_)
        if (each.name == name)
            return &each;
    return nullptr;
}
int HttpActorUpgrades::load(const std::string &sha256, const std::string &path, uint64_t &id, const std::string *type) {
    uint8_t digest[32];
    if (sha256.size() != 64)
        return ATTO_UPGRADE_INVALID_ARGUMENT;
    for (size_t i = 0; i < 32; ++i) {
        const auto [end, code] = std::from_chars(&sha256[2 * i], &sha256[2 * i] + 2, digest[i], 16);
        if (code != std::errc{} || end != &sha256[2 * i] + 2)
            return ATTO_UPGRADE_INVALID_ARGUMENT;
    }
    if (images_.size() >= most_images)
        return ATTO_UPGRADE_RESOURCE_LIMIT;
    void *library = atto_image_open_verified_v1(path.c_str(), digest);
    if (!library)
        return ATTO_UPGRADE_INVALID_ARTIFACT;
    const auto count = reinterpret_cast<uint64_t (*)()>(dlsym(library, "oreslang_source_http_actor_count"));
    const auto describe = reinterpret_cast<int32_t (*)(uint64_t, uint64_t, Descriptor *)>(dlsym(library, "oreslang_source_http_actor_descriptor"));
    const auto *states = static_cast<const AttoSourceHttpStateV1 *>(dlsym(library, "atto_source_http_state_table_v1"));
    try {
        if (!count || !describe || !states)
            throw std::invalid_argument("not an HTTP actor image");
        auto inventory = read_http_actor_descriptors(count, describe);
        const auto size = inventory.size();
        if (type && std::none_of(inventory.begin(), inventory.end(), [&](const auto &d) { return name_of(d) == *type; }))
            throw std::invalid_argument("no actor of this type");
        id = images_.back().id + 1;
        images_.push_back({id, sha256, std::move(inventory), state_texts(states, size)});
        return ATTO_UPGRADE_OK;
    } catch (const std::invalid_argument &) {
        (void)dlclose(library);
        return ATTO_UPGRADE_INVALID_ARTIFACT;
    }
}
int HttpActorUpgrades::rollout(const std::vector<std::string> &request, uint64_t &generation) {
    uint64_t stable = 0, candidate = 0, share = 0, salt = 0, expected = 0;
    if (request.size() != 7 || !number(request[1], stable) || !number(request[2], candidate) || !number(request[3], share) ||
        !number(request[4], salt) || !number(request[5], expected) || share > whole)
        return ATTO_UPGRADE_INVALID_ARGUMENT;
    auto *type = this->type(request[6]);
    if (!type)
        return ATTO_UPGRADE_BAD_MEMBER;
    const auto &current = *type->rollout.load(std::memory_order_acquire);
    if (current.generation != expected)
        return ATTO_UPGRADE_STALE_GENERATION;
    const int status = rollout(*type, stable, candidate, share, salt);
    if (status == ATTO_UPGRADE_OK)
        generation = expected + 1;
    return status;
}
const Descriptor *HttpActorUpgrades::code(const HttpActorType &type, uint64_t id, bool &fits) const noexcept {
    const auto &program = images_.front();
    size_t own = 0;
    while (name_of(program.descriptors[own]) != type.name)
        ++own;
    const auto &was = program.descriptors[own];
    for (const auto &image : images_)
        for (size_t i = 0; image.id == id && i < image.descriptors.size(); ++i)
            if (const auto &d = image.descriptors[i]; name_of(d) == type.name) {
                // Code changes, and nothing else. The actor keeps its heap, its scheduling
                // and its lifetime, so both versions must agree on them.
                fits = d.execution_domain == was.execution_domain && d.unary == was.unary && d.receive_mode == was.receive_mode &&
                       d.terminal == was.terminal && d.heap_slots == was.heap_slots && image.states[i] == program.states[own] &&
                       image.states[i].find('?') == std::string_view::npos;
                return &d;
            }
    return nullptr;
}
int HttpActorUpgrades::rollout(HttpActorType &type, uint64_t stable, uint64_t candidate, uint64_t share, uint64_t salt) {
    if (rollouts_.size() >= most_rollouts)
        return ATTO_UPGRADE_RESOURCE_LIMIT;
    bool fits[2] = {};
    const Descriptor *found[2] = {code(type, stable, fits[0]), code(type, candidate, fits[1])};
    if (!found[0] || !found[1])
        return ATTO_UPGRADE_BAD_MEMBER;
    if (!fits[0] || !fits[1])
        return ATTO_UPGRADE_INCOMPATIBLE;
    const auto generation = type.rollout.load(std::memory_order_acquire)->generation + 1;
    rollouts_.push_back({found[0], found[1], stable, candidate, share, salt, generation});
    type.rollout.store(&rollouts_.back(), std::memory_order_release);
    return ATTO_UPGRADE_OK;
}
std::string HttpActorUpgrades::answer(const std::string &request) {
    std::vector<std::string> words;
    std::istringstream text(request);
    for (std::string word; words.size() < 2 && text >> word;)
        words.push_back(word);
    if (words.empty())
        return failure(ATTO_UPGRADE_INVALID_ARGUMENT);
    uint64_t value = 0;
    if (words[0] == "load") {
        // The path is the rest of the line and may hold spaces.
        std::string path;
        text >> std::ws;
        std::getline(text, path);
        const int status = words.size() < 2 || path.empty() ? static_cast<int>(ATTO_UPGRADE_INVALID_ARGUMENT) : load(words[1], path, value);
        return status == ATTO_UPGRADE_OK ? "ok image=" + std::to_string(value) + "\n" : failure(status);
    }
    for (std::string word; words.size() < 8 && text >> word;)
        words.push_back(word);
    if (words[0] == "rollout") {
        const int status = rollout(words, value);
        return status == ATTO_UPGRADE_OK ? "ok generation=" + std::to_string(value) + "\n" : failure(status);
    }
    std::string result;
    if (words[0] == "images" && words.size() == 1) {
        for (const auto &image : images_)
            result += "image " + std::to_string(image.id) + " " + image.sha256 + "\n";
        return result + "ok\n";
    }
    if (words[0] == "rollouts" && words.size() == 1) {
        for (const auto &type : types_) {
            const auto &r = *type.rollout.load(std::memory_order_acquire);
            result += "rollout stable=" + std::to_string(r.stable_image) + " candidate=" + std::to_string(r.candidate_image) +
                      " share=" + std::to_string(r.share) + " salt=" + std::to_string(r.salt) +
                      " generation=" + std::to_string(r.generation) + " " + type.name + "\n";
        }
        return result + "ok\n";
    }
    if (words[0] == "progress" && words.size() == 2) {
        const auto *type = this->type(words[1]);
        if (!type)
            return failure(ATTO_UPGRADE_BAD_MEMBER);
        const auto &r = *type->rollout.load(std::memory_order_acquire);
        size_t moved = 0, waiting = 0;
        for (size_t i = 0; i < slots_.size(); ++i)
            if (const auto *code = slots_[i]->code.load(std::memory_order_acquire);
                code && slots_[i]->type.load(std::memory_order_acquire) == type)
                ++(code == r.code(i) ? moved : waiting);
        return "ok generation=" + std::to_string(r.generation) + " moved=" + std::to_string(moved) +
               " waiting=" + std::to_string(waiting) + " failed=0 other=0\n";
    }
    return failure(ATTO_UPGRADE_INVALID_ARGUMENT);
}
void HttpActorUpgrades::serve(int socket, std::vector<HttpActorSlot *> slots) {
    int kind = 0;
    socklen_t size = sizeof kind;
    if (::getsockopt(socket, SOL_SOCKET, SO_TYPE, &kind, &size) || kind != SOCK_STREAM || ::pipe(stop_.data()))
        throw std::invalid_argument("the actor control descriptor is not a stream socket");
#ifdef SO_NOSIGPIPE
    const int one = 1;
    (void)::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    socket_ = socket;
    slots_ = std::move(slots);
    operator_ = std::thread([this] { run(); });
}
void HttpActorUpgrades::serve_deploys(const std::string &path, const std::string &service, std::vector<HttpActorSlot *> slots) {
    const auto status = service.empty() ? atto_deploy_control_open_v1(path.c_str(), &control_)
                                        : atto_deploy_control_open_service_v1(service.c_str(), &control_);
    if (status != ATTO_DEPLOY_OK)
        throw std::runtime_error(service.empty() ? "--actor-control-socket needs an unused absolute path in a directory that only this user can enter"
                                                 : "--actor-control-service needs a name of up to 48 characters (a-z, 0-9, '.', '_', '-') whose "
                                                   "directory only this user can enter and no other process holds");
    slots_ = std::move(slots);
    for (auto &type : types_) {
        deploys_.push_back(std::make_unique<Deploy>(*this, type));
        if (atto_deploy_control_add_target_v1(control_, type.name.c_str(), type.name.c_str(), &Deploy::operations, deploys_.back().get()) != ATTO_DEPLOY_OK)
            throw std::runtime_error("actor " + type.name + " cannot be deployed to: 64 types at most, with names of up to 63 letters, digits, dots and _");
    }
    operator_ = std::thread([this] {
        while (!stopping_.load(std::memory_order_acquire))
            if (atto_deploy_control_poll_v1(control_, 100) < 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
    });
}
void HttpActorUpgrades::stop() {
    if (control_) {
        stopping_.store(true, std::memory_order_release);
        if (operator_.joinable())
            operator_.join();
        (void)atto_deploy_control_close_v1(control_);
        control_ = nullptr;
        return;
    }
    if (!operator_.joinable())
        return;
    (void)::close(stop_[1]);
    (void)::shutdown(socket_, SHUT_RDWR);
    operator_.join();
    (void)::close(stop_[0]);
    (void)::close(socket_);
}
void HttpActorUpgrades::run() {
    std::string input;
    for (;;) {
        pollfd waits[2] = {{socket_, POLLIN, 0}, {stop_[0], POLLIN, 0}};
        if (::poll(waits, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        char bytes[1024];
        const auto count = waits[1].revents ? 0 : ::recv(socket_, bytes, sizeof bytes, 0);
        if (count < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (count <= 0)
            return;
        input.append(bytes, static_cast<size_t>(count));
        for (size_t end; (end = input.find('\n')) != std::string::npos; input.erase(0, end + 1)) {
            const auto output = answer(input.substr(0, end));
#ifdef MSG_NOSIGNAL
            constexpr int flags = MSG_NOSIGNAL;
#else
            constexpr int flags = 0;
#endif
            for (size_t at = 0; at < output.size();) {
                const auto sent = ::send(socket_, output.data() + at, output.size() - at, flags);
                if (sent <= 0 && errno != EINTR)
                    return;
                at += sent > 0 ? static_cast<size_t>(sent) : 0;
            }
        }
        if (input.size() > most_request)
            return;
    }
}
} // namespace oreslang::runtime
