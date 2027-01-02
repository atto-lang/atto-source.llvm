#pragma once
// Saved actors in one SQLite file, with the tables of atto-source.java
// (SqliteDurableActorStore) and atto-source.net (AttoSqliteActorStoreV1). Any of
// the three can continue an actor that another one saved.
//
// Every call blocks until the drive has the data. Several threads may use a Store: `save` lets
// those that write at once share a transaction.
// Owners in other processes may use the same file: each activation raises the
// actor's epoch, and after that an earlier owner can write nothing. `share` divides the
// shards of an actor type among them, by the rules of AttoDurableShardStoreV1.cs and
// SharedDurableActorStore.java. A process that does not call it for the time of its lease
// counts as dead. It may be alive, and slow. So the lease protects nothing: that is what
// the epochs are for. The shard's is checked when a key is activated, and the key's by
// every write.
//
// What is written to an actor is a check and then a write. Both run inside a
// Transaction, so several actors of one file can be checked first and then
// written together.
//
// A payload is dropped once its message is consumed or its output is delivered.
// The ID and the digest stay, because they recognize a repeat.
//
// Trusted host code. The host chooses the file.
#include "AttoSavedActorStateV1.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <initializer_list>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace atto::saved_actor_v1 {
/// `domain` is the namespace of the keys.
struct Address {
    std::string tenant, domain, actor, key;
};
/// State as it is stored.
struct Snapshot {
    std::string schema;
    std::int64_t version = 0;
    Bytes state;
};
/// A message with its delivery ID, or an output with its output ID.
struct Record {
    std::string id;
    Bytes payload;
};
/// The caller owns the key until someone activates it again.
struct Activation {
    std::int64_t epoch = 0;
    Snapshot saved;
    std::vector<Record> inbox;  // messages that have not run, oldest first
    std::vector<Record> outbox; // outputs without a receipt, oldest first
};
/// Actors that were saved with one state type, and the state of one of them.
struct SavedStates {
    std::string schema;
    std::int64_t actors = 0;
    Bytes sample;
};
/// Messages that wait and start with the same byte, and the greatest of them.
struct WaitingMessages {
    std::int64_t messages = 0;
    Bytes greatest;
};

/// The keys of one actor type.
struct ActorType {
    std::string_view tenant, domain, actor;
};
/// A process's hold on a shard. Every new hold of the shard has a greater epoch.
struct ShardClaim {
    std::uint32_t shard = 0;
    std::int64_t epoch = 0;
};
struct Shares {
    std::vector<ShardClaim> claims;     // the shards this process has now
    std::vector<std::uint32_t> surplus; // those of them that another process should get
    bool too_few = false;               // it should have more, but the others still hold them
};

class Store {
    static constexpr std::size_t max_payload = 16u << 20;
    static constexpr const char *key = "tenant=?1 AND workflow=?2 AND run=?3 AND node=?4";
    static constexpr const char *of_type = "tenant=?1 AND workflow=?2 AND run=?3";
    sqlite3 *db_ = nullptr;
    bool open_transaction_ = false;
    /// Whoever uses the connection has it, and a transaction has it to its end, so that
    /// nobody reads what is not committed.
    mutable std::recursive_mutex using_;

    struct Work {
        const std::function<void()> &run;
        std::optional<std::string> failure;
        bool done = false, leads = false;
        std::condition_variable turn; // one of the two is true
    };
    static constexpr std::size_t most_works_at_once = 64;
    std::mutex queue_; // of the next two. Taken before `using_`, and not kept
    std::deque<Work *> works_;
    bool working_ = false;

    [[noreturn]] void fail(const char *step) const {
        throw Error(std::string("saved actor store, ") + step + ": " + (db_ ? sqlite3_errmsg(db_) : "out of memory"));
    }
    static const Bytes &checked(const Bytes &bytes) {
        if (bytes.size() > max_payload)
            throw Error("a saved payload is larger than 16 MiB");
        return bytes;
    }

    class Statement {
        const Store &store_;
        std::lock_guard<std::recursive_mutex> using_;
        sqlite3_stmt *statement_ = nullptr;
        int next_ = 1;

