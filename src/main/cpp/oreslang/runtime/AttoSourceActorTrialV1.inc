// The trial of an upgrade, included by AttoSourceActorMigrationV1.inc.
// See atto-spec chapter 27, section 3.5.
//
// When an actor leaves code that had proven itself, the state of that moment is
// kept outside its heap until the code it runs has proven itself in turn. Until
// then it can go back:
//   - nothing has been committed since: to the kept state, exactly;
//   - something has: with its present state, as in any other upgrade, and to the
//     kept state only if that fails and the loss is allowed;
//   - its code fails for good: by itself, in the same two steps, and once more to
//     the kept state if the state that was carried back fails the old code too.
//     A version that an operator has published meanwhile comes before that.
// What is lost is always reported, and so is an actor that goes back because its
// code failed.
void mail_move(OresSourceRootContextV1 &context, LocalActor &actor);
bool mail_wants_trial(const OresSourceRootContextV1 &context) {
    return context.config.actor_trial_ns || context.config.actor_trial_receives;
}
// The actor is about to run other code with the state `state`.
void mail_keep(OresSourceRootContextV1 &context, LocalActor &actor, std::unique_ptr<MailTrial> trial, bool kept) {
    auto &mail = *actor.mail;
    if (!kept) {
        mail_report(context, actor, "has no room to keep its state from before the upgrade");
        return;
    }
    trial->from = mail.code;
    mail.trial = std::move(trial);
    mail.changes = 0;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    mail.kept = mail.trial->from.image.get()->id;
}
// Before a switch that leaves the state where it is.
void mail_keep_copy(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    if (mail.hidden)
        return;
    auto trial = std::make_unique<MailTrial>();
    size_t bytes = 0;
    trial->state.arrays = mail.arrays != nullptr;
    const bool kept = mail.memory->copy(mail_is_text(mail), trial->state.cells) &&
                      (!mail.arrays || (mail.arrays->copy(trial->state.elements, bytes) && trial->state.cells.charge.add(bytes)));
    mail_keep(context, actor, std::move(trial), kept);
}
// After a migration, which has built the new state beside the old one.
void mail_keep_heap(OresSourceRootContextV1 &context, LocalActor &actor, std::unique_ptr<atto::runtime::ActorMemory> old) {
    auto trial = std::make_unique<MailTrial>();
    std::unique_ptr<MailArrays> none; // a state with an array does not migrate
    const auto *kinds = actor.mail->code.descriptor->state_kinds;
    const bool kept = mail_take(old, none, [kinds](size_t field) { return kinds[field] == ORES_SOURCE_MAIL_STATE_TEXT; }, trial->state);
    mail_keep(context, actor, std::move(trial), kept);
}
// The actor has other code now, which has yet to prove itself.
void mail_try(MailActor &mail) {
    if (!mail.trial)
        return;
    mail.trial->good = 0;
    mail.trial->began = now_ns();
}
// A receive has completed. Returns the trial if that was the last one needed.
std::unique_ptr<MailTrial> mail_proven_locked(const OresSourceRootContextV1 &context, MailActor &mail) {
    if (!mail.trial || ++mail.trial->good < context.config.actor_trial_receives || mail.adopted != mail.generation ||
        now_ns() - mail.trial->began < context.config.actor_trial_ns)
        return nullptr;
    mail.kept = 0;
    return std::move(mail.trial);
}
// Code and state together as they were. `generation` is the change of route that
// asked for it.
void mail_restore(OresSourceRootContextV1 &context, LocalActor &actor, uint64_t generation) {
    auto &mail = *actor.mail;
    const auto trial = std::move(mail.trial);
    const auto lost = mail.changes.exchange(0);
    mail.arrays.reset();
    mail.memory.reset();
    const bool room = mail_open(mail, trial->state);
    bool failed = false; // not an operator's wish
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        const auto move = std::move(mail.move);
        mail.code = trial->from;
        mail.adopted = generation;
        mail.cancelling = false;
        if (move && move->late)
            mail_lose_old_locked(context, actor);
        mail.kept = 0;
        ATTO_BOUNDARY(mail, switched(mail.name, true));
        if (mail.generation == generation) {
            failed = mail.may_lose == UINT64_MAX;
            mail.restoring = false;
            mail.may_lose = 0;
        }
        mail_plan_route_locked(context, mail);
    }
    if (lost || failed)
        mail_report(context, actor, "went back to its code and state from before the upgrade" +
                                    (lost ? ", and " + std::to_string(lost) + (lost == 1 ? " later change" : " later changes") + " of its state " +
                                                (lost == 1 ? "is" : "are") + " lost" : std::string()));
    if (room)
        return;
    mail_report(context, actor, "ended, because there is no room for that state");
    mail_end(context, actor, true);
}
void mail_report_unread(const OresSourceRootContextV1 &context, const LocalActor &actor, size_t lost, const char *code) {
    if (lost)
        mail_report(context, actor, "lost " + std::to_string(lost) + (lost == 1 ? " message" : " messages") + " that its " + code + " code cannot read");
}
// The same case, when the route already leads to a third version: the actor takes
// that up with its last committed state, and the trial goes on. If the state
// cannot migrate, the failed code keeps its messages and its count of failures: it
// starts once more, and the actor goes back when it fails again. False if there is
// no such version or no room.
bool mail_fall_forward(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    const auto chosen = [&] {
        const auto *to = mail.route.image.get();
        return mail.adopted != mail.generation && to != mail.code.image.get() && to != mail.trial->from.image.get();
    };
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        if (!mail.memory || !chosen())
            return false;
    }
    if (!mail_renew(mail))
        return false;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        if (!chosen()) // the operator has changed the route again
            return false;
        mail.accepted = false; // that was for the code that failed
        mail.move = std::make_unique<MailMove>();
        mail.move->to = mail.route;
        mail.move->generation = mail.generation;
        mail.move->forward = true;
    }
    mail_report(context, actor, "goes on with the version that was published meanwhile, because its code failed");
    mail_move(context, actor);
    return true;
}
// The code that this actor runs has failed for good. Its frames are gone, and its
// start hook has yet to run. Messages that only the failed code can read are lost.
void mail_fall_back(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    if (mail_fall_forward(context, actor))
        return;
    const bool carry = mail.memory && mail.changes && mail.code.image.get() != mail.trial->from.image.get() && mail_renew(mail);
    mail.failures.clear();
    size_t lost = 0;
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        mail.route = mail.trial->from;
        mail.failed = generation = ++mail.generation;
        mail.previous = mail.faults = 0;
        mail.may_lose = UINT64_MAX;
        mail.accepted = false; // that was for the code that failed
        mail.restoring = !carry;
        mail_plan_route_locked(context, mail);
        lost = mail_drop_unread_locked(context, mail);
        if (carry) {
            mail.move = std::make_unique<MailMove>();
            mail.move->to = mail.route;
            mail.move->generation = generation;
        }
    }
    mail_report_unread(context, actor, lost, "earlier");
    if (carry) {
        mail_report(context, actor, "goes back to its code from before the upgrade");
        mail_move(context, actor);
    } else
        mail_restore(context, actor, generation);
    if (mail.life.ended())
        return;
    // Messages that were on their way from a turn that has not committed yet.
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    mail.cancelling = mail.unread != 0;
}
