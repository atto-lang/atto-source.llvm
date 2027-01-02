// Channel reads and writes that `nb` started. Included by NativeSourceRootV1.cpp.
//
// Each is a record among the tasks that runs no guest code and never has a turn,
// so its handle can be awaited, selected and dropped like that of a task. It
// belongs to the channel and not to the task that started it: it goes on when
// that task ends, and ends at the latest with the channel. An error is told only
// to who awaits it.
//
// A channel serves who waits for it in the order in which they came. A frame
// that waits takes its value in its own turn, so a started operation that came
// later lets a value or room lie until then, and everybody who came after it
// waits too.
std::deque<int64_t> &started_queue(LocalChannel &channel, PendingKind kind) {
    return kind == PendingKind::channel_write ? channel.started_writes : channel.started_reads;
}
// Whether a started operation is before `order` in the line.
bool started_before(const OresSourceRootContextV1 &context, LocalChannel &channel, PendingKind kind, uint64_t order) {
    const auto &queue = started_queue(channel, kind);
    return !queue.empty() && context.tasks.at(queue.front())->pending.order < order;
}
// Whether a frame that waits for the same is before `order` in the line.
bool frame_before(const OresSourceRootContextV1 &context, int64_t channel, PendingKind kind, uint64_t order) {
    const auto before = [&](const Pending &pending) {
        return !pending.completed && pending.order < order &&
            (pending.kind == kind || (kind == PendingKind::channel_read && pending.kind == PendingKind::mixed_select)) &&
            pending_channel_reference(pending, channel);
    };
    return before(context.pending) || std::any_of(context.tasks.begin(), context.tasks.end(), [&](const auto &entry) {
        return !entry.second->operation && !entry.second->cancelled && before(entry.second->pending);
    });
}
void settle_started_locked(OresSourceRootContextV1 &context, OresSourceTaskContextV1 &operation) {
    auto &pending = operation.pending;
    if (pending.write_error) {
        operation.error = std::move(pending.write_error);
        operation.result_v2.reset();
    } else if (pending.kind == PendingKind::channel_read)
        operation.result_v2 = std::move(pending.value);
    ATTO_SCHEDULE_RECORD("J %lld", (long long)operation.id);
    pending = {};
    operation.completed = true;
    publish_waiter(context, operation.waiter);
    if (operation.result_discarded)
        context.tasks.erase(operation.id);
}
bool serve_queue_locked(OresSourceRootContextV1 &context, int64_t id, LocalChannel &channel, PendingKind kind) {
    auto &queue = started_queue(channel, kind);
    bool served = false;
    while (!queue.empty()) {
        auto &operation = *context.tasks.at(queue.front());
        const bool fails = channel.closed && (kind == PendingKind::channel_write || channel.values.empty());
        if ((!fails && frame_before(context, id, kind, operation.pending.order)) ||
            !move_through_channel(context, channel, operation.pending))
            break;
        queue.pop_front();
        settle_started_locked(context, operation);
        served = true;
    }
    return served;
}
// A read makes room for a write, and a write brings a value for a read.
void serve_started_locked(OresSourceRootContextV1 &context) {
    for (auto it = context.started_channels.begin(); it != context.started_channels.end();) {
        auto &channel = context.channels.at(*it);
        bool served = true;
        while (served) {
            served = serve_queue_locked(context, *it, channel, PendingKind::channel_read);
            served |= serve_queue_locked(context, *it, channel, PendingKind::channel_write);
        }
        if (channel.started_reads.empty() && channel.started_writes.empty())
            it = context.started_channels.erase(it);
        else
            ++it;
    }
}
// The scope or the task that started it is over, so nobody can await it any more.
void orphan_started_locked(OresSourceTaskContextV1 &operation) {
    if (auto &context = *operation.owner; context.watches.erase(operation.id)) {
        context.tasks.erase(operation.id);
        return;
    }
    operation.owner_task = operation.scope_id = 0;
    operation.result_discarded = true;
}
// A frame has given up its wait, so somebody behind it may be next.
void serve_line_without_locked(OresSourceRootContextV1 &context) {
    if (!context.started_channels.empty())
        notify_local_waits(context);
}
