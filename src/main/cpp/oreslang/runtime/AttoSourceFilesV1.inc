// std.fs of a source program. Included by NativeSourceRootV1.cpp after its
// task code, and only for a program that uses files.
//
// One thread does the reading and writing, so that no carrier waits for a disk.
// It starts with the first request and ends with the program.

void release_file_waiter_locked(OresSourceRootContextV1 &context, const Pending &pending) {
    if (pending.kind != PendingKind::file)
        return;
    const auto found = context.files.works.find(pending.future);
    if (found == context.files.works.end())
        return;
    found->second->waiter = {};
    found->second->abandoned = true;
    if (found->second->done)
        context.files.works.erase(found);
}
FileOutcome perform_file_work(OresSourceRootContextV1 &context, const FileWork &work) {
    auto &files = context.files;
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
    if (work.actors)
        return files.journal ? FileOutcome{files.journal->calls.call(work.text)}
                             : atto::runtime::files::failed("start the program with --journal FILE, which keeps its actors");
#endif
    if (!files.open)
        return atto::runtime::files::failed("permission_denied");
    return work.write ? atto::runtime::files::write_text(files.broker, 1, 1, work.path, work.text)
                      : atto::runtime::files::read_text(files.broker, 1, 1, work.path, valid_text);
}
void file_worker(OresSourceRootContextV1 &context) {
#if defined(__APPLE__)
    (void)pthread_setname_np("files");
#else
    (void)pthread_setname_np(pthread_self(), "files");
#endif
    auto &files = context.files;
    std::unique_lock<std::mutex> lock(context.mailbox_mutex);
    for (;;) {
        files.wake.wait(lock, [&] { return files.closing || !files.queue.empty(); });
        if (files.queue.empty())
            return;
        const auto id = files.queue.front();
        files.queue.pop_front();
        const auto work = files.works.at(id);
        if (!work->abandoned) { // else nobody waits any more, and a write must not happen later
            lock.unlock();
            FileOutcome outcome;
            try {
                outcome = perform_file_work(context, *work);
            } catch (const std::bad_alloc &) {
                outcome = atto::runtime::files::failed("resource_limit");
            }
            lock.lock();
            work->outcome = std::move(outcome);
        }
        work->done = true;
        publish_waiter(context, work->waiter);
        if (work->abandoned)
            files.works.erase(id);
    }
}
// The working folder of the start is the root of every path. A program that was
// granted nothing may be started from a folder it cannot open.
void open_files(OresSourceRootContextV1 &context) {
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
    const auto &journal = context.config.journal;
    if (journal.empty() && atto_event_sourced_program_count_v1)
        throw std::runtime_error("this program has event-sourced actors: start it with --journal FILE, which keeps them");
    if (!journal.empty()) {
        try {
            context.files.journal = std::make_unique<Journal>(journal);
        } catch (const atto::event_sourced_v1::Error &error) {
            throw std::runtime_error("cannot open the journal " + journal + ": " + error.what());
        }
    }
#endif
    const auto &grants = context.config.files;
    if (grants.allow_read.empty() && grants.allow_write.empty())
        return;
    atto_fs_layered_policy policy{};
    policy.tenant_id = policy.generation = 1;
    const auto scope = [](const std::string &lines) { return lines.empty() ? nullptr : lines.c_str(); };
    const atto_fs_policy_layer launch{scope(grants.allow_read), scope(grants.allow_write), scope(grants.deny_read),
                                      scope(grants.deny_write)};
    policy.host = policy.artifact = policy.runtime = policy.tenant = policy.actor = policy.delegation = launch;
    if (const int error = atto_fs_broker_init_layers(&context.files.broker, grants.root.c_str(), &policy))
        throw std::runtime_error("cannot open the files of " + grants.root + ": " + std::strerror(-error));
    context.files.open = true;
}
// No task is left that could ask for more.
void close_files(OresSourceRootContextV1 &context) {
    auto &files = context.files;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        files.closing = true;
    }
    files.wake.notify_all();
    if (files.thread.joinable())
        files.thread.join();
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
    files.journal.reset(); // the next program can have the actors at once
#endif
    if (files.open)
        atto_fs_broker_close(&files.broker);
    files.open = false;
}
