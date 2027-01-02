// The host does the work of one of a guest's actors, through the C API, as a host in another language would.
//   tenant_vm_services_test LOWERED_FOLDER
// office.atto: a Clerk sends each job it gets to the Printer that it was started with. Here the host is that Printer.
#include "oreslang/runtime/TenantVmCApi.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {
#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::_Exit(1);                                                              \
        }                                                                               \
    } while (0)
void same(const std::string& got, const std::string& want) {
    if (got == want) return;
    std::fprintf(stderr, "  FAIL got %s\n      want %s\n", got.c_str(), want.c_str());
    std::_Exit(1);
}

using Bytes = std::vector<std::uint8_t>;
enum { PRINTER, GUARD, CLERK, BOSS };

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}
std::string field(const std::string& manifest, const std::string& name) {
    const std::string before = "\"" + name + "\": \"";
    const std::size_t at = manifest.find(before);
    CHECK(at != std::string::npos);
    return manifest.substr(at + before.size(), manifest.find('"', at + before.size()) - at - before.size());
}

struct Office {
    OresVmCHost* host = ores_vm_c_host_new(2, 8);
    OresVmCServices* services = ores_vm_c_services_new();
    OresVmCGuest* guest;
    OresVmCTypes* types = nullptr;
    OresVmCVm* vm;
    std::string refused;

    explicit Office(const std::string& folder) {
        const std::string manifest = read_file(folder + "/manifest.json"), actors = read_file(folder + "/actors.json");
        const std::string sha256 = field(manifest, "sha256");
        guest = ores_vm_c_guest_load((folder + "/" + field(manifest, "library")).c_str(), sha256.c_str());
        CHECK(host && services && guest);
        std::uint64_t length = 0;
        CHECK(ores_vm_c_types_read(actors.data(), actors.size(), sha256.c_str(), &types, nullptr, 0, &length) == ORES_VM_C_VALUE_OK);
        std::int32_t status = -1;
        vm = ores_vm_c_open_guest(host, "office", guest, 5000, &status);
        CHECK(vm);
    }
    ~Office() {
        ores_vm_c_vm_free(vm);
        ores_vm_c_types_free(types);
        ores_vm_c_host_free(host);
        ores_vm_c_services_free(services);
        ores_vm_c_guest_free(guest);
    }
    // Empty if it was refused, and then `refused` says why.
    Bytes frame(std::uint32_t kind, const char* type, const std::string& json, const std::vector<OresVmCActor*>& actors) {
        Bytes out(4096);
        std::uint64_t length = 0;
        const std::int32_t result = ores_vm_c_to_frame_with(types, kind, type, json.data(), json.size(), actors.data(),
                                                            static_cast<std::uint32_t>(actors.size()), out.data(), out.size(), &length);
        CHECK(length <= out.size());
        out.resize(length);
        if (result == ORES_VM_C_VALUE_OK) return out;
        refused.assign(out.begin(), out.end());
        return {};
    }
    std::string message(std::uint32_t kind, const std::uint8_t* payload, std::uint32_t size) {
        std::string out(4096, '\0');
        std::uint64_t length = 0;
        const std::int32_t result = ores_vm_c_message_from_frame(types, kind, payload, size, &out[0], out.size(), &length);
        CHECK(length <= out.size());
        out.resize(length);
        return (result == ORES_VM_C_VALUE_OK ? "" : "refused: ") + out;
    }
    void tell(OresVmCActor* actor, const Bytes& bytes) {
        CHECK(!bytes.empty());
        CHECK(ores_vm_c_tell(host, actor, bytes.data(), static_cast<std::uint32_t>(bytes.size())) == ORES_VM_C_OK);
    }
    OresVmCActor* start(std::uint32_t kind) {
        std::int32_t status = -1;
        OresVmCActor* const actor = ores_vm_c_spawn(host, vm, kind, &status);
        CHECK(actor);
        return actor;
    }
    std::string next(std::uint64_t token, bool answer) {
        OresVmCServiceMail mail;
        CHECK(ores_vm_c_services_take(services, &mail) == 1);
        CHECK(mail.token == token);
        CHECK(mail.sender_kind == CLERK);
        const std::string out = message(PRINTER, mail.payload, mail.payload_length);
        if (answer) {
            const Bytes forget = frame(mail.sender_kind, "Job", "\"Forget\"", {});
            CHECK(ores_vm_c_service_answer(&mail, forget.data(), static_cast<std::uint32_t>(forget.size())) == ORES_VM_C_OK);
            CHECK(ores_vm_c_service_answer(&mail, forget.data(), static_cast<std::uint32_t>(forget.size())) == ORES_VM_C_INVALID_ARGUMENT);
        }
        ores_vm_c_service_mail_free(&mail);
        return out;
    }
};

