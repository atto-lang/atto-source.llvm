// In place of the storage on several computers, for event_sourced_calls_v1_c_host.hpp. It keeps
// each group in a file, and the "directory" is its name. atto-eventlog.rs tests the real one.
#pragma once
struct EventlogStorage : Journal {
    explicit EventlogStorage(const std::string& directory) : Journal(directory, directory.find("other-tenant") == directory.npos ? "default" : "other", true) {}
    /// As if a program that was killed still had the first actor for a moment.
    atto::event_sourced_v1::Taken take(const atto::event_sourced_v1::Bytes& stream) override {
        static int held = 3;
        if (held > 0 && held--) atto::event_sourced_v1::fail("HELD");
        return Journal::take(stream);
    }
};
