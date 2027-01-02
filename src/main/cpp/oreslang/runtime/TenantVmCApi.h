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
#define ORES_VM_C_API_VERSION 12u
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

/* ---- Added in version 2: turns that do not hold a thread ----
 *
 * Start turns from any thread, and let one thread of your own take the ends out of a queue. There is no
 * callback, because it would run on a carrier. A language runtime would then manage that thread, and
 * could stop it or inspect it in the middle of a guest. */
typedef struct OresVmCQueue OresVmCQueue;
typedef struct OresVmCTurnEnd {
    uint64_t token;        /* the one given to ores_vm_c_start */
    const uint8_t* reply;  /* NULL if it is empty. Valid until ores_vm_c_turn_end_free. */
    uint32_t reply_length;
    int32_t status;
    void* owner;           /* of the reply */
} OresVmCTurnEnd;

ORES_VM_C_API OresVmCQueue* ores_vm_c_queue_new(void);
/* Ends that nobody took are dropped, and so are those of turns that still run. No thread may be inside
 * ores_vm_c_queue_take. */
ORES_VM_C_API void ores_vm_c_queue_free(OresVmCQueue*);
/* Never blocks. If the status is ORES_VM_C_OK, the queue gets exactly one end with this token, perhaps
 * before this returns. With any other status it gets none. */
ORES_VM_C_API int32_t ores_vm_c_start(OresVmCHost*, OresVmCActor*, const uint8_t* input, uint32_t input_length,
                                      OresVmCQueue*, uint64_t token);
/* Blocks until there is an end, then takes up to `capacity` of them. Returns how many. Returns 0 only if
 * the queue is closed and every end has been taken. Go by the token, not by the order: the ends of two
 * turns can arrive the other way round, even if they are turns of one actor. */
ORES_VM_C_API uint32_t ores_vm_c_queue_take(OresVmCQueue*, OresVmCTurnEnd* ends, uint32_t capacity);
/* Once for each end that was taken. */
ORES_VM_C_API void ores_vm_c_turn_end_free(const OresVmCTurnEnd*);
/* Refuses new turns with ORES_VM_C_HOST_CLOSED. Those that run still get their end. */
ORES_VM_C_API void ores_vm_c_queue_close(OresVmCQueue*);

/* ---- Added in version 3: limits and usage of each tenant ---- */
/* Start from ores_vm_c_default_limits. Zero is refused, except where it has a meaning below. The names behind the
 * arrows are the statuses and reasons that a tenant at its limit gets. */
typedef struct OresVmCLimits {
    uint64_t heap_bytes;          /* memory of all its actors -> HEAP_BUDGET. Counts against the host's total from the start */
    uint64_t max_queued_bytes;    /* host memory that its mail may hold -> BUSY */
    uint64_t cpu_budget_ms;       /* turn time over its whole life, 0 = no limit -> it ends, REASON_CPU_BUDGET */
    uint32_t max_actors;          /* alive at once -> ACTOR_QUOTA */
    uint32_t mailbox_capacity;    /* messages waiting for one actor -> MAILBOX_FULL */
    uint32_t max_inflight;        /* messages waiting in the whole tenant -> BUSY */
    uint32_t max_parallel_turns;  /* threads it can hold at once; more turns wait */
    uint32_t max_payload_bytes;   /* one message -> PAYLOAD_TOO_LARGE */
    uint32_t max_reply_bytes;     /* one reply -> REPLY_TOO_LARGE */
    uint32_t turn_deadline_ms;    /* CPU time of one turn */
    uint32_t restart_budget;      /* restarts of one actor in the window, 0 = none -> ACTOR_TERMINATED */
    uint32_t restart_window_ms;
    uint32_t restart_backoff_ms;  /* before its next turn, doubling with each failure in the window. 0 = no wait */
} OresVmCLimits;
ORES_VM_C_API void ores_vm_c_default_limits(OresVmCLimits*);
/* As ores_vm_c_open and ores_vm_c_open_guest. */
ORES_VM_C_API OresVmCVm* ores_vm_c_open_limited(OresVmCHost*, const char* tenant_id, const OresVmGuestModule* module,
                                                const OresVmCLimits*, int32_t* status);
