/* Independent positive control for each direct ELF allocator wrap. */
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/types.h>
int main(int argc, char **argv) {
    if (argc != 2 || argv[1][0] == '\0' || argv[1][1] != '\0') return 99;
    void *volatile p = NULL;
    void *aligned = NULL;
    switch (argv[1][0]) {
    case '0': return 42; /* no allocation: distinguish blanket failure */
    case '1': p = malloc(8); break;
    case '2': p = calloc(1,8); break;
    case '3': p = realloc(NULL,8); break;
    case '4': p = aligned_alloc(16,16); break;
    case '5': return posix_memalign(&aligned,16,16) ? 91 : 92;
    case '6': p = mmap(NULL,4096,PROT_NONE,MAP_PRIVATE,-1,0); break;
    default: return 99;
    }
    return p ? 93 : 94; /* any return here means the trap failed */
}
