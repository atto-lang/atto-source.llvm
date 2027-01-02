// How private pools start, run and end. Included by NativeSourceRootV1.cpp
// after the general actors, whose turns run in them.

void pool_name(ActorPool &pool) {
    if (std::exchange(pool.named, true))
        return;
    // Operating systems keep 15 bytes. Do not cut a character in half.
    std::string name = "own:" + pool.actor->mail->name;
    size_t size = std::min<size_t>(name.size(), 15);
    while (size < name.size() && (static_cast<unsigned char>(name[size]) & 0xc0) == 0x80)
        --size;
    name.resize(size);
#if defined(__APPLE__)
    (void)pthread_setname_np(name.c_str());
#else
    (void)pthread_setname_np(pthread_self(), name.c_str());
#endif
}
void pool_turn(void *raw, size_t slot, uint64_t payload) {
    auto &pool = *static_cast<ActorPool *>(raw);
    require(slot == 0 && payload == 0);
    pool_name(pool);
    mail_turn(*pool.owner, *pool.actor);
}
void pool_wake(void *raw, size_t slot, OresNativeWakeTicket ticket, OresNativeWakeOutcome outcome) {
    auto &pool = *static_cast<ActorPool *>(raw);
    require(slot == 0 && ores_native_actor_scheduler_is_current_wake(pool.scheduler, ticket));
    mail_wake(*pool.owner, *pool.actor, ticket, outcome);
}
// Runs on no carrier of this pool.
ActorPool::~ActorPool() {
    if (!scheduler)
        return;
    {
        std::unique_lock<std::shared_mutex> guard(owner->pools_mutex);
        owner->pools.erase(ref.scheduler_domain);
    }
    if (!actor && ref.scheduler_domain) // never given to an actor
        require(ores_native_actor_scheduler_stop_sealed(scheduler, ref));
    ores_native_actor_scheduler_retire(scheduler);
    require(ores_native_actor_scheduler_drain(scheduler));
    require(ores_native_actor_scheduler_pending_io_watches(scheduler) == 0);
    require(ores_native_actor_scheduler_pending_timers(scheduler) == 0);
    require(ores_native_actor_scheduler_try_destroy(scheduler));
}
// Null when the system has no room for another carrier.
std::shared_ptr<ActorPool> open_pool(OresSourceRootContextV1 &context) {
    constexpr size_t waits = mail_waits;
    auto pool = std::make_shared<ActorPool>();
    pool->owner = &context;
    OresNativeActorSchedulerOptions options{};
    options.actor_count = 1;
    options.per_actor_capacity = 2; // an actor has at most one turn queued
    options.workers = 1;
    options.on_message = pool_turn;
    options.on_wake = pool_wake;
    options.ctx = pool.get();
    options.lock_protocol = ORES_NATIVE_SCHEDULER_LOCK_PRIORITY_INHERIT;
    pool->scheduler = ores_native_actor_scheduler_open_with_options(&options);
    if (!pool->scheduler ||
        !ores_native_actor_scheduler_configure_queue_policy(pool->scheduler, context.config.queue_policy) ||
        !ores_native_actor_scheduler_configure_wake_credits(pool->scheduler, waits) ||
        !ores_native_actor_scheduler_configure_timers(pool->scheduler, waits) ||
        !ores_native_actor_scheduler_configure_io(pool->scheduler, waits))
        return nullptr;
    // Starts the carrier, so that an actor that exists can always run.
    pool->ref = ores_native_actor_scheduler_spawn_ready(pool->scheduler, 0);
    if (!pool->ref.scheduler_domain)
        return nullptr;
    std::unique_lock<std::shared_mutex> guard(context.pools_mutex);
    context.pools.emplace(pool->ref.scheduler_domain, pool.get());
    return pool;
}
// A place for one more isolated actor. Given back unless an actor takes `pool`.
struct PoolClaim {
    OresSourceRootContextV1 &context;
    std::shared_ptr<ActorPool> pool{};
    bool take(Failure &refusal) {
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            if (context.isolated_actors >= context.config.isolated_actors) {
                refusal = io_failure(EAGAIN, "E_SPAWN_QUOTA: isolated actor limit, see --isolated-actors");
                return false;
            }
            ++context.isolated_actors;
            ++context.isolated_carriers;
        }
        if ((pool = open_pool(context)))
            return true;
        give_back();
        refusal = io_failure(EAGAIN, "E_SPAWN_QUOTA: the system refused a thread for an isolated actor");
        return false;
    }
    ~PoolClaim() {
        if (std::exchange(pool, nullptr))
            give_back();
    }

  private:
    void give_back() {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        --context.isolated_actors;
        --context.isolated_carriers;
    }
};
// A schedule plan chooses every turn of a program on one carrier.
bool one_carrier_only() {
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    return atto_schedule_active();
#else
    return false;
#endif
}
// Ends the carriers of isolated actors that are gone. Only the launching thread
// calls this, which is not a carrier.
void reap_pools(OresSourceRootContextV1 &context) {
    std::vector<std::shared_ptr<ActorPool>> ended;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        if (!context.isolated_carriers)
            return;
        for (auto &[id, actor] : context.actors) {
            (void)id;
            if (actor.pool && actor.stopped && actor_finished(context, actor) &&
                (!actor.under_workers || actor.terminal_published))
                ended.push_back(std::move(actor.pool));
        }
    }
    if (ended.empty())
        return;
    const auto count = ended.size();
    ended.clear();
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    context.isolated_carriers -= count;
}
