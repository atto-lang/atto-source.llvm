// The operator's side of actor hot upgrade, included by NativeSourceRootV1.cpp
// in a program linked with ATTO_ACTOR_UPGRADE=1. See AttoSourceActorUpgradeV1.h.
//
// All of it runs on the host thread, which otherwise only waits for the
// program to finish: an upgrade adds no thread and never blocks a carrier.
// Fields that describe exactly `cells` cells.
bool valid_fields(const AttoSourceMailFieldV1 *fields, uint64_t count, uint64_t cells) {
    if (count > cells || (count && !fields))
        return false;
    uint64_t total = 0;
    for (uint64_t i = 0; i < count; ++i) {
        const auto &field = fields[i];
        if (!field.text || !field.text_bytes || field.text_bytes > 1024 * 1024 || !valid_text({field.text, field.text_bytes}) ||
            !field.cells || field.cells > cells - total || field.has_default > 1 || (field.has_default && field.cells != 1) ||
            field.default_bytes > 1024 * 1024 || (field.default_bytes && !field.default_text) ||
            !valid_text({field.default_bytes ? field.default_text : "", field.default_bytes}))
            return false;
        total += field.cells;
    }
    return total == cells;
}
bool valid_schema(const OresSourceMailActorDescriptorV1 &descriptor, const AttoSourceMailSchemaV1 &schema) {
    if (schema.abi_version != ATTO_SOURCE_MAIL_SCHEMA_V1 || schema.struct_size != sizeof schema ||
        !valid_fields(schema.fields, schema.field_count, descriptor.state_count) || schema.migration_count > 64 ||
        (schema.migration_count && !schema.migrations))
        return false;
    for (uint64_t i = 0; i < schema.migration_count; ++i) {
        const auto &block = schema.migrations[i];
        uint64_t cells = 0;
        for (uint64_t j = 0; block.fields && j < block.field_count && j < 64; ++j)
            cells += block.fields[j].cells;
        if (block.reverse > 1 || cells > 64 || !valid_fields(block.fields, block.field_count, cells) || !block.hook.prepare ||
            !block.hook.init || !block.hook.resume || !block.hook.retire)
            return false;
    }
    return true;
}
std::shared_ptr<MailImage> mail_image(OresSourceRootContextV1 &context, uint64_t id) {
    for (const auto &image : context.mail_images)
        if (image->id == id)
            return image;
    return nullptr;
}
int upgrade_load(OresSourceRootContextV1 &context, const std::string &path, const std::string &sha256, uint64_t &id) {
    constexpr size_t most_images = 64, most_types = 65536;
    uint8_t digest[32];
    if (sha256.size() != 64)
        return ATTO_UPGRADE_INVALID_ARGUMENT;
    for (size_t i = 0; i < 32; ++i) {
        const auto [end, code] = std::from_chars(&sha256[2 * i], &sha256[2 * i] + 2, digest[i], 16);
        if (code != std::errc{} || end != &sha256[2 * i] + 2)
            return ATTO_UPGRADE_INVALID_ARGUMENT;
    }
    if (context.mail_images.size() >= most_images || context.mail_types.size() >= most_types)
        return ATTO_UPGRADE_RESOURCE_LIMIT;
    auto image = std::make_shared<MailImage>();
    image->library = atto_image_open_verified_v1(path.c_str(), digest);
    if (!image->library)
        return ATTO_UPGRADE_INVALID_ARTIFACT;
    const auto refuse = [&](int status) {
        (void)dlclose(image->library);
        return status;
    };
    const auto *count = static_cast<const uint64_t *>(dlsym(image->library, "oreslang_source_mail_actor_count_v1"));
    const auto *table = static_cast<const OresSourceMailActorDescriptorV1 *>(
        dlsym(image->library, "oreslang_source_mail_actor_table_v1"));
    image->contracts = static_cast<const AttoSourceMailContractV1 *>(
        dlsym(image->library, "atto_source_mail_contract_table_v1"));
    image->schemas = static_cast<const AttoSourceMailSchemaV1 *>(dlsym(image->library, "atto_source_mail_schema_table_v1"));
    image->arguments = static_cast<const AttoSourceMailArgumentsV1 *>(dlsym(image->library, "atto_source_mail_arguments_v1"));
    image->code = static_cast<const AttoSourceMailCodeV1 *>(dlsym(image->library, "atto_source_mail_code_v1"));
    image->outside = static_cast<const AttoSourceMailOutsideV1 *>(dlsym(image->library, "atto_source_mail_outside_v1"));
    const auto actors_v1 = reinterpret_cast<decltype(&oreslang_source_actor_count_v1)>(dlsym(image->library, "oreslang_source_actor_count_v1"));
    const auto actor_v1 = reinterpret_cast<decltype(&oreslang_source_actor_descriptor_v1)>(dlsym(image->library, "oreslang_source_actor_descriptor_v1"));
    const auto actors_v2 = reinterpret_cast<decltype(&oreslang_source_actor_count_v2)>(dlsym(image->library, "oreslang_source_actor_count_v2"));
    const auto actor_v2 = reinterpret_cast<decltype(&oreslang_source_actor_descriptor_v2)>(dlsym(image->library, "oreslang_source_actor_descriptor_v2"));
    if ((actors_v1 && (!actor_v1 || !read_descriptors(actors_v1(), actor_v1, image->request_actors))) ||
        (actors_v2 && (!actor_v2 || !read_descriptors(actors_v2(), actor_v2, image->request_actors_v2))))
        return refuse(ATTO_UPGRADE_INVALID_ARTIFACT);
    if (!count || !image->contracts || !mail_admit_table(context, *image, table, *count))
        return refuse(ATTO_UPGRADE_INVALID_ARTIFACT);
    for (size_t i = 0; i < image->types.size(); ++i)
        if (!valid_contract(image->contracts[i]) || (image->schemas && !valid_schema(*image->descriptors[i], image->schemas[i])))
            return refuse(ATTO_UPGRADE_INVALID_ARTIFACT);
    if (!mail_read_types(context, *image))
        return refuse(ATTO_UPGRADE_INVALID_ARTIFACT);
    for (const auto &loaded : context.mail_images) {
        // Equal names in two modules cannot be told apart from outside.
        for (const auto *each : {loaded.get(), image.get()})
            for (const auto &[name, type] : context.mail_types)
                if (each->find(type) && name.find('\n') != std::string::npos)
                    return refuse(ATTO_UPGRADE_INCOMPATIBLE);
    }
    image->sha256 = sha256;
    image->id = id = ++context.mail_image_ids;
    context.mail_images.push_back(std::move(image));
    return ATTO_UPGRADE_OK;
}
// deploy_route in atto-common-source: a key belongs to the candidate if its
// bucket is below the share. Raising the share only ever adds keys.
uint32_t rollout_bucket(uint64_t salt, uint64_t key) {
    uint64_t z = (key ^ salt) + UINT64_C(0x9e3779b97f4a7c15);
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return static_cast<uint32_t>((z ^ (z >> 31)) % 10000);
}
// What kind of value the constructor of an actor type takes at a position that
// is counted from 1, or 0.
uint32_t argument_kind(const OresSourceMailActorDescriptorV1 &descriptor, uint64_t argument) {
    if (!argument || argument > descriptor.init_count)
        return 0;
    const auto &shape = descriptor.init_shapes[argument - 1];
    return shape.nodes[shape.root].kind;
}
// "customer:String,number:int" for an operator who chooses such an argument, or
// "none". Empty if the compiler of this image did not write it down.
std::string argument_list(const MailImage &image, size_t type) {
    const auto position = mail_position(image, type);
    if (!image.arguments || position >= image.types.size())
        return {};
    const auto &list = image.arguments[position];
    return list.bytes ? std::string(list.text, list.bytes) : "none";
}
bool code_known(const MailImage &image) {
    return image.code && image.code->abi_version == ATTO_SOURCE_MAIL_CODE_V1 && image.code->actor_count == image.types.size();
}
// What the code of an actor type is, or null if the compiler did not write it down.
const uint8_t *code_digest(const MailImage &image, size_t type) {
    const auto position = mail_position(image, type);
    if (!code_known(image) || position >= image.types.size())
        return nullptr;
    return reinterpret_cast<const uint8_t *>(image.code) + ATTO_SOURCE_MAIL_CODE_FIRST + 32 * position;
}
bool key_argument_valid(const MailImage &image, size_t type, uint64_t argument) {
    const auto *descriptor = image.find(type);
    const auto kind = descriptor ? argument_kind(*descriptor, argument) : 0;
    if (!argument)
        return true;
    if (kind != ORES_SOURCE_VALUE_INT && kind != ORES_SOURCE_VALUE_STRING)
        return false;
    // Other types may have the shape of an int.
    std::string_view rest = image.arguments ? std::string_view(image.arguments[mail_position(image, type)].text,
                                                               image.arguments[mail_position(image, type)].bytes)
                                            : std::string_view();
    for (uint64_t i = 1; i < argument && !rest.empty(); ++i)
        rest.remove_prefix(std::min(rest.find(','), rest.size() - 1) + 1);
    rest = rest.substr(0, rest.find(','));
    return !image.arguments || rest.substr(std::min(rest.find(':'), rest.size())) != ":other";
}
// What an actor is chosen by: its address, or with `argument` the value that its
// constructor got there. Neither changes while the actor lives, and versions
// that can replace each other take the same arguments. Nothing: a reserved slot
// that has not been spawned and has no arguments yet.
std::optional<uint64_t> rollout_key_locked(const LocalActor &actor, uint64_t argument) {
    auto &mail = *actor.mail;
    if (!argument)
        return static_cast<uint64_t>(actor.id);
    if (argument > actor.init_values.size())
        return std::nullopt;
    if (mail.key_argument != argument) {
        const auto &value = actor.init_values[argument - 1];
        mail.key = argument_kind(*mail.route.descriptor, argument) == ORES_SOURCE_VALUE_STRING
                       ? atto_deploy_text_key_v1(value.text.data(), value.text.size())
                       : static_cast<uint64_t>(value.scalar);
        mail.key_argument = argument;
    }
    return mail.key;
}
// Whether the actor is among the `share` of 10000 that run the candidate.
bool rollout_chosen_locked(const LocalActor &actor, uint64_t salt, uint64_t argument, uint32_t share) {
    const auto key = rollout_key_locked(actor, argument);
    return key ? rollout_bucket(salt, *key) < share : share == 10000;
}
const MailImage &rollout_image_locked(const MailRollout &rollout, const LocalActor &actor) {
    return rollout_chosen_locked(actor, rollout.salt, rollout.argument, rollout.share) ? *rollout.candidate : *rollout.stable;
}
void upgrade_route_locked(OresSourceRootContextV1 &context, LocalActor &actor, const MailImage &image, bool rollback, bool cancel) {
    auto &mail = *actor.mail;
    mail.drain_cancel = cancel;
    mail.restoring = false;
    mail.may_lose = 0;
    if (!cancel) // what was given up already stays so, but nothing more
        mail.cancelling = false;
    // A second rollback would return to the code that was just rejected.
    mail.previous = rollback ? 0 : mail.route.image.get()->id;
    mail.route = {MailLease(image), image.find(mail.type)};
    ++mail.generation;
    mail.faults = 0;
    mail_plan_route_locked(context, mail);
    mail_kick_locked(context, actor);
}
// A new actor starts on the code its type is being rolled out with, unless
// its creator was compiled with another idea of what that actor is.
void mail_start_code_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    const auto found = context.mail_rollouts.find(mail.type);
    if (found == context.mail_rollouts.end())
        return;
    const auto &image = rollout_image_locked(*found->second, actor);
    if (&image != mail.route.image.get() && same_start(*mail.route.image.get(), image, mail.type))
        mail.code = mail.route = {MailLease(image), image.find(mail.type)};
}
// A reserved actor has just got its arguments, and with them its key. Its heap
// was made for the code it has, so from here it moves like any other actor.
void mail_key_code_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    const auto &mail = *actor.mail;
    const auto found = context.mail_rollouts.find(mail.type);
    if (found == context.mail_rollouts.end() || !found->second->argument)
        return;
    const auto &image = rollout_image_locked(*found->second, actor);
    if (&image != mail.route.image.get() && mail_plan(mail_source_locked(mail), image, mail.type))
        upgrade_route_locked(context, actor, image, false, found->second->cancel);
}
// Whether the actor can go back to this image and its kept state without a loss.
bool mail_exact_locked(const MailActor &mail, const MailImage &image) {
    return !mail.move && !mail.accepted && mail.kept == image.id && !mail.changes;
}
// Back to the kept state, at the cost of up to `changes` changes since.
int upgrade_restore(OresSourceRootContextV1 &context, int64_t id, uint64_t changes, uint64_t &generation) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    const auto found = context.actors.find(id);
    if (found == context.actors.end() || !found->second.mail)
        return ATTO_UPGRADE_BAD_MEMBER;
    auto &mail = *found->second.mail;
    if (mail.life.ended() || mail.stopping || mail.life.given_up())
        return ATTO_UPGRADE_BAD_MEMBER;
    if (mail.generation != generation || generation == UINT64_MAX)
        return ATTO_UPGRADE_STALE_GENERATION;
    const auto image = mail_image(context, mail.kept);
    if (!image || mail.accepted || mail.changes > changes)
        return ATTO_UPGRADE_ROLLBACK_UNAVAILABLE;
    upgrade_route_locked(context, found->second, *image, true, context.config.actor_drain_cancel);
    mail.restoring = true;
    mail.may_lose = changes;
    mail_plan_route_locked(context, mail);
    generation = mail.generation;
    return ATTO_UPGRADE_OK;
}
// The operator trusts the code that the actor runs, and its state.
void mail_accept_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    if (!mail.kept || mail.adopted != mail.generation || mail.route.image.get()->id == mail.kept)
        return;
    mail.accepted = true;
    mail_kick_locked(context, actor);
}
int upgrade_accept(OresSourceRootContextV1 &context, int64_t id, uint64_t generation) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    const auto found = context.actors.find(id);
    if (found == context.actors.end() || !found->second.mail || found->second.mail->life.ended() || found->second.mail->life.given_up())
        return ATTO_UPGRADE_BAD_MEMBER;
    if (found->second.mail->generation != generation)
        return ATTO_UPGRADE_STALE_GENERATION;
    mail_accept_locked(context, found->second);
    return ATTO_UPGRADE_OK;
}
int upgrade_publish(OresSourceRootContextV1 &context, int64_t id, uint64_t image_id, uint64_t &generation, bool rollback) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    const auto found = context.actors.find(id);
    if (found == context.actors.end() || !found->second.mail)
        return ATTO_UPGRADE_BAD_MEMBER;
    auto &mail = *found->second.mail;
    if (mail.life.ended() || mail.stopping || mail.life.given_up())
        return ATTO_UPGRADE_BAD_MEMBER;
    if (mail.generation != generation || generation == UINT64_MAX)
        return ATTO_UPGRADE_STALE_GENERATION;
    const auto image = mail_image(context, rollback ? mail.previous : image_id);
    if (!image)
        return rollback ? ATTO_UPGRADE_ROLLBACK_UNAVAILABLE : ATTO_UPGRADE_INVALID_ARGUMENT;
    const auto &current = *mail.route.image.get();
    if (image.get() == &current)
        return ATTO_UPGRADE_INVALID_ARGUMENT;
    if (!mail_plan(mail_source_locked(mail), *image, mail.type) && !mail_exact_locked(mail, *image))
        return rollback ? ATTO_UPGRADE_ROLLBACK_UNAVAILABLE : ATTO_UPGRADE_INCOMPATIBLE;
    upgrade_route_locked(context, found->second, *image, rollback, context.config.actor_drain_cancel);
    generation = mail.generation;
    return ATTO_UPGRADE_OK;
}
struct RolloutMoves {
    size_t to_candidate = 0, to_stable = 0, restored = 0, carried = 0;
    std::string why; // it was refused
};
// Moves every actor of the type to where the new shares put it, or none. A `drain`
// that is not the default replaces --actor-drain-policy for these moves. `failing`:
// the candidate failed, so an actor may lose changes that cannot be carried back.
// With one image for both, the actors that run it have proven it. `lose`: all go back to
// the stable code, and those that keep their state from before the upgrade get exactly that,
// at the cost of up to `lose` changes each. If one has made more, none goes back. An actor
// without such a state, because it started on the candidate or has proven it, goes back with
// its present one.
int upgrade_rollout(OresSourceRootContextV1 &context, uint64_t stable, uint64_t candidate, uint64_t share, uint64_t salt,
                    uint64_t &generation, const std::string &name, uint64_t argument = 0,
                    AttoDeployDrainPolicyV1 drain = ATTO_DEPLOY_DRAIN_DEFAULT, RolloutMoves *moves = nullptr, bool failing = false,
                    const uint64_t *lose = nullptr) {
    auto next = std::make_shared<MailRollout>();
    next->stable = mail_image(context, stable);
    next->candidate = mail_image(context, candidate);
    const auto type = context.mail_types.find(name);
    if (!next->stable || !next->candidate || share > 10000 || type == context.mail_types.end() ||
        !next->stable->find(type->second) || !next->candidate->find(type->second))
        return ATTO_UPGRADE_INVALID_ARGUMENT;
    const auto number = type->second;
    if (!key_argument_valid(*next->stable, number, argument))
        return ATTO_UPGRADE_INVALID_ARGUMENT;
    if (!mail_plan(*next->stable, *next->candidate, number))
        return ATTO_UPGRADE_INCOMPATIBLE;
    // Part of a type may only run code that it can be taken back from.
    if (share && share < 10000 && !mail_plan(*next->candidate, *next->stable, number))
        return ATTO_UPGRADE_ROLLBACK_UNAVAILABLE;
    next->keep_stable = MailLease(*next->stable);
    next->keep_candidate = MailLease(*next->candidate);
    next->share = static_cast<uint32_t>(share);
    next->salt = salt;
    next->argument = argument;
    next->cancel = drain == ATTO_DEPLOY_DRAIN_DEFAULT ? context.config.actor_drain_cancel : drain == ATTO_DEPLOY_DRAIN_CANCEL;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    const auto current = context.mail_rollouts.find(number);
    if (generation != (current == context.mail_rollouts.end() ? 0 : current->second->generation) || generation == UINT64_MAX)
        return ATTO_UPGRADE_STALE_GENERATION;
    std::vector<LocalActor *> moving, staying, restoring;
    const auto refuse = [&](int status, std::string why) {
        if (moves)
            moves->why = std::move(why);
        return status;
    };
    std::map<std::pair<const MailImage *, const MailImage *>, bool> possible;
    for (auto &[id, actor] : context.actors) {
        if (!actor.mail || actor.mail->type != number || actor.mail->life.ended() || actor.mail->stopping || actor.mail->life.given_up())
            continue;
        const auto *from = actor.mail->route.image.get();
        const auto &to = rollout_image_locked(*next, actor);
        if (lose && actor.mail->kept == to.id && !actor.mail->accepted && (from != &to || actor.mail->changes)) {
            if (const auto changes = actor.mail->changes.load(); changes > *lose)
                return refuse(ATTO_UPGRADE_ROLLBACK_UNAVAILABLE, "actor " + std::to_string(id) + " has changed its state " + std::to_string(changes) +
                                                                     (changes == 1 ? " time" : " times") + " since the upgrade");
            restoring.push_back(&actor);
            continue;
        }
        if (lose && from != &to && actor.mail->move && actor.mail->move->to.image.get() != &to)
            return refuse(ATTO_UPGRADE_BUSY, "actor " + std::to_string(id) + " is changing its code right now");
        if (from == &to) {
            staying.push_back(&actor);
            continue;
        }
        const auto *source = &mail_source_locked(*actor.mail);
        const auto [known, unseen] = possible.try_emplace({source, &to}, false);
        if (unseen)
            known->second = mail_plan(*source, to, number).has_value();
        if (!known->second && !mail_exact_locked(*actor.mail, to) && !(failing && actor.mail->kept == to.id))
            return &to == next->stable.get() ? refuse(ATTO_UPGRADE_ROLLBACK_UNAVAILABLE, "the present state of actor " + std::to_string(id) + " cannot be carried back" +
                                                                                             (lose ? ", and it has none from before the upgrade" : ""))
                                              : ATTO_UPGRADE_INCOMPATIBLE;
        moving.push_back(&actor);
    }
    for (auto *actor : restoring) {
        const auto &to = rollout_image_locked(*next, *actor);
        if (moves) {
            ++moves->restored;
            moves->to_stable += actor->mail->route.image.get() != &to;
        }
        upgrade_route_locked(context, *actor, to, false, next->cancel);
        actor->mail->restoring = true;
        actor->mail->may_lose = std::min(*lose, UINT64_MAX - 1); // the largest one means that its code failed
        mail_plan_route_locked(context, *actor->mail);
    }
    for (auto *actor : moving) {
        const auto &to = rollout_image_locked(*next, *actor);
        if (moves) {
            ++(&to == next->candidate.get() ? moves->to_candidate : moves->to_stable);
            moves->carried += lose && &mail_source_locked(*actor->mail) != &to;
        }
        upgrade_route_locked(context, *actor, to, false, next->cancel);
        actor->mail->may_lose = failing ? UINT64_MAX : 0;
        if (failing && actor->mail->kept == to.id)
            actor->mail->accepted = false; // that was for the code that failed
    }
    if (stable == candidate)
        for (auto *actor : staying)
            mail_accept_locked(context, *actor);
    generation = ++(next->generation = generation);
    context.mail_rollouts[number] = std::move(next);
    return ATTO_UPGRADE_OK;
}
// For actors whose suspended receives or old mail did not end in time. They keep
// their old code. Those with `drain_cancel` get the same time once more, in
// which they give up both. Runs on the host thread, and looks at actors only
// when a deadline has passed or memory is short.
void mail_expire_drains(OresSourceRootContextV1 &context) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    const auto now = now_ns();
    // When all actors together are close to their limit, states from before an
    // upgrade go first. An actor that is changing its code may need its own.
    if (now >= context.mail_scarce_check && atto::runtime::ActorMemory::scarce()) {
        context.mail_scarce_check = now + 100000000;
        for (auto &[id, actor] : context.actors) {
            (void)id;
            if (!actor.mail || !actor.mail->kept || actor.mail->accepted || actor.mail->adopted != actor.mail->generation)
                continue;
            mail_report(context, actor, "gives up its state from before the upgrade, because memory is short");
            actor.mail->accepted = true;
            mail_kick_locked(context, actor);
        }
    }
    if (now < context.mail_drain_check)
        return;
    context.mail_drain_check = UINT64_MAX;
    for (auto &[id, actor] : context.actors) {
        (void)id;
        if (!actor.mail || (!actor.mail->moving && !actor.mail->unread) || actor.mail->life.ended())
            continue;
        auto &mail = *actor.mail;
        if (!mail.life.spawned()) // a reserved slot has nothing to drain yet
            mail.drain_deadline = now + context.config.actor_drain_ns;
        if (!mail.move && now >= mail.drain_deadline && mail.drain_cancel && !mail.cancelling) {
            mail.cancelling = true;
            mail_boundary_route_locked(mail);
            mail.drain_deadline = now + context.config.actor_drain_ns;
            mail_kick_locked(context, actor);
        }
        if (!mail.move && now >= mail.drain_deadline) {
            mail_report(context, actor, "did not finish its receives in time and keeps its old code");
            ATTO_BOUNDARY(mail, late(mail.name, false));
            mail_refuse_move_locked(context, actor, mail.generation);
            mail_kick_locked(context, actor);
        } else
            context.mail_drain_check = std::min(context.mail_drain_check, mail.drain_deadline);
    }
}
int upgrade_unload(OresSourceRootContextV1 &context, uint64_t id) {
    const auto found = std::find_if(context.mail_images.begin(), context.mail_images.end(),
                                    [id](const auto &image) { return image->id == id; });
    if (found == context.mail_images.end() || !(*found)->library)
        return ATTO_UPGRADE_INVALID_ARGUMENT;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        release_ended_images_locked(context);
    }
    // Leases are copied only from an actor or by this thread, so none can
    // appear once the count is zero.
    if ((*found)->leases.load(std::memory_order_acquire))
        return ATTO_UPGRADE_BUSY;
    void *library = (*found)->library;
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    if (context.config.actor_events >= 0)
        context.mail_unloaded_images.push_back({id, (*found)->sha256, (*found)->sites});
