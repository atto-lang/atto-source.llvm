// Saved actors: the bytes and the SQLite tables that LLVM shares with Java and .NET.
// The schemas, states and messages below were written by those two; their tests check
// the same ones (AttoDurableGeneralActorsGuestTest.java, Ores.Net.DurableGeneralActors).
#include "oreslang/runtime/AttoSavedActorReportV1.hpp"
#include "oreslang/runtime/AttoSavedActorStoreV1.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <atomic>
#include <chrono>
#include <functional>
#include <fstream>
#include <iostream>
#include <limits>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace atto::saved_actor_v1;
namespace {
std::atomic<int> checks = 0;
void require(bool good, const std::string &what) {
    ++checks;
    if (!good) {
        std::cerr << "FAILED: " << what << "\n";
        std::exit(1);
    }
}
void same_text(const std::string &want, const std::string &got, const std::string &what) { require(want == got, what + "\n  want " + want + "\n  got  " + got); }
std::string refused(const std::function<void()> &run, const std::string &part) {
    try {
        run();
    } catch (const Error &why) {
        require(std::string(why.what()).find(part) != std::string::npos, "refused for another reason: " + std::string(why.what()) + ", not " + part);
        return why.what();
    }
    require(false, "was not refused: " + part);
    return {};
}
std::string upper_hex(const Bytes &bytes) {
    std::string out;
    for (const auto byte : bytes)
        for (const int half : {byte >> 4, byte & 15})
            out.push_back("0123456789ABCDEF"[half]);
    return out;
}
Bytes from_hex(const std::string &text) {
    Bytes out;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2)
        out.push_back(static_cast<std::uint8_t>(std::stoi(text.substr(i, 2), nullptr, 16)));
    return out;
}
Value number(std::int64_t value) { return {{{value, ""}}, {}}; }
Value text(const std::string &value) { return {{{0, value}}, {}}; }

const std::string unit = "enum Unit{Meter{},Foot{}}";
const std::string ledger = "let log:String;let count:int;let odd:bool;";
const std::string gauge = "let unit:" + unit + ";let level:enum Level{Low{},High{by:int;unit:" + unit + ";},Named{text:String;loud:bool;}};";
const std::string notes = "let total:double;let mark:enum Mark{None{},Scored{by:double;}};let words:[String];let sums:[double];"
                          "let items:class $InvertedArray.Item{let $title:[String];let $price:[double];let $ticked:[bool];};";
// The bytes in tests/fixtures/saved-actors-v1/notes-state-v1.hex, which atto-source.net checks as well.
const std::string notes_hex = "4154544F41533031000000050005746F74616C083FB999999999999A00046D61726B04000653636F726564083FA999999999999A000577"
                              "6F72647306030000000200000002C3A900000000000473756D7306080000000280000000000000003FB999999999999A00056974656D73"
                              "0700030005707269636508000000013FF000000000000000067469636B656402000000010100057469746C65030000000100000004C3A9"
                              "213F";
const std::vector<Value> notes_values{{{{0x3FB999999999999A, ""}}, {}}, {{{1, ""}, {0x3FA999999999999A, ""}}, {}},
                                      {{}, {Column(std::vector<std::string>{"\xC3\xA9", ""})}},
                                      {{}, {{std::numeric_limits<std::int64_t>::min(), 0x3FB999999999999A}}},
                                      {{}, {Column(std::vector<std::string>{"\xC3\xA9!?"}), {0x3FF0000000000000}, {1}}}};
const std::string shelf = "let sizes:[int];let flags:[bool];let units:[" + unit + "];let rows:class $InvertedArray.Row{val $n:[int];val $even:[bool];val $unit:[" + unit + "];};";

