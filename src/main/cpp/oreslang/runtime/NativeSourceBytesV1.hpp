#pragma once
#include "NativeSourceBytesV1.h"
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <vector>

namespace ores::source_bytes {
inline constexpr std::size_t max_value_bytes = 1024 * 1024;
inline constexpr std::size_t max_region_bytes = 16 * 1024 * 1024;
inline constexpr std::size_t max_region_handles = 65536;
struct Blob {
    explicit Blob(std::vector<std::uint8_t> bytes);
    ~Blob();
    Blob(const Blob &) = delete;
    Blob &operator=(const Blob &) = delete;
    const std::vector<std::uint8_t> bytes;
};
using Storage = std::shared_ptr<const Blob>;
Storage create(std::vector<std::uint8_t> bytes);
class Region {
    std::map<int64_t, Storage> values_;
    std::size_t bytes_ = 0;

  public:
    Region() = default;
    ~Region();
    Region(Region &&other) noexcept;
    Region &operator=(Region &&other) noexcept;
    Region(const Region &) = delete;
    Region &operator=(const Region &) = delete;
    Storage view(int64_t handle) const;
    bool insert(const Storage &value, int64_t &out);
    bool close(int64_t handle);
    bool take(int64_t handle, int64_t &out);
    bool consume(const std::set<int64_t> &handles);
    void clear() noexcept;
};
/* Only trusted scheduler turn entry creates a binding; generated guest code
 * uses checked handle operations and cannot select an allocation owner. */
class Scope {
    Region *previous_;

  public:
    explicit Scope(Region &region) noexcept;
    ~Scope();
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;
};
Region *current() noexcept;
} // namespace ores::source_bytes
