#include "NativeSuspensionReleaseAuthority.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sched.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "SRA_FAIL %d: %s\n", __LINE__, #x); abort(); } } while (0)

typedef struct {
    OresSuspensionReleaseWord *word;
    uint64_t epoch;
    int operation;
    atomic_bool *start;
    int result;
} Race;

static void *run(void *arg) {
    Race *r = arg;
    while (!atomic_load(r->start)) sched_yield();
    r->result = r->operation == 0 ? ores_sra_release(r->word, r->epoch)
        : ores_sra_publish(r->word, r->epoch, r->operation);
    return NULL;
}

int main(void) {
    OresSuspensionReleaseWord word = 0;
    /* Fail closed on platforms without lock-free 64-bit atomics. */
    CHECK(atomic_is_lock_free(&word));
    int permutations = 0;
    for (int a=0;a<4;a++) for (int b=0;b<4;b++) for (int c=0;c<4;c++) for (int d=0;d<4;d++) {
        if (a==b || a==c || a==d || b==c || b==d || c==d) continue;
        uint64_t epoch = ores_sra_begin(&word);
        CHECK(epoch && !ores_sra_begin(&word) && !ores_sra_retire_quiescent(&word, epoch));
        CHECK(!ores_sra_release(&word, epoch-1) && !ores_sra_publish(&word, epoch-1, ORES_SRA_READY));
        CHECK(!ores_sra_publish(&word, epoch, 0));
        bool released=false, won=false;
        int events[]={a,b,c,d};
        for (int i=0;i<4;i++) {
            int e=events[i];
            if (!e) {
                CHECK(ores_sra_release(&word, epoch)==(won?ORES_SRA_HANDOFF:ORES_SRA_PARKED));
                released=true;
                CHECK(!ores_sra_release(&word, epoch));
            } else {
                CHECK(ores_sra_publish(&word, epoch, e)==(won?ORES_SRA_REJECTED:released?ORES_SRA_AFTER_PARK:ORES_SRA_BEFORE_RELEASE));
                won=true;
            }
        }
        CHECK(ores_sra_retire_quiescent(&word, epoch));
        CHECK(!ores_sra_retire_quiescent(&word, epoch) && !ores_sra_release(&word, epoch));
        CHECK(!ores_sra_publish(&word, epoch, ORES_SRA_READY));
        permutations++;
    }
    CHECK(permutations==24);
    const int races=1000;
    for (int i=0;i<races;i++) {
        uint64_t epoch=ores_sra_begin(&word);
        CHECK(epoch);
        atomic_bool start=false;
        pthread_t threads[4];
        Race args[4];
        for (int j=0;j<4;j++) {
            args[j]=(Race){&word,epoch,j,&start,0};
            CHECK(!pthread_create(&threads[j],NULL,run,&args[j]));
        }
        atomic_store(&start,true);
        for (int j=0;j<4;j++) CHECK(!pthread_join(threads[j],NULL));
        int winners=0;
        for (int j=1;j<4;j++) if (args[j].result) {
            winners++;
            CHECK((args[0].result==ORES_SRA_PARKED && args[j].result==ORES_SRA_AFTER_PARK)
                || (args[0].result==ORES_SRA_HANDOFF && args[j].result==ORES_SRA_BEFORE_RELEASE));
        }
        CHECK(winners==1 && ores_sra_retire_quiescent(&word,epoch));
    }
    OresSuspensionReleaseWord exhausted=(ORES_SRA_MAX_EPOCH<<4)|UINT64_C(15);
    CHECK(!ores_sra_begin(&exhausted));
    printf("NATIVE_SUSPENSION_RELEASE_AUTHORITY_PASS permutations=%d concurrent=%d\n",permutations,races);
    return 0;
}