      public:
        Statement(const Store &store, const std::string &sql) : store_(store), using_(store.using_) {
            if (sqlite3_prepare_v2(store.db_, sql.c_str(), -1, &statement_, nullptr) != SQLITE_OK)
                store.fail("prepare");
        }
        Statement(const Store &store, const std::string &sql, const Address &at) : Statement(store, sql) {
            add(at.tenant).add(at.domain).add(at.actor).add(at.key);
        }
        Statement(const Store &store, const std::string &sql, const ActorType &type) : Statement(store, sql) {
            add(type.tenant).add(type.domain).add(type.actor);
        }
        Statement(const Statement &) = delete;
        Statement &operator=(const Statement &) = delete;
        ~Statement() { sqlite3_finalize(statement_); }

        Statement &add(std::int64_t value) {
            if (sqlite3_bind_int64(statement_, next_++, value) != SQLITE_OK)
                store_.fail("bind");
            return *this;
        }
        Statement &add(std::string_view text) {
            if (text.size() > INT_MAX || sqlite3_bind_text(statement_, next_++, text.empty() ? "" : text.data(), static_cast<int>(text.size()), SQLITE_TRANSIENT) != SQLITE_OK)
                store_.fail("bind");
            return *this;
        }
        Statement &add(const Bytes &bytes) {
            // A null pointer would bind NULL, also for no bytes.
            if (sqlite3_bind_blob(statement_, next_++, bytes.empty() ? static_cast<const void *>("") : bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT) != SQLITE_OK)
                store_.fail("bind");
            return *this;
        }
        /// False when there is no other row.
        bool step() {
            const int status = sqlite3_step(statement_);
            if (status != SQLITE_ROW && status != SQLITE_DONE)
                store_.fail("step");
            return status == SQLITE_ROW;
        }
        /// Runs it and says how many rows it changed.
        int change() {
            while (step())
                ;
            return sqlite3_changes(store_.db_);
        }
        std::int64_t number(int column) const { return sqlite3_column_int64(statement_, column); }
        Bytes bytes(int column) const {
            const auto *const data = static_cast<const std::uint8_t *>(sqlite3_column_blob(statement_, column)); // before its length
            return data ? Bytes(data, data + sqlite3_column_bytes(statement_, column)) : Bytes{};
        }
        std::string text(int column) const {
            const auto found = bytes(column);
            return {found.begin(), found.end()};
        }
    };