void run(const std::string& folder) {
    Office office(folder);
    std::int32_t status = -1;
    OresVmCActor* const printer = ores_vm_c_spawn_service(office.host, office.vm, PRINTER, office.services, 99, &status);
    CHECK(printer && status == ORES_VM_C_OK);
    CHECK(!ores_vm_c_spawn_service(office.host, office.vm, 77, office.services, 0, &status) && status == ORES_VM_C_BAD_KIND);

    // Who may send to whom is for the host to say, and only to actors of the right kind.
    OresVmCActor* const clerk = office.start(CLERK);
    const auto refused = [&](const std::string& json, const std::vector<OresVmCActor*>& actors, const std::string& why) {
        CHECK(office.frame(CLERK, "init", json, actors).empty());
        same(office.refused, "init[0]: " + why);
    };
    refused("[{\"ActorRef\": 1}, \"x\"]", {printer}, "there is no target 1");
    refused("[{\"ActorRef\": -1}, \"x\"]", {printer}, "there is no target -1");
    refused("[{\"ActorRef\": 0}, \"x\"]", {clerk}, "needs an actor Printer, and target 0 is a Clerk");
    refused("[0, \"x\"]", {printer}, "needs {\"ActorRef\": number}");
    refused("[{\"ActorRef\": \"0\"}, \"x\"]", {printer}, "needs {\"ActorRef\": number}");
    char why[200];
    std::uint64_t length = 0;
    const std::string init = "[{\"ActorRef\": 0}, \"first\"]";
    CHECK(ores_vm_c_to_frame(office.types, CLERK, "init", init.data(), init.size(), reinterpret_cast<std::uint8_t*>(why), sizeof why, &length) ==
          ORES_VM_C_VALUE_REFUSED);
    same(std::string(why, length), "init[0]: an ActorRef has no JSON, because it lets its holder send");

    office.tell(clerk, office.frame(CLERK, "init", init, {printer}));
    const auto job = [&](const char* text, int times) {
        office.tell(clerk, office.frame(CLERK, "Job", "{\"Write\": {\"text\": \"" + std::string(text) + "\", \"times\": " + std::to_string(times) + "}}", {}));
    };
    job("a", 1);
    same(office.next(99, true), "{\"type\":\"Line\",\"value\":{\"text\":\"first>a\",\"total\":101001}}");
    job("b\\n\xc3\xbc", 2); // and the host's answer came before this, so the last text is "forgot"
    const std::string second = "{\"type\":\"Line\",\"value\":{\"text\":\"forgot>b\\n\xc3\xbc\",\"total\":301004}}";
    same(office.next(99, false), second);
    same(office.next(99, false), second);

    // The same guest starts a Printer of its own, and the host hears nothing of what it gets.
    OresVmCActor* const boss = office.start(BOSS);
    office.tell(boss, office.frame(BOSS, "int", "3", {}));
    job("c", 1);
    const std::string third = "{\"type\":\"Line\",\"value\":{\"text\":\"b\\n\xc3\xbc>c\",\"total\":";
    same(office.next(99, false).substr(0, third.size()), third);

    same(office.message(PRINTER, nullptr, 0), "refused: not a message for Printer");
    const Bytes text = office.frame(BOSS, "String", "\"x\"", {});
    same(office.message(BOSS, text.data(), static_cast<std::uint32_t>(text.size())), "{\"type\":\"String\",\"value\":\"x\"}");
    same(office.message(PRINTER, text.data(), static_cast<std::uint32_t>(text.size())), "refused: not a message for Printer");

    // A thread that waits is let go when the host closes the services.
    std::thread waiting([&] {
        OresVmCServiceMail mail;
        CHECK(ores_vm_c_services_take(office.services, &mail) == 0);
        ores_vm_c_service_mail_free(&mail);
    });
    ores_vm_c_services_close(office.services);
    waiting.join();

    CHECK(ores_vm_c_spawn_service(office.host, office.vm, PRINTER, nullptr, 0, &status) == nullptr && status == ORES_VM_C_INVALID_ARGUMENT);
    OresVmCServiceMail mail;
    CHECK(ores_vm_c_services_take(nullptr, &mail) == 0);
    ores_vm_c_services_close(nullptr);
    ores_vm_c_services_free(nullptr);
    ores_vm_c_service_mail_free(nullptr);
    CHECK(ores_vm_c_service_answer(nullptr, nullptr, 0) == ORES_VM_C_INVALID_ARGUMENT);
    for (OresVmCActor* actor : {printer, clerk, boss}) ores_vm_c_actor_free(actor);
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    run(std::string(argv[1]) + "/atto_typed_office");
    std::puts("SERVICES_TEST_PASS");
    return 0;
}
