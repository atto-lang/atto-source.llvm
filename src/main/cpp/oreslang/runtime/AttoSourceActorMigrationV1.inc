// State migration of a general actor, included by NativeSourceMailActorsV1.inc.
// See AttoSourceActorUpgradeV1.h and spec chapter 27, section 3.
//
// A version with other state fields is taken up in three steps. The actor
// starts no new receive (drain); its new state is built in a second heap while
// the old one stays as it is (copy); then code and heap change together
// (switch). If anything goes wrong before the switch, the actor keeps its old
// code and its old heap. What is kept after the switch is in
// AttoSourceActorTrialV1.inc.
bool same_text(const char *left, uint64_t left_bytes, const char *right, uint64_t right_bytes) {
    return left_bytes == right_bytes && (!left_bytes || std::memcmp(left, right, left_bytes) == 0);
}
bool valid_contract(const AttoSourceMailContractV1 &contract) {
    if (contract.abi_version != ATTO_SOURCE_MAIL_CONTRACT_V1 || contract.struct_size != sizeof contract)
        return false;
    for (const auto &[text, bytes] : {std::pair{contract.messages, contract.message_bytes},
                                      std::pair{contract.init, contract.init_bytes}, std::pair{contract.state, contract.state_bytes}})
        // '?' stands for a type that the compiler cannot compare.
        if (!text || bytes > 1024 * 1024 || !valid_text({text, bytes}) || std::memchr(text, '?', bytes))
            return false;
    return contract.message_bytes != 0;
}
size_t mail_position(const MailImage &image, size_t type) {
    return static_cast<size_t>(std::find(image.types.begin(), image.types.end(), type) - image.types.begin());
}
// Appends the cells that hold `field` in a version with the fields `among`.
bool find_cells(const AttoSourceMailFieldV1 &field, const AttoSourceMailFieldV1 *among, uint64_t count, std::vector<size_t> &cells) {
    size_t first = 0;
    for (uint64_t i = 0; i < count; first += among[i++].cells)
        if (field.cells == among[i].cells && same_text(field.text, field.text_bytes, among[i].text, among[i].text_bytes)) {
            for (size_t cell = 0; cell < field.cells; ++cell)
                cells.push_back(first + cell);
            return true;
        }
    return false;
}
bool same_fields(const AttoSourceMailMigrationV1 &block, const AttoSourceMailSchemaV1 &schema, std::vector<size_t> &cells) {
    cells.clear();
    if (block.field_count != schema.field_count)
        return false;
    for (uint64_t i = 0; i < block.field_count; ++i)
        if (!find_cells(block.fields[i], schema.fields, schema.field_count, cells))
            return false;
    return true;
}
std::vector<size_t> own_cells(size_t count) {
    std::vector<size_t> cells(count);
    for (size_t i = 0; i < count; ++i)
        cells[i] = i;
    return cells;
}
#if defined(ORES_SOURCE_HAS_MAIL_ACTORS) && ORES_SOURCE_HAS_MAIL_ACTORS
// Interns the message types of an image whose contracts are valid. False if a
// type does not describe the image's own layout.
bool mail_read_types(OresSourceRootContextV1 &context, MailImage &image) {
    image.messages_by_type.assign(image.by_type.size(), nullptr);
    bool fits = true;
    for (size_t i = 0; i < image.types.size(); ++i) {
        const auto &contract = image.contracts[i];
        if (!valid_contract(contract))
            continue;
        const std::string text(contract.messages, contract.message_bytes);
        auto &known = context.mail_message_types[text];
        if (!known)
            known = std::make_shared<const MailType>(MailTypeReader::read(text));
        fits = fits && mail_type_fits(*known, *image.descriptors[i]);
        image.messages_by_type[image.types[i]] = known.get();
    }
    return fits;
}
#endif
// Whether an actor can start on, or move to, `to` in place of `from`: the same
// arguments for the start hook and the same discipline. Its messages may differ:
// the old code handles what the new one cannot read. The hook runs again after
// a restart with the arguments of the first start.
bool same_start(const MailImage &from, const MailImage &to, size_t type) {
    const auto a = mail_position(from, type), b = mail_position(to, type);
    if (a >= from.types.size() || b >= to.types.size() || !from.contracts || !to.contracts)
        return false;
    const auto &left = from.contracts[a], &right = to.contracts[b];
    return valid_contract(left) && valid_contract(right) &&
           (from.message_type(type) == to.message_type(type) ||
            (from.descriptors[a]->message_count == 1 && to.descriptors[b]->message_count == 1)) &&
           same_text(left.init, left.init_bytes, right.init, right.init_bytes) &&
           from.descriptors[a]->serial == to.descriptors[b]->serial;
}
bool same_state(const MailImage &from, const MailImage &to, size_t type) {
    if (&from == &to)
        return true;
    const auto &a = from.contracts[mail_position(from, type)], &b = to.contracts[mail_position(to, type)];
    return same_text(a.state, a.state_bytes, b.state, b.state_bytes);
}
// How an actor's state gets from one version to another. The new version's
// `upgrade from` is asked first, then the old version's `downgrade to`; without
// either, every old field must still exist and every new one have a literal.
std::optional<MailPlan> mail_plan(const MailImage &from, const MailImage &to, size_t type) {
    if (!same_start(from, to, type))
        return std::nullopt;
    MailPlan plan;
    plan.same = same_state(from, to, type);
    if (plan.same)
        return plan;
    if (!from.schemas || !to.schemas)
        return std::nullopt;
    const auto a = mail_position(from, type), b = mail_position(to, type);
    const auto &old_schema = from.schemas[a], &new_schema = to.schemas[b];
    for (uint64_t i = 0; i < new_schema.migration_count; ++i)
        if (const auto &block = new_schema.migrations[i]; !block.reverse && same_fields(block, old_schema, plan.read)) {
            plan.write = own_cells(to.descriptors[b]->state_count);
            plan.hook = &block.hook;
            plan.owner = &to;
            return plan;
        }
    for (uint64_t i = 0; i < old_schema.migration_count; ++i)
        if (const auto &block = old_schema.migrations[i]; block.reverse && same_fields(block, new_schema, plan.write)) {
            plan.read = own_cells(from.descriptors[a]->state_count);
            plan.hook = &block.hook;
            plan.owner = &from;
            return plan;
        }
    plan.read.clear();
    plan.write.clear();
    size_t carried = 0, first = 0;
    for (uint64_t i = 0; i < new_schema.field_count; first += new_schema.fields[i++].cells) {
        const auto &field = new_schema.fields[i];
        if (find_cells(field, old_schema.fields, old_schema.field_count, plan.read)) {
            for (size_t cell = 0; cell < field.cells; ++cell)
                plan.write.push_back(first + cell);
            ++carried;
        } else if (mail_is_array(to.descriptors[b]->state_kinds[first]) ? field.default_word == 1 : field.has_default)
            plan.defaults.emplace_back(first, &field);
        else
            return std::nullopt;
    }
    if (carried != old_schema.field_count)
        return std::nullopt;
    return plan;
}
// The code whose state the actor has, or will have if the move that is running
// succeeds. If that move fails, the next one is planned again from the old code.
const MailImage &mail_source_locked(const MailActor &mail) {
    return mail.move ? *mail.move->to.image.get() : *mail.code.image.get();
}
// Accepted messages that the route cannot read: those in the mailbox, and those
// of senders that have not committed. Later ones are refused by mail_admit.
size_t mail_unread_locked(const OresSourceRootContextV1 &context, const MailActor &mail) {
    const auto *from = mail_source_locked(mail).message_type(mail.type), *to = mail.route.message_type(mail.type);
    if (from == to && !mail.unread)
        return 0;
    size_t count = 0;
    for (const auto &message : mail.inbox)
        count += !mail_readable(message, to);
    if (mail.reserved)
        for (const auto &[id, sender] : context.actors)
            for (const auto &[target, message] : sender.outbox)
                count += target->mail.get() == &mail && !mail_readable(message, to);
    return count;
}
// Until the actor changes: does it start receives, on its old code?
bool mail_takes_mail(const MailActor &mail) {
    return mail.unread ? !mail.cancelling : !mail.moving;
}
// A suspended receive that can be told to end. One that has returned, or that
// runs its cleanup already, ends by itself.
bool mail_can_cancel(const MailFrame &frame) {
    return frame.role == MailRole::receive && !frame.closing && !frame.task->cancelled &&
           (!frame.task->unwinding.active || frame.task->unwinding.scope);
}
// A message that only the present code can read. The actor keeps it until it has
// left that code, because it may have to stay on it.
bool mail_is_old_locked(const MailActor &mail, const MailMessage &message) {
    return !mail_readable(message, mail.route.message_type(mail.type)) && mail_readable(message, mail.code.message_type(mail.type));
}
// Whether old messages hold the actor up. Once the time for the change is over it
// handles none of them, but all have to be here: the turn that sends one may
// still fail.
bool mail_waits_for_mail_locked(const MailActor &mail) {
    if (!mail.unread || !mail.cancelling || !mail.moving)
        return mail.unread != 0;
    return static_cast<size_t>(std::count_if(mail.inbox.begin(), mail.inbox.end(), [&](const auto &message) {
               return mail_is_old_locked(mail, message);
           })) != mail.unread;
}
// Tells the check whether the actor is to run other code and begins nothing more on
// its present one. Messages that only this one can read hold that up until the time
// for the change is over.
void mail_boundary_route_locked([[maybe_unused]] MailActor &mail) {
    if (!mail.move) // otherwise it is on its way already
        ATTO_BOUNDARY(mail, route(mail.name, mail.moving && (!mail.unread || mail.cancelling)));
}
// True when the time for a change is over and the lane has something to give up:
// receives, and messages that neither the route nor the present code can read.
bool mail_gives_way_locked(const MailActor &mail) {
    if (!mail.cancelling || !mail.life.runs() || mail.exclusive || mail.holder)
        return false;
    return (mail.moving && std::any_of(mail.frames.begin(), mail.frames.end(), [](const auto &item) { return mail_can_cancel(item.second); })) ||
           (mail.unread && std::any_of(mail.inbox.begin(), mail.inbox.end(), [&](const auto &message) {
                return !mail_readable(message, mail.route.message_type(mail.type)) && !mail_is_old_locked(mail, message);
            }));
}
// Messages that neither `to` nor `other` can read are lost. The rest keep their order.
size_t mail_drop_unread_locked(OresSourceRootContextV1 &context, MailActor &mail, const MailType *to, const MailType *other) {
    if (!mail.unread)
        return 0;
    const auto *const route = mail.route.message_type(mail.type);
    std::deque<MailMessage> rest;
    size_t dropped = 0;
    for (auto &message : mail.inbox) {
        if (mail_readable(message, to) || (other != to && mail_readable(message, other))) {
            rest.push_back(std::move(message));
            continue;
        }
        mail.waiting_bytes -= message.bytes;
        mail.unread -= to == route || !mail_readable(message, route);
        wipe(message.payload);
        ++dropped;
    }
    mail.inbox = std::move(rest);
    mail.outstanding -= dropped;
    mail_settle_locked(context, dropped);
    return dropped;
}
size_t mail_drop_unread_locked(OresSourceRootContextV1 &context, MailActor &mail) {
    const auto *const route = mail.route.message_type(mail.type);
    return mail_drop_unread_locked(context, mail, route, route);
}
// The time for the change was over, and the actor has just left its old code.
void mail_lose_old_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    const auto *const now = mail.code.message_type(mail.type);
    mail.unread = std::max<size_t>(mail.unread, 1); // look at every message
    const auto lost = mail_drop_unread_locked(context, mail, now, now);
    if (!lost)
        return;
    context.mail_losses[mail.type].messages += lost;
    mail_report(context, actor, "changes its code late: receives cancelled=0 messages lost=" + std::to_string(lost));
}
void mail_plan_route_locked(OresSourceRootContextV1 &context, MailActor &mail) {
    const bool waiting = mail.moving || mail.unread;
    mail.unread = mail_unread_locked(context, mail);
    mail.moving = mail.adopted != mail.generation && (mail.restoring || &mail_source_locked(mail) != mail.route.image.get());
    if (!waiting || (!mail.moving && !mail.unread))
        mail.cancelling = false;
    mail_boundary_route_locked(mail);
    if (!mail.moving && !mail.unread)
        return;
    if (!waiting)
        mail.drain_deadline = now_ns() + context.config.actor_drain_ns;
    context.mail_drain_check = std::min(context.mail_drain_check, mail.drain_deadline);
}
// The actor stays on the code and the state it has.
void mail_refuse_move_locked(OresSourceRootContextV1 &context, LocalActor &actor, uint64_t generation) {
    auto &mail = *actor.mail;
    mail.failed = generation;
    if (mail.generation == generation) {
        if (!mail.hidden)
            ++mail_evidence_locked(*mail.route.image.get(), mail.type).failed;
        mail.route = mail.code;
        mail.adopted = generation;
        mail.previous = 0;
        mail.restoring = false;
        mail.may_lose = 0;
    }
    mail_plan_route_locked(context, mail);
}
#include "AttoSourceActorTrialV1.inc"
// The change in `move` leads back to the code that the trial came from.
bool mail_goes_back(const MailActor &mail) {
    return mail.trial && mail.move->to.image.get() == mail.trial->from.image.get();
}
// How many changes of the state the change in `move` may lose.
uint64_t mail_may_lose(OresSourceRootContextV1 &context, const MailActor &mail) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    return mail.generation == mail.move->generation ? mail.may_lose : 0;
}
// The actor runs the code that `move` leads to from here on. If it left code that
// had failed for good, that code's failures do not count any more. Messages that
// its present code cannot read are lost.
void mail_arrive(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    const bool forward = mail.move->forward, late = mail.move->late;
    size_t lost = 0;
    if (forward)
        mail.failures.clear();
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        const auto taken = std::move(mail.move);
        mail.code = taken->to;
        mail.adopted = taken->generation;
        mail.cancelling = false;
        ATTO_BOUNDARY(mail, switched(mail.name, true));
        if (forward) {
            mail.unread = std::max<size_t>(mail.unread, 1); // look at every message
            const auto *const now = mail.code.message_type(mail.type);
            lost = mail_drop_unread_locked(context, mail, now, now);
        } else if (late)
            mail_lose_old_locked(context, actor);
        mail_plan_route_locked(context, mail);
        // Messages that were on their way from a turn that has not committed yet.
        if (forward && mail.adopted == mail.generation)
            mail.cancelling = mail.unread != 0;
    }
    mail_report_unread(context, actor, lost, "newer");
}
void mail_moved(OresSourceRootContextV1 &context, LocalActor &actor, bool done) {
    auto &mail = *actor.mail;
    if (mail.lane)
        return mail_lane_moved(context, actor, done);
    if (done) {
        mail_settle_state(mail);
        if (!mail.trial && mail_wants_trial(context) && !mail.hidden)
            mail_keep_heap(context, actor, std::move(mail.move->old), std::move(mail.move->old_arrays));
    } else {
        if (mail_goes_back(mail) && mail.changes <= mail_may_lose(context, mail))
            return mail_restore(context, actor, mail.move->generation);
        mail.arrays.reset(); // before the heap they are in
        mail.memory = std::move(mail.move->old);
        mail.arrays = std::move(mail.move->old_arrays);
        mail_report(context, actor, "could not migrate its state and keeps its old code");
    }
    mail_try(mail);
    if (done)
        return mail_arrive(context, actor);
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    const auto move = std::move(mail.move);
    mail.cancelling = false;
    ATTO_BOUNDARY(mail, switched(mail.name, false));
    mail_refuse_move_locked(context, actor, move->generation);
}
void mail_begin(OresSourceRootContextV1 &context, LocalActor &actor, MailRole role, MailMessage message);
// Runs on the lane while no frame of this actor exists.
void mail_move(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    require(mail.move && mail.frames.empty());
    auto &move = *mail.move;
    bool asked = false; // for the kept state, whatever the present one is
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        asked = mail.restoring && mail.generation == move.generation;
    }
    if (mail_goes_back(mail) && (asked || !mail.changes)) {
        if (mail.changes <= mail_may_lose(context, mail))
            return mail_restore(context, actor, move.generation);
        mail_report(context, actor, "has changed its state more often than it may lose and keeps its code");
    }
    if (asked) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        const auto refused = std::move(mail.move);
        mail.cancelling = false;
        ATTO_BOUNDARY(mail, switched(mail.name, false));
        return mail_refuse_move_locked(context, actor, refused->generation);
    }
    const auto plan = mail_plan(*mail.code.image.get(), *move.to.image.get(), mail.type);
    if (plan && plan->same) { // only the code changes
        if (!mail.trial)
            mail_keep_copy(context, actor);
        mail_try(mail);
        return mail_arrive(context, actor);
    }
    move.old = std::move(mail.memory);
    move.old_arrays = std::move(mail.arrays);
    if (plan)
        mail_make_state(mail, *move.to.descriptor);
    if (!mail.memory)
        return mail_moved(context, actor, false);
    move.plan = *plan;
    if (move.plan.hook)
        return mail_begin(context, actor, MailRole::migrate, {});
    const auto *kinds = move.to.descriptor->state_kinds;
    bool done = true;
    for (size_t i = 0; i < move.plan.read.size() && done; ++i) {
        const auto from = move.plan.read[i], to = move.plan.write[i];
        if (kinds[to] == ORES_SOURCE_MAIL_STATE_TEXT)
            done = mail.memory->set_text(to, move.old->text(from));
        else if (mail_is_array(kinds[to]))
            done = mail_carry_array(mail, from, to);
        else
            mail.memory->set_number(to, move.old->number(from));
    }
    for (const auto &[to, field] : move.plan.defaults) {
        if (mail_is_array(kinds[to])) // a new one starts without elements
            continue;
        if (kinds[to] != ORES_SOURCE_MAIL_STATE_TEXT)
            mail.memory->set_number(to, field->default_word);
        else if (done)
            done = mail.memory->set_text(to, {field->default_bytes ? field->default_text : "", field->default_bytes});
    }
    mail_moved(context, actor, done);
}
