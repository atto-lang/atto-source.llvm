// What a tenant can reach through the file service, through the C API.
//   tenant_vm_files_test LOWERED_FOLDER
// notes.atto: an actor Notes asks the service for files, and reports what came of it to an actor whose work this test does.
#include "typed_host.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
enum { FILES, REPORT, NOTES };

void put(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
    CHECK(out.flush());
}
void remove_tree(const std::string& path) { // never follows a link
    struct stat st;
    if (lstat(path.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* const folder = opendir(path.c_str());
        CHECK(folder);
        while (const dirent* entry = readdir(folder)) {
            const std::string name = entry->d_name;
            if (name != "." && name != "..") remove_tree(path + "/" + name);
        }
        closedir(folder);
        rmdir(path.c_str());
    } else {
        unlink(path.c_str());
    }
}

// The same scopes from all six, which then narrow nothing.
OresVmCFileGrant grant(const std::string& root, OresVmCFileScopes scopes, std::uint64_t may_write = 1 << 20) {
    OresVmCFileGrant out{root.c_str(), {}, may_write};
    for (auto& ceiling : out.ceilings) ceiling = scopes;
    return out;
}
OresVmCFileGrant grant(std::string&&, OresVmCFileScopes, std::uint64_t = 0) = delete; // it would point into what is gone
const OresVmCFileScopes kAll = {"*", "*", nullptr, nullptr};

int open_files() {
    int count = 0;
    for (int fd = 0; fd < 1024; ++fd) count += fcntl(fd, F_GETFD) != -1;
    return count;
}

struct Host : TypedHost {
    OresVmCFiles* files = ores_vm_c_files_new(host, 2);
    const int open_before = open_files(); // without any tenant
    explicit Host(const std::string& folder) : TypedHost(folder) { CHECK(files); }
    ~Host() { ores_vm_c_files_free(files); }
};

// A tenant whose Notes has been lent a service with that grant.
struct Tenant {
    Host& on;
    OresVmCServices* services = ores_vm_c_services_new();
    OresVmCVm* vm;
    OresVmCActor *report, *files = nullptr, *notes = nullptr;
    int asked = 0;

    explicit Tenant(Host& host) : on(host) {
        static int number = 0;
        std::int32_t status = -1;
        vm = ores_vm_c_open_guest(on.host, ("tenant" + std::to_string(++number)).c_str(), on.guest, 5000, &status);
        CHECK(vm && services);
        report = ores_vm_c_spawn_service(on.host, vm, REPORT, services, 0, &status);
        CHECK(report);
    }
    Tenant(Host& host, const OresVmCFileGrant& allowed) : Tenant(host) {
        std::int32_t status = -1;
        char why[300];
        files = ores_vm_c_files_open(on.files, vm, FILES, on.types, &allowed, &status, why, sizeof why);
        SAME(why, "");
        CHECK(files && status == ORES_VM_C_OK);
        start();
    }
    ~Tenant() {
        ores_vm_c_kill(on.host, vm); // unless it has ended before
        for (OresVmCActor* actor : {report, files, notes}) ores_vm_c_actor_free(actor);
        ores_vm_c_vm_free(vm);
        ores_vm_c_services_close(services);
        ores_vm_c_services_free(services);
    }
    void start() {
        std::int32_t status = -1;
        ores_vm_c_actor_free(notes);
        notes = ores_vm_c_spawn(on.host, vm, NOTES, &status);
        CHECK(notes);
        asked = 0;
        tell("init", "[{\"ActorRef\": 0}, {\"ActorRef\": 1}]", {files, report});
    }
    void tell(const char* type, const std::string& json, const std::vector<OresVmCActor*>& actors = {}) {
        on.tell(notes, NOTES, type, json, actors);
    }
    void ask(const std::string& path) { tell("String", "\"" + path + "\""); }
    // What Notes reports next, without the number, which has to be that of the last request.
    std::string next() {
        const std::string json = on.take(services, REPORT);
        const std::string before = "{\"type\":\"String\",\"value\":\"" + std::to_string(++asked) + " ";
        SAME(json.substr(0, before.size()), before);
        return json.substr(before.size(), json.size() - before.size() - 2);
    }
    std::string read(const std::string& path) { ask(path); return next(); }
    std::string write(const std::string& path, const std::string& text) {
        tell("WriteText", "{\"id\": 0, \"path\": \"" + path + "\", \"text\": \"" + text + "\"}");
        return next();
    }
};

void reads_and_writes(Host& host, const std::string& base) {
    const std::string root = base + "/root";
    Tenant tenant(host, grant(root, kAll));
    SAME(tenant.read("data/a.txt"), "ok one");
    SAME(tenant.read("./data/a.txt"), "ok one");
    SAME(tenant.write("data/new.txt", "gr\xc3\xbc\xc3\x9f\\n\\\"dich\\\""), "ok ");
    SAME(read_file(root + "/data/new.txt"), "gr\xc3\xbc\xc3\x9f\n\"dich\"");
    SAME(tenant.read("data/new.txt"), "ok gr\xc3\xbc\xc3\x9f\\n\\\"dich\\\"");
    SAME(tenant.write("data/new.txt", ""), "ok ");
    SAME(tenant.read("data/new.txt"), "ok ");

    SAME(tenant.read("data/none.txt"), "not_found");
    SAME(tenant.read("data/a.txt/b"), "not_found");
    SAME(tenant.write("none/new.txt", "x"), "not_found");
    SAME(tenant.read("data"), "not_file");
    SAME(tenant.write("data", "x"), "not_file");
    SAME(tenant.read("data/latin1.txt"), "invalid_utf8");
    SAME(tenant.read("data/long.txt"), "resource_limit"); // longer than a message may be
    SAME(tenant.read("data/huge.txt"), "resource_limit"); // longer than the service reads
}

void stays_beneath_its_root(Host& host, const std::string& base) {
    const std::string root = base + "/root";
    Tenant tenant(host, grant(root, kAll));
    for (const char* path : {"../secret.txt", "data/../../secret.txt", "data/../data/a.txt", "..", "", "/", "./", "././data/a.txt", "data//a.txt",
                             "data/./a.txt", "data/", "data/a.txt\\u0000.png", "data\\\\a.txt", "-data", "C:secret"}) {
        SAME(tenant.read(path), "invalid_path");
        SAME(tenant.write(path, "x"), "invalid_path");
    }
    SAME(tenant.read(base + "/secret.txt"), "invalid_path");
    SAME(tenant.read(std::string(5000, 'a')), "invalid_path");
    // A link that is a file, a link that is a folder, one that stays inside, and a second name of a file outside.
    for (const char* path : {"link.txt", "up/secret.txt", "inside.txt", "hard.txt"}) {
        SAME(tenant.read(path), "permission_denied");
        SAME(tenant.write(path, "x"), "permission_denied");
    }
    SAME(tenant.read("pipe"), "permission_denied"); // and does not wait for a writer
    SAME(tenant.write("pipe", "x"), "permission_denied");
    SAME(read_file(base + "/secret.txt"), "secret");
    SAME(read_file(root + "/data/a.txt"), "one");
}

void gets_what_every_ceiling_allows(Host& host, const std::string& base) {
    const std::string root = base + "/root";
    {
        Tenant tenant(host, grant(root, {nullptr, nullptr, nullptr, nullptr}));
        SAME(tenant.read("data/a.txt"), "permission_denied");
        SAME(tenant.read("data/none.txt"), "permission_denied"); // not even whether it is there
        SAME(tenant.write("data/b.txt", "x"), "permission_denied");
    }
    for (int narrow = 0; narrow < 6; ++narrow) {
        OresVmCFileGrant less = grant(root, kAll);
        less.ceilings[narrow] = {"data", "data/sub", "data/private", "data/sub/fixed.txt"};
        Tenant tenant(host, less);
        SAME(tenant.read("data/a.txt"), "ok one");
        SAME(tenant.read("data2/a.txt"), "permission_denied");
        SAME(tenant.read("top.txt"), "permission_denied");
        SAME(tenant.read("data/private/key.txt"), "permission_denied");
        SAME(tenant.read("data/Private/key.txt"), "permission_denied"); // the same file, where names ignore case
        SAME(tenant.read("data/PRIVATE"), "permission_denied");
        SAME(tenant.write("data/a.txt", "x"), "permission_denied");
        SAME(tenant.write("data/sub/new.txt", "x"), "ok ");
        SAME(tenant.write("data/sub/fixed.txt", "x"), "permission_denied");
        SAME(tenant.write("data/sub/FIXED.txt", "x"), "permission_denied");
#if defined(__APPLE__)
        SAME(tenant.read("data/\xe2\x84\xaa.txt"), "permission_denied"); // a name that is "k.txt" to the file system
#endif
    }
    for (int narrow = 0; narrow < 6; ++narrow) { // several folders and files, one per line
        OresVmCFileGrant less = grant(root, kAll);
        less.ceilings[narrow] = {"data/a.txt\ndata/private\ntop.txt", "data2\ndata/sub", "data2\ndata/private", "none\ndata/sub/fixed.txt"};
        Tenant tenant(host, less);
        SAME(tenant.read("data/a.txt"), "ok one");
        SAME(tenant.read("data/b.txt"), "permission_denied");
        CHECK(tenant.read("top.txt").rfind("ok ", 0) == 0);
        SAME(tenant.read("data/private/key.txt"), "permission_denied");
        SAME(tenant.read("data/PRIVATE/key.txt"), "permission_denied");
        SAME(tenant.read("data/a.txt\\ndata/private"), "invalid_path"); // the line break as JSON writes it
        SAME(tenant.write("data/a.txt", "x"), "permission_denied");
        SAME(tenant.write("data/sub/new.txt", "x"), "ok ");
        SAME(tenant.write("data/sub/fixed.txt", "x"), "permission_denied");
    }
    SAME(read_file(root + "/data/a.txt"), "one");
    SAME(read_file(root + "/data/sub/fixed.txt"), "fixed");
}

void writes_no_more_than_allowed(Host& host, const std::string& base) {
    const std::string root = base + "/root";
    Tenant tenant(host, grant(root, kAll, 10));
    SAME(tenant.write("data/sub/new.txt", "123456"), "ok ");
    SAME(tenant.write("data/sub/new.txt", "12345"), "resource_limit");
    SAME(tenant.write("none/new.txt", "1234"), "not_found"); // wrote nothing, so it costs nothing
    SAME(tenant.write("data/sub/new.txt", "abcd"), "ok ");
    SAME(tenant.write("data/sub/new.txt", "e"), "resource_limit");
    SAME(read_file(root + "/data/sub/new.txt"), "abcd");
}

void has_nothing_without_the_host(Host& host, const std::string& base) {
    Tenant tenant(host);
    std::int32_t status = -1;
    tenant.files = ores_vm_c_spawn(host.host, tenant.vm, FILES, &status); // as a guest would
    CHECK(tenant.files);
    tenant.start();
    tenant.ask("data/a.txt");
    // The next Notes has a real service. If the first ever got an answer, its report came first, or comes now.
    OresVmCActor *const own = tenant.files, *const first = tenant.notes;
    tenant.notes = nullptr;
    const std::string root = base + "/root";
    const OresVmCFileGrant all = grant(root, kAll);
    tenant.files = ores_vm_c_files_open(host.files, tenant.vm, FILES, host.types, &all, &status, nullptr, 0);
    CHECK(tenant.files);
    tenant.start();
    for (int i = 0; i < 20; ++i) SAME(tenant.read("top.txt"), "ok top");
    ores_vm_c_actor_free(own);
    ores_vm_c_actor_free(first);
}

void tenants_have_their_own_files(Host& host, const std::string& base) {
    const std::string root = base + "/root", other = base + "/other";
    Tenant a(host, grant(root, kAll)), b(host, grant(other, kAll));
    for (int i = 0; i < 20; ++i) {
        a.ask("top.txt");
        b.ask("top.txt");
        SAME(b.next(), "ok other");
        SAME(a.next(), "ok top");
    }
    b.ask("top.txt");
    CHECK(ores_vm_c_wait_idle(host.host, b.vm, 30) == ORES_VM_C_BUSY); // its report is not taken yet
    SAME(b.next(), "ok other");
    CHECK(ores_vm_c_wait_idle(host.host, b.vm, 10000) == ORES_VM_C_OK);
    SAME(b.read("data/a.txt"), "not_found");
    SAME(b.write("mine.txt", "b"), "ok ");
    SAME(a.read("mine.txt"), "not_found");
    // Two grants for one tenant, and one of them is taken back.
    std::int32_t status = -1;
    const OresVmCFileGrant second = grant(other, kAll);
    OresVmCActor* const first = a.files;
    a.files = ores_vm_c_files_open(host.files, a.vm, FILES, host.types, &second, &status, nullptr, 0);
    CHECK(a.files);
    OresVmCActor* const before = a.notes;
    a.notes = nullptr;
    a.start();
    SAME(a.read("mine.txt"), "ok b");
    CHECK(ores_vm_c_stop_actor(host.host, first) == ORES_VM_C_OK);
    SAME(a.read("mine.txt"), "ok b");
    ores_vm_c_actor_free(first);
    ores_vm_c_actor_free(before);
}

// An actor whose work is all on the disk, for hosts that have only this service.
void copies_files(const std::string& guest, const std::string& base) {
    Host host(guest);
    std::int32_t status = -1;
    OresVmCVm* const vm = ores_vm_c_open_guest(host.host, "copier", host.guest, 5000, &status);
    const std::string root = base + "/root";
    OresVmCFileGrant allowed = grant(root, kAll);
    allowed.ceilings[3].deny_read = "data/private";
    OresVmCActor* const files = ores_vm_c_files_open(host.files, vm, 0, host.types, &allowed, &status, nullptr, 0);
    OresVmCActor* const copier = ores_vm_c_spawn(host.host, vm, 1, &status);
    CHECK(files && copier);
    const auto tell = [&](const char* type, const std::string& json) {
        const Bytes bytes = host.frame(1, type, json, {files});
        CHECK(ores_vm_c_tell(host.host, copier, bytes.data(), static_cast<std::uint32_t>(bytes.size())) == ORES_VM_C_OK);
        CHECK(ores_vm_c_wait_idle(host.host, vm, 10000) == ORES_VM_C_OK);
    };
    tell("init", "[{\"ActorRef\": 0}]");
    const auto copy = [&](const std::string& from) {
        tell("Copy", "{\"source\": \"" + from + "\", \"to\": \"copy.txt\"}");
        return read_file(root + "/copy.txt");
    };
    SAME(copy("top.txt"), "top");
    SAME(copy("data/a.txt"), "one");
    SAME(copy("data/private/key.txt"), "permission_denied");
    SAME(copy("none.txt"), "not_found");
    SAME(copy("../secret.txt"), "invalid_path");
    CHECK(ores_vm_c_kill(host.host, vm) == ORES_VM_C_OK);
    CHECK(ores_vm_c_wait_idle(host.host, vm, 10000) == ORES_VM_C_OK);
    CHECK(ores_vm_c_wait_idle(host.host, nullptr, 0) == ORES_VM_C_INVALID_ARGUMENT);
    ores_vm_c_actor_free(files);
    ores_vm_c_actor_free(copier);
    ores_vm_c_vm_free(vm);
}

void grants_are_checked(Host& host, const std::string& base) {
    Tenant tenant(host);
    std::int32_t status = -1;
    char why[300];
    const auto refused = [&](OresVmCFileGrant wrong, std::uint32_t kind = FILES) {
        status = -1;
        CHECK(!ores_vm_c_files_open(host.files, tenant.vm, kind, host.types, &wrong, &status, why, sizeof why));
        CHECK(status == ORES_VM_C_INVALID_ARGUMENT);
        return std::string(why);
    };
    const std::string root = base + "/root", link = root + "/up", none = base + "/none", file = root + "/top.txt", relative = "root";
    const std::string about = "the file grant for ";
    SAME(refused(grant(relative, kAll)), about + "root is not valid: " + std::strerror(EINVAL));
    SAME(refused(grant(none, kAll)), about + none + " is not valid: " + std::strerror(ENOENT));
    SAME(refused(grant(file, kAll)), about + file + " is not valid: " + std::strerror(ENOTDIR));
    CHECK(refused(grant(link, kAll)).find("is not valid") != std::string::npos);
    for (const char* scope : {"..", "a/../b", "/data", "data/", "a//b", "data\n", "\ndata", "data\n/top.txt", "*\n.."}) {
        for (int at = 0; at < 4; ++at) {
            OresVmCFileScopes wrong = {"*", "*", nullptr, nullptr};
            (at == 0 ? wrong.allow_read : at == 1 ? wrong.allow_write : at == 2 ? wrong.deny_read : wrong.deny_write) = scope;
            OresVmCFileGrant one = grant(root, kAll);
            one.ceilings[5] = wrong;
            SAME(refused(one), about + root + " is not valid: " + std::strerror(EINVAL));
        }
    }
    CHECK(!refused(grant(root, kAll), REPORT).empty()); // it receives no ReadText
    CHECK(!refused(grant(root, kAll), 77).empty());
    CHECK(!ores_vm_c_files_open(nullptr, tenant.vm, FILES, host.types, nullptr, &status, why, 1) && why[0] == '\0');
    CHECK(!ores_vm_c_files_new(nullptr, 1));
    ores_vm_c_files_free(nullptr);
    CHECK(ores_vm_c_kill(host.host, tenant.vm) == ORES_VM_C_OK);
    const OresVmCFileGrant all = grant(root, kAll);
    CHECK(!ores_vm_c_files_open(host.files, tenant.vm, FILES, host.types, &all, &status, why, sizeof why) && status != ORES_VM_C_OK);
}

void tenants_end_while_files_are_open(Host& host, const std::string& base) {
    const std::string root = base + "/root", text(20000, 'x');
    for (int round = 0; round < 40; ++round) {
        Tenant tenant(host, grant(root, kAll));
        for (int i = 0; i < 12; ++i) {
            tenant.ask("top.txt");
            tenant.tell("WriteText", "{\"id\": 0, \"path\": \"data/sub/round.txt\", \"text\": \"" + text + "\"}");
        }
        for (int i = 0; i < round % 4; ++i) tenant.next();
    }
    // The service lets go of a root a moment after its tenant has ended.
    for (int waited = 0; open_files() != host.open_before; ++waited) {
        CHECK(waited < 6000);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    SAME(read_file(root + "/data/sub/round.txt"), text); // whole, whenever its tenant was killed
    DIR* const folder = opendir((root + "/data/sub").c_str());
    while (const dirent* entry = readdir(folder)) CHECK(std::strncmp(entry->d_name, ".atto-t-", 8) != 0);
    closedir(folder);
    Tenant after(host, grant(root, kAll));
    SAME(after.read("top.txt"), "ok top");
}

void make_files(const std::string& base) {
    const std::string root = base + "/root";
    for (const char* folder : {"/root", "/root/data", "/root/data/sub", "/root/data/private", "/root/data2", "/other"})
        CHECK(mkdir((base + folder).c_str(), 0700) == 0);
    put(base + "/secret.txt", "secret");
    put(base + "/other/top.txt", "other");
    put(root + "/top.txt", "top");
    put(root + "/data/a.txt", "one");
    put(root + "/data/k.txt", "k");
    put(root + "/data/latin1.txt", "gr\xfc\xdf");
    put(root + "/data/long.txt", std::string(70000, 'a'));
    put(root + "/data/huge.txt", std::string((1 << 20) + 1, 'a'));
    put(root + "/data/private/key.txt", "key");
    put(root + "/data/sub/fixed.txt", "fixed");
    put(root + "/data2/a.txt", "two");
    CHECK(symlink("../secret.txt", (root + "/link.txt").c_str()) == 0);
    CHECK(symlink("..", (root + "/up").c_str()) == 0);
    CHECK(symlink("data/a.txt", (root + "/inside.txt").c_str()) == 0);
    CHECK(link((base + "/secret.txt").c_str(), (root + "/hard.txt").c_str()) == 0);
    CHECK(mkfifo((root + "/pipe").c_str(), 0600) == 0);
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string guest = std::string(argv[1]) + "/atto_typed_notes", copier = std::string(argv[1]) + "/atto_typed_copier";
    char here[4096], name[] = "files-test-XXXXXX"; // not in /tmp, which is a link on macOS
    CHECK(getcwd(here, sizeof here) && mkdtemp(name));
    const std::string base = std::string(here) + "/" + name;
    const struct { const char* name; void (*run)(Host&, const std::string&); } cases[] = {
        {"reads_and_writes", reads_and_writes},
        {"stays_beneath_its_root", stays_beneath_its_root},
        {"gets_what_every_ceiling_allows", gets_what_every_ceiling_allows},
        {"writes_no_more_than_allowed", writes_no_more_than_allowed},
        {"has_nothing_without_the_host", has_nothing_without_the_host},
        {"tenants_have_their_own_files", tenants_have_their_own_files},
        {"grants_are_checked", grants_are_checked},
        {"tenants_end_while_files_are_open", tenants_end_while_files_are_open},
    };
    {
        Host host(guest);
        const auto with_files = [&](const char* name, const auto& run) {
            std::printf("%s\n", name);
            std::fflush(stdout);
            make_files(base);
            run();
            remove_tree(base + "/root");
            remove_tree(base + "/other");
            remove_tree(base + "/secret.txt");
        };
        for (const auto& test : cases) with_files(test.name, [&] { test.run(host, base); });
        with_files("copies_files", [&] { copies_files(copier, base); });
    }
    remove_tree(base);
    std::puts("FILES_TEST_PASS");
    return 0;
}
