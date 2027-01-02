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
        b.started(name); b.mail(name, 1); b.failed(name); b.shut(name); b.restarted(name, false); b.over(name, false);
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
    check("a restart after the program began to end", "`init_ok` cannot happen here: child=done slot=stopped", [](MailBoundary &b) {
        b.started(name); b.mail(name, 1); b.failed(name); b.shut(name); b.restarted(name, false); b.started(name);
    });
    check("a failure after the end", "`panic` cannot happen here: child=done", [](MailBoundary &b) {
        b.started(name); b.stop(name); b.over(name, false); b.failed(name);
    });
    if (failures)
        return 1;
    std::puts("ATTO_ACTOR_BOUNDARY_V1_PASS cases=11");
}
