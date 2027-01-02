// The operations of AttoSourceFilesV1.h. Included by NativeSourceRootV1.cpp
// after the other source operations.
namespace {
int32_t start_file_work(int64_t path, const int64_t *text, int64_t pc, bool actors = false) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    auto name = string_value(path);
    if (!context || pc <= 0 || pending->kind != PendingKind::none || !name)
        return ORES_SOURCE_AWAIT_DENIED;
    auto work = std::make_shared<FileWork>();
    work->actors = actors;
    (actors ? work->text : work->path) = std::move(*name);
    if (text) {
        auto content = string_value(*text);
        if (!content)
            return ORES_SOURCE_AWAIT_DENIED;
        work->write = true;
        work->text = std::move(*content);
    }
    bool inline_work = false;
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    // A chosen schedule has to be repeatable, and a thread of its own is not.
    inline_work = atto_schedule_active();
#endif
    if (inline_work) {
        work->outcome = perform_file_work(*context, *work);
        work->done = true;
    }
    const auto id = context->new_handle();
    std::lock_guard<std::mutex> guard(context->mailbox_mutex);
    auto &files = context->files;
    if (!inline_work && !files.thread.joinable())
        files.thread = std::thread([context] { file_worker(*context); });
    files.works.emplace(id, std::move(work));
    if (!inline_work) {
        files.queue.push_back(id);
        files.wake.notify_one();
    }
    pending->kind = PendingKind::file;
    pending->owner_task = caller_id;
    pending->future = id;
    pending->pc = pc;
    return complete_local_pending_locked(*context, *pending) ? ORES_SOURCE_AWAIT_READY : ORES_SOURCE_AWAIT_PARKED;
}
int32_t file_result(int64_t *out, bool write, OresSourceErrorV1 *error, bool actors = false) {
    int64_t caller_id = 0;
    Pending *pending = nullptr;
    auto *context = request_caller(caller_id, pending, true);
    if (!context || (!write && !out) || pending->kind != PendingKind::file || !pending->completed)
        return ORES_SOURCE_OP_DENIED;
    std::shared_ptr<FileWork> work;
    {
        std::lock_guard<std::mutex> guard(context->mailbox_mutex);
        const auto found = context->files.works.find(pending->future);
        if (found == context->files.works.end() || found->second->write != write || found->second->actors != actors || !found->second->done ||
            found->second->abandoned)
            return ORES_SOURCE_OP_DENIED;
        work = std::move(found->second);
        context->files.works.erase(found);
    }
    *pending = {};
    if (work->outcome.error)
        return report_thread_failure(*context, caller_id, Failure{EIO, work->outcome.error}, error);
    if (write)
        return ORES_SOURCE_OP_OK;
    const auto text = publish_string(work->outcome.text);
    if (!text) // it does not fit in the caller's heap
        return report_thread_failure(*context, caller_id, Failure{EIO, "resource_limit"}, error);
    *out = text;
    return ORES_SOURCE_OP_OK;
}
} // namespace
extern "C" int32_t atto_source_actors_call(int64_t request, int64_t pc) {
    return start_file_work(request, nullptr, pc, true);
}
extern "C" int32_t atto_source_actors_call_result(int64_t *out, OresSourceErrorV1 *error) {
    return file_result(out, false, error, true);
}
extern "C" int32_t atto_source_fs_read_text(int64_t path, int64_t pc) {
    return start_file_work(path, nullptr, pc);
}
extern "C" int32_t atto_source_fs_read_text_result(int64_t *out, OresSourceErrorV1 *error) {
    return file_result(out, false, error);
}
extern "C" int32_t atto_source_fs_write_text(int64_t path, int64_t text, int64_t pc) {
    return start_file_work(path, &text, pc);
}
extern "C" int32_t atto_source_fs_write_text_result(OresSourceErrorV1 *error) {
    return file_result(nullptr, true, error);
}
