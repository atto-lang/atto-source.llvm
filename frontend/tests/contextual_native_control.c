#include <stdint.h>
#include <stdlib.h>
#if CONTROL >= 1 && CONTROL <= 4
static void *volatile sink;
#endif
int64_t atto_guest_main(void){
#if CONTROL == 1
 sink=malloc(8);
#elif CONTROL == 2
 sink=calloc(2,4);
#elif CONTROL == 3
 sink=realloc(NULL,8);
#elif CONTROL == 4
 sink=aligned_alloc(16,16);
#elif CONTROL == 5
 free(NULL);
#endif
 return 42;
}