ORES_VM_C_API OresVmCVm* ores_vm_c_open_guest_limited(OresVmCHost*, const char* tenant_id, const OresVmCGuest*,
                                                      const OresVmCLimits*, int32_t* status);

typedef struct OresVmCUsage {
    /* Only grow. After the tenant has ended they are final, and stay readable for as long as its handle. */
    uint64_t turns;              /* that were started */
    uint64_t turn_ns;            /* how long they held a thread: elapsed time, so it includes waiting for a busy CPU */
    uint64_t actor_restarts;
    uint64_t actors_terminated;  /* they spent their restart budget */
    uint64_t mail_lost;          /* by restarts, where no caller could be told */
    uint64_t mail_abandoned;     /* was waiting for an actor that was terminated */
    /* Of this moment. Zero after the tenant has ended. */
    uint64_t committed_bytes;    /* memory taken from the system */
    uint64_t used_bytes;         /* of it, given to actors */
    uint64_t live_actors;
    uint64_t waiting_messages;
} OresVmCUsage;
/* Can wait for a moment while the tenant ends. */
ORES_VM_C_API int32_t ores_vm_c_usage(OresVmCHost*, OresVmCVm*, OresVmCUsage*);

/* ---- Added in version 4: typed messages as JSON ----
 *
 * An actor with typed messages takes and answers frames. These functions turn JSON into frames and back, by the
 * actors.json that is next to the guest's library. TenantVmTypes.hpp says what each type looks like as JSON. */
typedef struct OresVmCTypes OresVmCTypes;
enum {
    ORES_VM_C_VALUE_OK = 0,
    ORES_VM_C_VALUE_REFUSED = 1,  /* the output is the reason, for a person to read */
    ORES_VM_C_VALUE_TOO_LONG = 2  /* the output does not fit. Nothing was written. Ask again with *output_length bytes */
};
/* All text here is UTF-8 with a length, and without a NUL at its end, except `sha256_hex` and `type`.
 * *output_length is always set, and `output` only for OK and REFUSED. *types is NULL unless the result is OK. */
ORES_VM_C_API int32_t ores_vm_c_types_read(const char* actors_json, uint64_t actors_json_length, const char* sha256_hex,
                                           OresVmCTypes** types, char* output, uint64_t output_capacity, uint64_t* output_length);
ORES_VM_C_API void ores_vm_c_types_free(OresVmCTypes*);
/* A message for an actor of that kind. `type` is the name of the message's class or enum, or its type as in
 * actors.json, or "init" for the arguments of an actor. With NULL the value has to fit exactly one type that the actor
 * receives. */
ORES_VM_C_API int32_t ores_vm_c_to_frame(const OresVmCTypes*, uint32_t kind, const char* type, const char* json,
                                         uint64_t json_length, uint8_t* output, uint64_t output_capacity, uint64_t* output_length);
/* A reply of an actor of that kind, or of main. An actor that answers nothing has empty replies, which are no frames. */
ORES_VM_C_API int32_t ores_vm_c_from_frame(const OresVmCTypes*, uint32_t kind, const uint8_t* frame, uint64_t frame_length,
                                           char* output, uint64_t output_capacity, uint64_t* output_length);

/* ---- Added in version 5: services, which are actors whose work the host does ----
 *
 * A guest can do nothing outside its VM by itself. To let it, the host starts a service in that VM and tells a guest actor
 * about it with ores_vm_c_to_frame_with. To its senders it is an actor of the kind it was started as, but none of its guest
 * code runs. Threads of the host take its messages, decide, and answer. A guest that starts the same kind itself gets an
 * ordinary actor, which can do no more than any other. */
typedef struct OresVmCServices OresVmCServices; /* the messages of any number of services and tenants */
typedef struct OresVmCServiceMail {
    uint64_t token;          /* the one given to ores_vm_c_spawn_service */
    OresVmCActor* sender;    /* belongs to this message. The core says who it is, not the guest. */
    const uint8_t* payload;  /* NULL if it is empty */
    uint32_t payload_length;
    uint32_t sender_kind;
    void* owner;
} OresVmCServiceMail;

