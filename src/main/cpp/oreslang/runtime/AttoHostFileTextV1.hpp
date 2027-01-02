#pragma once
// Whole files as texts through the host's file broker, for std.fs. A program has the same limits and the same errors in a
// process of its own as in a TenantVM.
#include "atto/host_fs_broker.h"
#include <cerrno>
#include <cstdint>
#include <string>

namespace atto::runtime::files {
constexpr std::size_t max_bytes = ATTO_FS_MAX_BYTES;

struct Outcome {
    std::string text;
    const char *error = nullptr; // the name of an FsErrorKind of std.fs
};
inline Outcome failed(const char *error) {
    return {"", error};
}
inline const char *kind_of(int error) { // the broker's errors are negative
    switch (-error) {
    case ENOENT: case ENOTDIR: return "not_found";
    case EINVAL: case ENAMETOOLONG: return "invalid_path";
    case EISDIR: return "not_file";
    case EACCES: case EPERM: case ELOOP: case EXDEV: case EROFS: return "permission_denied";
    case EFBIG: case ENOSPC: case EDQUOT: case ENOMEM: return "resource_limit";
    default: return "io_error";
    }
}
// A path as the broker takes it, or false.
inline bool plain_path(std::string &path) {
    if (path.compare(0, 2, "./") == 0)
        path.erase(0, 2);
    return path.find('\0') == std::string::npos;
}
template <typename Valid>
Outcome read_text(atto_fs_broker &broker, std::uint64_t tenant, std::uint64_t generation, std::string path, Valid valid_utf8) {
    if (!plain_path(path))
        return failed("invalid_path");
    Outcome out;
    out.text.resize(max_bytes);
    std::size_t length = 0;
    const int error = atto_fs_broker_read(&broker, tenant, generation, path.c_str(),
                                          reinterpret_cast<unsigned char *>(&out.text[0]), out.text.size(), &length);
    if (error)
        return failed(kind_of(error));
    out.text.resize(length);
    out.text.shrink_to_fit();
    return valid_utf8(out.text) ? out : failed("invalid_utf8");
}
// Replaces the whole file, or changes nothing.
inline Outcome write_text(atto_fs_broker &broker, std::uint64_t tenant, std::uint64_t generation, std::string path,
                          const std::string &text) {
    if (!plain_path(path))
        return failed("invalid_path");
    if (text.size() > max_bytes)
        return failed("resource_limit");
    const int error = atto_fs_broker_write(&broker, tenant, generation, path.c_str(),
                                           reinterpret_cast<const unsigned char *>(text.data()), text.size());
    return error ? failed(kind_of(error)) : Outcome{};
}
} // namespace atto::runtime::files
