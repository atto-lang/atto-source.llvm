/* What every target of `atto deploy` shares: image digests, who tries a version,
 * and operation receipts. AttoActorDeployV1.h declares it. Included by
 * AttoActorDeployV1.c, and by AttoDeployRulesV1.c for a library without actor
 * cohorts, such as libtenantvm. */
#include <stdint.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

#include "oreslang/runtime/AttoSha256V1.inc"

/* ---- routing ------------------------------------------------------------ */

uint64_t atto_deploy_text_key_v1(const char* text, size_t bytes) {
    uint8_t digest[32];
    uint64_t key = 0;
    Sha256 s;
    sha256_init(&s);
    if (bytes) sha256_update(&s, (const uint8_t*)text, bytes);
    sha256_final(&s, digest);
    for (int i = 0; i < 8; ++i) key = key << 8 | digest[i];
    return key;
}

uint32_t atto_deploy_bucket_v1(uint64_t salt, uint64_t key) {
    uint64_t z = (key ^ salt) + UINT64_C(0x9e3779b97f4a7c15);
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    z ^= z >> 31;
    return (uint32_t)(z % ATTO_DEPLOY_BPS_TOTAL);
}

static int64_t clamp_i64(uint64_t v) { return v > INT64_MAX ? INT64_MAX : (int64_t)v; }

/* ---- operation receipts ------------------------------------------------- */

/* Same rules as atto-common-source stdlib/core/deploy_receipt.atto. */
AttoReceiptAdmitV1 atto_receipt_admit_v1(int same_namespace, int64_t sequence, int64_t issued,
                                         int64_t high, int retained, int same_request) {
    if (!same_namespace) return ATTO_RECEIPT_UNKNOWN;
    if (sequence < 1 || sequence > issued) return ATTO_RECEIPT_INVALID;
    if (retained) return same_request ? ATTO_RECEIPT_REPLAY : ATTO_RECEIPT_CONFLICT;
    return sequence <= high ? ATTO_RECEIPT_EXPIRED : ATTO_RECEIPT_RUN;
}
int64_t atto_receipt_issue_v1(int64_t issued) { return issued < 0 || issued == INT64_MAX ? 0 : issued + 1; }
int64_t atto_receipt_slot_v1(int64_t sequence, int64_t capacity) {
    return sequence < 1 || capacity < 1 ? -1 : sequence % capacity;
}

/* Keep only what the kind uses, so ignored fields never cause a conflict. */
static int canonical_request(const AttoDeployRequestV1* in, AttoDeployRequestV1* out) {
    *out = (AttoDeployRequestV1){.kind = in->kind, .expected_epoch = in->expected_epoch};
    switch (in->kind) {
        case ATTO_DEPLOY_OP_STAGE:
            out->candidate = in->candidate;
            out->candidate_id = in->candidate_id;
            out->key_argument = in->key_argument;
            out->drain_policy = in->drain_policy;
            return 1;
        case ATTO_DEPLOY_OP_SET_TRAFFIC: out->candidate_bps = in->candidate_bps; return 1;
        case ATTO_DEPLOY_OP_PROMOTE:
        case ATTO_DEPLOY_OP_ABORT:
        case ATTO_DEPLOY_OP_CANARY_CONTINUE: return 1;
        case ATTO_DEPLOY_OP_CANARY_START:
            out->policy = in->policy;
            for (uint32_t i = in->policy.step_count; i < ATTO_CANARY_MAX_STEPS; ++i) out->policy.steps_bps[i] = 0;
            out->now = in->now;
            return 1;
        case ATTO_DEPLOY_OP_CANARY_CANCEL: out->expected_epoch = 0; return 1;
        case ATTO_DEPLOY_OP_COMPARE:
            out->compare_receives = in->compare_receives;
            out->compare_every = in->compare_every;
            return 1;
        case ATTO_DEPLOY_OP_RESTORE: out->lose_changes = in->lose_changes; return 1;
    }
    return 0;
}

/* Field by field: the structs have padding. */
static int same_request(const AttoDeployRequestV1* a, const AttoDeployRequestV1* b) {
    const AttoCanaryPolicyV1 *p = &a->policy, *q = &b->policy;
    return a->kind == b->kind && a->expected_epoch == b->expected_epoch
        && a->candidate == b->candidate && a->candidate_id == b->candidate_id && a->key_argument == b->key_argument
        && a->drain_policy == b->drain_policy
        && a->candidate_bps == b->candidate_bps && a->now == b->now
        && a->compare_receives == b->compare_receives && a->compare_every == b->compare_every
        && a->lose_changes == b->lose_changes
        && memcmp(p->steps_bps, q->steps_bps, sizeof p->steps_bps) == 0
        && p->step_count == q->step_count && p->min_samples == q->min_samples
        && p->max_ticks == q->max_ticks && p->max_failures == q->max_failures
        && p->healthy == q->healthy && p->context == q->context && p->held == q->held;
}

