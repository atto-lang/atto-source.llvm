// Sends the requests of event_sourced_calls_v1_host.cpp through atto_event_sourced_calls_run_v1.
#pragma once
#include "EventSourcedJournalsV1.hpp"

// As a group of computers that has no majority at the moment.
static int busy = 0;
struct Journal : atto::event_sourced_v1::Store {
    using Store::Store;
    static void ask() { if (busy && --busy == 0) atto::event_sourced_v1::fail("NO_MAJORITY"); }
    atto::event_sourced_v1::Settled prepare(const atto::event_sourced_v1::Part& part, const atto::event_sourced_v1::Bytes& home) override { return ask(), Store::prepare(part, home); }
    atto::event_sourced_v1::Receipt cancel(const atto::event_sourced_v1::Bytes& stream, std::int64_t epoch, const atto::event_sourced_v1::TransactionName& name,
                                           const atto::event_sourced_v1::Bytes& reply) override { return ask(), Store::cancel(stream, epoch, name, reply); }
};
#define ATTO_EVENT_SOURCED_FILE Journal
#define ATTO_EVENT_SOURCED_PROBE probe_
static atto::event_sourced_v1::Probe probe_;
#include "EventSourcedHostV1.cpp"

namespace c_calls {
inline Input in(const std::string& of) { return {reinterpret_cast<const std::uint8_t*>(of.data()), static_cast<std::int64_t>(of.size())}; }

class Calls {
public:
    Calls(const std::vector<std::string>& files, const std::vector<const Program*>& programs, std::size_t most_open, Probe probe) {
        probe_ = std::move(probe);
        char error[512];
        std::vector<Input> paths;
        for (const std::string& file : files) paths.push_back(in(file));
        const std::string tenant = "default";
        store_ = files.size() == 1 ? atto_event_sourced_store_open_v1(paths[0], in(tenant), error)
                                   : atto_event_sourced_store_open_several_v1(paths.data(), static_cast<std::int64_t>(paths.size()), in(tenant), error);
        if (!store_) fail(error);
        const std::vector<const void*> list(programs.begin(), programs.end());
        calls_ = atto_event_sourced_calls_new_v1(store_, list.data(), static_cast<std::int64_t>(list.size()), static_cast<std::int64_t>(most_open), error);
        if (!calls_) fail(error);
    }
    ~Calls() {
        atto_event_sourced_calls_free_v1(calls_);
        atto_event_sourced_store_close_v1(store_);
    }
    std::int64_t finish_open() { return atto_event_sourced_calls_finish_open_v1(calls_); }
    std::vector<std::string> call(const std::vector<std::string_view>& requests) {
        std::vector<Input> list;
        for (const std::string_view one : requests) list.push_back({reinterpret_cast<const std::uint8_t*>(one.data()), static_cast<std::int64_t>(one.size())});
        if (!atto_event_sourced_calls_run_v1(calls_, list.data(), static_cast<std::int64_t>(list.size()))) throw std::bad_alloc();
        std::vector<std::string> answers;
        for (std::size_t i = 0; i < list.size(); ++i) {
            Input answer;
            const bool again = atto_event_sourced_calls_answer_v1(calls_, static_cast<std::int64_t>(i), &answer);
            answers.push_back(text(answer));
            if (again != atto::event_sourced_v1::Calls::again(answers.back())) fail("AGAIN");
        }
        return answers;
    }

private:
    atto_event_sourced_store_v1* store_;
    atto_event_sourced_calls_v1* calls_;
};
}  // namespace c_calls
