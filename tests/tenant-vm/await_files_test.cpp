// `await` on the functions of std.fs in a tenant, through the C API.
//   tenant_vm_await_files_test LOWERED_FOLDER
// waits.atto: its Reader waits for files in every place where code can wait, and reports to a Log whose work this test does.
#include "typed_host.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace {
enum { LOG, READER, FILES };

void put(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
    CHECK(out.flush());
}

struct Tenant {
    TypedHost& on;
    OresVmCFiles* files;
    OresVmCServices* services = ores_vm_c_services_new();
    OresVmCVm* vm;
    OresVmCActor *log, *service = nullptr, *reader;

    Tenant(TypedHost& host, OresVmCFiles* with, const char* root, const char* deny = nullptr, std::uint64_t may_write = 1 << 20) : on(host), files(with) {
        static int number = 0;
        std::int32_t status = -1;
        vm = ores_vm_c_open_guest(on.host, ("tenant" + std::to_string(++number)).c_str(), on.guest, 5000, &status);
        CHECK(vm && services);
        log = ores_vm_c_spawn_service(on.host, vm, LOG, services, 0, &status);
        reader = ores_vm_c_spawn(on.host, vm, READER, &status);
        CHECK(log && reader);
        if (!root) return;
        OresVmCFileGrant grant{root, {}, may_write};
        for (auto& ceiling : grant.ceilings) ceiling = {"*", "*", deny, nullptr};
        char why[300];
        service = ores_vm_c_files_open(files, vm, FILES, on.types, &grant, &status, why, sizeof why);
        SAME(why, "");
        CHECK(service && status == ORES_VM_C_OK);
    }
    ~Tenant() {
        ores_vm_c_kill(on.host, vm);
        for (OresVmCActor* actor : {log, service, reader}) ores_vm_c_actor_free(actor);
        ores_vm_c_vm_free(vm);
        ores_vm_c_services_close(services);
        ores_vm_c_services_free(services);
    }
    void ask(const std::string& what, const std::string& path, int number = 0) {
        on.tell(reader, READER, "Ask",
                "{\"to\": {\"ActorRef\": 0}, \"what\": \"" + what + "\", \"path\": \"" + path + "\", \"number\": " + std::to_string(number) + "}", {log});
    }
    std::string next() {
        const std::string json = on.take(services, LOG), before = "{\"type\":\"Line\",\"value\":{\"text\":\"";
        SAME(json.substr(0, before.size()), before);
        return json.substr(before.size(), json.size() - before.size() - 3);
    }
    std::string told(const std::string& what, const std::string& path, int number = 0) { ask(what, path, number); return next(); }
};

void waits_everywhere(TypedHost& host, OresVmCFiles* files, const std::string& root) {
    Tenant t(host, files, root.c_str());
    SAME(t.told("read", "a.txt"), "1 read one after none");
    SAME(t.told("write", "new.txt", 7), "2 write written after read");
    SAME(read_file(root + "/new.txt"), "n7");
    SAME(t.told("tally", "a.txt", 3), "3 tally 4one43one3-|43one3- after write");
    SAME(t.told("guarded", "stop.txt"), "finally3");
    SAME(t.next(), "4 guarded stopped3 after tally");
    SAME(t.told("guarded", "to_a.txt"), "finally4");
    SAME(t.next(), "5 guarded one4 after guarded");
    SAME(t.told("nested", "to_a.txt", 10), "6 nested 13 after guarded");
}

void gets_what_the_grant_allows(TypedHost& host, OresVmCFiles* files, const std::string& root) {
    Tenant none(host, files, nullptr), denied(host, files, root.c_str(), "a.txt"), little(host, files, root.c_str(), nullptr, 3);
    SAME(none.told("write", "new.txt"), "1 write write_text new.txt: permission_denied after none");
    SAME(read_file(root + "/new.txt"), "n7");
    SAME(denied.told("write", "none/new.txt"), "1 write write_text none/new.txt: not_found after none");
    SAME(little.told("write", "new.txt", 1), "1 write written after none");
    SAME(little.told("write", "new.txt", 2), "2 write write_text new.txt: resource_limit after write");
    SAME(read_file(root + "/new.txt"), "n1");
    SAME(denied.told("write", "../out.txt", 2), "2 write write_text ../out.txt: invalid_path after write");
}

void others_go_on_while_one_waits(TypedHost& host, OresVmCFiles* files, const std::string& root) {
    Tenant t(host, files, root.c_str());
    for (int i = 0; i < 12; ++i) t.ask("read", "a.txt");
    std::vector<int> seen;
    for (int i = 0; i < 12; ++i) {
        const std::string text = t.next();
        seen.push_back(std::atoi(text.c_str()));
        CHECK(text.find(" read one after ") != std::string::npos);
    }
    std::sort(seen.begin(), seen.end());
    for (int i = 0; i < 12; ++i) CHECK(seen[i] == i + 1);
}