ORES_VM_C_API OresVmCServices* ores_vm_c_services_new(void);
/* No thread may be inside ores_vm_c_services_take. */
ORES_VM_C_API void ores_vm_c_services_free(OresVmCServices*);
/* Every take returns 0 from now on. Messages that nobody took stay with their tenant. So shutting that down waits forever,
 * and it has to be killed. */
ORES_VM_C_API void ores_vm_c_services_close(OresVmCServices*);
/* The handle is for ores_vm_c_to_frame_with and ores_vm_c_stop_actor. Guests cannot stop a service. */
ORES_VM_C_API OresVmCActor* ores_vm_c_spawn_service(OresVmCHost*, OresVmCVm*, uint32_t kind, OresVmCServices*, uint64_t token,
                                                    int32_t* status);
/* Blocks until there is a message and returns 1, or 0 once closed. Any number of threads may take. Tenants take turns.
 * Several may have messages of one service at the same time. */
ORES_VM_C_API int32_t ores_vm_c_services_take(OresVmCServices*, OresVmCServiceMail*);
/* Sends the sender a message, as the one answer to this. It takes over the request's place, so a full mailbox cannot refuse
 * it, nor can a tenant that is shutting down. What can, and then the request is still open: a sender that is gone, an answer
 * that is too large for it, or one that is larger than the request while the tenant's mail is at its limit. */
ORES_VM_C_API int32_t ores_vm_c_service_answer(const OresVmCServiceMail*, const uint8_t* answer, uint32_t answer_length);
/* Once for each message, answered or not. Until one of the two, it counts against its tenant's limits, and a tenant that is
 * shutting down waits for it. One that is killed does not. May be called after the host is gone. */
ORES_VM_C_API void ores_vm_c_service_mail_free(const OresVmCServiceMail*);
/* A message whose reply nobody wants. Never blocks. */
ORES_VM_C_API int32_t ores_vm_c_tell(OresVmCHost*, OresVmCActor*, const uint8_t* input, uint32_t input_length);

/* As ores_vm_c_to_frame, and {"ActorRef": n} in the JSON stands for actors[n], which has to be of the kind that the type
 * asks for and in the VM that the message goes to. This gives the receiver the right to send to that actor. So never pass
 * JSON that comes from someone else. */
ORES_VM_C_API int32_t ores_vm_c_to_frame_with(const OresVmCTypes*, uint32_t kind, const char* type, const char* json,
                                              uint64_t json_length, OresVmCActor* const* actors, uint32_t actor_count,
                                              uint8_t* output, uint64_t output_capacity, uint64_t* output_length);
/* A message that a service of that kind got, as {"type": its class or enum, or else its type, "value": the value}. */
ORES_VM_C_API int32_t ores_vm_c_message_from_frame(const OresVmCTypes*, uint32_t kind, const uint8_t* frame, uint64_t frame_length,
                                                   char* output, uint64_t output_capacity, uint64_t* output_length);

/* ---- Added in version 6 ---- */
/* Blocks until the tenant has nothing to do: no turn runs, and no message waits for an actor or is open at a service. It
 * looks about once in a millisecond. ORES_VM_C_OK then, or if the tenant has ended, and ORES_VM_C_BUSY after the time. */
ORES_VM_C_API int32_t ores_vm_c_wait_idle(OresVmCHost*, OresVmCVm*, uint32_t timeout_ms);

/* ---- A service that reads and writes files ----
 *
 * TenantVmFiles.hpp says which messages the guest's actor has to receive, and what the answers are. */
