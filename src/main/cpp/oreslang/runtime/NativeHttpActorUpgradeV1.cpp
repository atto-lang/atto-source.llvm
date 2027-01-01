#include "oreslang/runtime/NativeHttpActorUpgradeV1.hpp"
#include "oreslang/runtime/AttoImageFileV1.h"
#include "oreslang/runtime/AttoSourceActorUpgradeV1.h"
#include "oreslang/runtime/NativeSourceHttpDescriptorsV1.hpp"
#include <cerrno>
#include <charconv>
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
int HttpActorUpgrades::load(const std::string &sha256, const std::string &path, uint64_t &id) {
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
    if (rollouts_.size() >= most_rollouts)
        return ATTO_UPGRADE_RESOURCE_LIMIT;
    const Descriptor *found[2] = {};
    std::string_view states[2];
    const uint64_t ids[2] = {stable, candidate};
    for (size_t side = 0; side < 2; ++side)
        for (const auto &image : images_)
            for (size_t i = 0; image.id == ids[side] && i < image.descriptors.size(); ++i)
                if (name_of(image.descriptors[i]) == type->name) {
                    found[side] = &image.descriptors[i];
                    states[side] = image.states[i];
                }
    if (!found[0] || !found[1])
        return ATTO_UPGRADE_BAD_MEMBER;
    // Code changes, and nothing else. The actor keeps its heap, its scheduling
    // and its lifetime, so both versions must agree on them.
    for (const auto *d : {found[0], found[1]})
        if (d->execution_domain != current.stable->execution_domain || d->unary != current.stable->unary ||
            d->receive_mode != current.stable->receive_mode || d->terminal != current.stable->terminal ||
            d->heap_slots != current.stable->heap_slots)
            return ATTO_UPGRADE_INCOMPATIBLE;
    const auto &program = images_.front();
    for (size_t i = 0; i < program.descriptors.size(); ++i)
        if (name_of(program.descriptors[i]) == type->name)
            for (const auto state : states)
                if (state != program.states[i] || state.find('?') != std::string_view::npos)
                    return ATTO_UPGRADE_INCOMPATIBLE;
    rollouts_.push_back({found[0], found[1], stable, candidate, share, salt, expected + 1});
    type->rollout.store(&rollouts_.back(), std::memory_order_release);
    generation = expected + 1;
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
void HttpActorUpgrades::stop() {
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