void a_stopped_actor_finishes_its_receives(TypedHost& host, OresVmCFiles* files, const std::string& root) {
    for (int round = 0; round < 50; ++round) {
        Tenant t(host, files, root.c_str());
        t.ask("tally", "a.txt", 3);
        t.ask("nested", "to_a.txt", 10);
        CHECK(ores_vm_c_stop_actor(host.host, t.reader) == ORES_VM_C_OK);
        const std::string a = t.next(), b = t.next();
        CHECK((a + b).find("tally 4one43one3-|43one3-") != std::string::npos && (a + b).find("nested 13") != std::string::npos);
    }
}

// The requests of a tenant to std.fs, which this test answers when it likes.
struct Held {
    Tenant& on;
    OresVmCServices* asked = ores_vm_c_services_new();
    OresVmCServiceMail mail{};
    explicit Held(Tenant& tenant) : on(tenant) {
        std::int32_t status = -1;
        on.service = ores_vm_c_spawn_service(on.on.host, on.vm, FILES, asked, 0, &status);
        CHECK(asked && on.service);
    }
    ~Held() {
        ores_vm_c_services_close(asked);
        ores_vm_c_services_free(asked);
    }
    // Takes the next request, which has to be to read this.
    std::string take(const std::string& path) {
        CHECK(ores_vm_c_services_take(asked, &mail) == 1);
        std::string json(1000, 0);
        std::uint64_t length = 0;
        CHECK(ores_vm_c_message_from_frame(on.on.types, FILES, mail.payload, mail.payload_length, &json[0], json.size(), &length) == ORES_VM_C_VALUE_OK);
        json.resize(length);
        const std::string before = "{\"type\":\"std.fs.ReadText\",\"value\":{\"id\":", after = ",\"path\":\"" + path + "\"}}";
        CHECK(json.size() > before.size() + after.size());
        SAME(json.substr(0, before.size()), before);
        SAME(json.substr(json.size() - after.size()), after);
        return json.substr(before.size(), json.size() - before.size() - after.size());
    }
    void answer(const std::string& id, const std::string& text) {
        const Bytes bytes = on.on.frame(READER, "std.fs.FileAnswer", "{\"id\": " + id + ", \"outcome\": {\"Ok\": \"" + text + "\"}}");
        CHECK(ores_vm_c_service_answer(&mail, bytes.data(), static_cast<std::uint32_t>(bytes.size())) == ORES_VM_C_OK);
        ores_vm_c_service_mail_free(&mail);
    }
};

void an_upgrade_waits_for_receives_that_wait(TypedHost& host, TypedHost& next) {
    Tenant t(host, nullptr, nullptr);
    Held files(t);
    t.ask("nested", "to_a.txt", 10);
    const std::string first = files.take("to_a.txt");
    AttoVmCUpgrade done{};
    CHECK(atto_vm_c_upgrade(host.host, t.vm, next.guest, 50, &done) == ORES_VM_C_BUSY); // and it goes on with the old code
    std::int32_t status = -1;
    std::thread upgrade([&] { status = atto_vm_c_upgrade(host.host, t.vm, next.guest, 60000, &done); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    t.ask("read", "b.txt"); // for the new code
    files.answer(first, "a.txt");
    files.answer(files.take("a.txt"), "one"); // it waits once more, still on the old code
    SAME(t.next(), "1 nested 13 after none");
    files.answer(files.take("b.txt"), "two");
    SAME(t.next(), "2 read two since nested");
    upgrade.join();
    CHECK(status == ORES_VM_C_OK && done.code_generation == 2 && done.switched == 1);
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    alarm(100); // a receive that never goes on would block forever
    char here[4096], name[] = "await-test-XXXXXX"; // not in /tmp, which is a link on macOS
    CHECK(getcwd(here, sizeof here) && mkdtemp(name));
    const std::string root = std::string(here) + "/" + name;
    put(root + "/a.txt", "one");
    put(root + "/to_a.txt", "a.txt");
    put(root + "/stop.txt", "stop");
    {
        TypedHost host(std::string(argv[1]) + "/atto_typed_waits");
        OresVmCFiles* const files = ores_vm_c_files_new(host.host, 2);
        CHECK(files);
        const struct { const char* name; void (*run)(TypedHost&, OresVmCFiles*, const std::string&); } cases[] = {
            {"waits_everywhere", waits_everywhere},
            {"gets_what_the_grant_allows", gets_what_the_grant_allows},
            {"others_go_on_while_one_waits", others_go_on_while_one_waits},
            {"a_stopped_actor_finishes_its_receives", a_stopped_actor_finishes_its_receives},
        };
        for (const auto& test : cases) {
            std::printf("%s\n", test.name);
            std::fflush(stdout);
            test.run(host, files, root);
        }
        ores_vm_c_files_free(files);
        TypedHost next(std::string(argv[1]) + "/atto_typed_waits_next");
        std::printf("an_upgrade_waits_for_receives_that_wait\n");
        an_upgrade_waits_for_receives_that_wait(host, next);
    }
    for (const char* file : {"/a.txt", "/to_a.txt", "/stop.txt", "/new.txt"}) unlink((root + file).c_str());
    return rmdir(root.c_str());
}