typedef struct OresVmCFiles OresVmCFiles;
/* NULL for nothing, "*" for everything beneath the root, or a folder or file beneath it. Deny wins over allow. */
typedef struct OresVmCFileScopes {
    const char* allow_read;
    const char* allow_write;
    const char* deny_read;
    const char* deny_write;
} OresVmCFileScopes;
typedef struct OresVmCFileGrant {
    const char* root; /* an absolute path, and no symbolic link */
    /* Every one of these has to allow an operation, and none may deny it: what the host allows at all, what the guest was
     * built for, what this launch asks for, what the tenant may do, what the actor may do, and what it was lent. */
    OresVmCFileScopes ceilings[6];
    uint64_t max_written_bytes; /* in all */
} OresVmCFileGrant;
/* These threads do the reading and writing, for all tenants. */
ORES_VM_C_API OresVmCFiles* ores_vm_c_files_new(OresVmCHost*, uint32_t threads);
/* Waits for what is being read or written. Before the host is freed. */
ORES_VM_C_API void ores_vm_c_files_free(OresVmCFiles*);
/* Starts a service, as ores_vm_c_spawn_service does. It ends with the VM, or with ores_vm_c_stop_actor. If it is refused,
 * `why` gets a text for a person, cut to fit and with a NUL at its end. */
ORES_VM_C_API OresVmCActor* ores_vm_c_files_open(OresVmCFiles*, OresVmCVm*, uint32_t kind, const OresVmCTypes*,
                                                 const OresVmCFileGrant*, int32_t* status, char* why, uint32_t why_capacity);

/* ---- Added in version 7: a service that calls web servers ----
 *
 * TenantVmHttp.hpp says which messages the guest's actor has to receive, what the answers are, and what the lists of
 * servers may hold. */
typedef struct OresVmCHttp OresVmCHttp;
typedef struct OresVmCHttpScopes { /* NULL for nothing. Deny wins over allow. */
    const char* allow;
    const char* deny;
} OresVmCHttpScopes;
typedef struct OresVmCHttpGrant { /* a 0 stands for what TenantVmHttp.hpp says */
    OresVmCHttpScopes ceilings[6]; /* in the order of OresVmCFileGrant */
    uint32_t max_open;
    uint32_t timeout_ms;
    uint64_t max_body_bytes;
} OresVmCHttpGrant;
/* 0 if this library was built without TLS. Every https call then fails. */
ORES_VM_C_API int32_t ores_vm_c_http_has_tls(void);
/* `ca_file` has the certificates to trust, in PEM. NULL for the system's. If NULL comes back, `why` says why, as below. */
ORES_VM_C_API OresVmCHttp* ores_vm_c_http_new(OresVmCHost*, uint32_t lookups, const char* ca_file, char* why, uint32_t why_capacity);
/* Ends the calls that are under way. Before the host is freed. */
ORES_VM_C_API void ores_vm_c_http_free(OresVmCHttp*);
/* As ores_vm_c_files_open. */
ORES_VM_C_API OresVmCActor* ores_vm_c_http_open(OresVmCHttp*, OresVmCVm*, uint32_t kind, const OresVmCTypes*,
                                                const OresVmCHttpGrant*, int32_t* status, char* why, uint32_t why_capacity);

/* ---- Added in version 8: new code for a tenant that runs ---- */
/* Statuses of atto_vm_c_upgrade alone. Nothing has changed then. */
enum {
    ATTO_VM_C_NO_CONTRACT = 25,       /* one of the two libraries does not say what its actors take and keep */
    ATTO_VM_C_INTERFACE_CHANGED = 26, /* a kind takes or answers something else, is gone, or has another number */
    ATTO_VM_C_STATE_CHANGED = 27      /* a live actor keeps its state in another form, and neither library has code that leads there */
};
typedef struct AttoVmCUpgrade {
    uint64_t code_generation; /* 1 for the library the VM was opened with, and one more with each upgrade */
    uint64_t switched;        /* actors that now run the new code */
    uint64_t left;            /* actors without state to take over, as main. They run the old code until they end */
    uint32_t kind;            /* the first one in the way, if the status is INTERFACE_CHANGED, STATE_CHANGED or GUEST_ERROR */
    uint32_t reserved;        /* 0 */
} AttoVmCUpgrade;
/* The tenant's actors go on with the code of another library. They keep their references, their waiting messages and the
 * state of their last turn. Only for a VM from ores_vm_c_open_guest or ores_vm_c_open_guest_limited.
 *
 * No turn of this tenant starts from now on, and this waits up to `patience_ms`, at most an hour, for those that run, and for
 * receives that wait for an answer of a service. Keep answering requests meanwhile.
 * ORES_VM_C_BUSY if that was not enough, or if another upgrade is under way. If the new library keeps other fields, the states
 * are rewritten on copies first, and ORES_VM_C_GUEST_ERROR says that the tenant's code for that failed. With any status but
 * ORES_VM_C_OK the tenant goes on with the code and the state it had. Going back to earlier code is another upgrade.
 *
 * The tenant's ores_vm_c_types still fit its old kinds. New kinds need those of the new library. `result` may be NULL, and
 * the library's handle may be freed right after this. */
