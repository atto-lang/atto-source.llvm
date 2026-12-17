#include "NativeCoverageLifecycleV1.h"
#include <stdlib.h>
#include <stdio.h>
#define CHECK(x) do { if (!(x)) abort(); } while (0)
static const uint8_t map[32]={1},session[32]={2};
int main(void) {
    const uint64_t vals[]={0,1,UINT64_MAX-1,UINT64_MAX};
    unsigned cases=0;
    for (unsigned a=0;a<4;++a) for (unsigned b=0;b<4;++b)
      for (unsigned rev=0;rev<2;++rev) {
        OresCoverageLifecycleV1 c={0}; OresCoverageEntryV1 entries[3];
        uint32_t x=0,y=0,z=0; OresCoverageLifecycleReportV1 out={.domain=99};
        CHECK(ores_coverage_init_v1(&c,entries,3,42,map,session));
        CHECK(!ores_coverage_init_v1(&c,entries,3,42,map,session));
        CHECK(ores_coverage_admit_v1(&c,0,1,&x));
        CHECK(!ores_coverage_admit_v1(&c,0,1,&x));
        CHECK(ores_coverage_admit_v1(&c,1,1,&y));
        CHECK(ores_coverage_receipt_v1(&c,x,42,0,1,vals[a],vals[a],0));
        CHECK(ores_coverage_admit_v1(&c,0,2,&z)); /* reused physical slot */
        CHECK(x==1 && y==2 && z==3);
        uint32_t denied=0; CHECK(!ores_coverage_admit_v1(&c,2,1,&denied));
        CHECK(!denied);
        CHECK(ores_coverage_snapshot_v1(&c,&out)==0 && out.domain==99);
        c.frozen=1;
        CHECK(!ores_coverage_admit_v1(&c,2,1,&denied));
        if (rev) CHECK(ores_coverage_receipt_v1(&c,z,42,0,2,vals[b],0,vals[b]));
        else CHECK(ores_coverage_receipt_v1(&c,y,42,1,1,0,0,0));
        CHECK(ores_coverage_publish_v1(&c,&out)==0 && out.domain==99);
        if (rev) CHECK(ores_coverage_receipt_v1(&c,y,42,1,1,0,0,0));
        else CHECK(ores_coverage_receipt_v1(&c,z,42,0,2,vals[b],0,vals[b]));
        __uint128_t wide=(__uint128_t)vals[a]+vals[b];
        const uint64_t expected=wide>=UINT64_MAX?UINT64_MAX:(uint64_t)wide;
        const OresCoverageLifecycleStatusV1 status=wide>=UINT64_MAX?ORES_COVERAGE_SATURATED_V1:ORES_COVERAGE_COMPLETE_V1;
        CHECK(ores_coverage_snapshot_v1(&c,&out)==status);
        CHECK(out.domain==42 && out.admitted==3 && out.accepted==expected && out.processed==vals[a] && out.abandoned==vals[b]);
        CHECK(!memcmp(out.map,map,32) && !memcmp(out.session,session,32));
        CHECK(ores_coverage_publish_v1(&c,&out)==status);
        out.domain=99; CHECK(ores_coverage_publish_v1(&c,&out)==0 && out.domain==99);
        CHECK(ores_coverage_snapshot_v1(&c,&out)==status && out.domain==42);
        ++cases;
    }
    { /* A fully receipted but still open roster cannot publish. */
        OresCoverageLifecycleV1 c={0}; OresCoverageEntryV1 entries[2];
        uint32_t x=0,y=0; OresCoverageLifecycleReportV1 out={.domain=99};
        CHECK(ores_coverage_init_v1(&c,entries,2,42,map,session));
        CHECK(ores_coverage_admit_v1(&c,0,1,&x));
        CHECK(ores_coverage_receipt_v1(&c,x,42,0,1,1,1,0));
        CHECK(!ores_coverage_snapshot_v1(&c,&out) && out.domain==99);
        CHECK(!ores_coverage_publish_v1(&c,&out) && out.domain==99);
        CHECK(ores_coverage_admit_v1(&c,0,2,&y));
        CHECK(ores_coverage_receipt_v1(&c,y,42,0,2,1,1,0));
        c.frozen=1;
        CHECK(ores_coverage_publish_v1(&c,&out)==ORES_COVERAGE_COMPLETE_V1);
        CHECK(out.admitted==2 && out.accepted==2);
    }
    for (unsigned k=0;k<8;++k) {
        OresCoverageLifecycleV1 c={0}; OresCoverageEntryV1 entries[1]; uint32_t x=0;
        OresCoverageLifecycleReportV1 out={.domain=99};
        CHECK(ores_coverage_init_v1(&c,entries,1,42,map,session));
        CHECK(ores_coverage_admit_v1(&c,0,1,&x)); c.frozen=1;
        uint32_t token=x; uint64_t domain=42,slot=0,gen=1,accepted=3,processed=2,abandoned=1;
        switch(k){case 0:token=0;break;case 1:token=2;break;case 2:domain=43;break;case 3:slot=1;break;case 4:gen=2;break;case 5:processed=4;break;case 6:abandoned=2;break;default:CHECK(ores_coverage_receipt_v1(&c,x,42,0,1,3,2,1));break;}
        const uint64_t before=c.report.accepted;
        CHECK(!ores_coverage_receipt_v1(&c,token,domain,slot,gen,accepted,processed,abandoned));
        CHECK(c.failed && c.report.accepted==before);
        CHECK(!ores_coverage_snapshot_v1(&c,&out) && out.domain==99);
        CHECK(!ores_coverage_publish_v1(&c,&out) && out.domain==99);
    }
    printf("%u boundary/order scenarios, 8 invalid receipts rejected\n",cases);
}