    /// Each in its own savepoint. Sets the failures.
    void together(const std::vector<Work *> &group) {
        const bool alone = group.size() == 1;
        try {
            Transaction saving(*this);
            for (auto *work : group) {
                if (!alone)
                    run("SAVEPOINT one");
                try {
                    work->run();
                } catch (const std::exception &failure) {
                    work->failure = failure.what();
                    if (alone || sqlite3_get_autocommit(db_)) // a full disk, for example, ends the whole transaction
                        throw;
                    run("ROLLBACK TO one");
                }
                if (!alone)
                    run("RELEASE one");
            }
            saving.commit();
        } catch (const std::exception &failure) {
            for (auto *work : group)
                if (!work->failure)
                    work->failure = failure.what();
        }
    }
    /// Another connection is writing. SQLite's own waits grow to 100 ms. A process that saves
    /// one message after the other leaves the file free for much less than that in between, so
    /// the others would hardly ever get it. This gives up after about 30 seconds.
    static int wait(void *, int times) {
        if (times >= 25'000)
            return 0;
        sqlite3_sleep(1);
        return 1;
    }
    void run(const std::string &sql) { (void)Statement(*this, sql).change(); }
    /// A new file gets its write-ahead log. While another process does the same, SQLite
    /// says that the file is locked and does not ask `wait`, so this does.
    void use_log() {
        for (int times = 0;; ++times) {
            sqlite3_stmt *statement = nullptr;
            auto status = sqlite3_prepare_v2(db_, "PRAGMA journal_mode=WAL", -1, &statement, nullptr);
            if (status == SQLITE_OK)
                status = sqlite3_step(statement);
            const auto *const mode = status == SQLITE_ROW ? reinterpret_cast<const char *>(sqlite3_column_text(statement, 0)) : nullptr;
            const bool on = mode && std::string_view(mode) == "wal";
            sqlite3_finalize(statement);
            if (on)
                return;
            if (status == SQLITE_ROW)
                throw Error("saved actor store: this file cannot have a write-ahead log");
            if ((status & 0xff) != SQLITE_BUSY || !wait(nullptr, times))
                fail("write-ahead log");
        }
    }
    void in_transaction() const {
        if (!open_transaction_)
            throw Error("saved actor store: this needs a transaction");
    }
    std::vector<Record> records(const std::string &sql, const Address &at, std::int64_t limit) const {
        std::vector<Record> found;
        Statement query(*this, sql, at);
        query.add(limit);
        while (query.step())
            found.push_back({query.text(0), query.bytes(1)});
        return found;
    }
    std::vector<Record> inbox(const Address &at, std::int64_t limit) const {
        return records(std::string("SELECT delivery_id,payload FROM durable_inbox WHERE ") + key + " AND consumed=0 ORDER BY sequence LIMIT ?5", at, limit);
    }
    void replace(const Address &at, const Snapshot &next, std::string_view was) {
        if (Statement(*this, std::string("UPDATE durable_actors SET state_version=?5, state=?6, state_sha256=?7, code_generation=?8 WHERE ") + key + " AND state_version=?5-1 AND code_generation=?9", at)
                .add(next.version).add(checked(next.state)).add(sha256_hex(next.state)).add(next.schema).add(was).change() != 1)
            throw Error("the saved state is not the one that was read");
    }

  public:
    /// From here to `commit` everything is one transaction. Without `commit` all of
    /// it is undone. A failed `commit` may have happened all the same.
    class Transaction {
        Store &store_;
        std::lock_guard<std::recursive_mutex> using_;

      public:
        explicit Transaction(Store &store) : store_(store), using_(store.using_) {
            if (store.open_transaction_)
                throw Error("saved actor store: a transaction is open already");
            store.run("BEGIN IMMEDIATE");
            store.open_transaction_ = true;
        }
        Transaction(const Transaction &) = delete;
        Transaction &operator=(const Transaction &) = delete;
        void commit() {
            store_.in_transaction();
            store_.run("COMMIT");
            store_.open_transaction_ = false;
        }
        ~Transaction() {
            // Some failures end the transaction themselves.
            if (store_.open_transaction_ && !sqlite3_get_autocommit(store_.db_))
                (void)sqlite3_exec(store_.db_, "ROLLBACK", nullptr, nullptr, nullptr);
            store_.open_transaction_ = false;
        }
    };

    /// Runs `run` in a transaction and returns when the drive has it. It may run on another
    /// thread. Callers that wait for each other share one transaction, since each commit takes
    /// as long as the drive needs, whatever is in it: while one thread commits, others queue
    /// here, and then the first of them runs all. One that throws is undone without the
    /// others. If the commit fails, all of them fail, and it may have happened all the same.
    void save(const std::function<void()> &run) {
        Work mine{run, {}, false, false, {}};
        std::unique_lock<std::mutex> lock(queue_);
        works_.push_back(&mine);
        if (working_)
            mine.turn.wait(lock, [&] { return mine.done || mine.leads; });
        if (!mine.done) {
            working_ = true;
            const auto count = static_cast<std::ptrdiff_t>(std::min(works_.size(), most_works_at_once));
            const std::vector<Work *> group(works_.begin(), works_.begin() + count);
            works_.erase(works_.begin(), works_.begin() + count);
            lock.unlock();
            together(group);
            lock.lock();
            for (auto *work : group) {
                work->done = true;
                work->turn.notify_one(); // with the lock, as it is gone once its thread has seen this
            }
            if (works_.empty())
                working_ = false;
            else {
                works_.front()->leads = true;
                works_.front()->turn.notify_one();
            }
        }
        if (mine.failure)
            throw Error(*mine.failure);
    }

    explicit Store(const std::string &file) {
        try {
            if (sqlite3_open_v2(file.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK)
                fail("open");
            if (sqlite3_busy_handler(db_, wait, nullptr) != SQLITE_OK)
                fail("busy handler");
            use_log();
            run("PRAGMA synchronous=FULL");
            run("PRAGMA fullfsync=ON"); // macOS: a plain fsync may stay in the drive's cache
            run("PRAGMA foreign_keys=ON");
            const std::string columns = "tenant TEXT NOT NULL, workflow TEXT NOT NULL, run TEXT NOT NULL, node TEXT NOT NULL, ";
            const std::string actor = "FOREIGN KEY(tenant, workflow, run, node) REFERENCES durable_actors(tenant, workflow, run, node))";
            run("CREATE TABLE IF NOT EXISTS durable_actors ( " + columns +
                "epoch INTEGER NOT NULL DEFAULT 0 CHECK(epoch >= 0), active INTEGER NOT NULL DEFAULT 0 CHECK(active IN (0,1)), "
                "format_version INTEGER NOT NULL, schema_version INTEGER NOT NULL, code_generation TEXT NOT NULL, "
                "state_version INTEGER NOT NULL CHECK(state_version >= 0), state BLOB NOT NULL, state_sha256 TEXT NOT NULL, "
                "PRIMARY KEY(tenant, workflow, run, node))");
            run("CREATE TABLE IF NOT EXISTS durable_inbox ( sequence INTEGER PRIMARY KEY AUTOINCREMENT, " + columns +
                "delivery_id TEXT NOT NULL, payload BLOB NOT NULL, payload_sha256 TEXT NOT NULL, "
                "consumed INTEGER NOT NULL DEFAULT 0 CHECK(consumed IN (0,1)), "
                "UNIQUE(tenant, workflow, run, node, delivery_id), " + actor);
            run("CREATE INDEX IF NOT EXISTS durable_inbox_pending ON durable_inbox(tenant, workflow, run, node, sequence) WHERE consumed=0");
            run("CREATE TABLE IF NOT EXISTS durable_outbox ( sequence INTEGER PRIMARY KEY AUTOINCREMENT, " + columns +
                "intent_id TEXT NOT NULL, idempotency_key TEXT NOT NULL, payload BLOB NOT NULL, receipt_id TEXT, "
                "UNIQUE(tenant, workflow, run, node, intent_id), UNIQUE(tenant, workflow, run, node, idempotency_key), " + actor);
            run("CREATE INDEX IF NOT EXISTS durable_outbox_pending ON durable_outbox(tenant, workflow, run, node, sequence) WHERE receipt_id IS NULL");
            // At this time the newest message had this number. So numbers tell how old a message is.
            run("CREATE TABLE IF NOT EXISTS durable_inbox_times ( at_ms INTEGER PRIMARY KEY, sequence INTEGER NOT NULL)");
            const std::string type = "tenant TEXT NOT NULL, workflow TEXT NOT NULL, run TEXT NOT NULL, ";
            run("CREATE TABLE IF NOT EXISTS durable_processes ( " + type +
                "process TEXT NOT NULL, shards INTEGER NOT NULL, until_ms INTEGER NOT NULL, lease_ms INTEGER NOT NULL, "
                "PRIMARY KEY(tenant, workflow, run, process))");
            run("CREATE TABLE IF NOT EXISTS durable_shards ( " + type +
                "shard INTEGER NOT NULL, owner TEXT NOT NULL, epoch INTEGER NOT NULL CHECK(epoch > 0), "
                "PRIMARY KEY(tenant, workflow, run, shard))");
            run("CREATE TABLE IF NOT EXISTS durable_state_schemas ( code_generation TEXT PRIMARY KEY, descriptor TEXT NOT NULL)");
        } catch (...) {
            sqlite3_close_v2(db_);
            throw;
        }
    }
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;
    ~Store() { sqlite3_close_v2(db_); }

    // Reading. These need no transaction.
    bool exists(const Address &at) const { return Statement(*this, std::string("SELECT 1 FROM durable_actors WHERE ") + key, at).step(); }
    /// What `describe` kept for a schema.
    std::optional<std::string> description(std::string_view schema) const {
        Statement query(*this, "SELECT descriptor FROM durable_state_schemas WHERE code_generation=?1");
        query.add(schema);
        return query.step() ? std::optional(query.text(0)) : std::nullopt;
    }
    std::vector<SavedStates> saved_states(std::string_view tenant, std::string_view domain, std::string_view actor) const {
        Statement query(*this, "SELECT a.code_generation, g.actors, a.state FROM durable_actors a JOIN ("
                               "SELECT max(rowid) AS id, count(*) AS actors FROM durable_actors WHERE tenant=?1 AND workflow=?2 AND run=?3 "
                               "GROUP BY code_generation) g ON a.rowid=g.id ORDER BY a.code_generation");
        query.add(tenant).add(domain).add(actor);
        std::vector<SavedStates> found;
        while (query.step())
            found.push_back({query.text(0), query.number(1), query.bytes(2)});
        return found;
    }
    std::vector<WaitingMessages> waiting_messages(std::string_view tenant, std::string_view domain, std::string_view actor) const {
        Statement query(*this, "SELECT count(*), max(payload) FROM durable_inbox WHERE tenant=?1 AND workflow=?2 AND run=?3 AND consumed=0 "
                               "GROUP BY substr(payload,1,1) ORDER BY substr(payload,1,1)");
        query.add(tenant).add(domain).add(actor);
        std::vector<WaitingMessages> found;
        while (query.step())
            found.push_back({query.number(0), query.bytes(1)});
        return found;
    }
    /// What waits for all actors of this type: messages to run, and outputs to deliver.
    std::pair<std::uint64_t, std::uint64_t> backlog(const ActorType &type) const {
        const std::string of = " WHERE tenant=?1 AND workflow=?2 AND run=?3 AND ";
        Statement query(*this, "SELECT (SELECT count(*) FROM durable_inbox" + of + "consumed=0), (SELECT count(*) FROM durable_outbox" + of + "receipt_id IS NULL)");
        query.add(type.tenant).add(type.domain).add(type.actor);
        (void)query.step();
        return {static_cast<std::uint64_t>(query.number(0)), static_cast<std::uint64_t>(query.number(1))};
    }
    /// Up to `limit` keys after `after`, in order, that were saved with another schema.
    std::vector<std::string> saved_by_others(std::string_view tenant, std::string_view domain, std::string_view actor,
                                             std::string_view schema, std::string_view after, std::int64_t limit) const {
        Statement query(*this, "SELECT node FROM durable_actors WHERE tenant=?1 AND workflow=?2 AND run=?3 AND node>?4 AND code_generation<>?5 ORDER BY node LIMIT ?6");
        query.add(tenant).add(domain).add(actor).add(after).add(schema).add(limit);
        std::vector<std::string> found;
        while (query.step())
            found.push_back(query.text(0));
        return found;
    }

    // Checks. They throw, and change nothing.
    void check_owner(const Address &at, std::int64_t epoch) const {
        in_transaction();
        if (!Statement(*this, std::string("SELECT 1 FROM durable_actors WHERE ") + key + " AND epoch=?5 AND active=1", at).add(epoch).step())
            throw Error("epoch " + std::to_string(epoch) + " no longer owns " + at.key);
    }
    /// The caller may consume `message` and then save state number `version`.
    void check_turn(const Address &at, std::int64_t epoch, std::string_view message, std::int64_t version, std::string_view schema) const {
        check_owner(at, epoch);
        const auto oldest = inbox(at, 1);
        if (oldest.empty() || oldest[0].id != message)
            throw Error("not the oldest message that waits: " + std::string(message));
        Statement saved(*this, std::string("SELECT 1 FROM durable_actors WHERE ") + key + " AND state_version=?5-1 AND code_generation=?6", at);
        if (!saved.add(version).add(schema).step())
            throw Error("the saved state is not the one that was read");
    }

    // Writing.
    /// Keeps the fields of a state type, for a later version that converts it.
    void describe(const State &type) {
        in_transaction();
        (void)Statement(*this, "INSERT OR IGNORE INTO durable_state_schemas (code_generation,descriptor) VALUES (?1,?2)").add(type.schema).add(type.descriptor).change();
    }
    /// The first state of a key. False if it has one, which then stands.
    bool bootstrap(const Address &at, std::string_view schema, const Bytes &state) {
        in_transaction();
        return Statement(*this, "INSERT OR IGNORE INTO durable_actors (tenant,workflow,run,node,format_version,schema_version,code_generation,state_version,state,state_sha256) "
                                "VALUES (?1,?2,?3,?4,0,0,?5,0,?6,?7)", at).add(schema).add(checked(state)).add(sha256_hex(state)).change() == 1;
    }
    /// False for a repeat. The same ID with other contents throws.
    bool enqueue(const Address &at, const Record &message) {
        in_transaction();
        const auto digest = sha256_hex(checked(message.payload));
        if (Statement(*this, "INSERT INTO durable_inbox (tenant,workflow,run,node,delivery_id,payload,payload_sha256) VALUES (?1,?2,?3,?4,?5,?6,?7) "
                             "ON CONFLICT(tenant,workflow,run,node,delivery_id) DO NOTHING", at).add(message.id).add(message.payload).add(digest).change() == 1)
            return true;
        Statement first(*this, std::string("SELECT payload_sha256 FROM durable_inbox WHERE ") + key + " AND delivery_id=?5", at);
        if (first.add(message.id).step() && first.text(0) == digest)
            return false;
        throw Error("this message ID was used with other contents: " + message.id);
    }
    /// Become the key's owner.
    Activation activate(const Address &at) {
        in_transaction();
        if (Statement(*this, std::string("UPDATE durable_actors SET active=1, epoch=epoch+1 WHERE ") + key + " AND epoch < 9223372036854775807", at).change() != 1)
            throw Error("this key has no saved actor, or its epochs are used up");
        Activation found;
        std::string digest;
        {
            Statement row(*this, std::string("SELECT epoch,format_version,schema_version,code_generation,state_version,state,state_sha256 FROM durable_actors WHERE ") + key, at);
            if (!row.step() || row.number(1) || row.number(2))
                throw Error("the actor was saved in an unknown format");
            found.epoch = row.number(0);
            found.saved = {row.text(3), row.number(4), row.bytes(5)};
            digest = row.text(6);
        }
        if (sha256_hex(found.saved.state) != digest)
            throw Error("the saved state is damaged: its checksum does not match");
        found.inbox = inbox(at, -1);
        found.outbox = records(std::string("SELECT intent_id,payload FROM durable_outbox WHERE ") + key + " AND receipt_id IS NULL ORDER BY sequence LIMIT ?5", at, -1);
        return found;
    }
    /// The message, the next state and the outputs, after `check_turn`. `was` is the
    /// schema of the state that is replaced.
    void save_turn(const Address &at, std::string_view message, const Snapshot &next, std::string_view was, const std::vector<Record> &outputs) {
        in_transaction();
        if (Statement(*this, std::string("UPDATE durable_inbox SET consumed=1, payload=x'' WHERE ") + key + " AND delivery_id=?5 AND consumed=0", at).add(message).change() != 1)
            throw Error("this message does not wait: " + std::string(message));
        replace(at, next, was);
        for (const auto &output : outputs)
            (void)Statement(*this, "INSERT INTO durable_outbox (tenant,workflow,run,node,intent_id,idempotency_key,payload) VALUES (?1,?2,?3,?4,?5,?5,?6)", at).add(output.id).add(checked(output.payload)).change();
    }
    /// The same state in another schema, without a message. After `check_owner`.
    void convert(const Address &at, const Snapshot &next, std::string_view was) {
        in_transaction();
        replace(at, next, was);
    }
    /// The output was delivered. After `check_owner`.
    void acknowledge(const Address &at, std::string_view output) {
        in_transaction();
        if (Statement(*this, std::string("UPDATE durable_outbox SET receipt_id='delivered', payload=x'' WHERE ") + key + " AND intent_id=?5 AND receipt_id IS NULL", at).add(output).change() != 1)
            throw Error("no output waits for a receipt: " + std::string(output));
    }

    // Sharing.
    /// Says that this process is alive, gives back shards, and takes free ones up to its part:
    /// each process gets the same number, or one more. `process` is another one for each start.
    /// Throws if a live process has divided the keys into another number of shards.
    Shares share(const ActorType &type, std::string_view process, std::uint32_t shards, std::int64_t now_ms, std::int64_t lease_ms,
                 const std::vector<std::uint32_t> &give) {
        in_transaction();
        // A lease that ends later than it can was made before the clock was set back.
        (void)Statement(*this, std::string("DELETE FROM durable_processes WHERE ") + of_type + " AND (until_ms<=?4 OR until_ms>?4+lease_ms)", type).add(now_ms).change();
        (void)Statement(*this, "INSERT OR REPLACE INTO durable_processes (tenant,workflow,run,process,shards,until_ms,lease_ms) VALUES (?1,?2,?3,?4,?5,?6,?7)", type)
            .add(process).add(std::int64_t{shards}).add(now_ms + lease_ms).add(lease_ms).change();
        std::map<std::string, std::uint32_t, std::less<>> live; // and its place among them
        {
            Statement query(*this, std::string("SELECT process,shards FROM durable_processes WHERE ") + of_type + " ORDER BY process", type);
            while (query.step()) {
                if (query.number(1) != shards)
                    throw Error("process " + query.text(0) + " divides the keys of " + std::string(type.actor) + " into " +
                                std::to_string(query.number(1)) + " shards, not " + std::to_string(shards));
                live.emplace(query.text(0), static_cast<std::uint32_t>(live.size()));
            }
        }
        for (const auto shard : give)
            (void)Statement(*this, std::string("UPDATE durable_shards SET owner='' WHERE ") + of_type + " AND shard=?4 AND owner=?5", type).add(std::int64_t{shard}).add(process).change();

        const auto count = static_cast<std::uint32_t>(live.size());
        const auto part = shards / count + (live.find(process)->second < shards % count);
        Shares out;
        std::vector<ShardClaim> free;
        {
            std::vector<std::int64_t> epochs(shards);
            std::vector<bool> held(shards);
            Statement query(*this, std::string("SELECT shard,owner,epoch FROM durable_shards WHERE ") + of_type + " ORDER BY shard", type);
            while (query.step()) {
                const auto shard = query.number(0);
                if (shard < 0 || shard >= shards) // of a time with more shards
                    continue;
                const auto owner = query.text(1);
                epochs[shard] = query.number(2);
                held[shard] = live.count(owner);
                if (owner == process)
                    out.claims.push_back({static_cast<std::uint32_t>(shard), epochs[shard]});
            }
            for (std::uint32_t shard = 0; shard < shards; ++shard)
                if (!held[shard])
                    free.push_back({shard, epochs[shard] + 1});
        }
        for (std::size_t i = part; i < out.claims.size(); ++i)
            out.surplus.push_back(out.claims[i].shard);
        for (const auto &claim : free) {
            if (out.claims.size() >= part)
                break;
            (void)Statement(*this, "INSERT OR REPLACE INTO durable_shards (tenant,workflow,run,shard,owner,epoch) VALUES (?1,?2,?3,?4,?5,?6)", type)
                .add(std::int64_t{claim.shard}).add(process).add(claim.epoch).change();
            out.claims.push_back(claim);
        }
        out.too_few = out.claims.size() < part;
        return out;
    }
    /// The process ends: the others can have its shards at once.
    void leave(const ActorType &type, std::string_view process) {
        in_transaction();
        (void)Statement(*this, std::string("UPDATE durable_shards SET owner='' WHERE ") + of_type + " AND owner=?4", type).add(process).change();
        (void)Statement(*this, std::string("DELETE FROM durable_processes WHERE ") + of_type + " AND process=?4", type).add(process).change();
    }
    bool holds(const ActorType &type, std::string_view process, const ShardClaim &claim) const {
        return Statement(*this, std::string("SELECT 1 FROM durable_shards WHERE ") + of_type + " AND shard=?4 AND owner=?5 AND epoch=?6", type)
            .add(std::int64_t{claim.shard}).add(process).add(claim.epoch).step();
    }
    /// Changes, at least, when another process has written something. It is cheap.
    std::int64_t changes() const {
        Statement query(*this, "PRAGMA data_version");
        return query.step() ? query.number(0) : 0;
    }
    /// The messages of a key that have not run, in order.
    std::vector<Record> unread(const Address &at) const { return inbox(at, -1); }
    /// The keys that got a message after the one with the number `after` that has not run.
    /// `after` becomes the number to go on from.
    std::set<std::string> arrived(const ActorType &type, std::int64_t &after) const {
        Statement query(*this, std::string("SELECT sequence,node FROM durable_inbox WHERE sequence>?4 AND consumed=0 AND ") + of_type + " ORDER BY sequence", type);
        query.add(after);
        std::set<std::string> found;
        for (; query.step(); after = query.number(0))
            found.insert(query.text(1));
        return found;
    }
    /// The keys with a message that has not run or an output that was not delivered.
    std::set<std::string> unfinished(const ActorType &type) const {
        Statement query(*this, std::string("SELECT node FROM durable_inbox WHERE ") + of_type + " AND consumed=0 UNION SELECT node FROM durable_outbox WHERE " + of_type + " AND receipt_id IS NULL", type);
        std::set<std::string> found;
        while (query.step())
            found.insert(query.text(0));
        return found;
    }

    // Forgetting.
    /// Notes the time. `forget` only knows the age of messages between two notes.
    void note_time(std::int64_t now_ms) {
        in_transaction();
        (void)Statement(*this, "INSERT OR REPLACE INTO durable_inbox_times (at_ms,sequence) "
                               "SELECT ?1, coalesce((SELECT seq FROM sqlite_sequence WHERE name='durable_inbox'),0)").add(now_ms).change();
    }
    /// The newest message that was accepted before this time, or 0.
    std::int64_t accepted_before(std::int64_t at_ms) const {
        Statement query(*this, "SELECT coalesce(max(sequence),0) FROM durable_inbox_times WHERE at_ms<=?1");
        return query.add(at_ms).step() ? query.number(0) : 0;
    }
    /// Removes messages of these keys that have run, if their outputs were delivered, and
    /// those outputs. It looks at `limit` messages after `after`, up to `last`, and
    /// returns the last one it looked at, or nothing if there are no more.
    std::optional<std::int64_t> forget(std::string_view tenant, std::string_view domain, std::string_view actor,
                                       std::int64_t after, std::int64_t last, std::int64_t limit) {
        in_transaction();
        std::int64_t seen = 0;
        {
            Statement query(*this, "SELECT coalesce(max(sequence),0) FROM (SELECT sequence FROM durable_inbox WHERE sequence>?1 AND sequence<=?2 ORDER BY sequence LIMIT ?3)");
            if (!query.add(after).add(last).add(limit).step() || !(seen = query.number(0)))
                return std::nullopt;
        }
        struct Old {
            std::int64_t sequence;
            std::string key, id;
        };
        std::vector<Old> found;
        {
            Statement query(*this, "SELECT sequence,node,delivery_id FROM durable_inbox WHERE sequence>?1 AND sequence<=?2 AND consumed=1 AND tenant=?3 AND workflow=?4 AND run=?5");
            query.add(after).add(seen).add(tenant).add(domain).add(actor);
            while (query.step())
                found.push_back({query.number(0), query.text(1), query.text(2)});
        }
        for (const auto &old : found) {
            // Its outputs are {ID}/0, {ID}/1 and so on. `0` comes after `/`. This may find those
            // of a message {ID}/..., which only matter as long as they wait, too.
            const Address at{std::string(tenant), std::string(domain), std::string(actor), old.key};
            const std::string outputs = std::string(" FROM durable_outbox WHERE ") + key + " AND intent_id>?5 AND intent_id<?6";
            if (Statement(*this, "SELECT 1" + outputs + " AND receipt_id IS NULL", at).add(old.id + "/").add(old.id + "0").step())
                continue;
            (void)Statement(*this, "DELETE" + outputs, at).add(old.id + "/").add(old.id + "0").change();
            (void)Statement(*this, "DELETE FROM durable_inbox WHERE sequence=?1").add(old.sequence).change();
        }
        return seen;
    }
};
} // namespace atto::saved_actor_v1
