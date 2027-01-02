#include "NativeSourceBytesV1.hpp"
#include "NativeStringRegionInternal.h"
#include <algorithm>
#include <atomic>
#include <stdexcept>
#include <utility>

namespace ores::source_bytes {
namespace {
constexpr std::size_t max_process_bytes = 256 * 1024 * 1024;
constexpr std::size_t max_process_handles = 262144;
std::atomic<std::size_t> live_handles{0};
std::atomic<std::size_t> live_backing_bytes{0};
std::atomic<int64_t> next_handle{1};
thread_local Region *active = nullptr;
bool reserve_backing(std::size_t bytes) {
    auto used = live_backing_bytes.load(std::memory_order_relaxed);
    while (bytes <= max_process_bytes - used) {
        if (live_backing_bytes.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed))
            return true;
    }
    return false;
}
bool reserve_handle() {
    auto used = live_handles.load(std::memory_order_relaxed);
    while (used < max_process_handles) {
        if (live_handles.compare_exchange_weak(used, used + 1, std::memory_order_relaxed))
            return true;
    }
    return false;
}
int64_t fresh_handle() {
    auto value = next_handle.load(std::memory_order_relaxed);
    while (value < INT64_MAX) {
        if (next_handle.compare_exchange_weak(value, value + 1, std::memory_order_relaxed))
            return value;
    }
    return 0;
}
} // namespace
Blob::Blob(std::vector<std::uint8_t> value) : bytes(std::move(value)) {
    if (bytes.size() > max_value_bytes || bytes.capacity() > max_value_bytes || !reserve_backing(bytes.capacity()))
        throw std::length_error("Bytes backing quota");
}
Blob::~Blob() { live_backing_bytes.fetch_sub(bytes.capacity(), std::memory_order_relaxed); }
Storage create(std::vector<std::uint8_t> bytes) {
    try {
        return std::make_shared<const Blob>(std::move(bytes));
    } catch (const std::exception &) {
        return {};
    }
}
Region::~Region() { clear(); }
void Region::clear() noexcept {
    live_handles.fetch_sub(values_.size(), std::memory_order_relaxed);
    values_.clear();
    bytes_ = 0;
}
Region::Region(Region &&other) noexcept : bytes_(std::exchange(other.bytes_, 0)) { values_.swap(other.values_); }
Region &Region::operator=(Region &&other) noexcept {
    if (this != &other) {
        clear();
        values_.swap(other.values_);
        bytes_ = std::exchange(other.bytes_, 0);
    }
    return *this;
}
Storage Region::view(int64_t handle) const {
    const auto found = values_.find(handle);
    return found == values_.end() ? Storage{} : found->second;
}
bool Region::insert(const Storage &value, int64_t &out) {
    if (!value || values_.size() >= max_region_handles || value->bytes.size() > max_region_bytes - bytes_)
        return false;
    const auto handle = fresh_handle();
    if (!handle || !reserve_handle())
        return false;
    try {
        values_.emplace(handle, value);
    } catch (const std::bad_alloc &) {
        live_handles.fetch_sub(1, std::memory_order_relaxed);
        return false;
    }
    bytes_ += value->bytes.size();
    out = handle;
    return true;
}
bool Region::close(int64_t handle) {
    const auto found = values_.find(handle);
    if (found == values_.end())
        return false;
    bytes_ -= found->second->bytes.size();
    values_.erase(found);
    live_handles.fetch_sub(1, std::memory_order_relaxed);
    return true;
}
bool Region::take(int64_t handle, int64_t &out) {
    const auto found = values_.find(handle);
    if (found == values_.end())
        return false;
    const auto next = fresh_handle();
    if (!next)
        return false;
    try {
        values_.emplace(next, found->second);
    } catch (const std::bad_alloc &) {
        return false;
    }
    values_.erase(found);
    out = next;
    return true;
}
bool Region::consume(const std::set<int64_t> &handles) {
    for (const auto handle : handles)
        if (!values_.count(handle))
            return false;
    for (const auto handle : handles)
        (void)close(handle);
    return true;
}
Scope::Scope(Region &region) noexcept : previous_(active) { active = &region; }
Scope::~Scope() { active = previous_; }
Region *current() noexcept { return active; }
} // namespace ores::source_bytes

