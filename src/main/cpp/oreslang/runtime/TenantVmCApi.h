#pragma once
/* The shared tenant-VM core, for hosts in other languages: Cranelift, .NET, Java and Graal embed it
 * through these functions instead of writing their own sandbox.
 *
 * Guest code only ever runs on the host's own carrier threads, never on a caller's thread, so it
 * never runs on a thread that the calling language's runtime manages.
 *
 * FROZEN: every number and signature below. Additions go at the end and raise ORES_VM_C_API_VERSION.
 * tests/tenant-vm/hostile-suite holds the attacks that each embedding host has to survive.
 *
 * A handle may be used from any thread. The caller must not free one while another call uses it, and
 * must free every VM and actor handle before the host. Every function accepts NULL handles. */
#include "oreslang/runtime/TenantVmGuestAbi.h"
#include <stdint.h>
#if defined(TENANT_VM_C_API_EXPORT)
#define ORES_VM_C_API __attribute__((visibility("default")))
#else
#define ORES_VM_C_API
#endif
#ifdef __cplusplus
extern "C" {
#endif
#define ORES_VM_C_API_VERSION 1u
/* Call this first and refuse to run if it is lower than the version you were written for. */
ORES_VM_C_API uint32_t ores_vm_c_api_version(void);

enum {
    ORES_VM_C_OK = 0,
    ORES_VM_C_INVALID_ARGUMENT = 1,
    ORES_VM_C_DUPLICATE_TENANT = 2,
    ORES_VM_C_TENANT_QUOTA = 3,
    ORES_VM_C_HEAP_QUOTA = 4,
    ORES_VM_C_OUT_OF_ADDRESS_SPACE = 5,
    ORES_VM_C_STALE_HANDLE = 6,
    ORES_VM_C_FOREIGN_HANDLE = 7,
    ORES_VM_C_NOT_RUNNING = 8,
    ORES_VM_C_BUSY = 9,
    ORES_VM_C_PAYLOAD_TOO_LARGE = 10,
    ORES_VM_C_ACTOR_QUOTA = 11,
    ORES_VM_C_UNKNOWN_ACTOR = 12,
    ORES_VM_C_ACTOR_STOPPING = 13,
    ORES_VM_C_MAILBOX_FULL = 14,
    ORES_VM_C_HEAP_BUDGET = 15,
    ORES_VM_C_BAD_KIND = 16,
    ORES_VM_C_GUEST_ERROR = 17,
    ORES_VM_C_REPLY_TOO_LARGE = 18,
    ORES_VM_C_TENANT_FAILED = 19,
    ORES_VM_C_HOST_CLOSED = 20,
    ORES_VM_C_SIGNAL_HANDLER_LOST = 21,
    ORES_VM_C_ACTOR_RESTARTED = 22,
    ORES_VM_C_ACTOR_TERMINATED = 23,
    ORES_VM_C_CONFIDENTIAL_COMPUTE_UNAVAILABLE = 24
};
/* Why a VM ended. */
enum {
    ORES_VM_C_REASON_NONE = 0,
    ORES_VM_C_REASON_MEMORY_FAULT = 1,
    ORES_VM_C_REASON_WILD_ACCESS = 2,
    ORES_VM_C_REASON_STACK_OVERFLOW = 3,
    ORES_VM_C_REASON_TRAP = 4,
    ORES_VM_C_REASON_TURN_DEADLINE = 5,
    ORES_VM_C_REASON_CPU_BUDGET = 6,
    ORES_VM_C_REASON_HOST_KILL = 7,
    ORES_VM_C_REASON_HOST_CLOSED = 8
};

typedef struct OresVmCHost OresVmCHost;
typedef struct OresVmCVm OresVmCVm;
typedef struct OresVmCActor OresVmCActor;
typedef struct OresVmCGuest OresVmCGuest;

ORES_VM_C_API OresVmCHost* ores_vm_c_host_new(uint32_t carriers, uint32_t max_vms);
/* Kills every remaining VM. */
ORES_VM_C_API void ores_vm_c_host_free(OresVmCHost*);
/* TRUSTED code only: nothing checks that `module` follows the guest ABI's addressing rule. Tenants'
 * code goes through ores_vm_c_guest_load. */
ORES_VM_C_API OresVmCVm* ores_vm_c_open(OresVmCHost*, const char* tenant_id, const OresVmGuestModule* module,
                                        uint32_t turn_deadline_ms, int32_t* status);
/* A lowered guest library, admitted by its SHA-256. NULL if it is not exactly those bytes. */
ORES_VM_C_API OresVmCGuest* ores_vm_c_guest_load(const char* path, const char* sha256_hex);
ORES_VM_C_API void ores_vm_c_guest_free(OresVmCGuest*);
/* The VM keeps the library mapped for as long as it needs it. */
ORES_VM_C_API OresVmCVm* ores_vm_c_open_guest(OresVmCHost*, const char* tenant_id, const OresVmCGuest*,
                                              uint32_t turn_deadline_ms, int32_t* status);
/* Frees the handle only. The VM goes on until it is killed, shut down, or its host is freed. */
ORES_VM_C_API void ores_vm_c_vm_free(OresVmCVm*);
ORES_VM_C_API OresVmCActor* ores_vm_c_spawn(OresVmCHost*, OresVmCVm*, uint32_t kind, int32_t* status);
/* Frees the handle only. The actor goes on. */
ORES_VM_C_API void ores_vm_c_actor_free(OresVmCActor*);
/* Blocks the caller until the turn ends. If `output` is too small the status is
 * ORES_VM_C_REPLY_TOO_LARGE and *output_length is the size needed, but the turn has already run. */
ORES_VM_C_API int32_t ores_vm_c_call(OresVmCHost*, OresVmCActor*, const uint8_t* input, uint32_t input_length,
                                     uint8_t* output, uint32_t output_capacity, uint32_t* output_length);
/* Queued mail still runs; then the actor ends. */
ORES_VM_C_API int32_t ores_vm_c_stop_actor(OresVmCHost*, OresVmCActor*);
/* Queued mail still runs; then the VM ends. */
ORES_VM_C_API int32_t ores_vm_c_begin_shutdown(OresVmCHost*, OresVmCVm*);
ORES_VM_C_API int32_t ores_vm_c_kill(OresVmCHost*, OresVmCVm*);
/* Blocks until the VM's memory is gone and no thread can be inside it. Returns an
 * ORES_VM_C_REASON_ value, or -1 for a NULL handle. */
ORES_VM_C_API int32_t ores_vm_c_wait_closed(OresVmCHost*, OresVmCVm*);
ORES_VM_C_API const char* ores_vm_c_status_name(int32_t status);
ORES_VM_C_API const char* ores_vm_c_reason_name(int32_t reason);
#ifdef __cplusplus
}
#endif
