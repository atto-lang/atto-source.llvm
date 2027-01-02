// The operations of AttoSourceThreadV1.h. Included by NativeSourceRootV1.cpp
// after the other source operations.
namespace {
// Without a place for the error nobody traps it here. It is then kept for
// whoever catches the exception, or for the last message of the program.
int32_t report_thread_failure(OresSourceRootContextV1 &context, int64_t caller, const Failure &reason,
                              OresSourceErrorV1 *error) {
    if (error)
        return failure(reason, error);
    (caller ? active_task->operation_failure : context.terminal_failure) = reason;
    return ORES_SOURCE_OP_ERROR;
}
} // namespace
extern "C" int32_t atto_source_thread_create(const AttoSourceThreadDescriptorV1 *descriptor,
                                             const OresSourceValueAccessV2 *access, int64_t argument, int64_t options,
                                             int64_t name, int64_t stack_size, int64_t *out_thread) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    if (!context || caller_id < 0 || pending->kind != PendingKind::none || !descriptor ||
        !descriptor->entry || !out_thread || !ores::source_transfer::valid_layout(descriptor->argument) ||
        !ores::source_transfer::valid_layout(descriptor->result) || mail_saved_turn())
        return ORES_SOURCE_OP_DENIED;
    auto thread = std::make_unique<AttoSourceThreadV1>();
    thread->owner = context;
    thread->owner_task = caller_id;
    thread->code = *descriptor;
#if defined(ORES_SOURCE_HAS_MAIL_ACTORS) && ORES_SOURCE_HAS_MAIL_ACTORS
    if (active_task && active_task->image)
        thread->lease = std::make_shared<MailLease>(*active_task->image);
#endif
    // A value that cannot be used is reported by run, which can fail.
    if (!ores::source_transfer::freeze_owned(descriptor->argument, access, argument, thread->argument))
        thread->error = Failure{EOVERFLOW, "the thread's argument is too large"};
    if (options & ATTO_SOURCE_THREAD_NAME) {
        const auto text = string_value(name);
        if (!text)
            return ORES_SOURCE_OP_DENIED;
        if (text->empty() || text->size() > max_thread_name || !valid_text(*text))
            thread->error = Failure{EINVAL, "a thread's name has 1 to 15 bytes"};
        else
            thread->name = *text;
    }
    if (options & ATTO_SOURCE_THREAD_STACK_SIZE) {
        if (stack_size < min_thread_stack || stack_size > max_thread_stack)
            thread->error = Failure{EINVAL, "a thread's stack has 256 KiB to 1 GiB"};
        else {
            const auto page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
            thread->stack_bytes = (static_cast<uint64_t>(stack_size) + page - 1) / page * page;
        }
    }
    const auto id = context->new_handle();
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    context->threads.emplace(id, std::move(thread));
    *out_thread = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t atto_source_thread_run(int64_t id, int64_t *out_handle, OresSourceErrorV1 *error) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    if (!context || !out_handle || pending->kind != PendingKind::none)
        return ORES_SOURCE_OP_DENIED;
    std::optional<Failure> refused;
    {
        std::lock_guard<std::mutex> guard(context->mailbox_mutex);
        const auto found = context->threads.find(id);
        if (found == context->threads.end() || found->second->owner_task != caller_id ||
            found->second->state != ThreadState::created)
            return ORES_SOURCE_OP_DENIED;
        refused = start_thread_locked(*context, *found->second);
        if (refused)
            context->threads.erase(found);
    }
    if (refused)
        return report_thread_failure(*context, caller_id, *refused, error);
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    if (atto_schedule_active())
        settle_thread(*context, id);
#endif
    *out_handle = id;
    return ORES_SOURCE_OP_OK;
}
extern "C" int32_t atto_source_thread_join(int64_t handle, int64_t pc) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    if (!context || pc <= 0 || pending->kind != PendingKind::none)
        return ORES_SOURCE_AWAIT_DENIED;
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    const auto found = context->threads.find(handle);
    if (found == context->threads.end() || found->second->owner_task != caller_id ||
        found->second->state == ThreadState::created || found->second->discarded)
        return ORES_SOURCE_AWAIT_DENIED;
    pending->kind = PendingKind::thread_join;
    pending->owner_task = caller_id;
    pending->future = handle;
    pending->pc = pc;
    return complete_local_pending_locked(*context, *pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
extern "C" int32_t atto_source_thread_join_result(const OresSourceValueAccessV2 *access, int64_t *out,
                                                  OresSourceErrorV1 *error) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    if (!context || !out || pending->kind != PendingKind::thread_join || !pending->completed)
        return ORES_SOURCE_OP_DENIED;
    std::unique_ptr<AttoSourceThreadV1> thread;
    {
        std::lock_guard<std::mutex> guard(context->mailbox_mutex);
        const auto found = context->threads.find(pending->future);
        if (found == context->threads.end() || found->second->owner_task != caller_id)
            return ORES_SOURCE_OP_DENIED;
        end_thread_locked(*context, *found->second);
        if (found->second->state != ThreadState::ended)
            return ORES_SOURCE_OP_DENIED;
        thread = std::move(found->second);
        context->threads.erase(found);
    }
    *pending = {};
    if (thread->error)
        return report_thread_failure(*context, caller_id, *thread->error, error);
    return ores::source_transfer::thaw(thread->code.result, access, *thread->result, *out) ? ORES_SOURCE_OP_OK
                                                                                            : ORES_SOURCE_OP_DENIED;
}
extern "C" int32_t atto_source_thread_argument(AttoSourceThreadV1 *thread, const OresSourceValueAccessV2 *access,
                                               int64_t *out) {
    if (!thread || thread != active_thread || !out || thread->argument_taken)
        return ORES_SOURCE_OP_DENIED;
    thread->argument_taken = true;
    const bool taken = ores::source_transfer::thaw(thread->code.argument, access, thread->argument, *out);
    thread->argument = {};
    return taken ? ORES_SOURCE_OP_OK : ORES_SOURCE_OP_DENIED;
}
extern "C" int32_t atto_source_thread_return(AttoSourceThreadV1 *thread, const OresSourceValueAccessV2 *access,
                                             int64_t result) {
    if (!thread || thread != active_thread || thread->result || !thread->argument_taken)
        return ORES_SOURCE_OP_DENIED;
    ores::source_transfer::FrozenValue value;
    if (!ores::source_transfer::freeze_owned(thread->code.result, access, result, value)) {
        thread->error = Failure{EOVERFLOW, "the thread's result is too large"};
        return ORES_SOURCE_OP_DENIED;
    }
    thread->result = std::move(value);
    return ORES_SOURCE_OP_OK;
}
