#include "oreslang/runtime/TenantVmFiles.hpp"
#include "oreslang/runtime/TenantVmJson.hpp"
#include "oreslang/runtime/AttoHostFileTextV1.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>

namespace oreslang::runtime::vm {
namespace {
using atto::runtime::files::Outcome;
using atto::runtime::files::failed;
static_assert(TenantFiles::kMaxFileBytes == ATTO_FS_MAX_BYTES, "the broker's limit");

struct Grant {
    atto_fs_broker broker{};
    bool open = false;
    std::uint64_t vm_generation = 0;
    std::uint32_t kind = 0;
    std::string names; // what comes before the names of the three classes
    std::shared_ptr<const ActorTypes> types;
    std::atomic<std::uint64_t> may_write{0};
    ~Grant() { if (open) atto_fs_broker_close(&broker); }

    bool spend(std::uint64_t bytes) {
        std::uint64_t left = may_write;
        do if (bytes > left) return false; while (!may_write.compare_exchange_weak(left, left - bytes));
        return true;
    }
};

Outcome perform(Grant& grant, const std::string& type, const Json& request) {
    const std::string& path = request.find("path")->text;
    const std::uint64_t tenant = grant.vm_generation;
    if (type == "ReadText") return atto::runtime::files::read_text(grant.broker, tenant, tenant, path, valid_utf8);
    const std::string& text = request.find("text")->text;
    if (!grant.spend(text.size())) return failed("resource_limit");
    Outcome out = atto::runtime::files::write_text(grant.broker, tenant, tenant, path, text);
    if (out.error) grant.may_write += text.size(); // nothing was written
    return out;
}

void serve(Grant& grant, ServiceMail& mail) {
    const Json message = JsonReader(grant.types->message_from_frame(grant.kind, mail.payload.data(), mail.payload.size())).read();
    std::string type = message.find("type")->text;
    if (type.compare(0, grant.names.size(), grant.names)) return;
    type.erase(0, grant.names.size());
    if (type != "ReadText" && type != "WriteText") return; // the kind may receive more, but not from here
    const Json& request = *message.find("value");
    const std::string id = std::to_string(request.find("id")->number);
    const auto answer = [&](const Outcome& outcome) {
        const std::string json = "{\"id\":" + id + ",\"outcome\":{" +
                                 (outcome.error ? "\"Err\":\"" + std::string(outcome.error) + "\"" : "\"Ok\":" + quoted(outcome.text)) + "}}";
        return mail.answer(grant.types->to_frame(mail.sender_kind, grant.names + "FileAnswer", json));
    };
    const Status status = answer(perform(grant, type, request));
    if (status == Status::PayloadTooLarge || status == Status::Busy) answer(failed("resource_limit"));
}

// Refuses a kind that does not take both requests, with these fields and no others.
void check_kind(const ActorTypes& types, std::uint32_t kind, const std::string& names) {
    types.to_frame(kind, names + "ReadText", "{\"id\":0,\"path\":\"\"}");
    types.to_frame(kind, names + "WriteText", "{\"id\":0,\"path\":\"\",\"text\":\"\"}");
}

// The compiler's own kind for std.fs takes `std.fs.ReadText`, and one that the guest declares `ReadText`.
std::string names_of(const ActorTypes& types, std::uint32_t kind) {
    try {
        check_kind(types, kind, "std.fs.");
        return "std.fs.";
    } catch (const ValueRefused&) {
    }
    check_kind(types, kind, "");
    return "";
}
} // namespace

TenantFiles::TenantFiles(TenantVmHost& host, std::uint32_t threads) : host_(host) {
    try {
        for (std::uint32_t i = 0; i < std::max(threads, 1u); ++i) threads_.emplace_back([this] { work(); });
    } catch (...) {
        queue_.close();
        for (auto& thread : threads_) thread.join();
        throw;
    }
}
TenantFiles::~TenantFiles() {
    queue_.close();
    for (auto& thread : threads_) thread.join();
}

void TenantFiles::work() {
    ServiceMail mail;
    while (queue_.take(mail)) {
        try {
            serve(*static_cast<Grant*>(mail.context.get()), mail);
        } catch (...) { // a message of another type, a sender that takes no FileAnswer, or no memory. Nobody can be told.
        }
        mail.finish();
        mail.context.reset(); // else it would stay open until the next request
    }
}

VmSpawnResult TenantFiles::open(const VmHandle& vm, std::uint32_t kind, std::shared_ptr<const ActorTypes> types, const FileGrant& grant) {
    auto made = std::make_shared<Grant>();
    made->names = names_of(*types, kind);
    made->vm_generation = vm.generation();
    made->kind = kind;
    made->types = std::move(types);
    made->may_write = grant.max_written_bytes;
    atto_fs_layered_policy policy{};
    policy.tenant_id = policy.generation = vm.generation();
    atto_fs_policy_layer* const layers[] = {&policy.host, &policy.artifact, &policy.runtime, &policy.tenant, &policy.actor, &policy.delegation};
    for (std::size_t i = 0; i < grant.ceilings.size(); ++i) {
        const FileScopes& from = grant.ceilings[i];
        const auto scope = [](const std::string& s) { return s.empty() ? nullptr : s.c_str(); };
        *layers[i] = {scope(from.allow_read), scope(from.allow_write), scope(from.deny_read), scope(from.deny_write)};
    }
    const int error = atto_fs_broker_init_layers(&made->broker, grant.root.c_str(), &policy);
    if (error) refuse("the file grant for " + grant.root + " is not valid: " + std::strerror(-error));
    made->open = true;
    return host_.spawn_service(vm, kind, queue_, 0, std::move(made), true);
}
} // namespace oreslang::runtime::vm