ORES_VM_C_API int32_t atto_vm_c_upgrade(OresVmCHost*, OresVmCVm*, const OresVmCGuest* next, uint32_t patience_ms,
                                        AttoVmCUpgrade* result);

/* ---- Added in version 9: `atto deploy` for tenants ----
 *
 * An operator changes the library of running tenants with the atto-deploy command, step by step and back again.
 * docs/ATTO_DEPLOY_CONTROL_V1.md has the protocol, and TenantVmDeploy.hpp what it means for tenants. */
typedef struct AttoVmCDeploy AttoVmCDeploy;
typedef struct AttoVmCDeployOptions {
    const char* socket;  /* an absolute path in a directory that only this user can enter, or NULL if there is a service */
    const char* service; /* a name, for `atto-deploy --service NAME`, or NULL if there is a socket */
    const char* store;   /* a directory for promoted versions, or NULL. Without it the next process starts on the built-in ones */
    const char* build;   /* with a store: names the build of this process, such as its commit */
} AttoVmCDeployOptions;
/* If NULL comes back, `why` says why, as in ores_vm_c_files_open. */
ORES_VM_C_API AttoVmCDeploy* atto_vm_c_deploy_new(OresVmCHost*, const AttoVmCDeployOptions*, int32_t* status, char* why, uint32_t why_capacity);
/* Removes the socket. Its tenants go on. Before the host is freed, and no thread may be inside any other function of it. */
ORES_VM_C_API void atto_vm_c_deploy_free(AttoVmCDeploy*);
/* A program that tenants run, under the name that the operator gives as --cohort. Before its first tenant. With a store, its
 * tenants start on the version that was promoted last. If that cannot be used, they start on `built_in`, the status is
 * ORES_VM_C_OK all the same, and `why` is not empty. The handle of the library may be freed right after this. */
ORES_VM_C_API int32_t atto_vm_c_deploy_offer(AttoVmCDeploy*, const char* name, const OresVmCGuest* built_in, char* why, uint32_t why_capacity);
/* As ores_vm_c_open_guest_limited, with the version that this tenant should run now. Not for atto_vm_c_upgrade. */
ORES_VM_C_API OresVmCVm* atto_vm_c_deploy_open(AttoVmCDeploy*, const char* name, const char* tenant_id, const OresVmCLimits*, int32_t* status);
/* Answers one request of the operator, if it comes in that time, and goes on with what is under way. So call it again and
 * again, from a thread that does nothing else. 1: there was a request. 0: none. -1: the socket failed. */
ORES_VM_C_API int32_t atto_vm_c_deploy_poll(AttoVmCDeploy*, uint32_t timeout_ms);
/* With a store: this process is healthy. After three starts without this, promoted versions are not started any more. */
ORES_VM_C_API int32_t atto_vm_c_deploy_started(AttoVmCDeploy*);

/* ---- Added in version 10: what runs beside a guest ----
 *
 * Two hardware threads of one core share its caches, so what runs on one can measure the other. On Linux 5.14 and later the
 * kernel can keep the second one idle while a guest runs. That costs throughput, so it is off unless a host asks for it. */