namespace {
using namespace ores::source_bytes;
Storage view(int64_t handle) {
    auto *owner = current();
    return owner ? owner->view(handle) : Storage{};
}
int32_t publish(const Storage &value, int64_t *out) {
    auto *owner = current();
    return owner && out && owner->insert(value, *out);
}
int32_t publish_vector(std::vector<uint8_t> bytes, int64_t *out) { return publish(create(std::move(bytes)), out); }
} // namespace
extern "C" int32_t ores_source_bytes_empty(int64_t *out) { return publish_vector({}, out); }
extern "C" int32_t ores_source_bytes_from_string(int64_t string, int64_t *out) {
    const char *data = nullptr;
    std::size_t size = 0;
    if (!current() || !out || !ores_string_region_view(string, &data, &size) || size > max_value_bytes)
        return 0;
    try {
        std::vector<uint8_t> bytes;
        if (size)
            bytes.assign(data, data + size);
        return publish_vector(std::move(bytes), out);
    } catch (const std::bad_alloc &) {
        return 0;
    }
}
extern "C" int32_t ores_source_bytes_from_list(const int64_t *values, uint64_t count, int64_t *out) {
    if (!current() || !out || (!values && count) || count > max_value_bytes)
        return 0;
    try {
        std::vector<uint8_t> bytes;
        bytes.reserve(count);
        for (uint64_t i = 0; i < count; ++i) {
            if (values[i] < 0 || values[i] > 255)
                return 0;
            bytes.push_back(static_cast<uint8_t>(values[i]));
        }
        return publish_vector(std::move(bytes), out);
    } catch (const std::bad_alloc &) {
        return 0;
    }
}
extern "C" int32_t ores_source_bytes_size(int64_t handle, int64_t *out) {
    const auto bytes = view(handle);
    if (!bytes || !out)
        return 0;
    *out = static_cast<int64_t>(bytes->bytes.size());
    return 1;
}
extern "C" int32_t ores_source_bytes_byte_at(int64_t handle, int64_t index, int64_t *out) {
    const auto bytes = view(handle);
    if (!bytes || !out || index < 0 || static_cast<uint64_t>(index) >= bytes->bytes.size())
        return 0;
    *out = bytes->bytes[static_cast<size_t>(index)];
    return 1;
}
extern "C" int32_t ores_source_bytes_index_of(int64_t handle, int64_t byte, int64_t from, int64_t *out) {
    const auto bytes = view(handle);
    if (!bytes || !out || byte < 0 || byte > 255 || from < 0 || static_cast<uint64_t>(from) > bytes->bytes.size())
        return 0;
    const auto found = std::find(bytes->bytes.begin() + from, bytes->bytes.end(), static_cast<uint8_t>(byte));
    *out = found == bytes->bytes.end() ? -1 : found - bytes->bytes.begin();
    return 1;
}
extern "C" int32_t ores_source_bytes_slice(int64_t handle, int64_t start, int64_t end, int64_t *out) {
    const auto bytes = view(handle);
    if (!bytes || !out || start < 0 || end < start || static_cast<uint64_t>(end) > bytes->bytes.size())
        return 0;
    try {
        return publish_vector({bytes->bytes.begin() + start, bytes->bytes.begin() + end}, out);
    } catch (const std::bad_alloc &) {
        return 0;
    }
}
extern "C" int32_t ores_source_bytes_concat(int64_t left, int64_t right, int64_t *out) {
    const auto a = view(left), b = view(right);
    if (!a || !b || !out || b->bytes.size() > max_value_bytes - a->bytes.size())
        return 0;
    try {
        std::vector<uint8_t> value;
        value.reserve(a->bytes.size() + b->bytes.size());
        value.insert(value.end(), a->bytes.begin(), a->bytes.end());
        value.insert(value.end(), b->bytes.begin(), b->bytes.end());
        return publish_vector(std::move(value), out);
    } catch (const std::bad_alloc &) {
        return 0;
    }
}
extern "C" int32_t ores_source_bytes_equals(int64_t left, int64_t right, int64_t *out) {
    const auto a = view(left), b = view(right);
    if (!a || !b || !out)
        return 0;
    *out = a == b || a->bytes == b->bytes;
    return 1;
}
extern "C" int32_t ores_source_bytes_copy(int64_t handle, int64_t *out) { return publish(view(handle), out); }
extern "C" int32_t ores_source_bytes_take(int64_t handle, int64_t *out) {
    auto *owner = current();
    return owner && out && owner->take(handle, *out);
}
extern "C" int32_t ores_source_bytes_close(int64_t handle) {
    auto *owner = current();
    return owner && owner->close(handle);
}
extern "C" int32_t ores_source_bytes_join(const int64_t *parts, uint64_t count, int64_t *out) {
    auto *owner = current();
    if (!owner || !out || (!parts && count) || count > max_region_handles)
        return 0;
    try {
        std::set<int64_t> handles;
        std::vector<Storage> pieces;
        std::size_t size = 0;
        pieces.reserve(count);
        for (uint64_t i = 0; i < count; ++i) {
            const auto part = owner->view(parts[i]);
            if (!part || !handles.insert(parts[i]).second || part->bytes.size() > max_value_bytes - size)
                return 0;
            size += part->bytes.size();
            pieces.push_back(part);
        }
        std::vector<uint8_t> value;
        value.reserve(size);
        for (const auto &part : pieces)
            value.insert(value.end(), part->bytes.begin(), part->bytes.end());
        int64_t joined = 0;
        if (!owner->insert(create(std::move(value)), joined))
            return 0;
        if (!owner->consume(handles)) {
            (void)owner->close(joined);
            return 0;
        }
        *out = joined;
        return 1;
    } catch (const std::bad_alloc &) {
        return 0;
    }
}
