// The automatic canary of a type of general actors, included by
// AttoSourceActorUpgradeV1.inc. It raises the share of a rollout step by step
// while the candidate stays healthy, and takes the candidate back when it does
// not. AttoCanaryDecideV1.h decides, and the older actor profile uses it too.
//
// It runs on the host thread, between two requests, and needs no operator to
// stay connected.
struct CanaryPolicy {
    std::vector<uint64_t> steps; // shares of 10000, rising; the last is 10000
    uint64_t samples = 0;        // receives that the candidate must complete in each step
    uint64_t step_ns = 0;        // how long a step may take to get them
    uint64_t failures = 0;       // failures of the candidate allowed in the whole canary
    bool held = false;           // after each passed step, wait until `release`
};
bool canary_policy_valid(const CanaryPolicy &policy) {
    uint64_t previous = 0;
    for (const auto share : policy.steps) {
        if (share <= previous || share > 10000)
            return false;
        previous = share;
    }
    return !policy.steps.empty() && policy.steps.size() <= 16 && previous == 10000 && policy.samples && policy.step_ns &&
           std::max({policy.samples, policy.step_ns, policy.failures}) <= INT64_MAX;
}
class ActorCanaries {
    enum class Phase { running, rolling_back, promoted, rolled_back, superseded };
    struct Canary {
        CanaryPolicy policy;
        std::string name;
        std::shared_ptr<MailImage> stable, candidate;
        uint64_t salt = 0, argument = 0;
        AttoDeployDrainPolicyV1 drain = ATTO_DEPLOY_DRAIN_DEFAULT;
        uint64_t generation = 0; // of the rollout as this canary left it
        size_t step = 0;
        uint64_t step_began = 0, members = 0;
        MailEvidence at_start, at_step, seen;
        Phase phase = Phase::running;
        bool failing = false;                   // taken back because it failed
        bool waiting = false, released = false; // held: this step passed; its controller let it go
    };
    std::map<size_t, Canary> canaries_; // by type; a finished one stays until the next

