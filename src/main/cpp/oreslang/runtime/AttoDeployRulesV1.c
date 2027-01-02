/* The rules of AttoActorDeployV1.h that need no actor runtime. */
#if defined(__linux__)
#define _GNU_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE
#endif
#include "oreslang/runtime/AttoActorDeployV1.h"

#include "oreslang/runtime/AttoDeployRulesV1.inc"
