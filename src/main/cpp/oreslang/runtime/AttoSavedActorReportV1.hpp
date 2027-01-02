// How a table of saved actors is doing, as OpenMetrics text. The text is the same as that of
// atto-source.java and atto-source.net, except that a node here is a version of the code.
#pragma once

#include <array>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <string_view>

namespace atto::saved_actor_v1 {

/// The writes of this process, each with its wait for the drive.
struct Saves {
    static constexpr std::array<const char *, 7> bounds{"0.001", "0.005", "0.025", "0.1", "0.5", "2.5", "10.0"};
    static constexpr std::array<std::uint64_t, 7> bounds_ns{1'000'000, 5'000'000, 25'000'000, 100'000'000, 500'000'000, 2'500'000'000, 10'000'000'000};

    std::uint64_t failed = 0, nanoseconds = 0;
    std::array<std::uint64_t, 8> took{}; // by the first bound that holds; the last ones took longer

    void add(std::uint64_t time, bool saved) {
        std::size_t i = 0;
        while (i < bounds_ns.size() && time > bounds_ns[i])
            ++i;
        ++took[i];
        nanoseconds += time;
        failed += !saved;
    }
};

struct Report {
    struct Node {
        std::uint64_t saved = 0, stopped = 0, converted = 0;
    };
    std::string actor;
    std::uint64_t shards = 0, active = 0, stopped = 0, waiting_messages = 0, waiting_outputs = 0;
    std::map<std::string, Node> nodes;
    Saves saves;
    bool removal_fails = false;
};

/// Keys and reasons are not in it, as they can be private and there may be very many.
inline std::string open_metrics(const Report &report) {
    std::string text;
    const auto label = [](std::string_view value) {
        std::string quoted;
        for (const char c : value) {
            if (c == '\\' || c == '"')
                quoted += '\\';
            quoted += c == '\n' ? std::string("\\n") : std::string(1, c);
        }
        return quoted;
    };
    const auto actor = "actor=\"" + label(report.actor) + '"';
    const auto family = [&](const std::string &name, const char *type, const char *help) {
        text += "# TYPE atto_durable_" + name + ' ' + type + "\n# HELP atto_durable_" + name + ' ' + help + '\n';
    };
    const auto sample = [&](const std::string &name, const std::string &labels, std::uint64_t value) {
        text += "atto_durable_" + name + '{' + labels + "} " + std::to_string(value) + '\n';
    };
    const auto one = [&](const char *name, const char *help, std::uint64_t value) {
        family(name, "gauge", help);
        sample(name, actor, value);
    };
    const auto by_node = [&](const std::string &name, const char *help, std::uint64_t Report::Node::*value) {
        family(name, "counter", help);
        for (const auto &[node, did] : report.nodes)
            sample(name + "_total", actor + ",node=\"" + label(node) + '"', did.*value);
    };
    one("shards", "Shards that this process runs.", report.shards);
    one("keys_active", "Keys in the memory of this process.", report.active);
    one("keys_stopped", "Keys of this process that stopped and wait for resume.", report.stopped);
    one("messages_waiting", "Messages of all processes that are accepted and have not run.", report.waiting_messages);
    one("outputs_waiting", "Outputs of all processes that are saved and not delivered.", report.waiting_outputs);
    one("removal_failing", "1 if the last removal of old message IDs failed.", report.removal_fails ? 1 : 0);
    by_node("messages_run", "Messages that were run and saved.", &Report::Node::saved);
    by_node("key_stops", "Times that a key stopped.", &Report::Node::stopped);
    by_node("keys_converted", "Keys whose state was converted from another version.", &Report::Node::converted);
    family("saves_failed", "counter", "Writes to the store that failed.");
    sample("saves_failed_total", actor, report.saves.failed);
    text += "# TYPE atto_durable_save_seconds histogram\n# UNIT atto_durable_save_seconds seconds\n"
            "# HELP atto_durable_save_seconds Time of each write to the store.\n";
    std::uint64_t within = 0;
    for (std::size_t i = 0; i < report.saves.took.size(); ++i) {
        within += report.saves.took[i];
        sample("save_seconds_bucket", actor + ",le=\"" + (i == Saves::bounds.size() ? "+Inf" : Saves::bounds[i]) + '"', within);
    }
    sample("save_seconds_count", actor, within);
    char seconds[48];
    std::snprintf(seconds, sizeof seconds, "%" PRIu64 ".%09" PRIu64, report.saves.nanoseconds / 1'000'000'000, report.saves.nanoseconds % 1'000'000'000);
    return text + "atto_durable_save_seconds_sum{" + actor + "} " + seconds + "\n# EOF\n";
}

} // namespace atto::saved_actor_v1