enum {
    ATTO_VM_C_CORE_SCHEDULING_OFF = 0,
    ATTO_VM_C_CORE_SCHEDULING_IF_POSSIBLE = 1,
    ATTO_VM_C_CORE_SCHEDULING_REQUIRED = 2 /* no host if the result would be UNAVAILABLE */
};
/* What a host got. */
enum {
    ATTO_VM_C_BESIDE_OFF = 0,        /* not asked for */
    ATTO_VM_C_BESIDE_NOTHING = 1,    /* nothing runs beside a guest */
    ATTO_VM_C_BESIDE_NOT_NEEDED = 2, /* this machine shows no core with two hardware threads. A virtual one may hide them */
    ATTO_VM_C_BESIDE_UNAVAILABLE = 3 /* it can happen, and the system cannot prevent it */
};
typedef struct AttoVmCHostOptions {
    uint32_t carriers;
    uint32_t max_vms;
    uint32_t core_scheduling;
    uint32_t predictor_flush; /* since version 11, see below. An older library refuses anything but 0 */
    uint32_t reserved[4]; /* 0. A later version may give one a meaning, and this one then refuses to ignore it */
} AttoVmCHostOptions;
/* As ores_vm_c_host_new. */
ORES_VM_C_API OresVmCHost* atto_vm_c_host_new(const AttoVmCHostOptions*);
/* As it was when the host started. ATTO_VM_C_BESIDE_OFF for NULL. */
ORES_VM_C_API int32_t atto_vm_c_core_scheduling(const OresVmCHost*);

/* ---- Added in version 11: what a processor remembers from one tenant to the next ----
 *
 * A processor learns where branches go, and that can steer what it runs ahead of time for the next tenant. With the Linux
 * module in tools/tenant-vm/kernel, a host can make it forget before it runs another tenant. Each carrier then gets a
 * core that no other carrier of this process has, because the hardware threads of a core can share what they learn. So a
 * host can have at most as many carriers as there are free cores.
 * If a flush fails later, or something moves a carrier away, the process ends. Nothing runs without what was promised. */
enum {
    ATTO_VM_C_PREDICTOR_FLUSH_OFF = 0,
    ATTO_VM_C_PREDICTOR_FLUSH_IF_POSSIBLE = 1,
    ATTO_VM_C_PREDICTOR_FLUSH_REQUIRED = 2 /* no host if the result would be UNAVAILABLE */
};
/* What a host got. */
enum {
    ATTO_VM_C_PREDICTORS_OFF = 0,        /* not asked for */
    ATTO_VM_C_PREDICTORS_FLUSHED = 1,    /* between tenants */
    ATTO_VM_C_PREDICTORS_UNAVAILABLE = 3 /* no module, no permission, or too few free cores */
};
/* ATTO_VM_C_PREDICTORS_OFF for NULL. */
ORES_VM_C_API int32_t atto_vm_c_predictor_flush(const OresVmCHost*);
/* How many flushes there were so far. */
ORES_VM_C_API uint64_t atto_vm_c_predictor_flushes(const OresVmCHost*);

/* ---- Added in version 12: how deep a turn can go ----
 *
 * Without this a turn can use the whole stack of its thread, 8 MiB. So how deep an actor can call depends on the host. */
typedef struct AttoVmCOpenOptions {
    OresVmCLimits limits;
    uint32_t actor_stack_bytes; /* stack of one turn -> its actor restarts, as with any failure. Calls into the host are
                                 * included and reserve 256 KiB. From 320 KiB to somewhat less than 8 MiB, or 0 = no limit */
    uint32_t reserved[7];       /* 0. A later version may give one a meaning, and this one then refuses to ignore it */
} AttoVmCOpenOptions;
ORES_VM_C_API void atto_vm_c_default_open_options(AttoVmCOpenOptions*);
/* As ores_vm_c_open_limited, ores_vm_c_open_guest_limited and atto_vm_c_deploy_open. */
ORES_VM_C_API OresVmCVm* atto_vm_c_open_with(OresVmCHost*, const char* tenant_id, const OresVmGuestModule* module,
                                             const AttoVmCOpenOptions*, int32_t* status);
ORES_VM_C_API OresVmCVm* atto_vm_c_open_guest_with(OresVmCHost*, const char* tenant_id, const OresVmCGuest*,
                                                   const AttoVmCOpenOptions*, int32_t* status);
ORES_VM_C_API OresVmCVm* atto_vm_c_deploy_open_with(AttoVmCDeploy*, const char* name, const char* tenant_id,
                                                    const AttoVmCOpenOptions*, int32_t* status);
#ifdef __cplusplus
}
#endif
