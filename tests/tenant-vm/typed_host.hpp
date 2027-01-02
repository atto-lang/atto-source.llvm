#pragma once
// What the tests of the services share: a host with one guest of typed actors, through the C API.
#include "oreslang/runtime/TenantVmCApi.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::_Exit(1);                                                              \
        }                                                                               \
    } while (0)
#define SAME(got, want) same(got, want, __LINE__)
inline void same(const std::string& got, const std::string& want, int line) {
    if (got == want) return;
    std::fprintf(stderr, "  FAIL line %d got %.300s\n      want %.300s\n", line, got.c_str(), want.c_str());
    std::_Exit(1);
}

using Bytes = std::vector<std::uint8_t>;

inline std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "(no file)";
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}
inline std::string field(const std::string& manifest, const std::string& name) {
    const std::string before = "\"" + name + "\": \"";
    const std::size_t at = manifest.find(before);
    CHECK(at != std::string::npos);
    return manifest.substr(at + before.size(), manifest.find('"', at + before.size()) - at - before.size());
}

struct TypedHost {
    OresVmCHost* host = ores_vm_c_host_new(2, 64);
    OresVmCGuest* guest;
    OresVmCTypes* types = nullptr;

    explicit TypedHost(const std::string& folder) {
        const std::string manifest = read_file(folder + "/manifest.json"), actors = read_file(folder + "/actors.json");
        const std::string sha256 = field(manifest, "sha256");
        guest = ores_vm_c_guest_load((folder + "/" + field(manifest, "library")).c_str(), sha256.c_str());
        CHECK(host && guest);
        std::uint64_t length = 0;
        CHECK(ores_vm_c_types_read(actors.data(), actors.size(), sha256.c_str(), &types, nullptr, 0, &length) == ORES_VM_C_VALUE_OK);
    }
    TypedHost(const TypedHost&) = delete;
    TypedHost& operator=(const TypedHost&) = delete;
    ~TypedHost() {
        ores_vm_c_types_free(types);
        ores_vm_c_host_free(host);
        ores_vm_c_guest_free(guest);
    }
    Bytes frame(std::uint32_t kind, const char* type, const std::string& json, const std::vector<OresVmCActor*>& actors = {}) {
        Bytes out(1 << 18);
        std::uint64_t length = 0;
        CHECK(ores_vm_c_to_frame_with(types, kind, type, json.data(), json.size(), actors.data(), static_cast<std::uint32_t>(actors.size()),
                                      out.data(), out.size(), &length) == ORES_VM_C_VALUE_OK);
        out.resize(length);
        return out;
    }
    void tell(OresVmCActor* to, std::uint32_t kind, const char* type, const std::string& json, const std::vector<OresVmCActor*>& actors = {}) {
        const Bytes bytes = frame(kind, type, json, actors);
        CHECK(ores_vm_c_tell(host, to, bytes.data(), static_cast<std::uint32_t>(bytes.size())) == ORES_VM_C_OK);
    }
    // The next message for a service of that kind, as JSON.
    std::string take(OresVmCServices* services, std::uint32_t kind) {
        OresVmCServiceMail mail;
        CHECK(ores_vm_c_services_take(services, &mail) == 1);
        std::string json(1 << 18, '\0');
        std::uint64_t length = 0;
        CHECK(ores_vm_c_message_from_frame(types, kind, mail.payload, mail.payload_length, &json[0], json.size(), &length) == ORES_VM_C_VALUE_OK);
        json.resize(length);
        ores_vm_c_service_mail_free(&mail);
        return json;
    }
};