void known(const State &type, const std::vector<Value> &values, const std::string &hex, const std::string &what) {
    same_text(hex, upper_hex(encode(type.fields, values)), what);
    require(decode(type.fields, from_hex(hex)) == values, what + ", read back");
}
void the_bytes_are_those_of_java_and_net() {
    const auto l = State::read("Ledger", ledger);
    same_text("state:f444e88e2b382206d60b8078b2928e216f76a77caa87b3b33b15721a2796ea7e", l.schema, "schema of Ledger");
    known(l, {text("start,a,\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80,"), number(2), number(0)},
          "4154544F415330310000000300036C6F67030000001273746172742C612CC3A4E282ACF09F98802C0005636F756E7401000000000000000200036F64640200", "state of Ledger");
    const auto g = State::read("Gauge", gauge);
    same_text("atto.actor.state.v1|Gauge|0:unit:Unit#7aedffe574b6d1560accc79212ce685f:mut|1:level:Level#0e08c845c9ce0f634afa9cd85473e46d:mut|", g.descriptor, "descriptor of Gauge");
    same_text("state:f5afa2eb362b005f6a529f2ff4c7314414f2ebb190ce4c51de08ac5a9359f884", g.schema, "schema of Gauge");
    // Level: its case, by or loud, then the text, then unit.
    require(g.fields[1].type->text_cells == std::vector<bool>({false, false, false, true}), "cells of Level");
    known(g, {number(1), {{{1, ""}, {2, ""}, {1, ""}, {}}, {}}},
          "4154544F41533031000000020004756E6974040004466F6F7400056C6576656C04000448696768010000000000000002040004466F6F74", "Level.High");
    known(g, {number(1), {{{2, ""}, {1, ""}, {}, {0, "\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80"}}, {}}},
          "4154544F41533031000000020004756E6974040004466F6F7400056C6576656C0400054E616D656402010300000009C3A4E282ACF09F9880", "Level.Named");
    const auto s = State::read("Shelf", shelf);
    same_text("atto.actor.state.v1|Shelf|0:sizes:Array<int>:mut|1:flags:Array<bool>:mut|2:units:Array<Unit#7aedffe574b6d1560accc79212ce685f>:mut|"
          "3:rows:InvertedArray<Row#32541f2c9d2f33837b5b1975ccd94a50>:mut|", s.descriptor, "descriptor of Shelf");
    known(s, {{{}, {{0, 10}}}, {{}, {{0, 1}}}, {{}, {{0, 1}}}, {{}, {{10, -1}, {0, 1}, {1, 1}}}},
          "4154544F4153303100000004000573697A65730601000000020000000000000000000000000000000A0005666C61677306020000000200010005756E"
          "697473060400000002000200054D657465720004466F6F74000000010004726F777307000300046576656E0200000002000100016E01000000020000"
          "00000000000AFFFFFFFFFFFFFFFF0004756E69740400000002000200054D657465720004466F6F7400010001", "state of Shelf");
    const auto n = State::read("Notes", notes);
    known(n, notes_values, notes_hex, "state of Notes");
    // A NaN keeps every bit. A type number that is not known is refused.
    auto odd = notes_hex;
    require(odd.find("8000000000000000") != odd.npos, "one -0.0");
    auto values = notes_values;
    values[3].columns[0].numbers[0] = 0x7FF8000000000123;
    known(n, values, odd.replace(odd.find("8000000000000000"), 16, "7FF8000000000123"), "another NaN");
    odd.replace(odd.find("746F74616C08") + 10, 2, "09");
    (void)refused([&] { (void)decode(n.fields, from_hex(odd)); }, "not readable");
    known(State::read("Echo", ""), {}, "4154544F4153303100000000", "an actor without fields");
    known(State::read("Counter", "let total:int;let count:int;let scratch:int;"), {number(-1), number(2), number(7)},
          "4154544F41533031000000030005746F74616C01FFFFFFFFFFFFFFFF0005636F756E740100000000000000020007736372617463680100000000000000"
          "07", "state of Counter");
    for (const auto &[mail, hex] : std::vector<std::pair<Mail, std::string>>{{{Mail::Kind::number, 3, ""}, "490000000000000003"},
             {{Mail::Kind::number, -1, ""}, "49FFFFFFFFFFFFFFFF"}, {{Mail::Kind::flag, 1, ""}, "4201"},
             {{Mail::Kind::text, 0, "\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80"}, "53C3A4E282ACF09F9880"}, {{Mail::Kind::text, 0, ""}, "53"}}) {
        same_text(hex, upper_hex(encode(mail)), "message");
        require(decode_mail(from_hex(hex)) == mail, "message, read back");
    }
    for (const auto *hex : {"", "44000000000000F03F", "4202", "49", "53C3", "53EDA080"}) // none, a double of Java, and damaged ones
        require(decode_mail(from_hex(hex)).kind == Mail::Kind::none, std::string("not readable: ") + hex);
}
void a_type_is_known_by_its_definition() {
    const auto name = [](const std::string &type) { return read_field("f:" + type).type->name; };
    const auto was = name("enum E{A{x:int;},B{}}");
    for (const auto *other : {"enum E{B{},A{x:int;}}", "enum E{A{y:int;},B{}}", "enum E{A{x:bool;},B{}}", "enum E{A{:int;},B{}}", "enum E{A{x:int;},B{},C{}}", "enum F{A{x:int;},B{}}"})
        require(name(other) != was, other);
    same_text(name("enum E{A{x:int;y:bool;}}"), name("enum E{A{y:bool;x:int;}}"), "the order of a payload does not matter");
    require(State::read("A", "let n:int;").schema != State::read("A", "val n:int;").schema && State::read("A", "let n:int;").schema != State::read("B", "let n:int;").schema, "let, val and the actor count");
    const auto g = State::read("Gauge", gauge);
    const auto fields = described("Gauge", g.descriptor);
    require(fields.size() == 2 && fields[0].first == "unit" && fields[1] == std::pair(std::string("level"), g.fields[1].type->name), "a descriptor can be read");
    require(described("Echo", State::read("Echo", "").descriptor).empty(), "also one without fields");
    for (const auto &bad : {std::string("atto.actor.state.v1|Other|"), g.descriptor + "x", g.descriptor.substr(0, g.descriptor.size() - 1), std::string("atto.actor.state.v1|Gauge|1:a:int:mut|")})
        (void)refused([&] { (void)described("Gauge", bad); }, "not readable");
}
void what_cannot_be_saved_is_refused() {
    (void)refused([] { (void)State::read("A", "let other:ActorRef<B>;"); }, "field other of actor A: E_NON_PERSISTABLE_STATE: an ActorRef");
    for (const auto *type : {"bytes", "Option<int>", "[bytes]", "[[int]]", "[" "enum E{A{x:int;}}" "]", "enum E{A{x:[int];}}", "class C{let n:int;}", "class $InvertedArray.R{}", "integer", "?"})
        (void)refused([&] { (void)State::read("A", std::string("let f:") + type + ";"); }, "cannot be saved");
    for (const auto *contract : {"n:int;", "let n:int", "let n", "let n:int;x"})
        (void)refused([&] { (void)State::read("A", contract); }, "");
    const auto l = State::read("Ledger", ledger);
    (void)refused([&] { (void)encode(l.fields, {text(std::string(max_state_bytes, 'x')), number(0), number(0)}); }, "larger than 1 MiB");
    (void)refused([&] { (void)encode(l.fields, {text("\xff"), number(0), number(0)}); }, "not UTF-8");
    const auto a = State::read("A", "let n:[int];");
    Value many{{}, {std::vector<std::int64_t>(140000, 1)}};
    (void)refused([&] { (void)encode(a.fields, {many}); }, "larger than 1 MiB");
    const auto words = State::read("A", "let n:[String];");
    const auto of = [](std::vector<std::string> all) { return Value{{}, {Column(std::move(all))}}; };
    (void)refused([&] { (void)encode(words.fields, {of(std::vector<std::string>(300000))}); }, "larger than 1 MiB");
    (void)refused([&] { (void)encode(words.fields, {of({"a", std::string(max_state_bytes, 'x')})}); }, "larger than 1 MiB");
    (void)refused([&] { (void)encode(words.fields, {of({"a", "\xff"})}); }, "not UTF-8");
    (void)refused([&] { (void)encode(words.fields, {Value{{}, {{1, 2}}}}); }, "do not fit");
    (void)refused([&] { (void)encode(a.fields, {of({"a"})}); }, "do not fit");
    (void)refused([&] { (void)encode(State::read("G", "let u:" + unit + ";").fields, {number(2)}); }, "without a case");
}
void damaged_state_is_not_read() {
    for (const auto &[type, values] : std::vector<std::pair<State, std::vector<Value>>>{
             {State::read("Gauge", gauge), {number(1), {{{1, ""}, {2, ""}, {1, ""}, {}}, {}}}},
             {State::read("Notes", notes), notes_values},
             {State::read("Shelf", shelf), {{{}, {{0, 10}}}, {{}, {{0, 1}}}, {{}, {{0, 1}}}, {{}, {{10, -1}, {0, 1}, {1, 1}}}}}}) {
        const auto good = encode(type.fields, values);
        const auto read = [&type = type](const Bytes &bytes) -> std::optional<std::vector<Value>> {
            try {
                return decode(type.fields, bytes);
            } catch (const Error &) {
                return std::nullopt;
            }
        };
        for (std::size_t size = 0; size < good.size(); ++size)
            require(!read(Bytes(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(size))), "cut off after " + std::to_string(size));
        auto longer = good;
        longer.push_back(0);
        require(!read(longer), "one byte more");
        // A changed byte is refused, or it is the state with another value: never the same one, and never a crash.
        for (std::size_t at = 0; at < good.size(); ++at)
            for (const int change : {1, 2, 0x40, 0xff}) {
                auto bytes = good;
                bytes[at] = static_cast<std::uint8_t>(bytes[at] ^ change);
                const auto found = read(bytes);
                require(!found || (*found != values && encode(type.fields, *found) == bytes), "byte " + std::to_string(at));
            }
    }
}

