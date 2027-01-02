// Starts a server that was built with ATTO_ACTOR_UPGRADE=1 and lets one
// operator at a time reach its control socket through a Unix socket that only
// this user can open.
//   upgrade-host SOCKET_PATH SERVER [ARGUMENT...]    run the server
//   upgrade-host --send SOCKET_PATH REQUEST...       one line per request
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
namespace {
[[noreturn]] void fail(const char *what) {
    std::perror(what);
    std::exit(1);
}
sockaddr_un address_of(const char *path) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (std::strlen(path) >= sizeof address.sun_path) {
        errno = ENAMETOOLONG;
        fail(path);
    }
    std::strcpy(address.sun_path, path);
    return address;
}
bool pass(int from, int to) {
    char bytes[4096];
    const auto count = ::read(from, bytes, sizeof bytes);
    return count > 0 && ::write(to, bytes, static_cast<size_t>(count)) == count;
}
pid_t child = -1;
void forward(int signal) { (void)::kill(child, signal); }

int send(int count, char **arguments) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    const auto address = address_of(arguments[0]);
    if (::connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof address))
        fail(arguments[0]);
    int result = 0;
    for (int i = 1; i < count; ++i) {
        const auto request = std::string(arguments[i]) + "\n";
        if (::write(fd, request.data(), request.size()) != static_cast<ssize_t>(request.size()))
            fail("write");
        for (std::string line; line.substr(0, 3) != "ok\n" && line.substr(0, 3) != "ok " && line.substr(0, 6) != "error ";) {
            line.clear();
            for (char byte = 0; byte != '\n'; line += byte)
                if (::read(fd, &byte, 1) != 1)
                    fail("read");
            std::fputs(line.c_str(), stdout);
            result |= line.substr(0, 6) == "error ";
        }
    }
    return result;
}
} // namespace
int main(int argc, char **argv) {
    if (argc >= 4 && !std::strcmp(argv[1], "--send"))
        return send(argc - 2, argv + 2);
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s SOCKET_PATH SERVER [ARGUMENT...]\n       %s --send SOCKET_PATH REQUEST...\n", argv[0], argv[0]);
        return 2;
    }
    (void)std::signal(SIGPIPE, SIG_IGN);
    const auto address = address_of(argv[1]);
    const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
    (void)::umask(0077);
    if (::bind(listener, reinterpret_cast<const sockaddr *>(&address), sizeof address) || ::listen(listener, 4))
        fail(argv[1]);
    int control[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, control))
        fail("socketpair");
    child = ::fork();
    if (child < 0)
        fail("fork");
    if (!child) {
        ::close(control[0]);
        ::close(listener);
        const auto fd = std::to_string(control[1]);
        std::vector<char *> arguments(argv + 2, argv + argc);
        arguments.push_back(const_cast<char *>("--actor-control-fd"));
        arguments.push_back(const_cast<char *>(fd.c_str()));
        arguments.push_back(nullptr);
        ::execv(argv[2], arguments.data());
        fail(argv[2]);
    }
    ::close(control[1]);
    for (const int each : {SIGTERM, SIGINT})
        (void)std::signal(each, forward);
    for (int operator_fd = -1;;) {
        // The operator's side is read only while there is an operator.
        pollfd waits[2] = {{control[0], POLLIN, 0}, {operator_fd >= 0 ? operator_fd : listener, POLLIN, 0}};
        if (::poll(waits, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (waits[0].revents && !pass(control[0], operator_fd)) {
            if (operator_fd < 0)
                break;
            ::close(operator_fd);
            operator_fd = -1;
        }
        if (!waits[1].revents || operator_fd < 0) {
            if (operator_fd < 0 && waits[1].revents)
                operator_fd = ::accept(listener, nullptr, nullptr);
            continue;
        }
        if (!pass(operator_fd, control[0])) {
            ::close(operator_fd);
            operator_fd = -1;
        }
    }
    (void)::unlink(argv[1]);
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
