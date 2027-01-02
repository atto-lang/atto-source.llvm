// The check of docs/ACTOR_BOUNDARY_CHECK_V1.md itself: it follows an actor through
// what may happen, and stops the process at what may not.
#include <algorithm>
#include <array>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#define ATTO_SOURCE_ACTOR_BOUNDARY 1
namespace {
void require(bool condition) {
    if (!condition)
        std::abort();
}
#include "oreslang/runtime/AttoSourceActorLifeV1.inc"
#include "oreslang/runtime/AttoSourceActorBoundaryV1.inc"
const std::string name = "Bank";
int failures = 0;
using Life = std::function<void(MailBoundary &)>;
// `said` is empty for a life that the table allows.
void check(const char *what, const std::string &said, const Life &life) {
    int ends[2];
    if (pipe(ends))
        std::abort();
    const pid_t child = fork();
    if (!child) {
        dup2(ends[1], STDERR_FILENO);
        std::signal(SIGABRT, SIG_DFL);
        MailBoundary boundary;
        boundary.spawn(name, false);
        life(boundary);
        _exit(0);
    }
    close(ends[1]);
    std::string text;
    char buffer[512];
    for (ssize_t n; (n = read(ends[0], buffer, sizeof buffer)) > 0;)
        text.append(buffer, static_cast<size_t>(n));
    close(ends[0]);
    int status = 0;
    waitpid(child, &status, 0);
    const bool stopped = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
    if (said.empty() ? status == 0 : stopped && text.find(said) != std::string::npos)
        return;
    ++failures;
    std::fprintf(stderr, "FAIL %s: status=%d\n%s", what, status, text.c_str());
}
} // namespace
int main() {
    check("two receives, an upgrade and a stop", "", [](MailBoundary &b) {
        b.started(name);
        b.mail(name, 64); b.suspend(name);
        b.mail(name, 64); b.route(name, true); b.ended(name);
        b.resume(name); b.ended(name);
        b.switched(name, true); b.route(name, false);
        b.mail(name, 64); b.ended(name);
        b.stop(name); b.mail(name, 64); b.over(name, false);
    });
    check("a restart, then the program ends", "", [](MailBoundary &b) {
        b.started(name); b.mail(name, 1); b.failed(name); b.restarted(name, false);
        b.started(name); b.shut(name); b.over(name, false);
    });
    check("the program ends during a restart", "", [](MailBoundary &b) {
        b.started(name); b.mail(name, 1); b.failed(name); b.shut(name); b.over(name, false);
    });
    check("a message before the start", "`a message was taken` cannot happen here: child=starting", [](MailBoundary &b) { b.mail(name, 1); });
    check("a second receive of a serial actor", "`a message was taken` cannot happen here", [](MailBoundary &b) {
        b.started(name); b.mail(name, 1); b.suspend(name); b.mail(name, 1);
    });
    check("new code while a receive is open", "`switch_ok` cannot happen here: child=live.upgrading.draining.suspended", [](MailBoundary &b) {
        b.started(name); b.mail(name, 64); b.suspend(name); b.route(name, true); b.switched(name, true);
    });
    check("a message while the code changes", "`a message was taken` cannot happen here", [](MailBoundary &b) {
        b.started(name); b.route(name, true); b.mail(name, 64);
    });
    check("an end that nobody asked for", "`owned_settled` cannot happen here: child=live.serving.idle", [](MailBoundary &b) {
        b.started(name); b.over(name, false);
    });
    check("a message after the end", "cannot happen here: child=done slot=stopped", [](MailBoundary &b) {
        b.started(name); b.stop(name); b.over(name, false); b.mail(name, 1);
    });
    check("a restart after the program began to end", "`backoff_elapsed` cannot happen here: child=done slot=stopped", [](MailBoundary &b) {
        b.started(name); b.mail(name, 1); b.failed(name); b.shut(name); b.restarted(name, false);
    });
    check("a failure after the end", "`panic` cannot happen here: child=done", [](MailBoundary &b) {
        b.started(name); b.stop(name); b.over(name, false); b.failed(name);
    });
    // The life that the runtime itself keeps (AttoSourceActorLifeV1.inc).
    const auto is = [](bool holds, const char *what) {
        if (holds)
            return;
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", what);
    };
    // It does not tell the states in `live` apart, so they have to take these events alike.
    for (const auto event : {ATTO_CHILD_EVENT_STOP, ATTO_CHILD_EVENT_PANIC})
        for (uint8_t state = ATTO_CHILD_STATE_LIVE_SERVING_IDLE; state <= ATTO_CHILD_STATE_LIVE_UPGRADING_SWITCHING; ++state) {
            const auto none = [](uint8_t) { return false; };
            const auto *const row = boundary_row(atto_child_rows_v1, state, event, none);
            const auto *const idle = boundary_row(atto_child_rows_v1, ATTO_CHILD_STATE_LIVE_SERVING_IDLE, event, none);
            is(row && idle && row->target == idle->target && row->emit == idle->emit, atto_child_state_names_v1[state]);
        }
    {
        MailLife life;
        is(!life.spawned() && !life.shut(), "a reserved slot");
        life.spawn(false);
        is(life.starts() && !life.runs(), "a start");
        life.started();
        life.failed();
        is(life.fails() && !life.runs() && life.restarted(true) && life.starts(), "a restart");
        life.started();
        is(life.runs() && !life.shut(), "a stop leaves it to run");
        life.over(false);
        is(life.ended() && !life.shut(), "an end");
    }
    {
        MailLife life;
        life.spawn(false);
        life.started();
        life.failed();
        life.shut_down();
        is(!life.restarted(false) && life.shut() && life.fails(), "no restart when the program ends");
        life.over(false);
        is(life.ended(), "the end of a failed one");
    }
    {
        MailLife life;
        life.stop();
        life.shut_down();
        is(life.given_up() && life.shut() && !life.spawned(), "a slot that is given up");
        life.over(false);
        is(life.ended() && !life.given_up(), "the end of that slot");
    }
    {
        MailLife life;
        life.load(true);
        is(life.starts(), "the first turn of a saved actor");
        life.started();
        life.rest();
        life.load(false);
        is(life.runs(), "a later turn of a saved actor");
    }
    if (failures)
        return 1;
    std::puts("ATTO_ACTOR_BOUNDARY_V1_PASS cases=11 lives=4");
}
