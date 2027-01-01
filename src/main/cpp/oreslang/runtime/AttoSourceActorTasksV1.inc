// Tasks of general actors. Included by NativeSourceMailActorsV1.inc.
//
// A task that a frame of an actor starts is a frame of that actor too. It runs
// on the actor's lane, so in the actor's pool and never at the same time as
// another turn of the actor, and it keeps its frame in the actor's heap. All of
// this is lane state. No other thread sees these tasks, so none of it is locked.
//
// A frame that returns first cancels what its tasks have not finished and waits
// for their end. Its own result stays. What a task had thrown, raised or panicked
// with before that, and nobody awaited, is the failure of the frame. A function
// that starts tasks has a scope of its own, which ends in the same way.

// The running frame, if it belongs to a general actor.
OresSourceTaskContextV1 *mail_frame() {
    return active_task && active_task->home && !active_task->completed && task_on_lane(*active_task) ? active_task : nullptr;
}
int32_t mail_task_spawn(OresSourceTaskContextV1 &parent, std::unique_ptr<OresSourceTaskContextV1> task, int64_t *out) {
    auto &mail = *parent.home->mail;
    auto &frame = mail.frames.at(parent.id);
    const auto alive = mail.frames.size() - mail.receives - (mail.exclusive != 0);
    if (frame.role == MailRole::migrate || alive + mail.settled.size() >= mail_tasks)
        return ORES_SOURCE_OP_DENIED;
    const auto id = task->id;
    task->home = parent.home;
    task->image = parent.image;
    mail.frames.emplace(id, MailFrame{frame.image, std::move(task), MailRole::task});
    ++frame.children;
    mail.held.emplace_back(id, ORES_NATIVE_WAKE_READY); // it starts in a turn of its own
    ATTO_SCHEDULE_RECORD("T %lld %lld", (long long)parent.id, (long long)id);
    *out = id;
    return ORES_SOURCE_OP_OK;
}
// A task of this frame whose result nobody has taken.
OresSourceTaskContextV1 *mail_own_task(OresSourceTaskContextV1 &parent, int64_t id) {
    auto &mail = *parent.home->mail;
    const auto settled = mail.settled.find(id);
    const auto running = mail.frames.find(id);
    auto *const task = settled != mail.settled.end() ? settled->second.get()
        : running != mail.frames.end()               ? running->second.task.get()
                                                     : nullptr;
    return task && task->owner_task == parent.id && !task->result_discarded ? task : nullptr;
}
int32_t mail_task_await(OresSourceTaskContextV1 &parent, int64_t id, int64_t pc) {
    const auto *const task = mail_own_task(parent, id);
    auto &pending = parent.pending;
    if (!task || pc <= 0 || pending.kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    pending.kind = PendingKind::task_join;
    pending.owner_task = parent.id;
    pending.future = id;
    pending.pc = pc;
    pending.completed = task->completed;
    if (!pending.completed) {
        parent.home->mail->frames.at(parent.id).waits = true;
        return ORES_SOURCE_AWAIT_PARKED;
    }
    ATTO_SCHEDULE_RECORD("H %lld %d %lld", (long long)parent.id, static_cast<int>(pending.kind), (long long)id);
    return ORES_SOURCE_AWAIT_READY;
}
// The finished task that the running frame has waited for.
OresSourceTaskContextV1 *mail_joined_task(OresSourceTaskContextV1 &parent) {
    if (parent.pending.kind != PendingKind::task_join || !parent.pending.completed)
        return nullptr;
    auto *const task = mail_own_task(parent, parent.pending.future);
    return task && task->completed ? task : nullptr;
}
int32_t mail_task_taken(OresSourceTaskContextV1 &parent, int32_t status) {
    parent.home->mail->settled.erase(parent.pending.future);
    parent.pending = {};
    return status;
}
int32_t mail_task_discard(OresSourceTaskContextV1 &parent, int64_t id) {
    auto *const task = mail_own_task(parent, id);
    if (!task || parent.pending.kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    task->result_discarded = true;
    if (task->completed && !unheard(*task))
        parent.home->mail->settled.erase(id);
    return ORES_SOURCE_OP_OK;
}
void mail_cancel_tasks(OresSourceRootContextV1 &context, MailActor &mail, int64_t parent);
// The task takes this up in its next turn: its cleanup runs, then it ends.
void mail_cancel_task(OresSourceRootContextV1 &context, MailActor &mail, int64_t id) {
    const auto found = mail.frames.find(id);
    if (found == mail.frames.end() || found->second.task->cancelled)
        return;
    auto &frame = found->second;
    if (frame.closing && frame.status != ORES_SOURCE_ROOT_COMPLETED)
        return; // a failure that came first stays one
    frame.task->cancelled = true;
    mail_cancel_tasks(context, mail, id);
    if (frame.closing)
        frame.status = ORES_SOURCE_ROOT_FAILED;
    else if (std::exchange(frame.waits, false))
        mail.held.emplace_back(id, ORES_NATIVE_WAKE_CANCELLED);
    else if (frame.task->ticket.slot_generation)
        (void)publish_wake(context, frame.task->ticket, ORES_NATIVE_WAKE_CANCELLED);
    // Otherwise its next turn is queued already.
}
void mail_cancel_tasks(OresSourceRootContextV1 &context, MailActor &mail, int64_t parent) {
    for (auto &[id, frame] : mail.frames)
        if (frame.role == MailRole::task && frame.task->owner_task == parent)
            mail_cancel_task(context, mail, id);
}
bool mail_scope_ended(const MailActor &mail, int64_t parent, int64_t scope) {
    return std::none_of(mail.frames.begin(), mail.frames.end(), [&](const auto &entry) {
        return entry.second.role == MailRole::task && entry.second.task->owner_task == parent && entry.second.task->scope_id == scope;
    });
}
int32_t mail_scope_begin(OresSourceTaskContextV1 &parent, int64_t *out) {
    if (!out || parent.pending.kind != PendingKind::none || parent.scope_stack.size() >= 32)
        return ORES_SOURCE_OP_DENIED;
    *out = parent.owner->new_handle();
    parent.scope_stack.push_back(*out);
    return ORES_SOURCE_OP_OK;
}
int32_t mail_scope_finish(OresSourceTaskContextV1 &parent, int64_t scope, int64_t pc) {
    auto &mail = *parent.home->mail;
    auto &pending = parent.pending;
    if (pc <= 0 || pending.kind != PendingKind::none || parent.scope_stack.empty() || parent.scope_stack.back() != scope)
        return ORES_SOURCE_AWAIT_DENIED;
    for (auto &[id, frame] : mail.frames)
        if (frame.role == MailRole::task && frame.task->owner_task == parent.id && frame.task->scope_id == scope)
            mail_cancel_task(*parent.owner, mail, id);
    pending.kind = PendingKind::task_scope;
    pending.owner_task = parent.id;
    pending.future = scope;
    pending.pc = pc;
    pending.completed = mail_scope_ended(mail, parent.id, scope);
    if (!pending.completed) {
        mail.frames.at(parent.id).waits = true;
        return ORES_SOURCE_AWAIT_PARKED;
    }
    ATTO_SCHEDULE_RECORD("H %lld %d %lld", (long long)parent.id, static_cast<int>(pending.kind), (long long)scope);
    return ORES_SOURCE_AWAIT_READY;
}
int32_t mail_scope_result(OresSourceTaskContextV1 &parent) {
    auto &settled = parent.home->mail->settled;
    const auto scope = parent.pending.future;
    if (parent.pending.kind != PendingKind::task_scope || !parent.pending.completed || parent.scope_stack.empty() ||
        parent.scope_stack.back() != scope)
        return ORES_SOURCE_OP_DENIED;
    int32_t status = ORES_SOURCE_OP_OK;
    for (auto i = settled.begin(); i != settled.end();) {
        auto &task = *i->second;
        if (task.owner_task != parent.id || task.scope_id != scope) {
            ++i;
            continue;
        }
        if (task.panicked)
            status = ORES_SOURCE_OP_DENIED;
        else if (unheard(task) && status == ORES_SOURCE_OP_OK) {
            status = task.raised ? ORES_SOURCE_OP_RAISED : ORES_SOURCE_OP_ERROR;
            parent.operation_failure = std::move(task.error); // the first one describes the failure of the scope
        }
        i = settled.erase(i);
    }
    parent.scope_stack.pop_back();
    parent.pending = {};
    return status;
}
// Takes the result out of the frame's regions, which are still attached.
void mail_keep_result(OresSourceTaskContextV1 &task, int64_t &status, int64_t value) {
    bool kept = true;
    if (status == ORES_SOURCE_ROOT_THROWN || status == ORES_SOURCE_ROOT_RAISED) {
        task.guest_error = guest_failure(value);
        task.raised = status == ORES_SOURCE_ROOT_RAISED;
    } else if (status == ORES_SOURCE_ROOT_COMPLETED && task.result_layout)
        kept = ores::source_transfer::freeze_owned(*task.result_layout, &task.access, value, task.result_v2.emplace());
    else if (status == ORES_SOURCE_ROOT_COMPLETED)
        kept = snapshot(task.result_shape, value, task.result.emplace());
    if (!kept)
        status = ORES_SOURCE_ROOT_FAILED;
}
OresSourceTaskContextV1 *mail_unheard(MailActor &mail, int64_t parent) {
    for (auto &[id, task] : mail.settled)
        if (task->owner_task == parent && unheard(*task))
            return task.get();
    return nullptr;
}
void mail_finish(OresSourceRootContextV1 &context, LocalActor &actor, int64_t id, int64_t status);
// The turn of a frame that returned is over. Its regions are gone.
void mail_returned(OresSourceRootContextV1 &context, LocalActor &actor, int64_t id, int64_t status) {
    auto &mail = *actor.mail;
    auto &frame = mail.frames.at(id);
    const bool completed = status == ORES_SOURCE_ROOT_COMPLETED;
    if (frame.role == MailRole::task) {
        if (status == ORES_SOURCE_ROOT_FAILED && !frame.task->cancelled)
            mail_discard(context, actor);
        else
            mail_commit(context, actor);
    } else if (frame.task->cancelled) {
        // The actor is ending. What this cleanup did is there for the next one,
        // unless a panic ended it.
        if (frame.task->unwinding.active && !frame.task->unwinding.failed)
            mail_commit(context, actor);
        else
            mail_rollback(context, actor);
    }
    // A receive or hook that fails takes the whole incarnation with it.
    if (!frame.children || (!completed && !frame.task->cancelled && frame.role != MailRole::task)) {
        mail_finish(context, actor, id, status);
        return;
    }
    frame.closing = true;
    frame.status = status;
    if (frame.role != MailRole::task)
        mail_commit(context, actor);
    mail_cancel_tasks(context, mail, id);
}
void mail_task_finish(OresSourceRootContextV1 &context, LocalActor &actor, int64_t id, int64_t status) {
    auto &mail = *actor.mail;
    auto task = std::move(mail.frames.at(id).task);
    if (const auto *const child = status == ORES_SOURCE_ROOT_COMPLETED ? mail_unheard(mail, id) : nullptr) {
        status = child->panicked ? ORES_SOURCE_ROOT_FAILED : ORES_SOURCE_ROOT_THROWN;
        task->guest_error = child->error;
        task->raised = child->raised;
    }
    if (status != ORES_SOURCE_ROOT_COMPLETED) {
        task->result.reset();
        task->result_v2.reset();
        task->panicked = !task->cancelled && (status == ORES_SOURCE_ROOT_FAILED || !task->guest_error);
        if (task->cancelled || task->panicked) {
            task->error = io_failure(ECANCELED, "task failed or cancelled");
            task->raised = false;
        } else
            task->error = std::move(task->guest_error);
    }
    task->completed = true;
    ATTO_SCHEDULE_RECORD("J %lld", (long long)id);
    const auto parent_id = task->owner_task;
    if (!task->result_discarded || unheard(*task))
        mail.settled.emplace(id, std::move(task));
    mail_forget_frame(mail, id);
    auto &parent = mail.frames.at(parent_id);
    --parent.children;
    auto &pending = parent.task->pending;
    if (parent.waits && (pending.kind == PendingKind::task_join ? pending.future == id : mail_scope_ended(mail, parent_id, pending.future))) {
        parent.waits = false;
        pending.completed = true;
        ATTO_SCHEDULE_RECORD("H %lld %d %lld", (long long)parent_id, static_cast<int>(pending.kind), (long long)pending.future);
        mail.held.emplace_back(parent_id, ORES_NATIVE_WAKE_READY);
    } else if (parent.closing && !parent.children)
        mail_finish(context, actor, parent_id, parent.status);
}
// The turn of a task that was cancelled, or whose wait has failed.
void mail_interrupt(OresSourceRootContextV1 &context, LocalActor &actor, int64_t id) {
    auto &mail = *actor.mail;
    auto &task = *mail.frames.at(id).task;
    if (mail.holder == id)
        mail.holder = 0;
    if (task.cancelled && task.started && begin_cleanup(context, task)) {
        const auto pc = task.pending.pc;
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            abandon_task_pending_locked(context, task);
        }
        task.pending.pc = pc;
        mail_run(context, actor, id, true, nullptr);
        return;
    }
    if (task.started)
        mail_release_frame(context, task);
    mail_returned(context, actor, id, ORES_SOURCE_ROOT_FAILED);
}