struct File {
    std::string path;
    File() {
        std::string pattern = (std::filesystem::temp_directory_path() / "atto-saved-XXXXXX").string();
        require(mkdtemp(pattern.data()) != nullptr, "temporary folder");
        path = pattern + "/actors.db";
    }
    ~File() { std::filesystem::remove_all(std::filesystem::path(path).parent_path()); }
};
const Address at{"tenant", "test", "Ledger", "k"};
template <class Work> auto in(Store &store, Work work) {
    Store::Transaction transaction(store);
    if constexpr (std::is_void_v<decltype(work())>) {
        work();
        transaction.commit();
    } else {
        auto result = work();
        transaction.commit();
        return result;
    }
}
Bytes state_of(const State &type, std::int64_t count) { return encode(type.fields, {text(""), number(count), number(0)}); }

void a_turn_is_saved_as_one() {
    const File file;
    const auto type = State::read("Ledger", ledger);
    Store store(file.path);
    require(!store.exists(at), "nothing yet");
    require(in(store, [&] { store.describe(type); return store.bootstrap(at, type.schema, state_of(type, 0)); }), "first state");
    require(!in(store, [&] { return store.bootstrap(at, type.schema, state_of(type, 9)); }), "the first state stands");
    same_text(type.descriptor, store.description(type.schema).value_or(""), "description");
    require(!store.description("state:other"), "no description");
    require(in(store, [&] { return store.enqueue(at, {"m1", encode(Mail{Mail::Kind::text, 0, "a"})}) && store.enqueue(at, {"m2", encode(Mail{Mail::Kind::text, 0, "b"})}); }), "accepted");
    require(!in(store, [&] { return store.enqueue(at, {"m1", encode(Mail{Mail::Kind::text, 0, "a"})}); }), "a repeat");
    (void)refused([&] { (void)in(store, [&] { return store.enqueue(at, {"m1", encode(Mail{Mail::Kind::text, 0, "x"})}); }); }, "used with other contents");
    const auto owner = in(store, [&] { return store.activate(at); });
    require(owner.epoch == 1 && owner.saved.version == 0 && owner.saved.state == state_of(type, 0) && owner.inbox.size() == 2 && owner.inbox[0].id == "m1" && owner.outbox.empty(), "activation");
    const auto turn = [&](const std::string &message, std::int64_t version, std::int64_t epoch) {
        store.check_turn(at, epoch, message, version, type.schema);
        store.save_turn(at, message, {type.schema, version, state_of(type, version)}, type.schema, {{message + "/0", encode(Mail{Mail::Kind::number, version, ""})}});
    };
    (void)refused([&] { in(store, [&] { turn("m2", 1, 1); }); }, "not the oldest message");
    (void)refused([&] { in(store, [&] { turn("m1", 2, 1); }); }, "not the one that was read");
    {
        // Without a commit nothing of it stays.
        Store::Transaction abandoned(store);
        turn("m1", 1, 1);
    }
    in(store, [&] { turn("m1", 1, 1); });
    (void)refused([&] { in(store, [&] { turn("m1", 2, 1); }); }, "not the oldest message");
    const auto next = in(store, [&] { return store.activate(at); });
    require(next.epoch == 2 && next.saved.version == 1 && next.saved.state == state_of(type, 1) && next.inbox.size() == 1 && next.outbox.size() == 1 && next.outbox[0].id == "m1/0", "the next owner");
    (void)refused([&] { in(store, [&] { turn("m2", 2, 1); }); }, "epoch 1 no longer owns k");
    in(store, [&] { store.check_owner(at, 2); store.acknowledge(at, "m1/0"); });
    (void)refused([&] { in(store, [&] { store.acknowledge(at, "m1/0"); }); }, "no output waits");
    require(!in(store, [&] { return store.enqueue(at, {"m1", encode(Mail{Mail::Kind::text, 0, "a"})}); }), "still a repeat after it ran");
    (void)refused([&] { store.check_owner(at, 2); }, "needs a transaction");
    (void)refused([&] { (void)in(store, [&] { return store.activate({"tenant", "test", "Ledger", "none"}); }); }, "no saved actor");
    // Two keys together: if one of them is refused, neither is changed.
    const Address other{"tenant", "test", "Ledger", "l"};
    in(store, [&] { (void)store.bootstrap(other, type.schema, state_of(type, 0)); (void)store.enqueue(other, {"m1", {'B', 1}}); (void)store.activate(other); });
    (void)refused([&] { in(store, [&] {
        store.save_turn(other, "m1", {type.schema, 1, state_of(type, 1)}, type.schema, {});
        store.save_turn(at, "m2", {type.schema, 9, state_of(type, 9)}, type.schema, {});
    }); }, "not the one that was read");
    require(in(store, [&] { return store.activate(other); }).saved.version == 0, "neither was changed");
}
/// The first is alone in its transaction, and the others wait until it ends. Returns what each was refused for.
std::vector<std::string> together(Store &store, sqlite3 *other, const std::vector<std::function<void()>> &runs) {
    const auto sql = [&](const char *text) { require(sqlite3_exec(other, text, nullptr, nullptr, nullptr) == SQLITE_OK, text); };
    std::vector<std::string> refusals(runs.size());
    std::vector<std::thread> threads;
    std::atomic<std::size_t> started{0};
    sql("BEGIN IMMEDIATE"); // while another process writes, the first waits for it
    for (std::size_t i = 0; i < runs.size(); ++i) {
        threads.emplace_back([&, i] {
            ++started;
            try {
                store.save(runs[i]);
            } catch (const Error &refusal) {
                refusals[i] = refusal.what();
            }
        });
        if (!i)
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    while (started != runs.size())
        std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    sql("COMMIT");
    for (auto &thread : threads)
        thread.join();
    return refusals;
}
void saves_that_wait_share_a_transaction() {
    const File file;
    const auto type = State::read("Ledger", ledger);
    Store store(file.path);
    sqlite3 *other = nullptr;
    require(sqlite3_open(file.path.c_str(), &other) == SQLITE_OK, "another connection");
    const auto key = [](std::size_t i) { return Address{"tenant", "test", "Ledger", "k" + std::to_string(i)}; };
    in(store, [&] {
        store.describe(type);
        for (std::size_t i = 0; i < 20; ++i)
            (void)store.bootstrap(key(i), type.schema, state_of(type, 0));
        (void)store.enqueue(key(7), {"m1", {'I', 9}});
    });
    const auto tell = [&](const char *id) {
        std::vector<std::function<void()>> runs;
        for (std::size_t i = 0; i < 20; ++i)
            runs.push_back([&, i, id] { require(store.enqueue(key(i), {id, {'I', 1}}), "a new message"); });
        return runs;
    };
    const auto waiting = [&](std::size_t i) { return store.unread(key(i)).size(); };
    auto refusals = together(store, other, tell("m1"));
    for (std::size_t i = 0; i < 20; ++i) {
        require(refusals[i].empty() != (i == 7), "only the same ID with other contents is refused: " + refusals[i]);
        require(waiting(i) == 1, "one message");
    }
    // A failure that ends the transaction fails all that are in it, and none of them is saved.
    require(sqlite3_exec(other, "CREATE TRIGGER ends BEFORE INSERT ON durable_inbox WHEN NEW.node='k9' BEGIN SELECT RAISE(ROLLBACK,'disk full'); END", nullptr, nullptr, nullptr) == SQLITE_OK, "trigger");
    refusals = together(store, other, tell("m2"));
    for (std::size_t i = 0; i < 20; ++i) {
        require(i ? refusals[i].find("disk full") != std::string::npos : refusals[i].empty(), "all but the first fail: " + refusals[i]);
        require(waiting(i) == (i ? 1u : 2u), "and only the first is saved");
    }
    require(sqlite3_exec(other, "DROP TRIGGER ends", nullptr, nullptr, nullptr) == SQLITE_OK, "no trigger");
    for (const auto &refusal : together(store, other, tell("m3")))
        require(refusal.empty(), "the store goes on: " + refusal);
    sqlite3_close(other);

    // Many at once, each several times.
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < 20; ++i)
        threads.emplace_back([&, i] {
            for (int n = 0; n < 50; ++n)
                store.save([&] { (void)store.enqueue(key(i), {"n" + std::to_string(n), {'I', 1}}); });
        });
    for (auto &thread : threads)
        thread.join();
    for (std::size_t i = 0; i < 20; ++i)
        require(waiting(i) == (i ? 52u : 53u), "all are saved");
}
void what_an_upgrade_asks_for() {
    const File file;
    const auto type = State::read("Ledger", ledger), newer = State::read("Ledger", ledger + "let tag:String;");
    Store store(file.path);
    for (const auto *key : {"a", "b", "c"})
        in(store, [&] { (void)store.bootstrap({"tenant", "test", "Ledger", key}, type.schema, state_of(type, 1)); (void)store.enqueue({"tenant", "test", "Ledger", key}, {"m", encode(Mail{Mail::Kind::number, *key, ""})}); });
    in(store, [&] { (void)store.enqueue({"tenant", "test", "Ledger", "a"}, {"n", encode(Mail{Mail::Kind::text, 0, "x"})}); });
    const Address b{"tenant", "test", "Ledger", "b"};
    const auto converted = encode(newer.fields, {text(""), number(1), number(0), text("")});
    const auto owner = in(store, [&] { return store.activate(b); });
    in(store, [&] { store.check_owner(b, owner.epoch); store.convert(b, {newer.schema, 1, converted}, type.schema); });
    require(store.saved_by_others("tenant", "test", "Ledger", newer.schema, "", 10) == std::vector<std::string>({"a", "c"}), "keys of the old version");
    require(store.saved_by_others("tenant", "test", "Ledger", newer.schema, "a", 10) == std::vector<std::string>({"c"}), "after a");
    std::int64_t old = 0, fresh = 0;
    for (const auto &saved : store.saved_states("tenant", "test", "Ledger"))
        (saved.schema == type.schema ? old : fresh) += saved.actors;
    require(old == 2 && fresh == 1, "actors by version");
    const auto waiting = store.waiting_messages("tenant", "test", "Ledger");
    require(waiting.size() == 2 && waiting[0].messages == 3 && decode_mail(waiting[0].greatest).number == 'c' && decode_mail(waiting[1].greatest).text == "x", "messages by type");
    require(store.saved_states("tenant", "other", "Ledger").empty(), "another domain");
}
// Processes that start together all find a new file, and one of them prepares it.
// Connections lock each other out in the same way, so threads show it too.
void a_new_file_is_opened_together() {
    for (int round = 0; round < 40; ++round) {
        const File file;
        std::atomic<int> ready{0}, failed{0};
        std::vector<std::thread> owners;
        for (int i = 0; i < 6; ++i)
            owners.emplace_back([&] {
                for (++ready; ready < 6;)
                    std::this_thread::yield();
                try {
                    Store store(file.path);
                } catch (const std::exception &why) {
                    ++failed;
                    std::cerr << why.what() << "\n";
                }
            });
        for (auto &owner : owners)
            owner.join();
        require(!failed, "every owner opens the new file");
    }
}

