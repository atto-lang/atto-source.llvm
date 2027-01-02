// Native threads of a source program (atto-spec chapter 30). Included by
// NativeSourceRootV1.cpp after its task code. Everything about a thread except
// `thread_main` is guarded by the root's mailbox_mutex.
//
// A thread is created, run and joined by one owner: the root, a task or a
// receive of a general actor. When the owner is gone first, the thread runs to
// its end and nobody gets its result. No thread is ever killed.

thread_local AttoSourceThreadV1 *active_thread = nullptr;

void release_thread_waiter_locked(OresSourceRootContextV1 &context, const Pending &pending) {
    if (pending.kind != PendingKind::thread_join)
        return;
    const auto thread = context.threads.find(pending.future);
    if (thread != context.threads.end())
        thread->second->waiter = {};
}
// The end of the system thread of a finished one. It holds no lock any more,
// so this waits only for the system to take it down.
void end_thread_locked(OresSourceRootContextV1 &context, AttoSourceThreadV1 &thread) {
    if (thread.state != ThreadState::finished)
        return;
    require(pthread_join(thread.system, nullptr) == 0);
    thread.state = ThreadState::ended;
    require(context.running_threads > 0);
    --context.running_threads;
}
void reap_threads_locked(OresSourceRootContextV1 &context) {
    for (auto i = context.threads.begin(); i != context.threads.end();) {
        end_thread_locked(context, *i->second);
        i = i->second->discarded && i->second->state == ThreadState::ended ? context.threads.erase(i) : std::next(i);
    }
}
// An exception can take an owner away before it joins its threads.
void discard_threads_locked(OresSourceRootContextV1 &context, int64_t owner) {
    for (auto i = context.threads.begin(); i != context.threads.end();) {
        auto &thread = *i->second;
        if (thread.owner_task != owner) {
            ++i;
            continue;
        }
        if (thread.state == ThreadState::created) {
            i = context.threads.erase(i);
            continue;
        }
        thread.discarded = true;
        thread.waiter = {};
        ++i;
    }
    reap_threads_locked(context);
}

int32_t run_thread_entry(AttoSourceThreadV1 &thread) {
    ores::source_bytes::Region bytes;
    ores::source_bytes::Scope byte_scope(bytes);
    OresRecordRegionRootHolder *records = nullptr;
    if (ores_string_region_begin(0) != 0)
        return ATTO_SOURCE_THREAD_PANICKED;
    if (!ores_record_region_root_create(&records) || !ores_record_region_root_attach(records)) {
        (void)ores_string_region_end();
        return ATTO_SOURCE_THREAD_PANICKED;
    }
    int32_t status = ATTO_SOURCE_THREAD_PANICKED;
    try {
        status = thread.code.entry(&thread, thread.stack_bytes);
    } catch (const std::exception &) {
        status = ATTO_SOURCE_THREAD_PANICKED;
    }
    require(ores_record_region_root_detach(records));
    require(ores_record_region_root_drop(records));
    return ores_string_region_end() == 0 ? status : ATTO_SOURCE_THREAD_PANICKED;
}
void *thread_main(void *raw) {
    auto &thread = *static_cast<AttoSourceThreadV1 *>(raw);
    auto &context = *thread.owner;
    // Without a name of its own, Linux would show the name of the thread that started it, such as "own:Actor".
    const char *name = thread.name.empty() ? "thread" : thread.name.c_str();
#if defined(__APPLE__)
    (void)pthread_setname_np(name);
#else
    (void)pthread_setname_np(pthread_self(), name);
#endif
    active_thread = &thread;
    const int32_t status = run_thread_entry(thread);
    active_thread = nullptr;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (status != ATTO_SOURCE_THREAD_RETURNED || !thread.result) {
        thread.result.reset();
        if (!thread.error)
            thread.error = Failure{ECANCELED, status == ATTO_SOURCE_THREAD_THREW    ? "the thread's function threw"
                                              : status == ATTO_SOURCE_THREAD_RAISED ? "the thread's function raised"
                                                                                    : "the thread's function panicked"};
    }
    if (thread.discarded) { // nobody takes the result, and its code is done
        thread.result.reset();
        thread.lease.reset();
    }
    thread.state = ThreadState::finished;
    publish_waiter(context, thread.waiter);
    context.finished.notify_all();
    return nullptr;
}
std::optional<Failure> start_thread_locked(OresSourceRootContextV1 &context, AttoSourceThreadV1 &thread) {
    if (thread.error)
        return thread.error;
    reap_threads_locked(context);
    if (context.running_threads >= context.config.threads)
        return Failure{EAGAIN, "thread limit reached: the program may run " + std::to_string(context.config.threads) +
                                   " at once, see --threads"};
    pthread_attr_t attributes;
    if (const int code = pthread_attr_init(&attributes))
        return io_failure(code, "start a thread");
    int code = pthread_attr_setstacksize(&attributes, thread.stack_bytes);
    if (!code)
        code = pthread_create(&thread.system, &attributes, thread_main, &thread);
    (void)pthread_attr_destroy(&attributes);
    if (code)
        return io_failure(code, "start a thread");
    thread.state = ThreadState::running;
    ++context.running_threads;
    return std::nullopt;
}
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
// A chosen schedule has to be repeatable, and while a thread ran it would look
// like a deadlock. A thread shares nothing with the program, so that it ends
// before `run` returns is one of the orders a real run could have.
void settle_thread(OresSourceRootContextV1 &context, int64_t id) {
    for (;;) {
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            if (context.threads.at(id)->state == ThreadState::finished)
                return;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
}
#endif
// The program ends only after its threads have, unless the whole process has
// been told to stop.
bool await_threads(OresSourceRootContextV1 &context, const sigset_t &signals) {
    for (;;) {
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            reap_threads_locked(context);
            if (!context.running_threads)
                return true;
        }
        if (context.cancellation.load(std::memory_order_acquire))
            return false;
        sigset_t pending;
        require(sigpending(&pending) == 0);
        if (sigismember(&pending, SIGINT) || sigismember(&pending, SIGTERM)) {
            int signal;
            require(sigwait(&signals, &signal) == 0);
            context.cancellation.store(signal, std::memory_order_release);
            context.exit_code = 128 + signal;
            continue;
        }
        std::unique_lock<std::mutex> lock(context.finish_mutex);
        context.finished.wait_for(lock, std::chrono::milliseconds(10));
    }
}
