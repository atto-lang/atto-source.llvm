// `atto deploy` for general actors, included by AttoSourceActorUpgradeV1.inc.
//
// AttoDeployControlV1 owns the socket, the protocol and the store, and
// AttoActorDeployV1 the operation receipts. This file is what they act on: every
// actor type of the program is one cohort, made of its live actors and of those
// that are created later. All of it runs on the host thread.
class DeployType {
    OresSourceRootContextV1 &context_;
    std::string name_;
    size_t type_;
    std::shared_ptr<MailImage> stable_, candidate_; // no candidate most of the time
    MailLease keep_stable_, keep_candidate_;        // a type without actors needs its code as well
    uint64_t epoch_ = 1;
    uint64_t rollout_ = 0; // the generation of its rollout as this object left it
    uint32_t share_ = 0;   // of 10000
    uint64_t argument_ = 0; // what the candidate's actors are chosen by
    AttoDeployDrainPolicyV1 drain_ = ATTO_DEPLOY_DRAIN_DEFAULT; // for the actors that this deploy moves
    MailLosses before_; // what was lost before the last stage
    std::string arguments_; // the last answer of arguments()
    std::string reason_;    // why the last request was refused
    std::string field_;     // the last answer of comparison()
    ActorCanaries canary_;
    AttoDeployReceiptsV1 receipts_{};