// A process that is killed between any two writes leaves whole turns only.
void a_killed_owner_leaves_whole_turns(int kills) {
    const File file;
    const auto type = State::read("Ledger", ledger);
    constexpr int messages = 400;
    {
        Store store(file.path);
        in(store, [&] {
            (void)store.bootstrap(at, type.schema, state_of(type, 0));
            for (int i = 1; i <= messages; ++i)
                (void)store.enqueue(at, {"m" + std::to_string(i), encode(Mail{Mail::Kind::number, i, ""})});
        });
    }
    int killed = 0;
    std::int64_t done = 0;
    for (int round = 0; done < messages; ++round) {
        require(round < 10000, "no progress");
        const auto child = fork();
        require(child >= 0, "fork");
        if (!child) {
            try {
                Store store(file.path);
                const auto owner = in(store, [&] { return store.activate(at); });
                auto version = owner.saved.version;
                for (const auto &message : owner.inbox) {
                    ++version;
                    in(store, [&] {
                        store.check_turn(at, owner.epoch, message.id, version, type.schema);
                        store.save_turn(at, message.id, {type.schema, version, state_of(type, version)}, type.schema, {{message.id + "/0", message.payload}});
                    });
                }
                _exit(0);
            } catch (const std::exception &why) {
                std::cerr << why.what() << "\n";
                _exit(3);
            }
        }
        if (killed < kills) {
            usleep(static_cast<useconds_t>(3000 + 1733 * (round % 23)));
            kill(child, SIGKILL);
        }
        int status = 0;
        require(waitpid(child, &status, 0) == child, "wait");
        if (WIFSIGNALED(status))
            ++killed;
        else
            require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "an owner failed");
        Store store(file.path);
        const auto found = in(store, [&] { return store.activate(at); });
        done = found.saved.version;
        require(found.saved.state == state_of(type, done) && found.inbox.size() == static_cast<std::size_t>(messages - done) &&
                    found.outbox.size() == static_cast<std::size_t>(done) && (found.inbox.empty() || found.inbox[0].id == "m" + std::to_string(done + 1)),
                "state, messages and outputs belong together");
    }
    std::cout << "killed " << killed << " owners\n";
}
} // namespace
void the_report_is_that_of_java_and_net() {
    Report report;
    report.actor = "Order";
    report.shards = 8;
    report.active = 3;
    report.stopped = 2;
    report.waiting_messages = 6;
    report.waiting_outputs = 1;
    report.nodes = {{"v2", {7, 1, 5}}, {"v\"1\\", {40, 1, 0}}};
    report.saves.took = {0, 2, 1, 0, 0, 1, 0, 0};
    report.saves.nanoseconds = 1'500'000'002;
    report.saves.failed = 1;
    report.removal_fails = true;
    std::ifstream file(std::string(__FILE__).substr(0, std::string(__FILE__).rfind('/') + 1) + "fixtures/saved-actors-v1/report.txt");
    const std::string expected{std::istreambuf_iterator<char>(file), {}};
    require(!expected.empty(), "the text of the other backends");
    same_text(expected, open_metrics(report), "the report");
    Saves saves;
    for (const std::uint64_t time : {1'000'000ULL, 1'000'001ULL, 10'000'000'000ULL, 10'000'000'001ULL})
        saves.add(time, time != 1'000'001);
    require(saves.took == decltype(saves.took){1, 1, 0, 0, 0, 0, 1, 1} && saves.failed == 1 && saves.nanoseconds == 20'002'000'002, "a bound belongs to its bucket");
}

int main(int argc, char **argv) {
    the_report_is_that_of_java_and_net();
    the_bytes_are_those_of_java_and_net();
    a_type_is_known_by_its_definition();
    what_cannot_be_saved_is_refused();
    damaged_state_is_not_read();
    a_turn_is_saved_as_one();
    saves_that_wait_share_a_transaction();
    what_an_upgrade_asks_for();
    a_new_file_is_opened_together();
    a_killed_owner_leaves_whole_turns(argc > 1 ? std::atoi(argv[1]) : 10);
    std::cout << "PASS saved actors, bytes and store: " << checks << " checks\n";
}
