#include "oreslang/runtime/NativeCallbackContext.h"
#include "oreslang/runtime/NativeLogicalTrace.h"

#include <string.h>

static int same_handle(OresNativeStoreHandle left, OresNativeStoreHandle right) {
    return left.slot == right.slot && left.generation == right.generation;
}

static int same_execution_id(
        OresNativeExecutionId left, OresNativeExecutionId right) {
    return left.runtime_domain == right.runtime_domain
        && left.execution == right.execution;
}

static int boundary_valid(OresNativeCallbackBoundary boundary) {
    return boundary >= ORES_CALLBACK_BOUNDARY_HOST_CALLBACK
        && boundary <= ORES_CALLBACK_BOUNDARY_SPAWN;
}

static int context_zero(const OresNativeCallbackContext* context) {
    if (!context) return 0;
    static const OresNativeCallbackContext zero = {0};
    return memcmp(context, &zero, sizeof(*context)) == 0;
}

int ores_native_callback_context_capture(
        OresNativeExecutionContextStore* executions,
        OresNativeContinuationStore* continuations,
        OresNativeExecutionHandle source_execution,
        OresNativeContinuationHandle source_continuation,
        OresNativeCallbackBoundary boundary,
        OresNativeCallbackContext* out) {
    if (!executions || !continuations || !out || !boundary_valid(boundary)
            || !ores_native_store_handle_valid(source_execution)
            || !context_zero(out))
        return 0;

    OresNativeExecutionContext execution = {0};
    if (!ores_native_execution_context_store_get(
            executions, source_execution, &execution))
        return 0;

    if (ores_native_store_handle_valid(source_continuation)) {
        OresNativeContinuationRecord record = {0};
        if (!ores_native_continuation_store_get(
                continuations, source_continuation, &record)
                || !same_handle(record.execution, source_execution)
                || !same_execution_id(record.execution_id, execution.id))
            return 0;
    } else if (source_continuation.slot != 0
            || source_continuation.generation != 0) {
        return 0;
    }

    if (!ores_native_execution_context_store_retain(
            executions, source_execution))
        return 0;

    if (ores_native_store_handle_valid(source_continuation)
            && !ores_native_continuation_store_retain(
                continuations, source_continuation)) {
        (void)ores_native_execution_context_store_release(
            executions, source_execution);
        return 0;
    }

    out->source_execution_id = execution.id;
    out->source_execution = source_execution;
    out->source_continuation = source_continuation;
    out->boundary = (uint32_t)boundary;
    out->flags = 0;
    return 1;
}

int ores_native_callback_context_snapshot(
        OresNativeExecutionContextStore* executions,
        OresNativeContinuationStore* continuations,
        const OresNativeCallbackContext* context,
        OresNativeCallbackProvenance* out) {
    if (!executions || !continuations || !context || !out)
        return 0;
    memset(out, 0, sizeof(*out));
    if (!boundary_valid((OresNativeCallbackBoundary)context->boundary)
            || context->flags != 0
            || !ores_native_store_handle_valid(context->source_execution))
        return 0;

    OresNativeExecutionContext execution = {0};
    if (!ores_native_execution_context_store_get(
            executions, context->source_execution, &execution)
            || !same_execution_id(execution.id, context->source_execution_id))
        return 0;

    if (ores_native_store_handle_valid(context->source_continuation)) {
        OresNativeContinuationRecord record = {0};
        if (!ores_native_continuation_store_get(
                continuations, context->source_continuation, &record)
                || !same_handle(record.execution, context->source_execution)
                || !same_execution_id(record.execution_id, execution.id))
            return 0;
    } else if (context->source_continuation.slot != 0
            || context->source_continuation.generation != 0) {
        return 0;
    }

    out->source_execution_id = context->source_execution_id;
    out->source_execution = context->source_execution;
    out->source_continuation = context->source_continuation;
    out->boundary = (OresNativeCallbackBoundary)context->boundary;
    return 1;
}

int ores_native_callback_context_release(
        OresNativeExecutionContextStore* executions,
        OresNativeContinuationStore* continuations,
        OresNativeCallbackContext* context) {
    if (!executions || !continuations || !context) return 0;
    if (!ores_native_store_handle_valid(context->source_execution)) {
        return context_zero(context);
    }

    const OresNativeExecutionHandle execution = context->source_execution;
    const OresNativeContinuationHandle continuation =
        context->source_continuation;
    memset(context, 0, sizeof(*context));

    int ok = 1;
    if (ores_native_store_handle_valid(continuation)
            && !ores_native_continuation_store_release(
                continuations, continuation))
        ok = 0;
    if (!ores_native_execution_context_store_release(executions, execution))
        ok = 0;
    return ok;
}

// Lives here so that linking only the logical trace needs no callback context.
int ores_native_logical_trace_snapshot_callback(
        OresNativeExecutionContextStore* executions,
        OresNativeContinuationStore* continuations,
        const OresNativeCallbackContext* callback,
        OresNativeExecutionTraceFrame* execution_frames,
        size_t execution_capacity,
        OresNativeContinuationTraceFrame* continuation_frames,
        size_t continuation_capacity,
        OresNativeCallbackLogicalTraceResult* out) {
    if (!executions || !continuations || !callback || !out)
        return 0;

    memset(out, 0, sizeof(*out));
    if (!ores_native_callback_context_snapshot(
            executions, continuations, callback, &out->callback))
        return 0;

    if (!ores_native_logical_trace_snapshot(
            executions,
            continuations,
            out->callback.source_execution,
            execution_frames,
            execution_capacity,
            continuation_frames,
            continuation_capacity,
            &out->logical))
        return 0;

    /*
     * Callback diagnostics are provenance only. Never copy allocation-domain
     * authority into a foreign callback snapshot, and erase continuation
     * lifecycle state because it may change after callback registration.
     * The causal identity/boundary/source fields remain immutable while the
     * retained generation-checked lineage is live.
     */
    for (size_t i = 0; i < out->logical.execution_count; ++i) {
        execution_frames[i].context.allocation =
            (OresNativeAllocationDomainRef){0};
    }
    for (size_t i = 0; i < out->logical.continuation_count; ++i) {
        continuation_frames[i].record.allocation =
            (OresNativeAllocationDomainRef){0};
        continuation_frames[i].record.state = (OresNativeContinuationState)0;
    }
    return 1;
}
