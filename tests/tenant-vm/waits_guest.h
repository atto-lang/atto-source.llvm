#pragma once
/* Between waits_guest.c and waits_test.cpp. */
#include "oreslang/runtime/TenantVmGuestAbi.h"

#ifdef __cplusplus
extern "C" {
#endif
/* KIND_FILES is a service of the host. KIND_OTHER is one that no test starts. */
enum { KIND_ASKER, KIND_FILES, KIND_OTHER, WAITS_KINDS };
enum {
    WAITS_ASK,       /* a request to the service of kind a, with the number b. It waits if that was accepted */
    WAITS_ASK_LARGE, /* the same, with a request of b bytes */
    WAITS_ANSWER,    /* from a service: b is added up, and one less waits */
    WAITS_READ,
    WAITS_TRAP,
    WAITS_CLAIM,     /* a are said to wait */
    WAITS_ASKED,     /* what a service gets: b is the number */
    WAITS_ENDED      /* and when the last answer is there: b is the sum */
};
typedef struct {
    int64_t waits, sum, said; /* what the host last said to a send */
} Waiter;
extern const OresVmGuestModule waits_module;
extern const AttoVmGuestContract waits_contract;
#define WAITS_AT 4u
#ifdef __cplusplus
}
#endif