#endif
    context.mail_images.erase(found);
    return dlclose(library) ? ATTO_UPGRADE_INVALID_ARTIFACT : ATTO_UPGRADE_OK;
}
// Why actors of this type cannot be compared with `candidate`, or empty.
std::string mail_incomparable(const MailImage &running, const MailImage &candidate, size_t type) {
    const auto position = mail_position(candidate, type);
    if (position >= candidate.types.size())
        return "the new version has no such actor";
    if (!candidate.outside)
        return "the compiler of the new version is too old to say what its receive does";
    if (const auto &outside = candidate.outside[position]; outside.bytes)
        return "the receive of the new version would do this twice: " + std::string(outside.text, outside.bytes);
    for (const auto *descriptor : {running.find(type), candidate.find(type)})
        for (uint64_t i = 0; descriptor && i < descriptor->state_count; ++i)
            if (mail_is_array(descriptor->state_kinds[i]))
                return "its state has an array, which cannot be compared yet";
    return {};
}
// Starts a comparison, or replaces the one of this type. `why` tells a person
// what was wrong.
int mail_compare_start(OresSourceRootContextV1 &context, size_t type, const MailImage &running, std::shared_ptr<MailImage> candidate,
                       uint64_t wanted, uint64_t every, std::string &why) {
    if (!wanted || !every)
        return ATTO_UPGRADE_INVALID_ARGUMENT;
    why = mail_incomparable(running, *candidate, type);
    if (!why.empty())
        return ATTO_UPGRADE_INVALID_ARGUMENT;
    auto comparison = std::make_shared<MailComparison>();
    comparison->keep = MailLease(*candidate);
    comparison->candidate = std::move(candidate);
    comparison->wanted = wanted;
    comparison->every = every;
    std::shared_ptr<MailComparison> before; // gone after the lock
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    before = std::exchange(context.mail_comparisons[type], std::move(comparison));
    if (before)
        before->stopped = true;
    return ATTO_UPGRADE_OK;
}
// A receive that is being compared at the moment ends its comparison; nobody
// sees the result.
int mail_compare_stop(OresSourceRootContextV1 &context, size_t type) {
    std::shared_ptr<MailComparison> before;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    const auto found = context.mail_comparisons.find(type);
    if (found == context.mail_comparisons.end())
        return ATTO_UPGRADE_INVALID_ARGUMENT;
    before = std::move(found->second);
    before->stopped = true;
    context.mail_comparisons.erase(found);
    return ATTO_UPGRADE_OK;
}
#include "AttoSourceActorCanaryV1.inc"
#include "AttoSourceActorDeployV1.inc"
class ActorControl {
    static constexpr size_t most_request = 8192, most_backlog = 4 * 1024 * 1024;
    int fd_ = -1;
    std::string input_, output_;
    ActorCanaries canaries_;

