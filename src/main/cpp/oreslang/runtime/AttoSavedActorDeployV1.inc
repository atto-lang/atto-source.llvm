// `atto deploy` for the saved actors of one table, included by AttoSavedActorsV1.inc.
//
// The members are the table's shards, as in AttoDurableDeployTargetV1 of
// atto-source.net: every key of a shard runs the same version, and the first
// shards try a new one. The endpoint calls this from one thread at a time, and
// the table may run messages on others meanwhile.
class SavedDeploy {
    using Evidence = AttoSavedTableV1::Evidence;
    AttoSavedHostV1 &host_;
    const std::string actor_;
    AttoSavedTableV1 *table_ = nullptr; // none while the endpoint restores a version
    uint64_t stable_ = 1, candidate_ = 0;
    uint64_t epoch_ = 1;
    uint32_t bps_ = 0;
    AttoCanaryPolicyV1 policy_{};
    AttoCanaryPhaseV1 phase_ = ATTO_CANARY_IDLE;
    uint32_t step_ = 0;
    uint64_t step_began_ = 0;
    Evidence at_start_, at_step_;
    bool waiting_ = false, released_ = false; // held: this step passed; its controller let it go
    AttoDeployReceiptsV1 receipts_{};
    std::string reason_;

    static SavedDeploy &self(void *target) { return *static_cast<SavedDeploy *>(target); }
    AttoDeployStatusV1 refuse(AttoDeployStatusV1 status, std::string reason) {
        for (auto &c : reason)
            if (static_cast<unsigned char>(c) < ' ')
                c = ' ';
        reason_ = std::move(reason);
        return status;
    }
    // The callers are C, so nothing may be thrown through them.
    template <class Work> AttoDeployStatusV1 guarded(AttoDeployStatusV1 failed, Work work) noexcept {
        try {
            reason_.clear();
            return work();
        } catch (const std::exception &failure) {
            try {
                return refuse(failed, failure.what());
            } catch (const std::exception &) {
                return ATTO_DEPLOY_RESOURCE_LIMIT;
            }
        }
    }
    /// None at 0, all at 10000, and at least one in between.
    uint32_t share(uint32_t bps) const {
        return static_cast<uint32_t>((uint64_t{table_->shards()} * bps + ATTO_DEPLOY_BPS_TOTAL - 1) / ATTO_DEPLOY_BPS_TOTAL);
    }
    size_t route(uint32_t bps) {
        const auto left = table_->route(share(bps), candidate_, stable_);
        bps_ = bps;
        ++epoch_;
        return left;
    }
    size_t moving() const { return table_->misplaced(share(bps_), candidate_, stable_); }
    AttoDeployStatusV1 settled() {
        candidate_ = 0;
        bps_ = 0;
        ++epoch_;
        return ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 stage(const AttoDeployRequestV1 &request) {
        if (request.key_argument)
            return refuse(ATTO_DEPLOY_INVALID_ARGUMENT, "saved actors get a version by shard, not by an argument");
        if (request.drain_policy != ATTO_DEPLOY_DRAIN_DEFAULT)
            return refuse(ATTO_DEPLOY_INVALID_ARGUMENT, "saved actors have no drain policy: what a shard runs when it goes back runs again on the old version");
        if (request.expected_epoch != epoch_)
            return ATTO_DEPLOY_STALE_EPOCH;
        if (candidate_)
            return refuse(ATTO_DEPLOY_BUSY, "another version is staged");
        if (moving())
            return refuse(ATTO_DEPLOY_BUSY, "shards are still going back to the version before");
        try {
            table_->admit(request.candidate_id);
        } catch (const std::exception &failure) {
            return refuse(ATTO_DEPLOY_INCOMPATIBLE, failure.what());
        }
        candidate_ = request.candidate_id;
        phase_ = ATTO_CANARY_IDLE;
        return ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 traffic(const AttoDeployRequestV1 &request, AttoDeployRoutingReceiptV1 &routing) {
        if (request.candidate_bps > ATTO_DEPLOY_BPS_TOTAL)
            return ATTO_DEPLOY_INVALID_ARGUMENT;
        if (request.expected_epoch != epoch_)
            return ATTO_DEPLOY_STALE_EPOCH;
        if (!candidate_ && request.candidate_bps)
            return ATTO_DEPLOY_NO_CANDIDATE;
        const auto before = share(bps_), after = share(request.candidate_bps);
        (void)route(request.candidate_bps);
        routing.moved_to_candidate = after > before ? after - before : 0;
        routing.moved_to_stable = before > after ? before - after : 0;
        return ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 promote() {
        if (!candidate_)
            return ATTO_DEPLOY_NO_CANDIDATE;
        if (bps_ != ATTO_DEPLOY_BPS_TOTAL)
            return ATTO_DEPLOY_BUSY;
        if (const auto left = moving())
            return refuse(ATTO_DEPLOY_BUSY, std::to_string(left) + " shards still run a message of the old version");
        // Not earlier: a message that no version can run would end a canary that is not at fault.
        (void)table_->retry(std::exchange(stable_, candidate_));
        return settled();
    }
    AttoDeployStatusV1 abort() {
        if (!candidate_)
            return ATTO_DEPLOY_NO_CANDIDATE;
        return bps_ ? ATTO_DEPLOY_BUSY : settled();
    }
    void begin_step(uint32_t step, uint64_t now) {
        at_step_ = table_->evidence(candidate_);
        (void)route(policy_.steps_bps[step]);
        step_ = step;
        step_began_ = now;
        waiting_ = released_ = false;
    }
    AttoDeployStatusV1 start_canary(const AttoDeployRequestV1 &request) {
        const auto &wanted = request.policy;
        uint32_t previous = 0;
        bool valid = wanted.step_count && wanted.step_count <= ATTO_CANARY_MAX_STEPS && wanted.min_samples && wanted.max_ticks && !wanted.healthy &&
                     std::max({wanted.min_samples, wanted.max_ticks, wanted.max_failures}) <= INT64_MAX;
        for (uint32_t i = 0; valid && i < wanted.step_count; previous = wanted.steps_bps[i++])
            valid = wanted.steps_bps[i] > previous;
        if (!valid || previous != ATTO_DEPLOY_BPS_TOTAL)
            return ATTO_DEPLOY_INVALID_ARGUMENT;
        if (request.expected_epoch != epoch_)
            return ATTO_DEPLOY_STALE_EPOCH;
        if (!candidate_)
            return ATTO_DEPLOY_NO_CANDIDATE;
        if (bps_)
            return refuse(ATTO_DEPLOY_BUSY, "the staged version has traffic");
        if (moving())
            return refuse(ATTO_DEPLOY_BUSY, "shards are still moving");
        policy_ = wanted;
        phase_ = ATTO_CANARY_RUNNING;
        at_start_ = table_->evidence(candidate_);
        begin_step(0, request.now);
        return ATTO_DEPLOY_OK;
    }
    void roll_back() {
        (void)route(0);
        (void)abort();
        phase_ = ATTO_CANARY_ROLLED_BACK;
    }
    void advance_canary(uint64_t now) {
        if (phase_ != ATTO_CANARY_RUNNING)
            return;
        const auto seen = table_->evidence(candidate_);
        const auto count = [](uint64_t value) { return static_cast<int64_t>(value); };
        const auto elapsed = now > step_began_ ? count(now - step_began_) : 0, most = count(policy_.max_ticks);
        auto action = atto_canary_decide_v1(share(bps_), count(seen.failed - at_start_.failed), count(policy_.max_failures),
                                            count(seen.saved - at_step_.saved), count(policy_.min_samples), elapsed, most);
        if (policy_.held) {
            waiting_ = action == ATTO_CANARY_ADVANCE;
            action = atto_canary_held_decide_v1(action, released_, elapsed, most);
        }
        if (action == ATTO_CANARY_ROLLBACK)
            return roll_back();
        if (action != ATTO_CANARY_ADVANCE)
            return;
        if (step_ + 1 < policy_.step_count)
            return begin_step(step_ + 1, now);
        if (promote() == ATTO_DEPLOY_OK) // or a shard still runs an old message
            phase_ = ATTO_CANARY_PROMOTED;
    }
    AttoDeployStatusV1 run(const AttoDeployRequestV1 &request, AttoDeployRoutingReceiptV1 &routing) {
        const bool canary = phase_ == ATTO_CANARY_RUNNING;
        if (request.kind == ATTO_DEPLOY_OP_CANARY_CANCEL || request.kind == ATTO_DEPLOY_OP_CANARY_CONTINUE) {
            if (!canary)
                return ATTO_DEPLOY_NO_CANDIDATE;
            if (request.kind == ATTO_DEPLOY_OP_CANARY_CANCEL) {
                roll_back();
                return ATTO_DEPLOY_OK;
            }
            if (request.expected_epoch != epoch_)
                return ATTO_DEPLOY_STALE_EPOCH;
            released_ = waiting_;
            return waiting_ ? ATTO_DEPLOY_OK : ATTO_DEPLOY_BUSY;
        }
        if (request.kind == ATTO_DEPLOY_OP_COMPARE)
            return refuse(ATTO_DEPLOY_INVALID_ARGUMENT, "the versions of saved actors cannot be compared");
        if (request.kind == ATTO_DEPLOY_OP_RESTORE)
            return refuse(ATTO_DEPLOY_INVALID_ARGUMENT, "saved actors keep no state from before an upgrade");
        if (canary)
            return refuse(ATTO_DEPLOY_BUSY, "a canary is running");
        switch (request.kind) {
        case ATTO_DEPLOY_OP_STAGE: return stage(request);
        case ATTO_DEPLOY_OP_SET_TRAFFIC: return traffic(request, routing);
        case ATTO_DEPLOY_OP_CANARY_START: return start_canary(request);
        case ATTO_DEPLOY_OP_PROMOTE: return request.expected_epoch == epoch_ ? promote() : ATTO_DEPLOY_STALE_EPOCH;
        case ATTO_DEPLOY_OP_ABORT: return request.expected_epoch == epoch_ ? abort() : ATTO_DEPLOY_STALE_EPOCH;
        default: return refuse(ATTO_DEPLOY_INVALID_ARGUMENT, "this operation is not known");
        }
    }
    static AttoDeployStatusV1 run(void *target, const AttoDeployRequestV1 *request, AttoDeployRoutingReceiptV1 *routing) {
        auto &deploy = self(target);
        const auto status = deploy.guarded(ATTO_DEPLOY_RESOURCE_LIMIT, [&] { return deploy.run(*request, *routing); });
        routing->routing_epoch = deploy.epoch_;
        routing->candidate_bps = deploy.bps_;
        routing->members = deploy.table_->shards();
        routing->on_candidate = deploy.share(deploy.bps_);
        return status;
    }
    static AttoDeployStatusV1 load(void *target, const char *path, const uint8_t sha256[32], const char *, AttoActorImageV1 **image, uint64_t *id) {
        auto &deploy = self(target);
        return deploy.guarded(ATTO_DEPLOY_RESOURCE_LIMIT, [&] {
            char text[65];
            atto_deploy_hex_v1(sha256, text);
            std::lock_guard<std::mutex> guard(deploy.host_.mutex);
            auto &context = deploy.host_.context;
            if (const auto status = upgrade_load(context, path, text, *id); status != ATTO_UPGRADE_OK)
                return static_cast<AttoDeployStatusV1>(status); // ATTO_UPGRADE_* has the same numbers
            const auto loaded = mail_image(context, *id);
            const auto type = context.mail_types.find(deploy.actor_);
            if (type == context.mail_types.end() || !loaded->find(type->second)) {
                (void)upgrade_unload(context, *id);
                return deploy.refuse(ATTO_DEPLOY_INVALID_ARTIFACT, "this version has no actor " + deploy.actor_);
            }
            *image = reinterpret_cast<AttoActorImageV1 *>(loaded.get());
            return ATTO_DEPLOY_OK;
        });
    }
    // The endpoint asks again on each poll while this is BUSY.
    static AttoDeployStatusV1 retire(void *target, AttoActorImageV1 *image) {
        auto &deploy = self(target);
        const auto id = reinterpret_cast<const MailImage *>(image)->id;
        try {
            if (deploy.table_ && (id == deploy.stable_ || id == deploy.candidate_ || !deploy.table_->forget(id)))
                return ATTO_DEPLOY_BUSY;
            std::lock_guard<std::mutex> guard(deploy.host_.mutex);
            return static_cast<AttoDeployStatusV1>(upgrade_unload(deploy.host_.context, id));
        } catch (const std::exception &) {
            return ATTO_DEPLOY_BUSY; // the file may be readable later
        }
    }
    // An earlier process tried this version. `retire` converts what it saved, as after an abort.
    static AttoDeployStatusV1 take_back(void *target, AttoActorImageV1 *image) {
        auto &deploy = self(target);
        return deploy.guarded(ATTO_DEPLOY_INCOMPATIBLE, [&] {
            deploy.table_->admit(id(image));
            return ATTO_DEPLOY_OK;
        });
    }
    static uint64_t epoch(void *target) { return self(target).epoch_; }
    static AttoDeployStatusV1 health(void *target, AttoDeployHealthReportV1 *out) {
        auto &deploy = self(target);
        *out = deploy.table_->health(deploy.share(deploy.bps_), deploy.candidate_, deploy.stable_);
        return ATTO_DEPLOY_OK;
    }
    static AttoDeployStatusV1 tick(void *target, uint64_t now, AttoCanaryReportV1 *out) {
        auto &deploy = self(target);
        const auto candidate = deploy.candidate_; // it has none after the last step
        const auto status = deploy.guarded(ATTO_DEPLOY_RESOURCE_LIMIT, [&] {
            deploy.advance_canary(now);
            return ATTO_DEPLOY_OK;
        });
        const auto seen = deploy.table_->evidence(candidate);
        *out = {};
        out->phase = deploy.phase_;
        out->step = deploy.step_;
        out->candidate_bps = deploy.bps_;
        out->on_candidate = deploy.share(deploy.bps_);
        out->samples = seen.saved - deploy.at_step_.saved;
        out->failures = seen.failed - deploy.at_start_.failed;
        out->routing_epoch = deploy.epoch_;
        out->waiting = deploy.phase_ == ATTO_CANARY_RUNNING && deploy.waiting_;
        return status;
    }
    static const uint8_t *code(void *target, int candidate) {
        auto &deploy = self(target);
        std::lock_guard<std::mutex> guard(deploy.host_.mutex);
        auto &context = deploy.host_.context;
        const auto image = mail_image(context, candidate ? deploy.candidate_ : deploy.stable_);
        return image ? code_digest(*image, context.mail_types.at(deploy.actor_)) : nullptr;
    }
    static const char *reason(void *target) { return self(target).reason_.c_str(); }
    static AttoDeployStatusV1 issue(void *target, AttoDeployOperationIdV1 *out) { return atto_deploy_receipts_issue_v1(&self(target).receipts_, out); }
    static AttoDeployStatusV1 submit(void *target, AttoDeployOperationIdV1 id, const AttoDeployRequestV1 *request, AttoDeployOperationReceiptV1 *out) {
        self(target).reason_.clear();
        return atto_deploy_receipts_submit_v1(&self(target).receipts_, id, request, run, target, out);
    }
    static AttoDeployStatusV1 status(void *target, AttoDeployOperationIdV1 id, AttoDeployOperationReceiptV1 *out) {
        self(target).reason_.clear();
        return atto_deploy_receipts_status_v1(&self(target).receipts_, id, out);
    }

  public:
    static constexpr AttoDeployTargetV1 operations{load, retire, epoch, health, tick, issue, submit, status, nullptr, reason, "shard", nullptr, code, nullptr, take_back};

    SavedDeploy(AttoSavedHostV1 &host, std::string actor) : host_(host), actor_(std::move(actor)) {
        if (atto_deploy_receipts_open_v1(&receipts_) != ATTO_DEPLOY_OK)
            throw saved::Error("no random number for the receipts of `atto deploy`");
    }
    SavedDeploy(const SavedDeploy &) = delete;
    SavedDeploy &operator=(const SavedDeploy &) = delete;
    void serve(AttoSavedTableV1 &table, uint64_t version) {
        table_ = &table;
        stable_ = version;
    }
    static uint64_t id(const AttoActorImageV1 *image) { return reinterpret_cast<const MailImage *>(image)->id; }
};
