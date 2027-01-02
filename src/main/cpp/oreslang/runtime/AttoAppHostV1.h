#ifndef ATTO_APP_HOST_V1_H
#define ATTO_APP_HOST_V1_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* An Atto process inside another program, such as a phone or desktop app.
 * scripts/build-native-source-cli.sh makes libatto-app.a of a compiled guest and
 * the runtime when ATTO_APP_HOST=1, for a program that has its own `main`.
 *
 * The guest's `main` runs as usual and may have any number of actors. It reads
 * lines from `stdio.in` and writes to `stdio`, which are private to the host and
 * are not the input and output of the app.
 *
 * The app keeps its signals, its exit and its standard streams. The guest runs on
 * threads of its own, with asynchronous signals blocked there. One Atto process
 * runs at a time, and another can start after it was closed.
 *
 * The descriptors below are nonblocking, so the app can watch them in the loop of
 * its main thread. Read them until read() says EAGAIN. What the guest writes is not
 * trusted. Any thread may call these functions, except that nothing may use an
 * app during or after atto_app_close_v1. A broken rule of the runtime still ends the
 * whole app, as abort() does. */
typedef struct AttoAppV1 AttoAppV1;

/* `arguments` are the options of an Atto program, such as "--carriers", "2", then
 * "--" and the guest's own arguments. "--folder" and an absolute path may come before all
 * others: the guest's file paths, and those of --allow-read and --allow-write, are then
 * beneath that folder. Otherwise they are beneath the app's working folder, which on a phone
 * is of no use. The folder has to exist. Returns 0, EBUSY if an Atto process exists, or
 * another errno value. `error` may be NULL, and then `error_bytes` is 0. */
int32_t atto_app_start_v1(int32_t count, const char *const *arguments, AttoAppV1 **out,
                          char *error, size_t error_bytes);

/* What the guest writes, and its errors. Both end when the process does. They
 * belong to the app: do not close them. */
int32_t atto_app_output_v1(const AttoAppV1 *);
int32_t atto_app_errors_v1(const AttoAppV1 *);

/* Writes to the guest's input without waiting. Returns how many bytes were taken,
 * which may be fewer than `size`, and 0 when the input is full. Returns -EPIPE when the
 * process or its input has ended. atto_app_input_v1 becomes writable when there is room
 * again; only watch it. */
int64_t atto_app_write_v1(AttoAppV1 *, const void *bytes, size_t size);
int32_t atto_app_input_v1(const AttoAppV1 *);
/* The guest reads what was written, and then the end of its input. */
int32_t atto_app_finish_input_v1(AttoAppV1 *);

/* Asks the process to end, as SIGTERM does for a program: its cleanup runs, for a
 * limited time. A second request cuts the cleanup short. Code of the guest that calculates
 * without end and never waits does not notice a stop. */
void atto_app_stop_v1(AttoAppV1 *);
/* Waits up to `wait_ms`, or without limit if it is negative. Returns 1 and the exit
 * code when the process has ended, otherwise 0. The code is 143 after a stop. A native
 * thread that the guest started has to end by itself: until then, this returns 0. */
int32_t atto_app_wait_v1(AttoAppV1 *, int64_t wait_ms, int32_t *exit_code);
/* Frees an ended process, and closes the descriptors. EBUSY if it still runs. */
int32_t atto_app_close_v1(AttoAppV1 *);
#ifdef __cplusplus
}
#endif
#endif
