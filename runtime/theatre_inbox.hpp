#pragma once
#include "theatre_store.hpp"
#include <limits>
#include <optional>

namespace atto::theatre {
// Trusted host API. Authenticate the tenant, operation and actor externally.
// One scope per database. All operations lock the same metadata row first.
struct Binding { std::string name; I actor, revision, tenant, ns; };
// Stable ABI descriptor encoded as lowercase hex. The trusted deployment
// selects a compatible executable. A descriptor is not an authorization token.
struct SeedActor { I id; std::vector<std::string> names; };
struct TurnImage { int kind; std::string layout; };
struct Head { I id, value, sequence, attempt; std::string phase; };

class Inbox {
    const std::optional<TurnImage> image;
    Store db;
    I tenant, ns, epoch = 0;
    static void validate(const std::string &s) {
        require(!s.empty() && s.size() <= 128 && s.front() >= 'a' && s.front() <= 'z'
            && s.back() != '.' && s.find("..") == std::string::npos, "invalid address");
        for (char c : s) require((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
                               || c == '.' || c == '_', "invalid address");
    }
    Row lock() {
        auto r = db.sql(std::string("SELECT tenant,ns,epoch,serial_no FROM ") +
                        (image ? "theatre_managed_v1" : "theatre_v1") + " WHERE singleton=1"
#ifdef ATTO_THEATRE_PG
                        " FOR UPDATE"
#endif
        );
        require(r.size() == 1 && number(r[0][0]) == tenant && number(r[0][1]) == ns,
                "wrong database scope");
        return r.front();
    }
    template<class F> auto read(F f) {
        return db.transaction([&] {
            require(epoch > 0 && number(lock()[2]) == epoch, "stale controller");
            return f();
        });
    }
    template<class F> auto change(F f) {
        return db.transaction([&] {
            auto meta = lock();
            require(epoch > 0 && number(meta[2]) == epoch, "stale controller");
            I serial = number(meta[3]);
            require(serial >= 0 && serial < std::numeric_limits<I>::max(), "sequence exhausted");
            db.sql(image ? "UPDATE theatre_managed_v1 SET serial_no=$1" : "UPDATE theatre_v1 SET serial_no=$1", {str(++serial)});
            return f(serial);
        });
    }
    I type_of(I actor) {
        auto rows = db.sql("SELECT kind FROM theatre_actor WHERE actor=$1", {str(actor)});
        require(rows.size() == 1, "unknown actor");
        return number(rows[0][0]);
    }
    Binding lookup(const std::string &name) {
        validate(name);
        auto rows = db.sql("SELECT actor,revision FROM theatre_name WHERE alias=$1", {name});
        require(rows.size() == 1, "unknown address");
        return {name, number(rows[0][0]), number(rows[0][1]), tenant, ns};
    }
    void current(const Binding &b) {
        require(b.tenant == tenant && b.ns == ns, "wrong binding scope");
        auto actual = lookup(b.name);
        require(actual.actor == b.actor && actual.revision == b.revision, "stale binding");
    }
    std::optional<Head> front(I actor) {
        auto rows = db.sql("SELECT mid,payload,seq,attempt,phase FROM theatre_mail "
            "WHERE actor=$1 AND phase<>'done' ORDER BY seq LIMIT 1", {str(actor)});
        if (rows.empty()) return {};
        auto &r = rows.front();
        return Head{number(r[0]), number(r[1]), number(r[2]), number(r[3]), r[4]};
    }
    void create_turn_tables() {
        db.sql("CREATE TABLE IF NOT EXISTS theatre_checkpoint(actor BIGINT PRIMARY KEY,"
               "scalar_value BIGINT NOT NULL,last_mid BIGINT NOT NULL)");
        db.sql("CREATE TABLE IF NOT EXISTS theatre_outbox(turn_no BIGINT NOT NULL,"
               "ordinal INTEGER NOT NULL,sender BIGINT NOT NULL,target BIGINT NOT NULL,"
               "alias TEXT NOT NULL,revision BIGINT NOT NULL,payload BIGINT NOT NULL,"
               "PRIMARY KEY(turn_no,ordinal))");
    }
    bool uses_turns(I actor) {
        return !db.sql("SELECT actor FROM theatre_checkpoint WHERE actor=$1",{str(actor)}).empty();
    }
    I state_of(I actor) {
        auto rows = db.sql("SELECT scalar_value FROM theatre_checkpoint WHERE actor=$1",
                           {str(actor)});
        require(!rows.empty(), "missing transactional handler");
        return number(rows.front().at(0));
    }
    void transition(I actor, const Head &h, const char *from, const char *to) {
        change([&](I) {
            auto live = front(actor);
            require(live && live->id == h.id && live->attempt == h.attempt &&
                    live->sequence == h.sequence && live->phase == from, "stale delivery");
            db.sql("UPDATE theatre_mail SET phase=$1 WHERE mid=$2", {to,str(h.id)});
            return 0;
        });
    }
public:
    // Provision is explicit. Recovery must never silently create an empty ledger.
    Inbox(const std::string &location, I tenant_id, I namespace_id, bool provision=false,
          std::optional<TurnImage> deployment = {},
          const std::vector<SeedActor> &seed = {})
        : image(std::move(deployment)), db(location, provision, image.has_value()), tenant(tenant_id), ns(namespace_id) {
        require(tenant > 0 && ns > 0, "invalid scope");
        if (image) {
            const auto &layout = image->layout;
            require(image->kind >= 0 && !layout.empty() && layout.size() <= 1024 &&
                    layout.size()%2 == 0 && layout.find_first_not_of("0123456789abcdef") ==
                    std::string::npos, "invalid image");
        }
        if (provision && image) require(!seed.empty() && seed.size() <= 32, "actor inventory required");
        else require(seed.empty(), "seed only for managed provisioning");
        if (provision) db.transaction([&] {
            // A legacy controller must never silently consume a managed ledger.
            db.sql(std::string("CREATE TABLE ") + (image ? "theatre_managed_v1" : "theatre_v1") +
                "(singleton INTEGER PRIMARY KEY CHECK(singleton=1),"
                "tenant BIGINT NOT NULL,ns BIGINT NOT NULL,epoch BIGINT NOT NULL,serial_no BIGINT NOT NULL)");
            db.sql("CREATE TABLE theatre_actor(actor BIGINT PRIMARY KEY,kind INTEGER NOT NULL)");
            db.sql("CREATE TABLE theatre_name(alias TEXT PRIMARY KEY,actor BIGINT NOT NULL,"
                "revision BIGINT NOT NULL)");
            db.sql("CREATE TABLE theatre_mail(mid BIGINT PRIMARY KEY,actor BIGINT NOT NULL,"
                "alias TEXT NOT NULL,revision BIGINT NOT NULL,payload BIGINT NOT NULL,"
                "seq BIGINT UNIQUE NOT NULL,attempt BIGINT NOT NULL,phase TEXT NOT NULL "
                "CHECK(phase IN ('queued','started','uncertain','done')))");
            db.sql("CREATE INDEX theatre_fifo ON theatre_mail(actor,seq) WHERE phase<>'done'");
            db.sql(image ? "INSERT INTO theatre_managed_v1 VALUES(1,$1,$2,0,0)" :
                           "INSERT INTO theatre_v1 VALUES(1,$1,$2,0,0)", {str(tenant),str(ns)});
            if (image) {
                create_turn_tables();
                I revision = 0;
                for (const auto &actor : seed) {
                    require(actor.id > 0, "invalid actor");
                    db.sql("INSERT INTO theatre_actor VALUES($1,$2)",{str(actor.id),str(image->kind)});
                    db.sql("INSERT INTO theatre_checkpoint VALUES($1,0,0)",{str(actor.id)});
                    for (const auto &name : actor.names) {
                        validate(name);
                        require(++revision <= 256, "address registry full");
                        db.sql("INSERT INTO theatre_name VALUES($1,$2,$3)",
                               {name,str(actor.id),str(revision)});
                    }
                }
                db.sql("UPDATE theatre_managed_v1 SET serial_no=$1",{str(revision)});
                db.sql("CREATE TABLE theatre_image(kind INTEGER NOT NULL,layout TEXT NOT NULL)");
                db.sql("INSERT INTO theatre_image VALUES($1,$2)",{str(image->kind),image->layout});
            }
            return 0;
        });
        const auto current_epoch = observed_epoch();
        if (image) claim(current_epoch);
    }
    I observed_epoch() { return db.transaction([&] { return number(lock()[2]); }); }
    I owner_epoch() const { return epoch; }
    I tenant_id() const { return tenant; }
    // Call only after Director has fenced the prior worker or confirmed it dead.
    void takeover(I expected) {
        require(!image, "managed director owns takeover");
        claim(expected);
    }
private:
    void claim(I expected) {
        epoch = db.transaction([&] {
            require(expected >= 0 && expected < std::numeric_limits<I>::max()
                    && number(lock()[2]) == expected, "lost takeover");
            if (!image) create_turn_tables();
            if (image) {
                // Never recreate missing outbox or checkpoint tables on recovery.
                (void)db.sql("SELECT turn_no,ordinal FROM theatre_outbox LIMIT 0");
                require(db.sql("SELECT kind,layout FROM theatre_image") ==
                        Rows{{str(image->kind),image->layout}}, "incompatible image");
                require(db.sql("SELECT a.actor FROM theatre_actor a LEFT JOIN theatre_checkpoint c "
                               "ON a.actor=c.actor WHERE c.actor IS NULL OR a.kind<>$1 LIMIT 1",
                               {str(image->kind)}).empty(), "incompatible inventory");
            }
            db.sql(image ? "UPDATE theatre_managed_v1 SET epoch=$1" :
                           "UPDATE theatre_v1 SET epoch=$1", {str(expected+1)});
            db.sql("UPDATE theatre_mail SET phase='uncertain' WHERE phase='started'");
            return expected+1;
        });
    }
public:
    std::vector<I> actors() {
        return read([&] {
            std::vector<I> result;
            for (auto &row : db.sql("SELECT actor FROM theatre_actor ORDER BY actor LIMIT 33")) {
                auto id = number(row[0]);
                require(id > 0, "invalid logical ID");
                result.push_back(id);
            }
            require(result.size() <= 32, "native slot limit");
            return result;
        });
    }
    void register_actor(I actor, int kind, std::optional<I> initial_state = {}) {
        require(actor > 0 && kind >= 0, "invalid actor");
        require(!image, "managed actor inventory is sealed");
        change([&](I) {
            require(number(db.sql("SELECT count(*) FROM theatre_actor").at(0).at(0)) < 32,
                    "native slot limit");
            db.sql("INSERT INTO theatre_actor VALUES($1,$2)", {str(actor),str(kind)});
            if (initial_state) db.sql("INSERT INTO theatre_checkpoint VALUES($1,$2,0)",
                                      {str(actor),str(*initial_state)});
            return 0;
        });
    }
    int kind(I actor) {
        auto n = read([&] { return type_of(actor); });
        require(n >= 0 && n <= INT32_MAX, "invalid kind");
        return static_cast<int>(n);
    }
    Binding bind(const std::string &name, I actor) {
        validate(name);
        return change([&](I rev) {
            (void)type_of(actor);
            require(number(db.sql("SELECT count(*) FROM theatre_name").at(0).at(0)) < 256,
                    "address registry full");
            db.sql("INSERT INTO theatre_name VALUES($1,$2,$3)", {name,str(actor),str(rev)});
            return Binding{name,actor,rev,tenant,ns};
        });
    }
    Binding resolve(const std::string &name) {
        return read([&] { return lookup(name); });
    }
    std::vector<Binding> addresses(I actor) {
        return read([&] {
            (void)type_of(actor);
            std::vector<Binding> result;
            for (auto &row : db.sql("SELECT alias,revision FROM theatre_name WHERE actor=$1 "
                                    "ORDER BY alias LIMIT 257", {str(actor)})) {
                validate(row[0]);
                result.push_back({row[0],actor,number(row[1]),tenant,ns});
            }
            require(result.size() <= 256, "corrupt address count");
            return result;
        });
    }
    void unbind(const Binding &b) {
        change([&](I) {
            current(b);
            db.sql("DELETE FROM theatre_name WHERE alias=$1", {b.name});
            return 0;
        });
    }
    Binding transfer_address(const Binding &b, I actor) {
        return change([&](I rev) {
            current(b);
            require(type_of(actor) == type_of(b.actor), "incompatible protocol");
            db.sql("UPDATE theatre_name SET actor=$1,revision=$2 WHERE alias=$3",
                   {str(actor),str(rev),b.name});
            return Binding{b.name,actor,rev,tenant,ns};
        });
    }
    // A positive caller-stable message ID is unique across this scope.
    // Exact retries retrieve the original admission even after address transfer.
    I admit(const Binding &b, I id, I value) {
        validate(b.name);
        return admit_target(b,id,value);
    }
    // Actor IDs are scoped and never recycled. An empty name and revision
    // zero are reserved for this route. They can never be supplied by admit().
    I admit_by_id(I actor, I id, I value) {
        require(actor > 0, "invalid actor");
        return admit_target({"",actor,0,tenant,ns},id,value);
    }
private:
    I admit_target(const Binding &b, I id, I value) {
        require(b.tenant == tenant && b.ns == ns, "wrong binding scope");
        require(id > 0, "invalid message ID");
        return change([&](I seq) {
            auto rows = db.sql("SELECT actor,alias,revision,payload,seq FROM theatre_mail "
                               "WHERE mid=$1", {str(id)});
            if (!rows.empty()) {
                auto &r = rows.front();
                require(number(r[0]) == b.actor && r[1] == b.name && number(r[2]) == b.revision
                        && number(r[3]) == value, "message ID conflict");
                return number(r[4]);
            }
            if (b.name.empty()) (void)type_of(b.actor);
            else current(b);
            auto n = db.sql("SELECT count(*) FROM theatre_mail WHERE actor=$1 AND phase<>'done'",
                            {str(b.actor)});
            require(number(n.at(0).at(0)) < 128, "mailbox full");
            db.sql("INSERT INTO theatre_mail VALUES($1,$2,$3,$4,$5,$6,0,'queued')",
                {str(id),str(b.actor),b.name,str(b.revision),str(value),str(seq)});
            return seq;
        });
    }
public:
    std::optional<Head> inspect(I actor) {
        return read([&] { (void)type_of(actor); return front(actor); });
    }
    std::optional<Head> start(I actor) {
        return change([&](I attempt) {
            (void)type_of(actor);
            require(!uses_turns(actor), "transactional handler required");
            auto h = front(actor);
            if (h) {
                require(h->phase == "queued", "blocked by unsettled head");
                db.sql("UPDATE theatre_mail SET phase='started',attempt=$1 WHERE mid=$2",
                       {str(attempt),str(h->id)});
                h->phase = "started";
                h->attempt = attempt;
            }
            return h;
        });
    }
    bool transactional(I actor) {
        return read([&] { return uses_turns(actor); });
    }
    struct OutboxFull : std::runtime_error { OutboxFull() : std::runtime_error("outbox full") {} };
    struct Output { Binding target; I payload; };
    struct Decision { I state; std::vector<Output> outputs; };

    I checkpoint(I actor) {
        return read([&] {
            (void)type_of(actor);
            return state_of(actor);
        });
    }

    // Only for deterministic handlers with no external effects. Do not call
    // start() first. The input stays queued until every write commits.
    template<class Decide> bool atomic_turn(I actor, Decide decide) {
        const I owner = epoch;
        auto snapshot = read([&] {
            (void)type_of(actor);
            return std::make_pair(front(actor),state_of(actor));
        });
        if (!snapshot.first) return false;
        const auto &h = *snapshot.first;
        require(h.phase == "queued", "blocked by unsettled head");
        const Decision result = decide(I(snapshot.second), I(h.value));
        require(result.outputs.size() <= 32, "too many outputs");
        return change([&](I serial) {
            auto live = front(actor);
            require(owner == epoch && live && live->phase == "queued" &&
                    live->sequence == h.sequence && live->attempt == h.attempt &&
                    live->id == h.id && live->value == h.value &&
                    state_of(actor) == snapshot.second, "stale turn");
            auto count = db.sql("SELECT count(*) FROM theatre_outbox WHERE sender=$1",
                                {str(actor)});
            if (number(count.at(0).at(0)) + I(result.outputs.size()) > 128) throw OutboxFull();
            db.sql("DELETE FROM theatre_checkpoint WHERE actor=$1", {str(actor)});
            db.sql("INSERT INTO theatre_checkpoint VALUES($1,$2,$3)",
                   {str(actor),str(result.state),str(h.id)});
            db.sql("UPDATE theatre_mail SET phase='done' WHERE mid=$1", {str(h.id)});
            I ordinal = 0;
            for (const auto &output : result.outputs) {
                const auto &b = output.target;
                current(b);
                db.sql("INSERT INTO theatre_outbox VALUES($1,$2,$3,$4,$5,$6,$7)",
                       {str(serial),str(ordinal++),str(actor),str(b.actor),b.name,
                        str(b.revision),str(output.payload)});
            }
            return true;
        });
    }

    // Within one ledger, enqueue and remove are atomic. A positive ID is
    // reserved for external admission. Negative IDs use unique relay serials.
    bool pending_for(I target) {
        return read([&] {
            return !db.sql("SELECT target FROM theatre_outbox WHERE target=$1 LIMIT 1",
                           {str(target)}).empty();
        });
    }
    bool relay_one(I target, bool fail_if_full=true) {
        return change([&](I serial) {
            (void)type_of(target);
            auto rows = db.sql("SELECT turn_no,ordinal,alias,revision,payload FROM theatre_outbox "
                               "WHERE target=$1 ORDER BY turn_no,ordinal LIMIT 1",{str(target)});
            if (rows.empty()) return false;
            const auto &r = rows.front();
            auto n = db.sql("SELECT count(*) FROM theatre_mail WHERE actor=$1 AND phase<>'done'",
                            {str(target)});
            if (number(n.at(0).at(0)) >= 128) {
                require(!fail_if_full, "mailbox full");
                return false;
            }
            db.sql("INSERT INTO theatre_mail VALUES($1,$2,$3,$4,$5,$6,0,'queued')",
                   {str(-serial),str(target),r[2],r[3],r[4],str(serial)});
            db.sql("DELETE FROM theatre_outbox WHERE turn_no=$1 AND ordinal=$2",{r[0],r[1]});
            return true;
        });
    }
    void processed(I actor, const Head &h) { transition(actor,h,"started","done"); }
    void rejected_before_enqueue(I actor, const Head &h) { transition(actor,h,"started","queued"); }
    // Trusted reconciler must prove the outcome before releasing the head.
    void reconcile(I actor, const Head &h, bool committed) {
        transition(actor,h,"uncertain", committed ? "done" : "queued");
    }
};
} // namespace atto::theatre
