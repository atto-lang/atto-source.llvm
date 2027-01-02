#pragma once
// Makes a processor forget what one tenant taught it about branches, before the next tenant runs there.
//
// Linux does that between processes, but not between threads of one process, and a program cannot do it itself. So it needs
// the small kernel module in tools/tenant-vm/kernel, and is not available without it.
//
// What was learned belongs to a processor and not to a thread, and two hardware threads of one core can share it. So each
// carrier gets a core that no other carrier of this process has, and stays on one processor of it. It flushes when the
// tenant is not the one that it ran last.
//
// It does nothing for the host's own code that runs after a guest on the same processor, or for other processes there.
#include "oreslang/runtime/TenantVm.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>
#if defined(__linux__)
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace oreslang::runtime::vm::internal {

// Of one host. The carriers only read it.
class PredictorFlush {
public:
    PredictorFlush() = default;
    PredictorFlush(const PredictorFlush&) = delete;
    PredictorFlush& operator=(const PredictorFlush&) = delete;
    ~PredictorFlush() { stop(); }

    // Opens the device and reserves a core for each carrier. Without both there is no flush at all.
    bool start(const char* device, std::uint32_t carriers) {
#if defined(__linux__)
        const int file = ::open(device, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (file < 0) return false;
        struct stat what {};
        if (fstat(file, &what) != 0 || !S_ISCHR(what.st_mode) || ioctl(file, kFlush, 0UL) != 0 || !reserve(carriers)) {
            ::close(file);
            return false;
        }
        file_ = file;
        return true;
#else
        (void)device, (void)carriers;
        return false;
#endif
    }
    bool active() const noexcept { return file_ >= 0; }

    // Called by a carrier, before it runs its first guest. The start fails if one of them cannot stay on its processor.
    bool stay(std::uint32_t carrier) const noexcept {
#if defined(__linux__)
        cpu_set_t one;
        CPU_ZERO(&one);
        CPU_SET(processors_[carrier], &one);
        return pthread_setaffinity_np(pthread_self(), sizeof one, &one) == 0 && sched_getcpu() == processors_[carrier];
#else
        (void)carrier;
        return false;
#endif
    }

    // Called by a carrier before a guest's turn. Nothing may run without the protection that the host was told it has.
    bool before_turn(std::uint32_t carrier, std::uint64_t tenant, std::uint64_t& last) const noexcept {
#if defined(__linux__)
        // Somebody outside can move a thread in spite of its wish, for example by changing the container's processors.
        if (sched_getcpu() != processors_[carrier]) give_up("a carrier was moved to another processor");
        if (tenant == last) return false;
        if (ioctl(file_, kFlush, 0UL) != 0) give_up("the flush failed");
        last = tenant;
        return true;
#else
        (void)carrier, (void)tenant, (void)last;
        return false;
#endif
    }

    void stop() noexcept {
#if defined(__linux__)
        if (file_ >= 0) ::close(file_);
#endif
        file_ = -1;
        std::lock_guard<std::mutex> lock(taken_mutex());
        for (const int processor : reserved_) taken()[static_cast<std::size_t>(processor)] = false;
        reserved_.clear();
        processors_.clear();
    }

private:
    static constexpr unsigned long kFlush = 0xA701; // ATTO_PREDICTOR_FLUSH in tools/tenant-vm/kernel/atto_predictor_flush.h

    [[noreturn]] static void give_up(const char* why) noexcept {
        std::fprintf(stderr, "TenantVmHost: %s, so one tenant could steer another\n", why);
        std::abort();
    }
    // Of every host in this process, because two hosts on one processor would not know of each other's tenants.
    static std::mutex& taken_mutex() {
        static std::mutex mutex;
        return mutex;
    }
    static std::vector<bool>& taken() {
        static std::vector<bool> processors;
        return processors;
    }
#if defined(__linux__)
    bool reserve(std::uint32_t carriers) {
        cpu_set_t allowed;
        if (sched_getaffinity(0, sizeof allowed, &allowed) != 0) return false;
        std::lock_guard<std::mutex> lock(taken_mutex());
        taken().resize(CPU_SETSIZE);
        std::vector<bool> after = taken();
        std::vector<int> mine, cores;
        for (int processor = 0; processor < CPU_SETSIZE && mine.size() < carriers; ++processor) {
            if (!CPU_ISSET(processor, &allowed) || after[static_cast<std::size_t>(processor)]) continue;
            const std::vector<int> core = core_of(processor);
            if (core.empty()) return false;
            for (const int sibling : core) after[static_cast<std::size_t>(sibling)] = true, cores.push_back(sibling);
            mine.push_back(processor);
        }
        if (mine.size() < carriers) return false;
        taken() = std::move(after);
        processors_ = std::move(mine);
        reserved_ = std::move(cores);
        return true;
    }
    // Every processor of its core, itself too. Empty if the kernel does not say so in a form we know, such as "0,64" or "0-1".
    static std::vector<int> core_of(int processor) {
        char path[96];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", processor);
        std::FILE* file = std::fopen(path, "re");
        if (!file) return {};
        std::vector<int> out;
        bool itself = false, good = true;
        for (int next = ','; good && next == ',';) {
            int first = -1;
            good = std::fscanf(file, "%d", &first) == 1;
            int last = first;
            next = std::fgetc(file);
            if (good && next == '-') {
                good = std::fscanf(file, "%d", &last) == 1;
                next = std::fgetc(file);
            }
            good = good && first >= 0 && first <= last && last < CPU_SETSIZE && (next == ',' || next == '\n' || next == EOF);
            for (int i = first; good && i <= last; ++i) out.push_back(i), itself |= i == processor;
        }
        std::fclose(file);
        return good && itself ? out : std::vector<int>{};
    }
#endif

    int file_ = -1;
    std::vector<int> processors_; // by carrier
    std::vector<int> reserved_;   // the same, with the other processors of their cores
};

} // namespace oreslang::runtime::vm::internal
