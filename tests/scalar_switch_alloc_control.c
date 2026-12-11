#include <stdlib.h>
int main(int argc, char **argv) { (void)argv; void *p = NULL; switch (argc) {
case 1: return 42;
case 2: p = malloc(16); break;
case 3: p = calloc(1, 16); break;
case 4: p = realloc(NULL, 16); break;
case 5: p = aligned_alloc(16, 16); break;
case 6: return posix_memalign(&p, 16, 16);
case 7: free(NULL); return 0;
default: return 2; }
return p != NULL; }
