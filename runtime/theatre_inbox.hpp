#pragma once
#include "theatre_store.hpp"
#include <limits>
#include <optional>

namespace atto::theatre {
// Trusted host API. Authenticate the tenant, operation and actor externally.
// One scope per database. All operations lock the same metadata row first.
struct Binding { std::string name; I actor, revision, tenant, ns; };
struct Head { I id, value, sequence, attempt; std::string phase; };

class Inbox {
    Store db;
    I tenant, ns, epoch = 0;
    static void validate(const std::string &s) {
        require(!s.empty() && s.size() <= 128 && s.front() >= 'a' && s.front() <= 'z'
            && s.back() != '.' && s.find("..") == std::string::npos, "invalid address");
        for (char c : s) require((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
                               || c == '.' || c == '_', "invalid address");
    }
    Row lock() {
        auto r = db.sql("SELECT tenant,ns,epoch,serial_no FROM theatre_v1 WHERE singleton=1"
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
            db.sql("UPDATE theatre_v1 SET serial_no=$1", {str(++serial)});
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
    Inbox(const std::string &location, I tenant_id, I namespace_id, bool provision=false)
        : db(location, provision), tenant(tenant_id), ns(namespace_id) {
        require(tenant > 0 && ns > 0, "invalid scope");
        if (provision) db.transaction([&] {
            db.sql("CREATE TABLE theatre_v1(singleton INTEGER PRIMARY KEY CHECK(singleton=1),"
                "tenant BIGINT NOT NULL,ns BIGINT NOT NULL,epoch BIGINT NOT NULL,serial_no BIGINT NOT NULL)");
            db.sql("CREATE TABLE theatre_actor(actor BIGINT PRIMARY KEY,kind INTEGER NOT NULL)");
            db.sql("CREATE TABLE theatre_name(alias TEXT PRIMARY KEY,actor BIGINT NOT NULL,"
                "revision BIGINT NOT NULL)");
            db.sql("CREATE TABLE theatre_mail(mid BIGINT PRIMARY KEY,actor BIGINT NOT NULL,"
                "alias TEXT NOT NULL,revision BIGINT NOT NULL,payload BIGINT NOT NULL,"
                "seq BIGINT UNIQUE NOT NULL,attempt BIGINT NOT NULL,phase TEXT NOT NULL "
                "CHECK(phase IN ('queued','started','uncertain','done')))");
            db.sql("CREATE INDEX theatre_fifo ON theatre_mail(actor,seq) WHERE phase<>'done'");
            db.sql("INSERT INTO theatre_v1 VALUES(1,$1,$2,0,0)", {str(tenant),str(ns)});
            return 0;
        });
        (void)observed_epoch();
    }
    I observed_epoch() { return db.transaction([&] { return number(lock()[2]); }); }
    I owner_epoch() const { return epoch; }
    I tenant_id() const { return tenant; }
    // Call only after Director has fenced the prior worker or confirmed it dead.
    void takeover(I expected) {
        epoch = db.transaction([&] {
            require(expected >= 0 && expected < std::numeric_limits<I>::max()
                    && number(lock()[2]) == expected, "lost takeover");
            db.sql("UPDATE theatre_v1 SET epoch=$1", {str(expected+1)});
            db.sql("UPDATE theatre_mail SET phase='uncertain' WHERE phase='started'");
            return expected+1;
        });
    }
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
    void register_actor(I actor, int kind) {
        require(actor > 0 && kind >= 0, "invalid actor");
        change([&](I) {
            require(number(db.sql("SELECT count(*) FROM theatre_actor").at(0).at(0)) < 32,
                    "native slot limit");
            db.sql("INSERT INTO theatre_actor VALUES($1,$2)", {str(actor),str(kind)});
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
            current(b);
            auto n = db.sql("SELECT count(*) FROM theatre_mail WHERE actor=$1 AND phase<>'done'",
                            {str(b.actor)});
            require(number(n.at(0).at(0)) < 128, "mailbox full");
            db.sql("INSERT INTO theatre_mail VALUES($1,$2,$3,$4,$5,$6,0,'queued')",
                {str(id),str(b.actor),b.name,str(b.revision),str(value),str(seq)});
            return seq;
        });
    }
    std::optional<Head> inspect(I actor) {
        return read([&] { (void)type_of(actor); return front(actor); });
    }
    std::optional<Head> start(I actor) {
        return change([&](I attempt) {
            (void)type_of(actor);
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
    void processed(I actor, const Head &h) { transition(actor,h,"started","done"); }
    void rejected_before_enqueue(I actor, const Head &h) { transition(actor,h,"started","queued"); }
    // Trusted reconciler must prove the outcome before releasing the head.
    void reconcile(I actor, const Head &h, bool committed) {
        transition(actor,h,"uncertain", committed ? "done" : "queued");
    }
};
} // namespace atto::theatre
