/* A guest library with an artifact key. Loading it has a visible effect, so a test can tell whether a
 * refused library ran anything. */
#include "oreslang/runtime/TenantVmGuestAbi.h"
#include <stdlib.h>

__attribute__((constructor)) static void loaded(void) { setenv("ATTO_KEY_GUEST_LOADED", "1", 1); }

static int64_t turn(const OresVmHostApi* host, void* instance, uint8_t* cage, uint64_t self, uint32_t state,
                    uint32_t input, uint32_t input_length, uint32_t output, uint32_t capacity) {
    (void)host; (void)instance; (void)cage; (void)self; (void)state;
    (void)input; (void)input_length; (void)output; (void)capacity;
    return 0;
}
static const OresVmGuestKind kinds[] = {{turn, 16, 0, 64, 0, 0, 0}};
__attribute__((visibility("default"))) const OresVmGuestModule ores_vm_guest_module = {ORES_VM_GUEST_ABI_VERSION, 1, kinds};
__attribute__((visibility("default"))) const unsigned char atto_artifact_key[49] = "ATTO-ARTIFACT-1\0" "0123456789abcdef0123456789ABCDEF";
