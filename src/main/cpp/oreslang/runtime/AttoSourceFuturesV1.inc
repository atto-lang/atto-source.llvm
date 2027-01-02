// What `Future.all`, `settle`, `map` and `flat_map` need from the runtime. They are
// written in Atto themselves. Included by NativeSourceRootV1.cpp.
//
// A watch is a record among the tasks that runs no guest code, like a started
// channel operation. It ends when all Futures that it watches have ended, or as
// soon as one of them has failed or was cancelled. It does not own or consume
// them, and nothing that happens to it reaches them.
//
// A Future that one task gives to another is still only observed there: a task
// that is cancelled does not cancel it, but gives it back to where it came from.
bool failed_future(const OresSourceTaskContextV1 &task) { return task.completed && !task.result && !task.result_v2; }
bool watch_over(const OresSourceRootContextV1 &context, const OresSourceTaskContextV1 &watch) {
    bool all = true;
    for (const auto id : watch.watched) {
        const auto found = context.tasks.find(id);
        if (found == context.tasks.end())
            continue; // somebody has awaited it
        if (failed_future(*found->second))
            return true;
        all &= found->second->completed;
    }
    return all;
}
void end_watch_locked(OresSourceRootContextV1 &context, OresSourceTaskContextV1 &watch) {
    context.watches.erase(watch.id);
    watch.watched.clear();
    watch.result_v2.emplace(); // the number 0
    ATTO_SCHEDULE_RECORD("J %lld", (long long)watch.id);
    watch.completed = true;
    publish_waiter(context, watch.waiter);
    if (watch.result_discarded)
        context.tasks.erase(watch.id);
}
void end_watches_locked(OresSourceRootContextV1 &context) {
    for (auto it = context.watches.begin(); it != context.watches.end();) {
        auto &watch = *context.tasks.at(*it++);
        if (watch_over(context, watch))
            end_watch_locked(context, watch);
    }
}
// Whether what belongs to this frame is being cancelled.
bool frame_ends(const OresSourceRootContextV1 &context, int64_t id) {
    if (!id)
        return context.pending.kind == PendingKind::mail_drain;
    const auto &task = *context.tasks.at(id);
    return task.cancelled || task.deferred_completion;
}
// `parent` is over: what it was given goes back to who gave it, or to who gave it to them.
void give_back_locked(OresSourceRootContextV1 &context, int64_t parent) {
    for (auto &[id, child] : context.tasks) {
        (void)id;
        if (child->owner_task != parent || child->given_by.empty())
            continue;
        int64_t to = 0;
        while (!child->given_by.empty()) {
            to = child->given_by.back();
            child->given_by.pop_back();
            const auto giver = context.tasks.find(to);
            if (!to || (giver != context.tasks.end() && !giver->second->completed))
                break;
            to = 0;
        }
        child->owner_task = to;
        if (frame_ends(context, to))
            cancel_task_locked(context, *child);
    }
}
// A Future inside a value that goes to another task. Until the value is read it
// belongs to who sent it, but no longer to the function that started it.
bool transfer_future(const IoCaller &caller, int64_t handle, bool importing) {
    auto &context = *caller.root;
    const auto found = context.tasks.find(handle);
    if (found == context.tasks.end() || found->second->result_discarded || found->second->waiter.slot_generation)
        return false;
    auto &task = *found->second;
    if (!importing) {
        if (task.owner_task != caller.task)
            return false;
        task.kept = task.heard = true;
        const auto &stack = caller.task ? active_task->scope_stack : context.scope_stack;
        const auto scope = keeping_scope(stack, task.scope_id, [&](int64_t id) { return context.scopes.at(id).block; });
        if (scope != task.scope_id)
            move_to_scope_locked(context, task, scope);
        return true;
    }
    if (task.owner_task == caller.task)
        return true;
    if (task.scope_id)
        move_to_scope_locked(context, task, 0);
    task.given_by.push_back(task.owner_task);
    task.owner_task = caller.task;
    return true;
}
