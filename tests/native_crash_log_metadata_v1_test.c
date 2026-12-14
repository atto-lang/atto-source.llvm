#include "oreslang/runtime/NativeTelemetrySpan.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned checks;
static void require(int ok) { ++checks; if (!ok) abort(); }
int main(void) {
    OresNativeCrashLogSnapshot s;
    OresNativeTelemetryLogEvent drained[ORES_NATIVE_TELEMETRY_LOG_CAPACITY];
    const OresNativeCrashLogSite zero = {0};
    require(!ores_native_telemetry_crash_log_snapshot(NULL));
    ores_native_telemetry_set_enabled(1);
    uint64_t seq=0, dropped=0;
    for(unsigned cycle=0;cycle<256;++cycle) {
        uint64_t token=ores_native_telemetry_span_begin("scope",5);
        require(token!=0);
        unsigned count=cycle%33;
        for(unsigned j=0;j<count;++j) require(ores_native_telemetry_log_info(1,2,3,j+1,"private literal",15)==1);
        if(count==32){require(!ores_native_telemetry_log_info(1,2,3,4,"overflow",8));++dropped;}
        ores_native_telemetry_span_end(token);
        memset(&s,0xa5,sizeof(s));
        require(ores_native_telemetry_crash_log_snapshot(&s));
        require(s.written==seq+count && s.consumed==seq && s.count==count && s.dropped==dropped);
        for(unsigned j=0;j<32;++j){
            if(j<count){const OresNativeCrashLogSite* v=&s.sites[j];require(v->sequence==seq+j&&v->routine_high==1&&v->routine_low==2&&v->site_high==3&&v->site_low==j+1&&v->native_scope_token==token);}
            else require(memcmp(&s.sites[j],&zero,sizeof(zero))==0);
        }
        OresNativeCrashLogSnapshot repeat;
        require(ores_native_telemetry_crash_log_snapshot(&repeat));
        require(memcmp(&s,&repeat,sizeof(s))==0);
        require(ores_native_telemetry_log_stats().pending==count);
        require(ores_native_telemetry_log_drain(drained,32)==count);
        for(unsigned j=0;j<count;++j) require(strcmp(drained[j].message,"private literal")==0);
        seq+=count;
    }
    ores_native_telemetry_set_enabled(0);
    require(ores_native_telemetry_crash_log_snapshot(&s));
    require(s.count==0&&s.written==seq&&s.consumed==seq&&s.dropped==dropped);
    puts("LLVM_CRASH_LOG_METADATA_HOST_PASS");printf("%u checks\n",checks);return 0;
}