    static DeployType &self(void *target) { return *static_cast<DeployType *>(target); }
    static AttoActorImageV1 *handle(const std::shared_ptr<MailImage> &image) {
        return reinterpret_cast<AttoActorImageV1 *>(image.get());
    }
    // ATTO_UPGRADE_* has the numbers of AttoDeployStatusV1.
    static AttoDeployStatusV1 deployed(int status) { return static_cast<AttoDeployStatusV1>(status); }
    // The callers are C, so nothing may be thrown through them.
    template <class Work> static AttoDeployStatusV1 guarded(Work work) noexcept {
        try {
            return work();
        } catch (const std::exception &) {
            return ATTO_DEPLOY_RESOURCE_LIMIT;
        }
    }
    // Which actors try a version follows from the version: the same ones in
    // every process, and others for the next version.
    static uint64_t salt(const MailImage &image) {
        uint64_t value = 0;
        if (image.sha256.size() == 64)
            (void)std::from_chars(image.sha256.data(), image.sha256.data() + 16, value, 16);
        return value;
    }
    AttoDeployStatusV1 route(const MailImage &stable, const MailImage &candidate, uint32_t share, RolloutMoves *moves = nullptr, const uint64_t *lose = nullptr) {
        return deployed(upgrade_rollout(context_, stable.id, candidate.id, share, salt(candidate), rollout_, name_, argument_, drain_, moves, false, lose));
    }
    bool canary_runs() const {
        const auto phase = canary_.view(type_).phase;
        return phase == ATTO_CANARY_RUNNING || phase == ATTO_CANARY_ROLLING_BACK;
    }
    void count(AttoDeployHealthReportV1 &out) const {
        out = {};
        std::lock_guard<std::mutex> guard(context_.mailbox_mutex);
        for (const auto &[id, actor] : context_.actors) {
            if (!actor.mail || actor.mail->type != type_ || actor.mail->life.ended() || actor.mail->stopping || actor.mail->life.given_up())
                continue;
            const auto &mail = *actor.mail;
            const bool chosen = candidate_ && rollout_chosen_locked(actor, salt(*candidate_), argument_, share_);
            // Faulty: receives failed since it was last moved, or it is not on
            // the code that it should run because its state could not migrate.
            const bool faulty = mail.faults || mail.route.image.get() != (chosen ? candidate_ : stable_).get();
            ++(chosen ? out.candidate_members : out.stable_members);
            (chosen ? out.candidate_unhealthy : out.stable_unhealthy) += faulty;
        }
    }
    MailLosses losses_locked() const {
        const auto found = context_.mail_losses.find(type_);
        return found == context_.mail_losses.end() ? MailLosses{} : found->second;
    }
    AttoDeployStatusV1 stage(const AttoDeployRequestV1 &request) {
        const auto image = mail_image(context_, request.candidate_id);
        if (!image || handle(image) != request.candidate)
            return ATTO_DEPLOY_INVALID_ARGUMENT;
        if (request.expected_epoch != epoch_)
            return ATTO_DEPLOY_STALE_EPOCH;
        if (candidate_)
            return ATTO_DEPLOY_BUSY;
        if (!key_argument_valid(*stable_, type_, request.key_argument))
            return ATTO_DEPLOY_INVALID_ARGUMENT;
        if (!mail_plan(*stable_, *image, type_))
            return ATTO_DEPLOY_INCOMPATIBLE;
        candidate_ = image;
        keep_candidate_ = MailLease(*image);
        argument_ = request.key_argument;
        drain_ = request.drain_policy;
        canary_ = {};
        std::lock_guard<std::mutex> guard(context_.mailbox_mutex);
        before_ = losses_locked();
        return ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 traffic(const AttoDeployRequestV1 &request, AttoDeployRoutingReceiptV1 &routing) {
        if (request.candidate_bps > ATTO_DEPLOY_BPS_TOTAL)
            return ATTO_DEPLOY_INVALID_ARGUMENT;
        if (request.expected_epoch != epoch_)
            return ATTO_DEPLOY_STALE_EPOCH;
        if (request.candidate_bps && !candidate_)
            return ATTO_DEPLOY_NO_CANDIDATE;
        if (candidate_) {
            RolloutMoves moves;
            if (const auto status = route(*stable_, *candidate_, request.candidate_bps, &moves); status != ATTO_DEPLOY_OK)
                return status;
            if (request.candidate_bps)
                stop_comparing();
            routing.moved_to_candidate = moves.to_candidate;
            routing.moved_to_stable = moves.to_stable;
        }
        share_ = request.candidate_bps;
        ++epoch_;
        return ATTO_DEPLOY_OK;
    }
    // Also possible after an abort or a canary: an actor whose state was carried back
    // keeps the one from before the upgrade until the stable code has proven itself.
    AttoDeployStatusV1 restore(const AttoDeployRequestV1 &request, AttoDeployRoutingReceiptV1 &routing) {
        if (request.expected_epoch != epoch_)
            return ATTO_DEPLOY_STALE_EPOCH;
        RolloutMoves moves;
        if (const auto status = route(*stable_, candidate_ ? *candidate_ : *stable_, 0, &moves, &request.lose_changes); status != ATTO_DEPLOY_OK)
            return refuse(status, std::move(moves.why));
        routing.moved_to_stable = moves.to_stable;
        routing.restored = moves.restored;
        routing.carried = moves.carried;
        share_ = 0;
        ++epoch_;
        return ATTO_DEPLOY_OK;
    }
    // An actor that failed to migrate is tried once more here.
    AttoDeployStatusV1 promote() {
        if (!candidate_)
            return ATTO_DEPLOY_NO_CANDIDATE;
        if (share_ != ATTO_DEPLOY_BPS_TOTAL)
            return ATTO_DEPLOY_BUSY;
        if (const auto status = route(*candidate_, *candidate_, 0); status != ATTO_DEPLOY_OK)
            return status;
        stable_ = std::move(candidate_);
        keep_stable_ = std::move(keep_candidate_);
        return settled();
    }
    AttoDeployStatusV1 abort() {
        if (!candidate_)
            return ATTO_DEPLOY_NO_CANDIDATE;
        if (share_)
            return ATTO_DEPLOY_BUSY;
        // The rollout keeps both of its images loaded.
        if (rollout_)
            if (const auto status = route(*stable_, *stable_, 0); status != ATTO_DEPLOY_OK)
                return status;
        return settled();
    }
    AttoDeployStatusV1 refuse(AttoDeployStatusV1 status, std::string why) {
        reason_ = std::move(why);
        return status;
    }
    // Every actor is still on the stable version, so what is compared with is
    // what all of them run.
    AttoDeployStatusV1 compare(const AttoDeployRequestV1 &request) {
        if (request.expected_epoch != epoch_)
            return ATTO_DEPLOY_STALE_EPOCH;
        if (!candidate_)
            return ATTO_DEPLOY_NO_CANDIDATE;
        if (share_)
            return refuse(ATTO_DEPLOY_BUSY, "actors run the new version already");
        std::string why;
        const auto status = mail_compare_start(context_, type_, *stable_, candidate_, request.compare_receives, request.compare_every, why);
        return status == ATTO_UPGRADE_OK ? ATTO_DEPLOY_OK : refuse(deployed(status), std::move(why));
    }
    // Once actors move to the new version there is nothing left to compare.
    void stop_comparing() { (void)mail_compare_stop(context_, type_); }
    AttoDeployStatusV1 settled() {
        stop_comparing();
        candidate_ = nullptr;
        keep_candidate_ = {};
        share_ = 0;
        argument_ = 0;
        drain_ = ATTO_DEPLOY_DRAIN_DEFAULT;
        ++epoch_;
        return ATTO_DEPLOY_OK;
    }
    // Takes over what the canary did to the rollout, and ends the deploy with it.
    AttoDeployStatusV1 follow_canary() {
        const auto view = canary_.view(type_);
        if (!candidate_ || view.phase == ATTO_CANARY_IDLE)
            return ATTO_DEPLOY_OK;
        epoch_ += view.generation - rollout_;
        rollout_ = view.generation;
        share_ = view.phase == ATTO_CANARY_ROLLED_BACK ? 0 : view.share;
        return view.phase == ATTO_CANARY_PROMOTED ? promote() : view.phase == ATTO_CANARY_ROLLED_BACK ? abort() : ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 start_canary(const AttoDeployRequestV1 &request) {
        constexpr uint64_t most_milliseconds = uint64_t{366} * 24 * 3600 * 1000;
        const auto &wanted = request.policy;
        CanaryPolicy policy;
        if (wanted.step_count > ATTO_CANARY_MAX_STEPS || wanted.max_ticks > most_milliseconds || wanted.healthy)
            return ATTO_DEPLOY_INVALID_ARGUMENT;
        policy.steps.assign(wanted.steps_bps, wanted.steps_bps + wanted.step_count);
        policy.samples = wanted.min_samples;
        policy.step_ns = wanted.max_ticks * 1000000;
        policy.failures = wanted.max_failures;
        policy.held = wanted.held;
        if (!canary_policy_valid(policy))
            return ATTO_DEPLOY_INVALID_ARGUMENT;
        if (canary_runs())
            return ATTO_DEPLOY_BUSY;
        if (request.expected_epoch != epoch_)
            return ATTO_DEPLOY_STALE_EPOCH;
        if (!candidate_)
            return ATTO_DEPLOY_NO_CANDIDATE;
        if (share_)
            return ATTO_DEPLOY_BUSY;
        auto generation = rollout_;
        const auto status = deployed(canary_.start(context_, stable_->id, candidate_->id, std::move(policy), salt(*candidate_), generation, name_, argument_, drain_));
        if (status != ATTO_DEPLOY_OK)
            return status;
        stop_comparing();
        return follow_canary();
    }
    AttoDeployStatusV1 continue_canary(uint64_t expected_epoch) {
        if (canary_.view(type_).phase != ATTO_CANARY_RUNNING)
            return ATTO_DEPLOY_NO_CANDIDATE;
        if (expected_epoch != epoch_)
            return ATTO_DEPLOY_STALE_EPOCH;
        return canary_.release(type_) ? ATTO_DEPLOY_OK : ATTO_DEPLOY_BUSY;
    }
    AttoDeployStatusV1 cancel_canary() {
        if (!canary_runs())
            return ATTO_DEPLOY_NO_CANDIDATE;
        uint64_t generation = 0;
        (void)canary_.cancel(context_, generation, name_);
        if (const auto status = follow_canary(); status != ATTO_DEPLOY_OK)
            return status;
        return canary_runs() ? ATTO_DEPLOY_ROLLBACK_UNAVAILABLE : ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 run(const AttoDeployRequestV1 &request, AttoDeployRoutingReceiptV1 &routing) {
        if (request.kind == ATTO_DEPLOY_OP_CANARY_START)
            return start_canary(request);
        if (request.kind == ATTO_DEPLOY_OP_CANARY_CANCEL)
            return cancel_canary();
        if (request.kind == ATTO_DEPLOY_OP_CANARY_CONTINUE)
            return continue_canary(request.expected_epoch);
        if (canary_runs())
            return ATTO_DEPLOY_BUSY;
        if (request.kind == ATTO_DEPLOY_OP_STAGE)
            return stage(request);
        if (request.kind == ATTO_DEPLOY_OP_SET_TRAFFIC)
            return traffic(request, routing);
        if (request.kind == ATTO_DEPLOY_OP_COMPARE)
            return compare(request);
        if (request.kind == ATTO_DEPLOY_OP_RESTORE)
            return restore(request, routing);
        if (request.expected_epoch != epoch_)
            return ATTO_DEPLOY_STALE_EPOCH;
        return request.kind == ATTO_DEPLOY_OP_PROMOTE ? promote() : abort();
    }
    static AttoDeployStatusV1 run(void *target, const AttoDeployRequestV1 *request, AttoDeployRoutingReceiptV1 *routing) {
        auto &type = self(target);
        const auto status = guarded([&] { return type.run(*request, *routing); });
        AttoDeployHealthReportV1 now;
        type.count(now);
        routing->routing_epoch = type.epoch_;
        routing->candidate_bps = type.share_;
        routing->members = now.stable_members + now.candidate_members;
        routing->on_candidate = now.candidate_members;
        return status;
    }
    static AttoDeployStatusV1 load(void *target, const char *path, const uint8_t sha256[32], const char *, AttoActorImageV1 **image,
                                   uint64_t *id) {
        auto &type = self(target);
        type.reason_.clear();
        return guarded([&] {
            char text[65];
            atto_deploy_hex_v1(sha256, text);
            if (const auto status = upgrade_load(type.context_, path, text, *id); status != ATTO_UPGRADE_OK)
                return deployed(status);
            const auto loaded = mail_image(type.context_, *id);
            if (!loaded->find(type.type_)) {
                (void)upgrade_unload(type.context_, *id);
                return ATTO_DEPLOY_INVALID_ARTIFACT;
            }
            *image = handle(loaded);
            return ATTO_DEPLOY_OK;
        });
    }
    static AttoDeployStatusV1 retire(void *target, AttoActorImageV1 *image) {
        return deployed(upgrade_unload(self(target).context_, reinterpret_cast<const MailImage *>(image)->id));
    }
    static uint64_t epoch(void *target) { return self(target).epoch_; }
    static AttoDeployStatusV1 health(void *target, AttoDeployHealthReportV1 *out) {
        self(target).count(*out);
        return ATTO_DEPLOY_OK;
    }
    static AttoDeployStatusV1 tick(void *target, uint64_t, AttoCanaryReportV1 *out) {
        auto &type = self(target);
        const auto status = guarded([&] {
            type.canary_.tick(type.context_);
            return type.follow_canary();
        });
        const auto view = type.canary_.view(type.type_);
        AttoDeployHealthReportV1 now;
        type.count(now);
        *out = {};
        // Not over before the deploy has ended with it; the next tick tries again.
        out->phase = type.candidate_ && view.phase == ATTO_CANARY_PROMOTED ? ATTO_CANARY_RUNNING
                     : type.candidate_ && view.phase == ATTO_CANARY_ROLLED_BACK ? ATTO_CANARY_ROLLING_BACK : view.phase;
        out->step = view.step;
        out->candidate_bps = type.share_;
        out->on_candidate = now.candidate_members;
        out->samples = view.samples;
        out->failures = view.failures;
        out->routing_epoch = type.epoch_;
        out->waiting = out->phase == ATTO_CANARY_RUNNING && view.waiting;
        return status;
    }
    static void drain(void *target, AttoDeployDrainReportV1 *out) {
        const auto &type = self(target);
        std::lock_guard<std::mutex> guard(type.context_.mailbox_mutex);
        const auto losses = type.losses_locked();
        *out = {0, losses.receives - type.before_.receives, losses.messages - type.before_.messages};
        for (const auto &[id, actor] : type.context_.actors) {
            // A reserved actor that has not been spawned changes when it is.
            if (!actor.mail || actor.mail->type != type.type_ || !actor.mail->life.spawned() || actor.mail->life.ended() || actor.mail->stopping || actor.mail->life.given_up())
                continue;
            out->draining += actor.mail->adopted != actor.mail->generation || actor.mail->unread;
        }
    }
    static const char *arguments(void *target) {
        auto &deploy = self(target);
        deploy.arguments_ = argument_list(*deploy.stable_, deploy.type_);
        return deploy.arguments_.c_str();
    }
    static const uint8_t *code(void *target, int candidate) {
        const auto &deploy = self(target);
        const auto &image = candidate ? deploy.candidate_ : deploy.stable_;
        return image ? code_digest(*image, deploy.type_) : nullptr;
    }
    static int comparison(void *target, AttoDeployComparisonV1 *out) {
        auto &deploy = self(target);
        std::lock_guard<std::mutex> guard(deploy.context_.mailbox_mutex);
        const auto found = deploy.context_.mail_comparisons.find(deploy.type_);
        if (found == deploy.context_.mail_comparisons.end())
            return 0;
        const auto &now = *found->second;
        deploy.field_ = now.first_state;
        *out = {now.wanted, now.same, now.state, now.messages, now.failed, now.repaired, now.left_out, deploy.field_.c_str()};
        return 1;
    }
    static const char *reason(void *target) { return self(target).reason_.c_str(); }
    static AttoDeployStatusV1 issue(void *target, AttoDeployOperationIdV1 *out) {
        return atto_deploy_receipts_issue_v1(&self(target).receipts_, out);
    }
    static AttoDeployStatusV1 submit(void *target, AttoDeployOperationIdV1 id, const AttoDeployRequestV1 *request,
                                     AttoDeployOperationReceiptV1 *out) {
        self(target).reason_.clear();
        return atto_deploy_receipts_submit_v1(&self(target).receipts_, id, request, run, target, out);
    }
    static AttoDeployStatusV1 status(void *target, AttoDeployOperationIdV1 id, AttoDeployOperationReceiptV1 *out) {
        self(target).reason_.clear();
        return atto_deploy_receipts_status_v1(&self(target).receipts_, id, out);
    }

  public:
    static constexpr AttoDeployTargetV1 operations{load, retire, epoch, health, tick, issue, submit, status, arguments, reason, nullptr, drain, code, comparison, nullptr};

    DeployType(OresSourceRootContextV1 &context, std::string name, size_t type)
        : context_(context), name_(std::move(name)), type_(type), stable_(context.mail_images.front()), keep_stable_(*stable_) {
        if (atto_deploy_receipts_open_v1(&receipts_) != ATTO_DEPLOY_OK)
            throw std::runtime_error("no random number for the actor deploy socket");
    }
    DeployType(const DeployType &) = delete;
    DeployType &operator=(const DeployType &) = delete;
    // Before main runs: the actors of this type start on a promoted version.
    bool begin_with(const AttoActorImageV1 *image) {
        for (const auto &loaded : context_.mail_images)
            if (handle(loaded) == image && route(*loaded, *loaded, 0) == ATTO_DEPLOY_OK) {
                stable_ = loaded;
                keep_stable_ = MailLease(*loaded);
                return true;
            }
        return false;
    }
};
class ActorDeploy {
    AttoDeployControlV1 *control_ = nullptr;
    std::vector<std::unique_ptr<DeployType>> types_;
    uint64_t confirm_ = 0; // when this start counts as a good one; 0: no store, or it has

    static std::string program_digest() {
#if defined(__APPLE__)
        uint32_t size = 0;
        (void)_NSGetExecutablePath(nullptr, &size);
        std::string path(size, '\0');
        const bool known = _NSGetExecutablePath(path.data(), &size) == 0;
#else
        const std::string path = "/proc/self/exe";
        const bool known = true;
#endif
        uint8_t digest[32];
        char text[65];
        if (!known || !atto_file_sha256_v1(path.c_str(), digest))
            throw std::runtime_error("--actor-store cannot read this program's own file");
        atto_deploy_hex_v1(digest, text);
        return text;
    }
    static void report(const OresSourceRootContextV1 &context, const std::string &text) {
        if (context.stdio[2] >= 0)
            (void)!::write(context.stdio[2], text.data(), text.size());
    }

  public:
    explicit ActorDeploy(OresSourceRootContextV1 &context) {
        const auto &config = context.config;
        if (!config.actor_deploy_service.empty()) {
            const auto status = atto_deploy_control_open_service_v1(config.actor_deploy_service.c_str(), &control_);
            if (status != ATTO_DEPLOY_OK)
                throw std::runtime_error(status == ATTO_DEPLOY_BUSY
                                             ? "--actor-control-service: another process holds the service's directory"
                                         : status == ATTO_DEPLOY_RESOURCE_LIMIT
                                             ? "--actor-control-service: cannot make the lock file or the socket in the service's directory"
                                             : "--actor-control-service needs a name of up to 48 characters (a-z, 0-9, '.', '_', '-'), and "
                                               "$ATTO_DEPLOY_DIR or /tmp/atto-deploy-UID must be a directory that only this user can enter");
        } else if (config.actor_deploy_socket.empty())
            return;
        else if (atto_deploy_control_open_v1(config.actor_deploy_socket.c_str(), &control_) != ATTO_DEPLOY_OK)
            throw std::runtime_error("--actor-control-socket needs an unused absolute path in a directory that only this user can enter");
        try {
            std::size_t line = 0;
            if (!config.actor_deploy_trust.empty() &&
                atto_deploy_control_trust_v1(control_, config.actor_deploy_trust.c_str(), &line) != ATTO_DEPLOY_OK)
                throw std::runtime_error("--actor-control-trust needs a file that only its owner can write, with 1 to " + std::to_string(ATTO_DEPLOY_TRUSTED_KEYS_MAX) +
                                         " lines \"p256 KEY NAME\"" + (line ? ": line " + std::to_string(line) + " is not one, or is one too many" : ""));
            if (const auto &program = *context.mail_images.front(); code_known(program))
                atto_deploy_control_main_code_v1(control_, program.code->main);
            const bool store = !config.actor_store.empty();
            if (store) {
                const auto status = atto_deploy_control_use_store_v1(control_, config.actor_store.c_str(), program_digest().c_str());
                if (status != ATTO_DEPLOY_OK)
                    throw std::runtime_error(status == ATTO_DEPLOY_BUSY ? "another process uses the --actor-store directory"
                                                                        : "--actor-store needs an absolute directory that only this user can enter");
                confirm_ = now_ns() + config.actor_confirm_ns;
            }
            for (const auto &[name, number] : std::map(context.mail_types)) {
                if (!context.mail_images.front()->find(number))
                    continue;
                types_.push_back(std::make_unique<DeployType>(context, name, number));
                auto *type = types_.back().get(); // outlives the endpoint
                AttoActorImageV1 *image = nullptr;
                if (store && (atto_deploy_control_restore_target_v1(control_, name.c_str(), name.c_str(), &DeployType::operations,
                                                                   type, &image) != ATTO_DEPLOY_OK ||
                              (image && !type->begin_with(image))))
                    report(context, "actor " + name + " starts on the program's own version: " +
                                        (atto_deploy_control_untrusted_v1(control_, name.c_str()) ? "no trusted key signed the stored one\n"
                                                                                                  : "its stored version is not usable\n"));
                if (atto_deploy_control_add_target_v1(control_, name.c_str(), name.c_str(), &DeployType::operations, type) !=
                    ATTO_DEPLOY_OK)
                    report(context, "actor " + name + " cannot be deployed to: 64 types at most, with names of up to 63 letters, digits, dots and _\n");
            }
        } catch (...) {
            (void)atto_deploy_control_close_v1(control_);
            throw;
        }
    }
    ActorDeploy(const ActorDeploy &) = delete;
    ActorDeploy &operator=(const ActorDeploy &) = delete;
    ~ActorDeploy() {
        if (control_)
            (void)atto_deploy_control_close_v1(control_);
    }
    void poll() {
        if (!control_)
            return;
        if (confirm_ && now_ns() >= confirm_)
            started();
        (void)atto_deploy_control_poll_v1(control_, 0);
    }
    // The stored versions may be used again at the next start.
    void started() {
        if (confirm_ && atto_deploy_control_started_v1(control_) == ATTO_DEPLOY_OK)
            confirm_ = 0;
    }
};
