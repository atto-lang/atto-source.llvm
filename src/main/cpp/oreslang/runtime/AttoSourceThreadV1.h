#ifndef ATTO_SOURCE_THREAD_V1_H
#define ATTO_SOURCE_THREAD_V1_H
#include "NativeSourceRecursiveTransferV2.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Native threads of a source program (atto-spec chapter 30): create a thread,
 * run it, join it. The thread has its own heap. Its argument and its result
 * are copied between heaps and never shared. */
typedef struct AttoSourceThreadV1 AttoSourceThreadV1;
enum { ATTO_SOURCE_THREAD_NAME = 1, ATTO_SOURCE_THREAD_STACK_SIZE = 2 };
/* What a thread's function did. */
enum { ATTO_SOURCE_THREAD_RETURNED = 0, ATTO_SOURCE_THREAD_PANICKED = 1, ATTO_SOURCE_THREAD_THREW = 2, ATTO_SOURCE_THREAD_RAISED = 3 };
/* Compiled code for one entry function. It runs on the new thread, takes its
 * argument, calls the function and hands over the result. stack_bytes is the
 * size of its stack. Compiled code bounds its calls by what is left of it. */
typedef int32_t (*AttoSourceThreadEntryV1)(AttoSourceThreadV1 *, uint64_t stack_bytes);
typedef struct {
    AttoSourceThreadEntryV1 entry;
    OresSourceValueLayoutV2 argument, result;
} AttoSourceThreadDescriptorV1;

/* Describes a thread and copies its argument. Starts nothing. `options` says
 * which of the name and the stack size are given; run checks their values. */
int32_t atto_source_thread_create(const AttoSourceThreadDescriptorV1 *descriptor, const OresSourceValueAccessV2 *access,
                                  int64_t argument, int64_t options, int64_t name, int64_t stack_size,
                                  int64_t *out_thread);
/* Starts the operating system thread, or reports why it cannot. Either way the
 * created thread is used up. A null `error` means that nobody traps the failure here. */
int32_t atto_source_thread_run(int64_t thread, int64_t *out_handle, OresSourceErrorV1 *error);
/* Waits for the thread's end without blocking a worker. */
int32_t atto_source_thread_join(int64_t handle, int64_t pc);
int32_t atto_source_thread_join_result(const OresSourceValueAccessV2 *access, int64_t *out, OresSourceErrorV1 *error);
/* For the compiled entry only, on its own thread. */
int32_t atto_source_thread_argument(AttoSourceThreadV1 *, const OresSourceValueAccessV2 *access, int64_t *out);
int32_t atto_source_thread_return(AttoSourceThreadV1 *, const OresSourceValueAccessV2 *access, int64_t result);
#ifdef __cplusplus
}
static_assert(sizeof(AttoSourceThreadDescriptorV1) == 88, "thread descriptor ABI");
#endif
#endif
