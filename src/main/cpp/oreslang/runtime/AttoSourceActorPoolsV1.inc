// Private pools of isolated actors (atto-spec chapters 06 and 25, and runtime
// control loop v1 section 5). Included by NativeSourceRootV1.cpp.
//
// The root, its tasks and shared actors run on the carriers of the shared pool.
// Each isolated actor has a scheduler of its own with one carrier, because the
// turns of an actor never overlap. That carrier runs nothing else, and no other
// carrier runs a turn of the actor. A program whose turns are chosen by a
// schedule plan has a single carrier, so there every actor is in the shared pool.

struct ActorPool {
    OresSourceRootContextV1 *owner = nullptr;
    LocalActor *actor = nullptr; // set under mailbox_mutex, before the first message
    OresNativeActorScheduler *scheduler = nullptr;
    OresNativeActorRef ref{};
    bool named = false; // only its carrier uses this
    ~ActorPool();
};
OresNativeActorScheduler *actor_scheduler(const OresSourceRootContextV1 &context, const LocalActor &actor) {
    return actor.isolated ? actor.pool ? actor.pool->scheduler : nullptr : context.scheduler;
}
// Nothing of the actor runs any more, or ever will.
bool actor_finished(const OresSourceRootContextV1 &context, const LocalActor &actor) {
    auto *scheduler = actor_scheduler(context, actor);
    return !scheduler || !actor.ref.scheduler_domain || ores_native_actor_scheduler_poll_done(scheduler, actor.ref);
}
// Wakes whoever waits with this ticket, in the pool that it belongs to. An
// isolated actor that is gone has no one waiting. The lock keeps its scheduler
// alive during the call.
OresNativeWakePublishStatus publish_wake(OresSourceRootContextV1 &context, OresNativeWakeTicket ticket,
                                         OresNativeWakeOutcome outcome) {
    const auto domain = ticket.target.scheduler_domain;
    if (domain == context.shared_domain)
        return ores_native_actor_scheduler_publish_wake(context.scheduler, ticket, outcome);
    std::shared_lock<std::shared_mutex> guard(context.pools_mutex);
    const auto found = context.pools.find(domain);
    return found == context.pools.end()
               ? ORES_NATIVE_WAKE_TARGET_RETIRED
               : ores_native_actor_scheduler_publish_wake(found->second->scheduler, ticket, outcome);
}
// The scheduler whose turn is running, which is the turn of `self`.
OresNativeActorScheduler *own_scheduler(OresSourceRootContextV1 &context, OresNativeActorRef self) {
    const auto domain = self.scheduler_domain;
    if (domain == context.shared_domain)
        return context.scheduler;
    std::shared_lock<std::shared_mutex> guard(context.pools_mutex);
    return context.pools.at(domain)->scheduler;
}
