#pragma once
#include "oreslang/runtime/AttoDeployControlV1.h"
#include "oreslang/runtime/NativeSourceHttpSupervisorV1.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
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
    // Serves `atto-deploy` instead, at a socket that only this user can open.
    // Either an absolute path, or the name of a service. Throws if it cannot.
    void serve_deploys(const std::string &path, const std::string &service, std::vector<HttpActorSlot *> slots);
    void stop();

  private:
    class Deploy; // what the control protocol acts on: the actors of one type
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
    AttoDeployControlV1 *control_ = nullptr;
    std::vector<std::unique_ptr<Deploy>> deploys_; // outlive control_
    std::atomic<bool> stopping_{false};

    std::string answer(const std::string &request);
    int load(const std::string &sha256, const std::string &path, uint64_t &id, const std::string *type = nullptr);
    int rollout(const std::vector<std::string> &request, uint64_t &generation);
    int rollout(HttpActorType &type, uint64_t stable, uint64_t candidate, uint64_t share, uint64_t salt);
    // The code of a type in an image, or null, and whether its actors can run it.
    const OresSourceHttpActorDescriptorV1 *code(const HttpActorType &type, uint64_t image, bool &fits) const noexcept;
    void run();
};
} // namespace oreslang::runtime
