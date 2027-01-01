// std.env of a source program. Included by NativeSourceRootV1.cpp, and only for
// a program that reads the environment.
namespace {
// Fixed before any guest code runs, so every thread reads it without a lock.
struct Environment {
    EnvGrants grants;
    std::map<std::string, std::string, std::less<>> values; // only the allowed ones
} environment;

bool env_matches(const std::vector<std::string> &scopes, std::string_view name) {
    return std::any_of(scopes.begin(), scopes.end(), [&](std::string_view scope) {
        return scope.back() == '*' ? name.substr(0, scope.size() - 1) == scope.substr(0, scope.size() - 1) : name == scope;
    });
}
bool env_allowed(std::string_view name) {
    return env_matches(environment.grants.allow, name) && !env_matches(environment.grants.deny, name);
}
// The same text for the same bytes: each broken sequence becomes one U+FFFD.
std::string env_text(std::string_view bytes) {
    std::string text;
    for (size_t at = 0; at < bytes.size();) {
        const auto byte = [&](size_t i) { return static_cast<unsigned char>(bytes[i]); };
        const unsigned lead = byte(at);
        const size_t length = lead < 0x80 ? 1 : lead >= 0xC2 && lead <= 0xDF ? 2 : lead >= 0xE0 && lead <= 0xEF ? 3
            : lead >= 0xF0 && lead <= 0xF4 ? 4 : 0;
        // Too long, a surrogate or beyond U+10FFFF: the second byte tells.
        unsigned low = lead == 0xE0 ? 0xA0 : lead == 0xF0 ? 0x90 : 0x80;
        unsigned high = lead == 0xED ? 0x9F : lead == 0xF4 ? 0x8F : 0xBF;
        size_t read = 1;
        while (read < length && at + read < bytes.size() && byte(at + read) >= low && byte(at + read) <= high) {
            low = 0x80;
            high = 0xBF;
            ++read;
        }
        if (read == length)
            text += bytes.substr(at, read);
        else
            text += "\xEF\xBF\xBD";
        at += read;
    }
    return text;
}
// A program opens it once. A process that hosts saved actors can open it for each
// host, but running code does not say which host it belongs to, so all have the
// permissions of the first.
void open_environment(const EnvGrants &grants) {
    static std::mutex mutex;
    static bool open = false;
    std::lock_guard<std::mutex> guard(mutex);
    if (open) {
        if (grants.allow != environment.grants.allow || grants.deny != environment.grants.deny)
            throw std::runtime_error("every host in one process needs the same --allow-env and --deny-env");
        return;
    }
    environment.grants = grants;
    for (char **entry = environ; entry && *entry; ++entry) {
        const std::string_view line(*entry);
        const auto equals = line.find('=');
        // The name decides, before anything looks at the value.
        if (equals == std::string_view::npos || !env_name(line.substr(0, equals)) || !env_allowed(line.substr(0, equals)))
            continue;
        environment.values.emplace(line.substr(0, equals), env_text(line.substr(equals + 1)));
    }
    open = true;
}
int64_t env_state(std::string_view name) {
    if (!env_name(name))
        return ATTO_SOURCE_ENV_INVALID_NAME;
    if (!env_allowed(name))
        return ATTO_SOURCE_ENV_DENIED;
    return environment.values.find(name) == environment.values.end() ? ATTO_SOURCE_ENV_ABSENT : ATTO_SOURCE_ENV_PRESENT;
}
} // namespace
extern "C" int32_t atto_source_env_state(int64_t name, int64_t *out_state) {
    const auto text = string_value(name);
    if (!text || !out_state)
        return ORES_SOURCE_OP_DENIED;
    *out_state = env_state(*text);
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t atto_source_env_text(int64_t name, int64_t *out_text) {
    const auto text = string_value(name);
    if (!text || !out_text)
        return ORES_SOURCE_OP_DENIED;
    const auto found = environment.values.find(*text);
    *out_text = publish_string(found == environment.values.end() ? std::string_view() : std::string_view(found->second));
    return *out_text ? ORES_SOURCE_OP_OK : ORES_SOURCE_OP_DENIED;
}
