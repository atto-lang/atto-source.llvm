// Compares a new version of an actor type with the running one, on live
// messages. Included by NativeSourceMailActorsV1.inc. See atto-spec,
// proposals/actor-version-comparison-v1.md.
//
// For some receives, the state before the receive and the message are copied.
// When the running version has ended that receive, and its messages are on their
// way, a hidden copy of the actor runs the new version on both. What the two did
// is compared, counted and thrown away. No actor changes its code.
//
// The hidden copy is a LocalActor that no table knows. It runs on the lane of
// the real one, between two of its turns. `MailActor::hidden` keeps it from
// sending, printing, reporting, being scheduled and being counted. Only code
// whose receive reaches nothing else outside the actor may run like this, which
// the compiler decides and whoever starts the comparison has to check.
struct MailComparison {
    std::shared_ptr<MailImage> candidate;
    MailLease keep;
    uint64_t wanted = 0, every = 1; // how many receives to compare, and one in how many
    // Guarded by mailbox_mutex.
    uint64_t seen = 0, taken = 0;   // receives of the running version since the start; those chosen
    uint64_t same = 0, state = 0, messages = 0, failed = 0, repaired = 0;
    uint64_t left_out = 0;          // chosen, but not comparable: see mail_sample_drop
    std::string first_state;        // the field of the first state that differed
    bool stopped = false;
    uint64_t compared() const { return same + state + messages + failed + repaired; }
};
// A receive that is to be compared, from its start to its end.
struct MailSample {
    std::shared_ptr<MailComparison> comparison;
    int64_t frame = 0;
    MailMessage message;
    MailCode code;                             // what ran it
    atto::runtime::ActorMemory::Saved before;  // the state that it started with
    std::vector<MailOutgoing> sent;            // copies; the targets are only compared
    std::optional<ores::source_transfer::FrozenValue> reply{}; // a copy of its answer to a request
    ~MailSample() {
        wipe(message.payload);
        for (auto &out : sent)
            wipe(out.message.payload);
        if (reply)
            wipe(*reply);
    }
};
// The receive waited for something, sent a message that was refused, or cannot
// be read by the new version. Another one is chosen instead.
void mail_sample_drop(OresSourceRootContextV1 &context, std::shared_ptr<MailSample> sample) {
    if (!sample)
        return;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    ++sample->comparison->left_out;
    --sample->comparison->taken;
}
void mail_sample_drop(OresSourceRootContextV1 &context, MailActor &mail) {
    mail_sample_drop(context, std::move(mail.sample));
}
// The actor is about to receive `message`. Nothing of it runs at the moment.
void mail_sample_take(OresSourceRootContextV1 &context, LocalActor &actor, const MailMessage &message) {
    auto &mail = *actor.mail;
    std::shared_ptr<MailComparison> comparison;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        const auto found = context.mail_comparisons.find(mail.type);
        if (found == context.mail_comparisons.end() || mail.lane || mail.arrays || !mail.frames.empty() || mail.sample ||
            mail.adopted != mail.generation || mail.code.image.get() == found->second->candidate.get())
            return;
        auto &now = *found->second;
        if (now.stopped || now.taken >= now.wanted || now.seen++ % now.every)
            return;
        // An actor that is behind has no time for this.
        if (mail.inbox.size() > mail.capacity / 2)
            return;
        ++now.taken;
        comparison = found->second;
    }
    auto sample = std::make_shared<MailSample>();
    sample->comparison = std::move(comparison);
    sample->message.sequence = message.sequence;
    sample->message.ordinal = message.ordinal;
    sample->message.type = message.type;
    sample->message.payload = message.payload;
    sample->code = mail.code;
    const bool room = mail.memory->copy(mail_is_text(mail), sample->before);
    mail.sample = std::move(sample);
    if (!room || !mail_readable(message, mail.sample->comparison->candidate->message_type(mail.type)))
        mail_sample_drop(context, mail);
}
// A hidden copy of the actor with this state, on the new version. Null when it
// has no room or the state cannot be taken over.
std::unique_ptr<LocalActor> mail_hidden(OresSourceRootContextV1 &context, const LocalActor &actor, const MailSample &sample,
                                        atto::runtime::ActorMemory::Saved &state) {
    auto hidden = std::make_unique<LocalActor>();
    hidden->id = actor.id;
    hidden->ref = actor.ref;
    hidden->isolated = actor.isolated;
    hidden->pool = actor.pool;
    hidden->mail = std::make_shared<MailActor>();
    auto &mail = *hidden->mail;
    mail.hidden = true;
    mail.name = actor.mail->name;
    mail.type = actor.mail->type;
    mail.life.load(false);
    mail.code = sample.code;
    mail.memory = atto::runtime::ActorMemory::create(state);
    const auto &to = *sample.comparison->candidate;
    mail.route = {MailLease(to), to.find(mail.type)};
    mail.move = std::make_unique<MailMove>();
    mail.move->to = mail.route;
    mail.move->generation = mail.generation = 2;
    if (!mail.memory)
        return nullptr;
    mail_move(context, *hidden);
    return mail.code.image.get() == &to ? std::move(hidden) : nullptr;
}
std::vector<MailOutgoing> mail_copies(const std::vector<MailOutgoing> &outbox) {
    std::vector<MailOutgoing> copies;
    for (const auto &[target, message] : outbox) {
        auto &copy = copies.emplace_back();
        copy.target = target;
        copy.message.sequence = message.sequence;
        copy.message.ordinal = message.ordinal;
        copy.message.type = message.type;
        copy.message.payload = message.payload;
    }
    return copies;
}
bool mail_same_value(const ores::source_transfer::FrozenValue &a, const ores::source_transfer::FrozenValue &b) {
    return a.scalar == b.scalar && a.text == b.text && !a.bytes == !b.bytes && (!a.bytes || a.bytes->bytes == b.bytes->bytes) &&
           a.children.size() == b.children.size() && std::equal(a.children.begin(), a.children.end(), b.children.begin(), mail_same_value);
}
// `sent` is what the running version sent. Its message types may differ from
// those of the new one.
bool mail_same_messages(std::vector<MailOutgoing> &sent, const std::vector<MailOutgoing> &other) {
    return std::equal(sent.begin(), sent.end(), other.begin(), other.end(), [](MailOutgoing &a, const MailOutgoing &b) {
        if (a.target != b.target || !mail_readable(a.message, b.message.type))
            return false;
        mail_translate(a.message, b.message.type);
        return a.message.ordinal == b.message.ordinal && mail_same_value(a.message.payload, b.message.payload);
    });
}
// The name of the field that this cell of the state belongs to.
std::string mail_field_name(const MailImage &image, size_t type, size_t cell) {
    if (const auto position = mail_position(image, type); image.schemas && position < image.types.size()) {
        const auto &schema = image.schemas[position];
        for (uint64_t i = 0; i < schema.field_count; cell -= schema.fields[i++].cells)
            if (cell < schema.fields[i].cells) {
                const std::string_view text(schema.fields[i].text, schema.fields[i].text_bytes);
                return std::string(text.substr(0, text.find(':')));
            }
    }
    return "?";
}
// The receive has ended: with its messages in `sample->sent` and its state
// committed, or with `failed`.
void mail_compare(OresSourceRootContextV1 &context, LocalActor &actor, std::shared_ptr<MailSample> sample, bool failed) {
    auto &result = *sample->comparison;
    auto &mail = *actor.mail;
    atto::runtime::ActorMemory::Saved after;
    if (!failed && !mail.memory->copy(mail_is_text(mail), after))
        return mail_sample_drop(context, std::move(sample));
    bool fails = true, messages = true;
    std::optional<size_t> field;
    if (auto hidden = mail_hidden(context, actor, *sample, sample->before)) {
        auto &copy = *hidden->mail;
        mail_translate(sample->message, copy.code.message_type(copy.type));
        copy.twin = &sample->sent;
        mail_begin(context, *hidden, MailRole::receive, std::move(sample->message));
        fails = !copy.completed;
        if (!fails && !failed) {
            // The contract of the new version has the same answers.
            messages = mail_same_messages(sample->sent, hidden->outbox) && !sample->reply == !copy.reply &&
                       (!copy.reply || mail_same_value(*sample->reply, *copy.reply));
            const auto wanted = mail_hidden(context, actor, *sample, after);
            fails = !wanted; // the new version cannot take over what the old one made of its state
            const auto is_text = mail_is_text(copy);
            for (size_t i = 0; wanted && !field && i < copy.memory->fields(); ++i) {
                const auto &right = *wanted->mail->memory;
                if (is_text(i) ? copy.memory->text(i) != right.text(i) : copy.memory->number(i) != right.number(i))
                    field = i;
            }
        }
        for (auto &out : hidden->outbox)
            wipe(out.message.payload);
        if (copy.reply)
            wipe(*copy.reply);
    }
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (fails)
        ++(failed ? result.same : result.failed);
    else if (failed)
        ++result.repaired;
    else if (!messages)
        ++result.messages;
    else if (field) {
        if (!result.state++)
            result.first_state = mail_field_name(*result.candidate, mail.type, *field);
    } else
        ++result.same;
    if (result.compared() == result.wanted)
        result.keep = {};
}
