#pragma once
#include "oreslang/runtime/NativeSourceHttpSupervisorV1.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// Hot upgrade of the HTTP actors of a running server. An actor image is a
// second compiled guest, linked by scripts/build-actor-image.sh. Loading one
// runs none of it. See docs/http-actor-hot-upgrade-v1.md.
namespace oreslang::runtime {

// Which code the actors of one type should run. Immutable once published, and
// kept until the process ends, like the images that it points into.
struct HttpActorRollout final {
    const OresSourceHttpActorDescriptorV1 *stable, *candidate;
    uint64_t stable_image, candidate_image, share, salt, generation;
    const OresSourceHttpActorDescriptorV1 *code(uint64_t actor) const noexcept;
};
struct HttpActorType final {
    std::string name;
    std::atomic<const HttpActorRollout *> rollout{nullptr};
};
// What the operator can see of one actor. The server writes it.
struct HttpActorSlot final {
    std::atomic<const HttpActorType *> type{nullptr};
    // Code of its latest receive, or null before the first and after the last.
    std::atomic<const OresSourceHttpActorDescriptorV1 *> code{nullptr};
};

class HttpActorUpgrades final {
  public:
    explicit HttpActorUpgrades(std::vector<OresSourceHttpActorDescriptorV1> program);
    ~HttpActorUpgrades();
    HttpActorUpgrades(const HttpActorUpgrades &) = delete;
    HttpActorUpgrades &operator=(const HttpActorUpgrades &) = delete;

    HttpActorType *type(std::string_view name) noexcept;
    // Serves the operator at the other end of a stream socket. Takes the
    // socket, and runs on a thread of its own because loading code can block.
    void serve(int socket, std::vector<HttpActorSlot *> slots);
    void stop();

  private:
    struct Image {
        uint64_t id;
        std::string sha256;
        std::vector<OresSourceHttpActorDescriptorV1> descriptors;
        std::vector<std::string_view> states;
    };
    std::deque<Image> images_;
    std::deque<HttpActorType> types_;
    std::deque<HttpActorRollout> rollouts_;
    std::vector<HttpActorSlot *> slots_;
    std::thread operator_;
    int socket_ = -1;
    std::array<int, 2> stop_{-1, -1};

    std::string answer(const std::string &request);
    int load(const std::string &sha256, const std::string &path, uint64_t &id);
    int rollout(const std::vector<std::string> &request, uint64_t &generation);
    void run();
};
} // namespace oreslang::runtime
