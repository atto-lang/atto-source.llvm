#pragma once
#include <stdint.h>

/* Single-owner counter: exact maximum is distinguishable from overflow. */
typedef struct OresTelemetryLoss {
    uint64_t count;
    int lower_bound;
} OresTelemetryLoss;

static inline void ores_telemetry_loss_record(OresTelemetryLoss* loss) {
    if (loss->count == UINT64_MAX) loss->lower_bound = 1;
    else ++loss->count;
}