    static const char *status_name(int status) {
        switch (status) {
        case ATTO_UPGRADE_INVALID_ARTIFACT: return "INVALID_ARTIFACT";
        case ATTO_UPGRADE_INCOMPATIBLE: return "INCOMPATIBLE";
        case ATTO_UPGRADE_STALE_GENERATION: return "STALE_GENERATION";
        case ATTO_UPGRADE_BUSY: return "BUSY";
        case ATTO_UPGRADE_BAD_MEMBER: return "BAD_MEMBER";
        case ATTO_UPGRADE_RESOURCE_LIMIT: return "RESOURCE_LIMIT";
        case ATTO_UPGRADE_ROLLBACK_UNAVAILABLE: return "ROLLBACK_UNAVAILABLE";
        default: return "INVALID_ARGUMENT";
        }
    }
    void answer(int status, const std::string &detail = "") {
        output_ += status == ATTO_UPGRADE_OK ? "ok" + detail
                                             : "error " + std::to_string(status) + " " + status_name(status);
        output_ += '\n';
    }
    void list_actors(OresSourceRootContextV1 &context) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        for (const auto &[id, actor] : context.actors) {
            if (!actor.mail || actor.mail->life.ended() || actor.mail->life.given_up())
                continue;
            const auto &mail = *actor.mail;
            output_ += "actor " + std::to_string(id) + " " + mail.name + " image=" + std::to_string(mail.route.image.get()->id) +
                       " generation=" + std::to_string(mail.generation) + " adopted=" + std::to_string(mail.adopted) +
                       " previous=" + std::to_string(mail.previous) + " queued=" + std::to_string(mail.inbox.size()) +
                       (mail.failed == mail.generation ? " failed=" + std::to_string(mail.failed) : "") +
                       (mail.kept ? " kept=" + std::to_string(mail.kept) + " changes=" + std::to_string(mail.changes) : "") +
                       (mail.stopping ? " stopping\n" : "\n");
        }
        answer(ATTO_UPGRADE_OK);
    }
    void list_rollouts(OresSourceRootContextV1 &context) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        for (const auto &[name, type] : context.mail_types)
            if (const auto found = context.mail_rollouts.find(type); found != context.mail_rollouts.end()) {
                const auto &rollout = *found->second;
                output_ += "rollout stable=" + std::to_string(rollout.stable->id) + " candidate=" + std::to_string(rollout.candidate->id) +
                           " share=" + std::to_string(rollout.share) + " salt=" + std::to_string(rollout.salt) +
                           " generation=" + std::to_string(rollout.generation) + " " + name + "\n";
            }
        answer(ATTO_UPGRADE_OK);
    }
    // Where the live actors of one type are in its current rollout.
    void progress(OresSourceRootContextV1 &context, const std::string &name) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        const auto type = context.mail_types.find(name);
        const auto found = type == context.mail_types.end() ? context.mail_rollouts.end() : context.mail_rollouts.find(type->second);
        if (found == context.mail_rollouts.end())
            return answer(ATTO_UPGRADE_INVALID_ARGUMENT);
        const auto &rollout = *found->second;
        size_t moved = 0, waiting = 0, failed = 0, other = 0;
        for (const auto &[id, actor] : context.actors) {
            if (!actor.mail || actor.mail->type != type->second || actor.mail->life.ended() || actor.mail->life.given_up())
                continue;
            const auto &mail = *actor.mail;
            ++(mail.adopted != mail.generation ? waiting
               : mail.failed == mail.generation ? failed
               : mail.route.image.get() == &rollout_image_locked(rollout, actor) ? moved : other);
        }
        answer(ATTO_UPGRADE_OK, " generation=" + std::to_string(rollout.generation) + " moved=" + std::to_string(moved) +
                                    " waiting=" + std::to_string(waiting) + " failed=" + std::to_string(failed) +
                                    " other=" + std::to_string(other));
    }
    void compare(OresSourceRootContextV1 &context, uint64_t image, uint64_t wanted, uint64_t every, const std::string &name) {
        const auto type = context.mail_types.find(name);
        const auto candidate = mail_image(context, image);
        std::string why;
        answer(type == context.mail_types.end() || !candidate
                   ? ATTO_UPGRADE_INVALID_ARGUMENT
                   : mail_compare_start(context, type->second, *context.mail_images.front(), candidate, wanted, every, why));
    }
    void list_comparisons(OresSourceRootContextV1 &context) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        for (const auto &[name, type] : context.mail_types)
            if (const auto found = context.mail_comparisons.find(type); found != context.mail_comparisons.end()) {
                const auto &now = *found->second;
                output_ += "comparison candidate=" + std::to_string(now.candidate->id) + " wanted=" + std::to_string(now.wanted) +
                           " compared=" + std::to_string(now.compared()) + " same=" + std::to_string(now.same) +
                           " state=" + std::to_string(now.state) + " messages=" + std::to_string(now.messages) +
                           " failed=" + std::to_string(now.failed) + " repaired=" + std::to_string(now.repaired) +
                           " left_out=" + std::to_string(now.left_out) +
                           (now.first_state.empty() ? "" : " first_state=" + now.first_state) + " " + name + "\n";
            }
        answer(ATTO_UPGRADE_OK);
    }
    void list_images(OresSourceRootContextV1 &context) {
        for (const auto &image : context.mail_images)
            output_ += "image " + std::to_string(image->id) + " " + (image->library ? image->sha256 : "program") +
                       " leases=" + std::to_string(image->leases.load(std::memory_order_acquire)) + "\n";
        answer(ATTO_UPGRADE_OK);
    }
    // Splits off the next word; the last argument may hold spaces.
    static std::string_view word(std::string_view &rest) {
        const auto end = std::min(rest.find(' '), rest.size());
        const auto result = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        return result;
    }
    template <class T> static bool number(std::string_view &rest, T &out) {
        const auto text = word(rest);
        const auto [end, code] = std::from_chars(text.data(), text.data() + text.size(), out);
        return code == std::errc{} && end == text.data() + text.size();
    }
    // Shares separated by commas, then samples, milliseconds and failures.
    static bool policy(std::string_view &rest, CanaryPolicy &out) {
        constexpr uint64_t most_milliseconds = uint64_t{366} * 24 * 3600 * 1000;
        auto shares = word(rest);
        while (!shares.empty() && out.steps.size() <= 16) {
            const auto end = std::min(shares.find(','), shares.size());
            auto text = shares.substr(0, end);
            uint64_t share = 0;
            if (end + 1 == shares.size() || !number(text, share))
                return false;
            out.steps.push_back(share);
            shares.remove_prefix(std::min(end + 1, shares.size()));
        }
        uint64_t milliseconds = 0;
        if (!number(rest, out.samples) || !number(rest, milliseconds) || !number(rest, out.failures) || milliseconds > most_milliseconds)
            return false;
        out.step_ns = milliseconds * 1000000;
        return true;
    }
    void request(OresSourceRootContextV1 &context, std::string_view rest) {
        const auto name = word(rest);
        int64_t actor = 0;
        uint64_t image = 0, generation = 0, candidate = 0, share = 0, salt = 0;
        CanaryPolicy steps;
        if (name == "actors" && rest.empty())
            list_actors(context);
        else if (name == "images" && rest.empty())
            list_images(context);
        else if (name == "rollouts" && rest.empty())
            list_rollouts(context);
        else if (name == "progress" && !rest.empty())
            progress(context, std::string(rest));
        else if (name == "rollout" && number(rest, image) && number(rest, candidate) && number(rest, share) &&
                 number(rest, salt) && number(rest, generation) && !rest.empty()) {
            const auto status = upgrade_rollout(context, image, candidate, share, salt, generation, std::string(rest));
            answer(status, " generation=" + std::to_string(generation));
        } else if (name == "canary" && number(rest, image) && number(rest, candidate) && policy(rest, steps) &&
                   number(rest, salt) && number(rest, generation) && !rest.empty()) {
            const auto status = canaries_.start(context, image, candidate, std::move(steps), salt, generation, std::string(rest));
            answer(status, " generation=" + std::to_string(generation));
        } else if (name == "canary-cancel" && !rest.empty()) {
            const auto status = canaries_.cancel(context, generation, std::string(rest));
            answer(status, " generation=" + std::to_string(generation));
        } else if (name == "canaries" && rest.empty()) {
            output_ += canaries_.list();
            answer(ATTO_UPGRADE_OK);
        } else if (name == "compare" && number(rest, image) && number(rest, share) && number(rest, salt) && !rest.empty())
            compare(context, image, share, salt, std::string(rest));
        else if (name == "compare-stop" && !rest.empty()) {
            const auto type = context.mail_types.find(std::string(rest));
            answer(type == context.mail_types.end() ? ATTO_UPGRADE_INVALID_ARGUMENT : mail_compare_stop(context, type->second));
        } else if (name == "comparisons" && rest.empty())
            list_comparisons(context);
        else if (name == "load") {
            const std::string sha256(word(rest)), path(rest);
            const bool usable = !path.empty() && path[0] == '/' && path.find('\0') == std::string::npos;
            const auto status = usable ? upgrade_load(context, path, sha256, image) : ATTO_UPGRADE_INVALID_ARGUMENT;
            answer(status, " image=" + std::to_string(image));
        } else if (name == "publish" && number(rest, actor) && number(rest, image) && number(rest, generation) && rest.empty()) {
            const auto status = upgrade_publish(context, actor, image, generation, false);
            answer(status, " generation=" + std::to_string(generation));
        } else if (name == "rollback" && number(rest, actor) && number(rest, generation) && rest.empty()) {
            const auto status = upgrade_publish(context, actor, 0, generation, true);
            answer(status, " generation=" + std::to_string(generation));
        } else if (name == "restore" && number(rest, actor) && number(rest, generation) && number(rest, share) && rest.empty()) {
            const auto status = upgrade_restore(context, actor, share, generation);
            answer(status, " generation=" + std::to_string(generation));
        } else if (name == "accept" && number(rest, actor) && number(rest, generation) && rest.empty())
            answer(upgrade_accept(context, actor, generation));
        else if (name == "unload" && number(rest, image) && rest.empty())
            answer(upgrade_unload(context, image));
        else
            answer(ATTO_UPGRADE_INVALID_ARGUMENT);
    }
    void disconnect() {
        (void)::close(fd_);
        fd_ = -1;
    }
    // False when the operator has not read everything yet, or is gone.
    bool flush() {
        while (!output_.empty()) {
            const auto count = ::send(fd_, output_.data(), output_.size(), MSG_DONTWAIT);
            if (count > 0)
                output_.erase(0, static_cast<size_t>(count));
            else if (count < 0 && errno == EINTR)
                continue;
            else {
                if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK) || output_.size() > most_backlog)
                    disconnect();
                return false;
            }
        }
        return true;
    }

  public:
    explicit ActorControl(int fd) : fd_(fd) {
        if (fd < 0)
            return;
        // Only a local socket that the parent process handed over will do.
        sockaddr_storage address{};
        socklen_t bytes = sizeof address, size = sizeof(int);
        int type = 0;
        if (getsockname(fd, reinterpret_cast<sockaddr *>(&address), &bytes) || address.ss_family != AF_UNIX ||
            getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) || type != SOCK_STREAM ||
            fcntl(fd, F_SETFD, FD_CLOEXEC) == -1)
            throw std::runtime_error("--actor-control-fd needs a connected local stream socket");
    }
    ActorControl(const ActorControl &) = delete;
    ActorControl &operator=(const ActorControl &) = delete;
    ~ActorControl() {
        if (fd_ >= 0)
            disconnect();
    }
    // One request is answered in full before the next is read.
    void poll(OresSourceRootContextV1 &context) {
        canaries_.tick(context);
        while (fd_ >= 0 && flush()) {
            if (const auto end = input_.find('\n'); end != std::string::npos) {
                const auto line = input_.substr(0, end);
                input_.erase(0, end + 1);
                request(context, line);
                continue;
            }
            char block[4096];
            const auto count = ::recv(fd_, block, sizeof block, MSG_DONTWAIT);
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                return;
            if (count <= 0 || input_.size() + static_cast<size_t>(count) > most_request) {
                disconnect();
                return;
            }
            input_.append(block, static_cast<size_t>(count));
        }
    }
};