static AttoReceiptAdmitV1 look_up(const AttoDeployReceiptsV1* r, AttoDeployOperationIdV1 id,
                                  const AttoDeployRequestV1* request, int64_t* slot) {
    const int64_t sequence = clamp_i64(id.sequence);
    *slot = atto_receipt_slot_v1(sequence, ATTO_DEPLOY_RECEIPT_CAPACITY);
    const int retained = *slot >= 0 && r->kept[*slot].receipt.operation.sequence == id.sequence;
    return atto_receipt_admit_v1(id.namespace_id == r->namespace_id, sequence, r->issued, r->high, retained,
        retained && (!request || same_request(request, &r->kept[*slot].request)));
}

static AttoDeployStatusV1 refused(AttoReceiptAdmitV1 a) {
    return a == ATTO_RECEIPT_CONFLICT ? ATTO_DEPLOY_OPERATION_CONFLICT
         : a == ATTO_RECEIPT_EXPIRED ? ATTO_DEPLOY_RECEIPT_EXPIRED
         : a == ATTO_RECEIPT_UNKNOWN ? ATTO_DEPLOY_OUTCOME_UNKNOWN : ATTO_DEPLOY_INVALID_ARGUMENT;
}

AttoDeployStatusV1 atto_deploy_receipts_open_v1(AttoDeployReceiptsV1* r) {
    if (!r) return ATTO_DEPLOY_INVALID_ARGUMENT;
    memset(r, 0, sizeof *r);
    return getentropy(&r->namespace_id, sizeof r->namespace_id) == 0 && r->namespace_id
        ? ATTO_DEPLOY_OK : ATTO_DEPLOY_RESOURCE_LIMIT;
}

AttoDeployStatusV1 atto_deploy_receipts_issue_v1(AttoDeployReceiptsV1* r, AttoDeployOperationIdV1* out) {
    if (!r || !out) return ATTO_DEPLOY_INVALID_ARGUMENT;
    const int64_t next = atto_receipt_issue_v1(r->issued);
    if (next) r->issued = next;
    *out = (AttoDeployOperationIdV1){r->namespace_id, (uint64_t)next};
    return next ? ATTO_DEPLOY_OK : ATTO_DEPLOY_RESOURCE_LIMIT;
}

AttoDeployStatusV1 atto_deploy_receipts_submit_v1(
        AttoDeployReceiptsV1* r, AttoDeployOperationIdV1 id, const AttoDeployRequestV1* request,
        AttoDeployRunV1 run, void* target, AttoDeployOperationReceiptV1* out) {
    AttoDeployOperationReceiptV1 receipt = {0};
    AttoDeployRequestV1 wanted;
    if (out) *out = receipt;
    if (!r || !run || !request || !canonical_request(request, &wanted)) return ATTO_DEPLOY_INVALID_ARGUMENT;
    int64_t slot;
    const AttoReceiptAdmitV1 admit = look_up(r, id, &wanted, &slot);
    AttoDeployStatusV1 st;
    if (admit == ATTO_RECEIPT_RUN) {
        receipt.operation = id;
        receipt.kind = wanted.kind;
        st = receipt.status = run(target, &wanted, &receipt.routing);
        r->high = (int64_t)id.sequence;
        r->kept[slot].request = wanted;
        r->kept[slot].receipt = receipt;
    } else if (admit == ATTO_RECEIPT_REPLAY) {
        receipt = r->kept[slot].receipt;
        receipt.replayed = 1;
        st = receipt.status;
    } else {
        st = refused(admit);
    }
    if (out) *out = receipt;
    return st;
}

AttoDeployStatusV1 atto_deploy_receipts_status_v1(
        const AttoDeployReceiptsV1* r, AttoDeployOperationIdV1 id, AttoDeployOperationReceiptV1* out) {
    if (!r || !out) return ATTO_DEPLOY_INVALID_ARGUMENT;
    memset(out, 0, sizeof *out);
    int64_t slot;
    const AttoReceiptAdmitV1 admit = look_up(r, id, NULL, &slot);
    if (admit != ATTO_RECEIPT_REPLAY) return admit == ATTO_RECEIPT_RUN ? ATTO_DEPLOY_OUTCOME_UNKNOWN : refused(admit);
    *out = r->kept[slot].receipt;
    out->replayed = 1;
    return ATTO_DEPLOY_OK;
}
