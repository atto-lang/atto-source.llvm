#ifndef ATTO_NATIVE_SESSION_H
#define ATTO_NATIVE_SESSION_H
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>

#ifndef ATTO_SESSION_TIMEOUT_MS
#define ATTO_SESSION_TIMEOUT_MS 15000
#endif

enum { SESSION_CALL = 6, SESSION_INPUT = 64, SESSION_IO = 70, SESSION_TIMEOUT = 124 };

static unsigned operand(const char *step) {
    return (unsigned)(step[1] - '0') * 10 + (unsigned)(step[2] - '0');
}

// Reject a malformed or stale plan before the first side effect. Only scalar
// producing instructions can be referenced. A live final statement is scoped.
static int valid_plan(const char *plan, int *needs_prepare) {
    int child = 0;
    if (!plan) return 0;
    for (unsigned i = 0; i <= 64; ++i) {
        const char *s = plan + 3*i;
        if (!s[0] || s[1] < '0' || s[1] > '9' || s[2] < '0' || s[2] > '9') return 0;
        unsigned ref = operand(s);
        switch (s[0]) {
        case 'a': if (ref) return 0; break;
        case 'p':
            if (ref || child) return 0;
            child = *needs_prepare = 1;
            break;
        case 'c':
            if (ref || !child) return 0;
            child = 0;
            break;
        case 's': case 'v': case 'r':
            if (ref >= i || !strchr("avs",plan[3*ref])) return 0;
            if (s[0] == 's' && !child) return 0;
            if (s[0] == 'r') return !s[3];
            break;
        default: return 0;
        }
    }
    return 0;
}

static int64_t now_ms(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return -1;
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// One absolute budget covers input, every frame and process teardown.
static int ready(int fd, short events, int64_t end) {
    struct pollfd p = {fd, events, 0};
    for (;;) {
        int64_t now = now_ms();
        if (now < 0) return SESSION_IO;
        if (now >= end) return SESSION_TIMEOUT;
        int n = poll(&p, 1, (int)(end - now));
        if (n > 0) return p.revents & (events | POLLHUP) ? 0 : SESSION_IO;
        if (!n) return SESSION_TIMEOUT;
        if (errno != EINTR) return SESSION_IO;
    }
}

static int read_payload(uint8_t *data, size_t len, int64_t end) {
    size_t used = 0;
    for (;;) {
        int rc = ready(STDIN_FILENO, POLLIN, end);
        if (rc) return rc;
        ssize_t n = read(STDIN_FILENO, data + used, len + 1 - used);
        if (!n) return used == len ? 0 : SESSION_INPUT;
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return SESSION_INPUT;
        }
        used += (size_t)n;
        if (used > len) return SESSION_INPUT;
    }
}

