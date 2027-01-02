// Stands in for atto_eventlog_storage.hpp of atto-eventlog.rs: a file, and not five nodes.
#pragma once
#include "EventSourcedActorV1.hpp"

namespace atto::event_sourced_v1 {
struct EventlogStorage : Store {
    explicit EventlogStorage(const std::string& directory) : Store(checked(directory), "tenant-a") {}
    static std::string checked(const std::string& directory) {
        if (directory.find("no-such") != directory.npos) fail("JOURNAL_CONFIGURATION: " + directory + "/journal.conf: " + std::string(100, 'x') + " end");
        return directory;
    }
};
}  // namespace atto::event_sourced_v1
