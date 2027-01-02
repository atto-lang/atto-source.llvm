// std.fs of a source program. Included by NativeSourceRootV1.cpp after its
// task code, and only for a program that uses files.
//
// One thread does the reading and writing, so that no carrier waits for a disk.
// It starts with the first request and ends with the program. If the actors are in several
// journals, it starts with the program.

// The frame stops waiting before the work is done. What was read or written can still be taken.
void detach_file_waiter_locked(OresSourceRootContextV1 &context, const Pending &pending) {
    if (pending.kind != PendingKind::file)
        return;
    const auto found = context.files.works.find(pending.future);
    if (found != context.files.works.end())
        found->second->waiter = {};
}
// Nobody takes the result any more, and a write that has not begun does not happen.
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
                             : atto::runtime::files::failed("start the program with --journal PATH, which keeps its actors");
#endif
    if (!files.open)
        return atto::runtime::files::failed("permission_denied");
    return work.write ? atto::runtime::files::write_text(files.broker, 1, 1, work.path, work.text)
                      : atto::runtime::files::read_text(files.broker, 1, 1, work.path, valid_text);
}
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
// Commands for actors that came while the disk was busy are stored together. Work on files
// keeps its place in the queue.
//
// If another program has an actor, the command is tried again for a while. That is longer
// than a lease, so it also ends the wait for a program that was killed.
constexpr auto actor_patience = std::chrono::seconds(12);
// How often a program looks for transfers between journals that another one has left open. The
// second look that finds the same one ends it.
constexpr auto open_transfers_pause = std::chrono::seconds(5);
bool several_journals(const Files &files) { return files.journal && files.journal->stores.size() > 1; }
std::chrono::milliseconds actor_pause() {
    // Two programs that want the same actors must not try in step.
    static thread_local std::minstd_rand random(std::random_device{}());
    return std::chrono::milliseconds(std::uniform_int_distribution<int>(5, 60)(random));
}
void perform_actor_calls(OresSourceRootContextV1 &context, std::unique_lock<std::mutex> &lock) {
    constexpr size_t most = 256;
    auto &files = context.files;
    std::vector<std::pair<int64_t, std::shared_ptr<FileWork>>> works;
    for (auto next = files.queue.begin(); next != files.queue.end() && works.size() < most;) {
        const auto work = files.works.at(*next);
        if (!work->actors) {
            ++next;
            continue;
        }
        if (work->abandoned)
            files.works.erase(*next);
        else
            works.emplace_back(*next, work);
        next = files.queue.erase(next);
    }
    lock.unlock();
    std::vector<std::string> answers;
    bool failed = false;
    try {
        std::vector<std::string_view> requests;
        for (const auto &[id, work] : works)
            requests.push_back(work->text);
        answers = files.journal->calls.call(requests);
    } catch (const std::bad_alloc &) {
        failed = true;
    }
    lock.lock();
    for (size_t i = 0; i < works.size(); ++i) {
        const auto &[id, work] = works[i];
        if (!failed && !work->abandoned && atto::event_sourced_v1::Calls::again(answers[i])) {
            const auto now = std::chrono::steady_clock::now();
            if (!work->give_up)
                work->give_up = now + actor_patience;
            if (now < *work->give_up) {
                files.later.emplace(now + actor_pause(), id);
                continue;
            }
        }
        work->outcome = failed ? atto::runtime::files::failed("resource_limit") : FileOutcome{std::move(answers[i])};
        work->done = true;
        publish_waiter(context, work->waiter);
        if (work->abandoned)
            files.works.erase(id);
    }
}
#endif
void file_worker(OresSourceRootContextV1 &context) {
#if defined(__APPLE__)
    (void)pthread_setname_np("files");
#else
    (void)pthread_setname_np(pthread_self(), "files");
#endif
    auto &files = context.files;
    std::optional<std::chrono::steady_clock::time_point> look; // for open transfers
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
    if (several_journals(files))
        look = std::chrono::steady_clock::now();
#endif
    std::unique_lock<std::mutex> lock(context.mailbox_mutex);
    for (;;) {
        const auto ready = [&] { return files.closing || !files.queue.empty(); };
        auto next = look;
        if (!files.later.empty() && (!next || files.later.begin()->first < *next))
            next = files.later.begin()->first;
        if (next)
            files.wake.wait_until(lock, *next, ready);
        else
            files.wake.wait(lock, ready);
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
        if (look && !files.closing && std::chrono::steady_clock::now() >= *look) {
            lock.unlock();
            try {
                files.journal->calls.finish_open();
            } catch (const std::bad_alloc &) { // the next look can have the memory
            }
            look = std::chrono::steady_clock::now() + open_transfers_pause + actor_pause(); // not in step with others
            lock.lock();
        }
#endif
        for (const auto now = std::chrono::steady_clock::now(); !files.later.empty() && files.later.begin()->first <= now;) {
            files.queue.push_back(files.later.begin()->second);
            files.later.erase(files.later.begin());
        }
        if (files.queue.empty()) {
            if (files.closing)
                return;
            continue;
        }
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
        if (files.works.at(files.queue.front())->actors && files.journal) {
            perform_actor_calls(context, lock);
            continue;
        }
#endif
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
// Transfers that an earlier program left open also end if this one sends no command.
void watch_open_transfers(OresSourceRootContextV1 &context) {
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    if (atto_schedule_active())
        return;
#endif
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (several_journals(context.files) && !context.files.thread.joinable())
        context.files.thread = std::thread([&context] { file_worker(context); });
#else
    (void)context;
#endif
}
// The working folder of the start is the root of every path. A program that was
// granted nothing may be started from a folder it cannot open.
void open_files(OresSourceRootContextV1 &context) {
#if defined(ATTO_SOURCE_DURABLE_CALLS) && ATTO_SOURCE_DURABLE_CALLS
    const auto &journals = context.config.journals;
    if (journals.empty() && atto_event_sourced_program_count_v1)
        throw std::runtime_error("this program has event-sourced actors: start it with --journal PATH, which keeps them");
    if (!journals.empty()) {
        try {
            context.files.journal = std::make_unique<Journal>(journals);
        } catch (const atto::event_sourced_v1::Error &error) {
            throw std::runtime_error(std::string("cannot use the journals: ") + error.what());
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