static int send_all(int fd, const uint8_t *data, size_t len, int64_t end) {
    while (len) {
        int rc = ready(fd,POLLOUT,end);
        if (rc) return rc;
        ssize_t n = send(fd,data,len,MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (n <= 0) return SESSION_IO;
        data += n;
        len -= (size_t)n;
    }
    return 0;
}

static int reply(int fd, int64_t end, int64_t *value) {
    char line[24];
    size_t used = 0;
    while (used < sizeof line - 1) {
        int rc = ready(fd,POLLIN,end);
        if (rc) return rc;
        ssize_t n = recv(fd,line+used,sizeof line - 1 - used,MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) return SESSION_IO;
        used += (size_t)n;
        if (!memchr(line,'\n',used)) continue;
        if (line[used-1] != '\n' || memchr(line,0,used)) return SESSION_IO;
        line[used] = 0;
        if (!strcmp(line,"6 0\n")) return SESSION_CALL;
        if (used < 4 || line[0] != '0' || line[1] != ' ' ||
            (line[2] == '0' && used != 4)) return SESSION_IO;
        // All archive operations have nonnegative success values.
        int64_t v = 0;
        for (size_t i=2; i<used-1; ++i) {
            int d = line[i] - '0';
            if (d < 0 || d > 9 || v > (INT64_MAX-d)/10) return SESSION_IO;
            v = v*10 + d;
        }
        *value = v;
        return 0;
    }
    return SESSION_IO;
}

struct session {
    int fd;
    int64_t end;
    const uint8_t *data;
    size_t len;
};

static void little_endian(uint8_t *p, uint64_t n, unsigned width) {
    for (unsigned i = 0; i < width; ++i) { p[i] = (uint8_t)n; n >>= 8; }
}

static int frame(struct session *s, uint8_t op, int64_t generation, int64_t row, int64_t *value) {
    uint8_t head[21];
    size_t size = 5;
    size_t bytes = (op == 2 || op == 3 || op == 6) ? s->len : 0;
    head[4] = op;
    if (op == 6 || op == 7) { little_endian(head+size, (uint64_t)generation, 8); size += 8; }
    if (op == 3 || op == 6) { little_endian(head+size, (uint64_t)row, 8); size += 8; }
    little_endian(head, size-4+bytes, 4);
    int rc = send_all(s->fd, head, size, s->end);
    if (!rc && bytes) rc = send_all(s->fd, s->data, bytes, s->end);
    return rc ? rc : reply(s->fd, s->end, value);
}

static int execute_plan(struct session *s, const char *plan, int prepare, int64_t *result) {
    int64_t values[64] = {0}, generation = 0, value = 0;
    int rc;
    if (prepare) {
        rc = frame(s, 8, 0, 0, &value);
        if (rc || !(value & 1)) return rc ? rc : SESSION_CALL;
    }
    rc = frame(s, 1, 0, 0, &value);
    if (rc || value != 1) return rc ? rc : SESSION_IO;
    for (unsigned i=0; !rc; ++i) {
        const char *step = plan + i*3;
        unsigned ref = operand(step);
        if (*step == 'r') { *result = values[ref]; break; }
        if (*step == 'p') {
            rc = frame(s,5,0,0,&generation);
            if (!rc && !generation) rc = SESSION_IO;
        } else if (*step == 'c') {
            rc = frame(s,7,generation,0,&value);
            generation = 0; // Never replay a close after a lost response.
            if (!rc && value != 1) rc = SESSION_IO;
        } else {
            uint8_t op = *step == 'a' ? 2 : *step == 'v' ? 3 : 6;
            rc = frame(s,op,generation,values[ref],&values[i]);
            if (!rc && (op == 2 ? !values[i] : values[i] != (int64_t)s->len)) rc = SESSION_IO;
        }
    }
    // A call error preserves framing. Broken protocol or deadline instead
    // forces worker teardown; do not write another frame into a stale stream.
    if (rc && rc != SESSION_CALL) return rc;
    if (generation) {
        int final = frame(s,7,generation,0,&value);
        if (final && final != SESSION_CALL) return final;
        if (final || value != 1) rc = SESSION_CALL;
    }
    int close_status = frame(s,4,0,0,&value);
    if (close_status) return close_status;
    return value == 1 ? rc : SESSION_IO;
}

static int finish_worker(pid_t pid, int fd, int64_t end, int rc) {
    if (!rc || rc == SESSION_CALL) {
        if (shutdown(fd,SHUT_WR)) rc = SESSION_IO;
        else {
            int status = ready(fd,POLLIN,end);
            uint8_t extra;
            if (status) rc = status;
            else if (recv(fd,&extra,1,MSG_DONTWAIT) != 0) rc = SESSION_IO;
        }
    }
    close(fd);
    while (!rc || rc == SESSION_CALL) {
        int status;
        pid_t got = waitpid(pid,&status,WNOHANG);
        if (got == pid) return WIFEXITED(status) && !WEXITSTATUS(status) ? rc : SESSION_IO;
        if (got < 0 && errno != EINTR) return SESSION_IO;
        int64_t now = now_ms();
        if (now < 0 || now >= end) { rc = SESSION_TIMEOUT; break; }
        (void)poll(NULL,0,1);
    }
    (void)kill(pid,SIGKILL);
    while (waitpid(pid,NULL,0) < 0 && errno == EINTR) {}
    return rc;
}

int atto_native_launch_session(int argc, char **argv, const char *pkg,
                               const char *symbol, const char *digest, const char *plan) {
    int prepare = 0;
    if (!admitted(argc,argv,pkg,symbol,digest,10) || strcmp(pkg,"archive_store") ||
        strcmp(symbol,"session_blocking") || !valid_plan(plan,&prepare)) return 1;
    const char *length = argv[9];
    if (!*length || (length[0] == '0' && length[1])) return 1;
    size_t len = 0;
    for (const char *p = length; *p; ++p) {
        if (*p < '0' || *p > '9') return 1;
        len = len*10 + (size_t)(*p-'0');
        if (len > 1048576) return 1;
    }
    int64_t start = now_ms();
    if (start < 0) return SESSION_IO;
    int64_t end = start + ATTO_SESSION_TIMEOUT_MS;
    uint8_t *data = malloc(len+1);
    if (!data) return SESSION_IO;
    int rc = read_payload(data,len,end);
    int pair[2];
    if (!rc && socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,pair)) rc = SESSION_IO;
    if (rc) { free(data); return rc; }
    pid_t parent = getpid();
    pid_t pid = fork();
    if (!pid) {
        if (prctl(PR_SET_PDEATHSIG,SIGKILL) || getppid() != parent) _exit(126);
        close(pair[0]);
        if (dup2(pair[1],STDIN_FILENO) < 0 || dup2(pair[1],STDOUT_FILENO) < 0) _exit(126);
        close(pair[1]);
        char *args[] = {argv[5],argv[6],"--profile","regular","--allow-native",argv[2],
                        argv[4],"--host",argv[7],argv[8],"serve-bytes",argv[3],NULL};
        char *env[] = {NULL};
        execve(argv[5],args,env);
        _exit(126);
    }
    close(pair[1]);
    int64_t result = 0;
    if (pid < 0) { close(pair[0]); rc = SESSION_IO; }
    else {
        struct session s = {pair[0], end, data, len};
        rc = execute_plan(&s,plan,prepare,&result);
        rc = finish_worker(pid,pair[0],end,rc);
    }
    free(data);
    if (!rc && (printf("%" PRId64 "\n",result) < 0 || fflush(stdout))) return SESSION_IO;
    return rc;
}
#endif
