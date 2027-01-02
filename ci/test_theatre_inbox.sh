#!/usr/bin/env bash
# Run as an unprivileged user. No external credentials or persistent server.
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
flags=(-Wall -Wextra -Werror -pthread -O2)
"${CC:-cc}" -std=c11 "${flags[@]}" -c runtime/actor_runtime.c -o "$work/actor.o"
build() {
    local observe=()
    if [[ $(uname -s) == Linux ]]; then
        observe=(-DATTO_CAPTURE_RECEIPT -Wl,--wrap=atto_host_actor_send_ticket)
    fi
    "${CXX:-c++}" "${observe[@]}" -std=c++17 "${flags[@]}" tests/theatre_inbox.cpp "$work/actor.o" "$@" -o "$work/inbox"
}
run() { timeout 45 "$work/inbox" "$@"; }
director() {
    timeout 45 node tests/theatre/director.mjs "$1" "$work/native/$2" "$work/native/mismatch"
}
bash ci/build_theatre_oresvm.sh "$work/native" "${1:-sqlite}"
reader=llvm
verifier=llvm
if [[ -n ${ATTO_CRANELIFT_COMPILER:-} ]]; then reader=cranelift; fi
if [[ -n ${FORGE_SCALAR:-} ]]; then verifier=forge; fi
echo "OresVM AOT handoff: llvm -> $reader -> $verifier"
case "${1:-sqlite}" in
sqlite)
    build -lsqlite3
    mkdir "$work/source" "$work/replacement"
    db="$work/source/store.db"
    export ATTO_THEATRE_DB="$work/source/director.db"
    director seed llvm
    run seed "$db"
    run rollback "$db"
    run interrupt "$db"
    # Quiescent file relocation exercises a new path, not live replication.
    cp "$db" "$db-wal" "$work/replacement/"
    cp "$ATTO_THEATRE_DB" "$ATTO_THEATRE_DB-wal" "$work/replacement/"
    rm -rf "$work/source"
    export ATTO_THEATRE_DB="$work/replacement/director.db"
    director resume "$reader"
    director verify "$verifier"
    run recover "$work/replacement/store.db"
    run verify "$work/replacement/store.db"
    run late "$work/replacement/store.db"
    run turns "$work/replacement/store.db"
    echo 'PASS SQLite WAL crash, relocation and recovery'
    ;;
postgres)
    export PATH="$(pg_config --bindir):$PATH"
    build -DATTO_THEATRE_PG -I"$(pg_config --includedir)" -lpq
    export PGHOST="$work" PGPORT=54981 PGDATABASE=postgres PGUSER=postgres
    primary="$work/primary"
    standby="$work/standby"
    cleanup() {
        for dir in "$primary" "$standby"; do
            if [[ -f "$dir/postmaster.pid" ]]; then
                pg_ctl -D "$dir" -m immediate -w stop || true
            fi
        done
        rm -rf "$work"
    }
    trap cleanup EXIT
    initdb -U postgres -A trust --no-locale -D "$primary" > /dev/null
    # Only local Unix sockets inside a private directory.
    cat >> "$primary/postgresql.conf" <<CFG
listen_addresses = ''
unix_socket_directories = '$work'
port = 54981
wal_level = replica
fsync = on
CFG
    pg_ctl -D "$primary" -l "$work/primary.log" -w start
    pg_basebackup -D "$standby" -X stream
    touch "$standby/standby.signal"
    cat >> "$standby/postgresql.conf" <<CFG
port = 54982
primary_conninfo = 'host=$work port=54981 user=postgres application_name=replica'
CFG
    pg_ctl -D "$standby" -l "$work/standby.log" -w start
    echo "synchronous_standby_names = 'FIRST 1 (replica)'" >> "$primary/postgresql.conf"
    pg_ctl -D "$primary" reload
    for i in {1..100}; do
        if [[ $(psql -XAtc "SELECT count(*) FROM pg_stat_replication WHERE sync_state='sync'") == 1 ]]; then break; fi
        sleep 0.1
    done
    test "$(psql -XAtc "SELECT count(*) FROM pg_stat_replication WHERE sync_state='sync'")" = 1
    createdb director
    PGDATABASE=director director seed llvm
    run seed "dbname=postgres"
    run rollback "dbname=postgres"
    run interrupt "dbname=postgres"
    createdb former
    script="$PWD/tests/theatre/director.mjs"
    (cd "$work"; PGDATABASE=former timeout 60 node "$script" stale "$work/native/llvm") &
    watcher=$!
    for i in {1..150}; do
        [[ -f "$work/primary-ready" ]] && break
        sleep 0.1
    done
    test -f "$work/primary-ready"
    pg_ctl -D "$primary" -m immediate -w stop
    pg_ctl -D "$standby" -w promote
    export PGPORT=54982
    test "$(psql -XAtc 'SELECT pg_is_in_recovery()')" = f
    touch "$work/promoted"
    wait "$watcher"
    PGDATABASE=director director resume "$reader"
    PGDATABASE=director director verify "$verifier"
    run recover "dbname=postgres"
    run verify "dbname=postgres"
    run late "dbname=postgres"
    run turns "dbname=postgres"
    echo 'PASS PostgreSQL synchronous standby promotion and actor recovery'
    ;;
*) echo 'expected sqlite or postgres' >&2; exit 2 ;;
esac