    static uint64_t members_locked(const OresSourceRootContextV1 &context, size_t type, const MailRollout &rollout) {
        uint64_t count = 0;
        for (const auto &[id, actor] : context.actors)
            count += actor.mail && actor.mail->type == type && !actor.mail->life.ended() && !actor.mail->life.given_up() &&
                     rollout_chosen_locked(actor, rollout.salt, rollout.argument, rollout.share);
        return count;
    }
    int begin_step(OresSourceRootContextV1 &context, size_t type, Canary &canary, size_t step) {
        MailEvidence before;
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            before = mail_evidence_locked(*canary.candidate, type);
        }
        const auto status = upgrade_rollout(context, canary.stable->id, canary.candidate->id, canary.policy.steps[step],
                                            canary.salt, canary.generation, canary.name, canary.argument, canary.drain);
        if (status != ATTO_UPGRADE_OK)
            return status;
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        canary.step = step;
        canary.step_began = now_ns();
        canary.at_step = canary.seen = before;
        canary.members = members_locked(context, type, *context.mail_rollouts.at(type));
        canary.waiting = canary.released = false;
        return ATTO_UPGRADE_OK;
    }
    // `failing`: the candidate did fail, so that an actor whose state cannot be
    // carried back may lose what has changed since.
    void roll_back(OresSourceRootContextV1 &context, Canary &canary, bool failing = false) {
        canary.failing = canary.failing || failing;
        // The rollout is refused only while an actor cannot go back yet; the
        // next tick tries again.
        const auto status = upgrade_rollout(context, canary.stable->id, canary.candidate->id, 0, canary.salt,
                                            canary.generation, canary.name, canary.argument, canary.drain, nullptr, canary.failing);
        canary.phase = status == ATTO_UPGRADE_OK ? Phase::rolled_back : Phase::rolling_back;
    }
    void tick(OresSourceRootContextV1 &context, size_t type, Canary &canary) {
        const auto now = now_ns();
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            const auto rollout = context.mail_rollouts.find(type);
            // The operator's own rollout of this type always wins.
            if (rollout == context.mail_rollouts.end() || rollout->second->generation != canary.generation) {
                canary.phase = Phase::superseded;
                return;
            }
            canary.seen = mail_evidence_locked(*canary.candidate, type);
            // Every member may have ended since the step began.
            if (canary.phase == Phase::running && now - canary.step_began >= canary.policy.step_ns)
                canary.members = members_locked(context, type, *rollout->second);
        }
        if (canary.phase == Phase::rolling_back)
            return roll_back(context, canary);
        const auto count = [](uint64_t value) { return static_cast<int64_t>(value); };
        const auto elapsed = count(now - canary.step_began), deadline = count(canary.policy.step_ns);
        auto action = atto_canary_decide_v1(count(canary.members), count(canary.seen.failed - canary.at_start.failed),
                                            count(canary.policy.failures), count(canary.seen.completed - canary.at_step.completed),
                                            count(canary.policy.samples), elapsed, deadline);
        if (canary.policy.held) {
            canary.waiting = action == ATTO_CANARY_ADVANCE;
            action = atto_canary_held_decide_v1(action, canary.released, elapsed, deadline);
        }
        switch (action) {
        case ATTO_CANARY_HOLD: return;
        case ATTO_CANARY_ROLLBACK: return roll_back(context, canary, canary.seen.failed - canary.at_start.failed > canary.policy.failures);
        case ATTO_CANARY_ADVANCE: break;
        }
        if (canary.step + 1 == canary.policy.steps.size())
            canary.phase = Phase::promoted;
        else if (begin_step(context, type, canary, canary.step + 1) != ATTO_UPGRADE_OK)
            roll_back(context, canary);
    }
    static const char *phase_name(Phase phase) {
        switch (phase) {
        case Phase::running: return "running";
        case Phase::rolling_back: return "rolling-back";
        case Phase::promoted: return "promoted";
        case Phase::rolled_back: return "rolled-back";
        case Phase::superseded: return "superseded";
        }
        return "unknown";
    }

  public:
    int start(OresSourceRootContextV1 &context, uint64_t stable, uint64_t candidate, CanaryPolicy policy, uint64_t salt,
              uint64_t &generation, const std::string &name, uint64_t argument = 0,
              AttoDeployDrainPolicyV1 drain = ATTO_DEPLOY_DRAIN_DEFAULT) {
        Canary canary;
        canary.stable = mail_image(context, stable);
        canary.candidate = mail_image(context, candidate);
        const auto type = context.mail_types.find(name);
        if (!canary_policy_valid(policy) || !canary.stable || !canary.candidate || canary.stable == canary.candidate ||
            type == context.mail_types.end() || !canary.stable->find(type->second) || !canary.candidate->find(type->second))
            return ATTO_UPGRADE_INVALID_ARGUMENT;
        const auto running = canaries_.find(type->second);
        if (running != canaries_.end() && (running->second.phase == Phase::running || running->second.phase == Phase::rolling_back))
            return ATTO_UPGRADE_BUSY;
        // A canary that could not take its candidate back would be a gamble.
        if (!mail_plan(*canary.stable, *canary.candidate, type->second))
            return ATTO_UPGRADE_INCOMPATIBLE;
        if (!mail_plan(*canary.candidate, *canary.stable, type->second))
            return ATTO_UPGRADE_ROLLBACK_UNAVAILABLE;
        canary.policy = std::move(policy);
        canary.name = name;
        canary.salt = salt;
        canary.argument = argument;
        canary.drain = drain;
        canary.generation = generation;
        if (const auto status = begin_step(context, type->second, canary, 0); status != ATTO_UPGRADE_OK)
            return status;
        canary.at_start = canary.at_step;
        generation = canary.generation;
        canaries_.insert_or_assign(type->second, std::move(canary));
        return ATTO_UPGRADE_OK;
    }
    int cancel(OresSourceRootContextV1 &context, uint64_t &generation, const std::string &name) {
        const auto type = context.mail_types.find(name);
        const auto found = type == context.mail_types.end() ? canaries_.end() : canaries_.find(type->second);
        if (found == canaries_.end() || (found->second.phase != Phase::running && found->second.phase != Phase::rolling_back))
            return ATTO_UPGRADE_INVALID_ARGUMENT;
        roll_back(context, found->second);
        generation = found->second.generation;
        return ATTO_UPGRADE_OK;
    }
    // Lets a held canary go on. False: it does not wait.
    bool release(size_t type) {
        const auto found = canaries_.find(type);
        if (found == canaries_.end() || found->second.phase != Phase::running || !found->second.waiting)
            return false;
        return found->second.released = true;
    }
    void tick(OresSourceRootContextV1 &context) {
        for (auto &[type, canary] : canaries_)
            if (canary.phase == Phase::running || canary.phase == Phase::rolling_back)
                tick(context, type, canary);
    }
    // What `atto deploy` shows of the canary of one type.
    struct View {
        AttoCanaryPhaseV1 phase = ATTO_CANARY_IDLE;
        uint32_t step = 0, share = 0;
        uint64_t samples = 0, failures = 0, generation = 0;
        bool waiting = false;
    };
    View view(size_t type) const {
        const auto found = canaries_.find(type);
        if (found == canaries_.end())
            return {};
        const auto &canary = found->second;
        // Nothing else changes a rollout that `atto deploy` started.
        const auto phase = canary.phase == Phase::running        ? ATTO_CANARY_RUNNING
                           : canary.phase == Phase::rolling_back ? ATTO_CANARY_ROLLING_BACK
                           : canary.phase == Phase::promoted     ? ATTO_CANARY_PROMOTED
                           : canary.phase == Phase::rolled_back  ? ATTO_CANARY_ROLLED_BACK
                                                                 : ATTO_CANARY_HALTED;
        return {phase, static_cast<uint32_t>(canary.step), static_cast<uint32_t>(canary.policy.steps[canary.step]),
                canary.seen.completed - canary.at_step.completed, canary.seen.failed - canary.at_start.failed, canary.generation,
                canary.phase == Phase::running && canary.waiting};
    }
    std::string list() const {
        std::string text;
        for (const auto &[type, canary] : canaries_) {
            (void)type;
            text += std::string("canary phase=") + phase_name(canary.phase) + " step=" + std::to_string(canary.step + 1) + "/" +
                    std::to_string(canary.policy.steps.size()) + " share=" + std::to_string(canary.policy.steps[canary.step]) +
                    " samples=" + std::to_string(canary.seen.completed - canary.at_step.completed) +
                    " failures=" + std::to_string(canary.seen.failed - canary.at_start.failed) +
                    " stable=" + std::to_string(canary.stable->id) + " candidate=" + std::to_string(canary.candidate->id) +
                    " generation=" + std::to_string(canary.generation) + " " + canary.name + "\n";
        }
        return text;
    }
};
