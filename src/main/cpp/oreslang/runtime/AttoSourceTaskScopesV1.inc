// `task scope { }` blocks. Included by NativeSourceRootV1.cpp.
//
// A scope that ends normally waits for its children. A child that fails cancels
// the other children and stops the body of the scope: the frame that opened the
// scope takes the failure edge of the wait it is in, or of its next one. That is
// how a cancelled frame cleans up too, but this one goes on behind the scope,
// which throws what the child had thrown.
//
// A function that starts tasks has a scope of its own. That one cancels what is
// left when the function returns, and a failed child does not stop the function.
//
// A frame and its tasks share one lane, so a scope never changes during a turn
// of another lane. `frame` is null for main.
std::map<int64_t, TaskScope> &frame_scopes(OresSourceRootContextV1 &context, OresSourceTaskContextV1 *frame) {
    return frame && frame->home ? frame->own_scopes : context.scopes;
}
std::vector<int64_t> &frame_stack(OresSourceRootContextV1 &context, OresSourceTaskContextV1 *frame) {
    return frame ? frame->scope_stack : context.scope_stack;
}
Unwinding &frame_unwinding(OresSourceRootContextV1 &context, OresSourceTaskContextV1 *frame) {
    return frame ? frame->unwinding : context.unwinding;
}
// The outermost open scope with a failed child. Its body, with every scope that
// is open inside it, has to stop. A cleanup that is running ends first, unless
// the scope was opened by that cleanup.
int64_t failed_scope(OresSourceRootContextV1 &context, OresSourceTaskContextV1 *frame) {
    const auto &unwinding = frame_unwinding(context, frame);
    const auto &scopes = frame_scopes(context, frame);
    for (const auto id : frame_stack(context, frame)) {
        const auto scope = scopes.find(id);
        if (scope != scopes.end() && scope->second.failed && !scope->second.finishing && scope->second.depth == unwinding.cleanups &&
            (!unwinding.active || scope->second.depth > unwinding.depth))
            return id;
    }
    return 0;
}
// Implicit output is not a wait that the source wrote, and is not cut short.
int64_t stop_due(OresSourceRootContextV1 &context, OresSourceTaskContextV1 *frame) {
    const auto &pending = frame ? frame->pending : context.pending;
    return pending.kind == PendingKind::write ? 0 : failed_scope(context, frame);
}
// True when this failure is the one that the scope ends with.
bool child_fails_scope(TaskScope &scope, const OresSourceTaskContextV1 &child) {
    if (!scope.block || scope.failed || scope.cancelling || !child.error || child.cancelled || child.stopped)
        return false;
    scope.failed = true;
    scope.failure = child.error;
    scope.raised = child.raised;
    scope.panicked = child.panicked;
    return true;
}
// A called function hands this child to the scope of its caller. True when the
// scope has to cancel its children: it had failed before, or does so with this
// child. The caller is running, and stops at its next wait.
bool joins_failed_scope(TaskScope &scope, const OresSourceTaskContextV1 &child) {
    return scope.block && (scope.failed || (child.completed && child_fails_scope(scope, child)));
}
// Nothing may publish the wake of a wait that the frame gives up.
void detach_waiters_locked(OresSourceRootContextV1 &context, OresSourceTaskContextV1 *frame, Pending &pending) {
    if (pending.kind == PendingKind::actor_request) {
        const auto request = context.requests.find(pending.future);
        if (request != context.requests.end())
            request->second->waiter = {};
    } else if (pending.kind == PendingKind::pipe_graph) {
        context.pipe_graphs.at(pending.future).waiter = {};
    } else if (pending.kind == PendingKind::task_children && frame) {
        frame->children_waiter = {};
    } else if (pending.kind == PendingKind::actor_spawn) {
        const auto actor = context.actors.find(pending.future);
        if (actor != context.actors.end())
            actor->second.init_waiter = {};
    } else if (pending.kind == PendingKind::task_scope) {
        const auto scope = context.scopes.find(pending.future);
        if (scope != context.scopes.end())
            scope->second.waiter = {};
    } else if (pending.kind == PendingKind::task_join) {
        const auto child = context.tasks.find(pending.future);
        if (child != context.tasks.end())
            child->second->waiter = {};
    }
    release_thread_waiter_locked(context, pending);
    detach_file_waiter_locked(context, pending);
}
// A scope of main or of a task of main has a failed child.
void stop_scope_locked(OresSourceRootContextV1 &context, TaskScope &scope) {
    for (const auto id : scope.children) {
        const auto child = context.tasks.find(id);
        if (child != context.tasks.end())
            cancel_task_locked(context, *child->second);
    }
    if (scope.finishing)
        return; // the body is over
    auto *const frame = scope.owner_task ? context.tasks.at(scope.owner_task).get() : nullptr;
    if (!stop_due(context, frame))
        return;
    const auto ticket = frame ? frame->ticket : context.ticket;
    if (!ticket.slot_generation)
        return; // its next turn is queued already
    detach_waiters_locked(context, frame, frame ? frame->pending : context.pending);
    (void)publish_wake(context, ticket, ORES_NATIVE_WAKE_CANCELLED);
}
// The next entry of the frame takes the failure edge.
void stop_body(OresSourceRootContextV1 &context, OresSourceTaskContextV1 *frame, int64_t scope) {
    auto &unwinding = frame_unwinding(context, frame);
    unwinding.at_once = false;
    frame_scopes(context, frame).at(scope).outer = unwinding;
    unwinding.active = unwinding.deliver = true;
    unwinding.failed = false;
    unwinding.scope = scope;
    unwinding.depth = unwinding.cleanups;
}
// A frame that is about to wait, although a task of its scope has failed, stops.
bool stops_new_wait(OresSourceRootContextV1 &context, OresSourceTaskContextV1 *frame) {
    return frame_unwinding(context, frame).at_once = stop_due(context, frame) != 0;
}
// A result that is ready is delivered before the stop, if the frame had waited
// for it when the task failed. What a cancelled sibling answers is not a result:
// it only follows from the failure.
bool ready_before_stop(OresSourceRootContextV1 &context, OresSourceTaskContextV1 *frame, OresNativeWakeOutcome outcome) {
    auto &pending = frame ? frame->pending : context.pending;
    if (outcome == ORES_NATIVE_WAKE_FAILED || frame_unwinding(context, frame).at_once)
        return false;
    if (pending.kind == PendingKind::task_join) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        if (context.tasks.at(pending.future)->cancelled)
            return false;
    }
    return complete_pending(context, pending);
}
// A failed scope takes no new child. The body that tries is stopped right there:
// it is on a failure edge, so nothing is left to deliver.
bool scope_refuses_child(OresSourceRootContextV1 &context, OresSourceTaskContextV1 *frame) {
    const auto scope = failed_scope(context, frame);
    if (!scope)
        return false;
    stop_body(context, frame, scope);
    frame_unwinding(context, frame).deliver = false;
    return true;
}
// The body has left the scope, and its cleanup is over. Scopes that a stopped
// body had left open end with this one. A frame that is interrupted while it
// waits here closes the scope once more, to cancel the tasks and to wait for
// their end. Null when the scope is not open.
TaskScope *close_scope(OresSourceRootContextV1 &context, OresSourceTaskContextV1 *frame, int64_t id, bool cancel) {
    auto &stack = frame_stack(context, frame);
    const auto at = std::find(stack.begin(), stack.end(), id);
    auto &scopes = frame_scopes(context, frame);
    const auto found = scopes.find(id);
    if (at == stack.end() || (!cancel && id != stack.back()) || found == scopes.end() || !found->second.block ||
        (found->second.finishing && !cancel))
        return nullptr;
    auto &scope = found->second;
    for (auto inner = at + 1; inner != stack.end(); ++inner) {
        const auto open = scopes.find(*inner);
        if (open == scopes.end())
            continue; // the scope of a function of a general actor
        scope.children.insert(open->second.children.begin(), open->second.children.end());
        scopes.erase(open);
    }
    stack.erase(at + 1, stack.end());
    scope.finishing = true;
    scope.cancelling = cancel;
    auto &unwinding = frame_unwinding(context, frame);
    scope.stopped = unwinding.active && unwinding.scope == id;
    if (scope.stopped)
        unwinding = scope.outer;
    return &scope;
}
// How a scope ends whose children are all gone. A body that failed by itself
// keeps its own failure.
int32_t scope_status(TaskScope &scope, bool child_panicked, std::optional<Failure> &failure) {
    const bool counts = scope.failed && (!scope.cancelling || scope.stopped);
    if (child_panicked || (counts && scope.panicked))
        return ORES_SOURCE_OP_DENIED;
    if (!counts)
        return ORES_SOURCE_OP_OK;
    failure = std::move(scope.failure);
    return scope.raised ? ORES_SOURCE_OP_RAISED : ORES_SOURCE_OP_ERROR;
}
