#pragma once
// Single-controller-thread connection. Use a dedicated database per scope.
// Both backends execute the same parameterized statements and transaction body.
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <utility>
#ifdef ATTO_THEATRE_PG
#include <libpq-fe.h>
#else
#include <sqlite3.h>
#endif

namespace atto::theatre {
using I = std::int64_t;
using Row = std::vector<std::string>;
using Rows = std::vector<Row>;
inline void require(bool ok, const char *message) {
    if (!ok) throw std::runtime_error(message);
}
inline I number(const std::string &s) {
    auto n = std::stoll(s);
    require(std::to_string(n) == s, "bad persisted integer");
    return n;
}
inline std::string str(I n) { return std::to_string(n); }

class Store {
#ifdef ATTO_THEATRE_PG
    std::unique_ptr<PGconn, decltype(&PQfinish)> db{nullptr, PQfinish};
#else
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db{nullptr, sqlite3_close};
#endif
public:
    Store(const std::string &location, bool create, bool managed=false) {
#ifdef ATTO_THEATRE_PG
        (void)create;
        db.reset(PQconnectdb(location.c_str()));
        require(db && PQstatus(db.get()) == CONNECTION_OK, "PostgreSQL connection");
        sql("SET search_path TO public, pg_temp");
        sql("SET synchronous_commit TO on");
        sql("SET lock_timeout TO '5s'");
        if (managed) {
            // One dedicated direct connection per database, never a pooled
            // transaction lease. No reconnect or lock stealing on disconnect.
            require(sql("SELECT pg_is_in_recovery()") == Rows{{"f"}}, "read-only standby");
            require(sql("SELECT pg_try_advisory_lock(1096045647,1)") == Rows{{"t"}},
                    "director occupied");
        }
        require(sql("SHOW fsync") == Rows{{"on"}}, "fsync disabled");
#else
        require(!location.empty() && location != ":memory:", "disk database required");
        sqlite3 *handle = nullptr;
        int rc = sqlite3_open_v2(location.c_str(), &handle,
            SQLITE_OPEN_READWRITE | (create ? SQLITE_OPEN_CREATE : 0), nullptr);
        db.reset(handle);
        require(rc == SQLITE_OK, "SQLite open");
        sqlite3_busy_timeout(handle, managed ? 250 : 5000);
        // Set before the first access to WAL. The first write obtains the
        // lifetime exclusive lock, released by close or process death.
        if (managed)
            require(sql("PRAGMA locking_mode=EXCLUSIVE") == Rows{{"exclusive"}},
                    "exclusive ownership required");
        require(sql("PRAGMA journal_mode=WAL") == Rows{{"wal"}}, "WAL required");
        sql("PRAGMA synchronous=FULL");
        require(sql("PRAGMA synchronous") == Rows{{"2"}}, "FULL required");
#endif
    }
    Rows sql(std::string text, const Row &args = {}) {
        Rows rows;
#ifdef ATTO_THEATRE_PG
        std::vector<const char*> params;
        for (const auto &s : args) params.push_back(s.c_str());
        std::unique_ptr<PGresult, decltype(&PQclear)> res(
            PQexecParams(db.get(), text.c_str(), static_cast<int>(args.size()),
                         nullptr, params.data(), nullptr, nullptr, 0), PQclear);
        require(res && (PQresultStatus(res.get()) == PGRES_TUPLES_OK ||
                        PQresultStatus(res.get()) == PGRES_COMMAND_OK), "PostgreSQL statement");
        for (int i = 0; i < PQntuples(res.get()); ++i) {
            Row row;
            for (int j = 0; j < PQnfields(res.get()); ++j) {
                require(!PQgetisnull(res.get(), i, j), "unexpected null");
                row.emplace_back(PQgetvalue(res.get(), i, j));
            }
            rows.push_back(std::move(row));
        }
#else
        for (char &c : text) if (c == '$') c = '?';
        sqlite3_stmt *raw = nullptr;
        int rc = sqlite3_prepare_v2(db.get(), text.c_str(), -1, &raw, nullptr);
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
        require(rc == SQLITE_OK && raw, "SQLite statement");
        for (size_t i = 0; i < args.size(); ++i)
            require(sqlite3_bind_text(raw, static_cast<int>(i+1), args[i].c_str(),
                -1, SQLITE_TRANSIENT) == SQLITE_OK, "SQLite parameter");
        while ((rc = sqlite3_step(raw)) == SQLITE_ROW) {
            Row row;
            for (int j = 0; j < sqlite3_column_count(raw); ++j) {
                auto s = sqlite3_column_text(raw, j);
                require(s != nullptr, "unexpected null");
                row.emplace_back(reinterpret_cast<const char*>(s), sqlite3_column_bytes(raw,j));
            }
            rows.push_back(std::move(row));
        }
        require(rc == SQLITE_DONE, "SQLite step");
#endif
        return rows;
    }
    template<class F> auto transaction(F body) {
#ifdef ATTO_THEATRE_PG
        sql("BEGIN ISOLATION LEVEL READ COMMITTED");
#else
        sql("BEGIN IMMEDIATE");
#endif
        try {
            auto value = body();
            sql("COMMIT");
            return value;
        } catch (...) {
            try { sql("ROLLBACK"); } catch (...) { /* discard broken connection */ }
            throw;
        }
    }
};
} // namespace atto::theatre
