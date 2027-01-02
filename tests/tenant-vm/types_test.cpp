// Typed messages as JSON and as frames, through the C API. The names, the types and the replies come from a tenant.
#include "oreslang/runtime/TenantVmCApi.h"
#include "oreslang/runtime/TenantVmGuestLoader.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace {
#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::_Exit(1);                                                              \
        }                                                                               \
    } while (0)
void same(const std::string& got, const std::string& want, const std::string& about) {
    if (got == want) return;
    std::fprintf(stderr, "  FAIL %s\n    got  %s\n    want %s\n", about.substr(0, 300).c_str(), got.substr(0, 600).c_str(), want.substr(0, 600).c_str());
    std::_Exit(1);
}

using Bytes = std::vector<std::uint8_t>;
using oreslang::runtime::vm::sha256_hex;
const std::string library(64, 'a');

std::string quoted(const std::string& s) { // names in types have no character that JSON would escape
    return "\"" + s + "\"";
}
struct Typed { std::string type, shape; };
std::string wire(const Typed& t) {
    return "{\"type\": " + quoted(t.type) + ", \"schema\": \"atto.type.v1." + sha256_hex(t.type.data(), t.type.size()) +
           "\", \"shape\": " + quoted(t.shape) + "}";
}
struct TestActor {
    std::string init = "null";
    std::vector<std::pair<Typed, std::string>> receives; // the message, and the reply or null
};
std::string file(const std::vector<TestActor>& actors, const std::string& main = "null") {
    std::string out = "{\"schema\": \"atto-tenant-vm-actors-v1\", \"library_sha256\": " + quoted(library) + ", \"state_bytes\": 64, \"actors\": [";
    for (std::size_t i = 0; i < actors.size(); ++i) {
        out += std::string(i ? ", " : "") + "{\"name\": \"Actor" + std::to_string(i) + "\", \"init\": " + actors[i].init + ", \"receives\": [";
        for (std::size_t k = 0; k < actors[i].receives.size(); ++k)
            out += std::string(k ? ", " : "") + "{\"message\": " + wire(actors[i].receives[k].first) + ", \"reply\": " + actors[i].receives[k].second + "}";
        out += "]}";
    }
    return out + "], \"main\": " + main + "}";
}

struct Answer {
    std::int32_t result = -1;
    std::string out;
    bool ok() const { return result == ORES_VM_C_VALUE_OK; }
};
// Calls twice, as a host does that does not know the size.
template <class F>
Answer ask(F f) {
    Answer a;
    std::uint64_t length = ~std::uint64_t{0};
    a.result = f(nullptr, 0, &length);
    if (a.result != ORES_VM_C_VALUE_TOO_LONG) {
        CHECK(length == 0);
        return a;
    }
    a.out.assign(length + 1, '#');
    std::uint64_t again = 0;
    CHECK(f(a.out.data(), length - 1, &again) == ORES_VM_C_VALUE_TOO_LONG && again == length);
    CHECK(a.out[0] == '#');
    a.result = f(a.out.data(), length, &again);
    CHECK(a.result != ORES_VM_C_VALUE_TOO_LONG && again == length && a.out.back() == '#');
    a.out.pop_back();
    return a;
}
class Types {
public:
    explicit Types(const std::string& json) {
        opened = ask([&](char* out, std::uint64_t capacity, std::uint64_t* length) {
            ores_vm_c_types_free(types_);
            return ores_vm_c_types_read(json.data(), json.size(), library.c_str(), &types_, out, capacity, length);
        });
        CHECK(opened.ok() == (types_ != nullptr));
    }
    ~Types() { ores_vm_c_types_free(types_); }
    Types(const Types&) = delete;
    Types& operator=(const Types&) = delete;
    Answer to_frame(const std::string& json, const char* type = nullptr, std::uint32_t kind = 0) const {
        return ask([&](char* out, std::uint64_t capacity, std::uint64_t* length) {
            return ores_vm_c_to_frame(types_, kind, type, json.data(), json.size(), reinterpret_cast<std::uint8_t*>(out), capacity, length);
        });
    }
    Answer from_frame(const std::string& frame, std::uint32_t kind = 0) const {
        const Bytes exact(frame.begin(), frame.end()); // so that a sanitizer sees a read after the end
        return ask([&](char* out, std::uint64_t capacity, std::uint64_t* length) {
            return ores_vm_c_from_frame(types_, kind, exact.data(), exact.size(), out, capacity, length);
        });
    }
    Answer opened;

private:
    OresVmCTypes* types_ = nullptr;
};
Types echo(const Typed& t) { return Types(file({{"null", {{t, wire(t)}}}})); }

// ------------------------------------------------------------------------

void frames_of_another_encoder(const std::string& path) {
    std::ifstream in(path);
    CHECK(in);
    int count = 0;
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> c(1);
        for (const char ch : line) {
            if (ch == '\t') c.emplace_back();
            else c.back() += ch;
        }
        CHECK(c.size() == 5);
        const Typed type{c[0], c[1]};
        std::string frame;
        for (std::size_t i = 0; i < c[3].size(); i += 2) frame += static_cast<char>(std::stoi(c[3].substr(i, 2), nullptr, 16));
        ++count;
        if (type.type.compare(0, 5, "init ") == 0) {
            const Types types(file({{wire(type), {{{"int", "I"}, "null"}}}}));
            CHECK(types.opened.ok());
            CHECK(types.to_frame(c[2], "init").out == frame);
            continue;
        }
        const Types types = echo(type);
        same(types.opened.out, "", line);
        const Answer to = types.to_frame(c[2]);
        CHECK(to.ok());
        if (to.out != frame) same("another frame", "the frame in the table", line);
        const Answer from = types.from_frame(frame);
        CHECK(from.ok());
        same(from.out, c[4] == "=" ? c[2] : c[4], line);
        // Nothing shorter or longer is that value.
        for (std::size_t n = 0; n < frame.size(); n += n < 110 ? 1 : 1 + frame.size() / 50) CHECK(types.from_frame(frame.substr(0, n)).result == ORES_VM_C_VALUE_REFUSED);
        CHECK(types.from_frame(frame + '\0').result == ORES_VM_C_VALUE_REFUSED);
    }
    CHECK(count > 50);
    std::printf("  %d frames\n", count);
}

void values_that_do_not_fit() {
    const std::string add = "class Add{val item:String;val count:int;}", shape = "T[S,I]";
    const Types t(file({{"null", {{{add, shape}, "null"}}}}));
    const auto refused = [&](const char* json, const char* why) {
        const Answer a = t.to_frame(json);
        CHECK(a.result == ORES_VM_C_VALUE_REFUSED);
        same(a.out, why, json);
    };
    CHECK(t.to_frame("{\"item\":\"a\",\"count\":1}").ok());
    refused("", "not JSON, at byte 0");
    refused("{\"item\":\"a\",\"count\":1", "not JSON, at byte 21");
    refused("{\"item\":\"a\",\"count\":1}}", "not JSON, at byte 22");
    refused("{\"item\":\"a\",\"count\":1,}", "not JSON, at byte 22");
    refused("{\"item\":\"a\",\"count\":1,\"count\":1}", "\"count\" is there twice");
    refused("{\"item\":\"a\"}", "Add.count is missing");
    refused("{\"item\":\"a\",\"count\":1,\"more\":1}", "Add: has no field \"more\"");
    refused("{\"item\":1,\"count\":1}", "Add.item: needs a string");
    refused("{\"item\":\"a\",\"count\":\"1\"}", "Add.count: needs an integer");
    refused("{\"item\":\"a\",\"count\":true}", "Add.count: needs an integer");
    refused("{\"item\":\"a\",\"count\":1.0}", "a number that is not an int");
    refused("{\"item\":\"a\",\"count\":1e3}", "a number that is not an int");
    refused("{\"item\":\"a\",\"count\":01}", "not JSON, at byte 22");
    refused("{\"item\":\"a\",\"count\":-}", "not JSON, at byte 21");
    refused("{\"item\":\"a\",\"count\":9223372036854775808}", "a number that does not fit an int");
    refused("{\"item\":\"a\",\"count\":-9223372036854775809}", "a number that does not fit an int");
    refused("{\"item\":\"a\",\"count\":99999999999999999999999}", "a number that does not fit an int");
    refused("{\"item\":\"\\ud800\",\"count\":1}", "not JSON, at byte 15");
    refused("{\"item\":\"\\udc00\",\"count\":1}", "not JSON, at byte 15");
    refused("{\"item\":\"\\x\",\"count\":1}", "not JSON, at byte 11");
    refused("{\"item\":\"a\nb\",\"count\":1}", "not JSON, at byte 10");
    refused("{\"item\":\"\xff\",\"count\":1}", "not UTF-8");
    refused("{\"item\":\"\xc0\xaf\",\"count\":1}", "not UTF-8");
    refused("{\"item\":\"\xed\xa0\x80\",\"count\":1}", "not UTF-8");
    refused("{\"item\":\"\xe2\x82\",\"count\":1}", "not UTF-8");
    refused("[1,2]", "Add: needs an object");
    refused("nul", "not JSON, at byte 0");
    same(t.to_frame(std::string("{\"item\":\"a\",\"count\":1}\0", 23)).out, "not JSON, at byte 22", "a NUL at the end");
    same(t.to_frame("{}", "Sub").out, "Actor0 does not receive Sub", "another name");
    same(t.to_frame("[]", "init").out, "Actor0 has no init", "no init");
    same(t.to_frame("{}", nullptr, 1).out, "there is no actor 1", "no such kind");
    same(t.to_frame(std::string(1000, '[')).out, "nested too deep", "depth");

    const std::string shape_type = "enum Shape{Dot{},Line{length:int;}}";
    const Types e = echo({shape_type, "T[I,I]"});
    const auto enum_refused = [&](const char* json, const char* why) { same(e.to_frame(json).out, why, json); };
    enum_refused("\"Line\"", "Shape: the case Line needs its fields");
    enum_refused("{\"Dot\":{}}", "Shape: the case Dot has no fields, so it is only \"Dot\"");
    enum_refused("\"Arc\"", "Shape: has no case \"Arc\"");
    enum_refused("{\"Line\":{\"length\":1},\"Dot\":{}}", "Shape: needs \"Case\" or {\"Case\": {...}}");
    enum_refused("{\"Line\":{\"length\":null}}", "Shape.Line.length: needs an integer");

    const Types o = echo({"Option<Option<int>>", "O[O[I]]"});
    for (const char* json : {"5", "null", "\"Some\"", "\"none\"", "{\"None\":null}", "{\"Some\":1,\"None\":1}"})
        same(o.to_frame(json).out, "Option<Option<int>>: needs \"None\" or {\"Some\": value}", json);
    same(o.to_frame("{\"Some\":5}").out, "Option<Option<int>>.Some: needs \"None\" or {\"Some\": value}", "the inner one");
    const std::string why = ": an ActorRef has no JSON, because it lets its holder send";
    const Types actors = echo({"[ActorRef<A>]", "A[I]"});
    same(actors.to_frame("[7]").out, "[ActorRef<A>][0]" + why, "an ActorRef in a message");
    std::string reply = actors.to_frame("[]").out;
    same(actors.from_frame(reply).out, "[]", "no ActorRef");
    reply.back() = '\x91';
    same(actors.from_frame(reply + '\x07').out, "[ActorRef<A>]" + why, "an ActorRef in a reply");
    const Types r = echo({"Result<[int],String>", "R[A[I],S]"});
    same(r.to_frame("[1]").out, "Result<[int],String>: needs {\"Ok\": value} or {\"Err\": value}", "[1]");
    same(r.to_frame("{\"Ok\":[1,2,\"3\"]}").out, "Result<[int],String>.Ok[2]: needs an integer", "where");
}

void one_actor_with_several_types() {
    const Typed job{"enum Job{Forget{}}", "I"}, first{"class First{val n:int;}", "T[I]"}, second{"class Second{val n:int;}", "T[I]"};
    const Typed init{"init Clerk(int,String)", "T[I,S]"}, number{"int", "I"};
    const Types t(file({{wire(init), {{number, wire(job)}, {{"String", "S"}, "null"}, {first, wire(first)}, {second, "null"}}}}, wire(number)));
    CHECK(t.opened.ok());
    const Types only_int = echo(number), only_second = echo(second), only_first = echo(first);
    CHECK(t.to_frame("5").out == only_int.to_frame("5").out);
    CHECK(t.to_frame("5", "int").out == t.to_frame("5").out);
    same(t.to_frame("{\"n\":1}").out, "it can be First or Second, so name the type in full", "two classes with the same fields");
    CHECK(t.to_frame("{\"n\":1}", "Second").out == only_second.to_frame("{\"n\":1}").out);
    CHECK(t.to_frame("{\"n\":1}", second.type.c_str()).out == only_second.to_frame("{\"n\":1}").out);
    same(t.to_frame("true").out, "int: needs an integer; String: needs a string; First: needs an object; Second: needs an object", "fits none");
    CHECK(t.to_frame("[1,\"x\"]", "init").ok());
    same(t.to_frame("[1]", "init").out, "init: takes 2 arguments, not 1", "too few");
    same(t.to_frame("[1,2]", "init").out, "init[1]: needs a string", "wrong argument");
    same(t.to_frame("[1,\"x\"]").out, "int: needs an integer; String: needs a string; First: needs an object; Second: needs an object", "init has to be named");
    // Its replies are its own, and main's are main's.
    CHECK(t.from_frame(echo(job).to_frame("\"Forget\"").out).out == "\"Forget\"");
    CHECK(t.from_frame(only_first.to_frame("{\"n\":1}").out).ok());
    same(t.from_frame(only_second.to_frame("{\"n\":1}").out).out, "not a reply of Actor0", "a type that it does not reply");
    CHECK(t.from_frame(only_int.to_frame("42").out, 1).out == "42");
    same(t.from_frame(only_first.to_frame("{\"n\":1}").out, 1).out, "not a reply of main", "a reply of an actor");
    same(t.to_frame("1", nullptr, 1).out, "main does not receive messages", "a message for main");
    same(t.from_frame("").out, "not a reply of Actor0", "an empty reply");
}

void files_that_are_not_right() {
    const Typed pair{"class Pair{val a:int;val b:bool;}", "T[I,B]"};
    const std::string right = file({{"null", {{pair, "null"}}}});
    CHECK(Types(right).opened.ok());
    const auto refused = [&](const std::string& from, const std::string& to, const char* why) {
        std::string json = right;
        const std::size_t at = json.find(from);
        CHECK(at != std::string::npos);
        json.replace(at, from.size(), to);
        same(Types(json).opened.out, why, to);
    };
    refused(library, std::string(64, 'b'), "it is about another library");
    refused("actors-v1", "actors-v2", "not an actors.json of version 1");
    refused("T[I,B]", "T[I,I]", "Actor0: the shape is not of this type");
    refused("val b:bool", "val c:bool", "Actor0: the schema is not of this type"); // names are part of it
    refused(", \"reply\": null", "", "Actor0: no \"reply\"");
    refused(", \"main\": null", "", "no \"main\"");
    refused("\"init\": null, ", "", "Actor0: no \"init\"");
    refused("\"receives\"", "\"takes\"", "Actor0: no \"receives\" as it should be");
    refused("\"main\": null}", "\"main\": null", ("not JSON, at byte " + std::to_string(right.size() - 1)).c_str());
    const auto bad_type = [](const std::string& type) {
        same(Types(file({{"null", {{{type, "I"}, "null"}}}})).opened.out, "Actor0: not a type that a message can have: " + type.substr(0, 200), type);
    };
    for (const char* type : {"", "?", "bytes", "float", "class {}", "class A{x:int;}", "class A{val x:int}", "class A{val x:int;val x:int;}", "class A{val x:int;",
                             "enum E{}", "enum E{A}", "enum E{A{},A{}}", "enum E{A{val x:int;}}", "enum E{A{x:[int];}}", "enum E{A{x:Option<int>;}}", "enum E{A{x:class C{};}}", "[int", "[int,int]", "[]", "Option<int", "Option<int,int>",
                             "Result<int>", "ActorRef<>", "int ", " int", "intint", "class A<{}", "init A(int", "init (int)", "[init A()]", "Option<?>"})
        bad_type(type);
    const auto wide = [](int fields) {
        std::string type = "enum E{A{";
        for (int i = 0; i < fields; ++i) type += "f" + std::to_string(i) + ":int;";
        return type + "},B{x:String;}}";
    };
    bad_type(wide(31)); // the compiler has no enum with more than 32 cells
    std::string full = "T[I";
    for (int i = 0; i < 30; ++i) full += ",I";
    CHECK(Types(file({{"null", {{{wide(30), full + ",S]"}, "null"}}}})).opened.ok());
    std::string deep = "int";
    for (int i = 0; i < 100; ++i) deep = "[" + deep + "]";
    same(Types(file({{"null", {{{deep, "I"}, "null"}}}})).opened.out, "Actor0: a type that is nested too deep", "depth");
    std::uint64_t length = 0;
    OresVmCTypes* none = nullptr;
    const std::string digest(64, '0');
    std::array<char, 200> why{};
    CHECK(ores_vm_c_types_read(nullptr, 0, digest.c_str(), &none, why.data(), why.size(), &length) == ORES_VM_C_VALUE_REFUSED && !none);
    CHECK(std::string(why.data(), length) != "an argument is NULL"); // no bytes can be at NULL, as many languages give them
    CHECK(ores_vm_c_to_frame(nullptr, 0, nullptr, "1", 1, nullptr, 0, &length) == ORES_VM_C_VALUE_TOO_LONG && length > 0);
    CHECK(ores_vm_c_to_frame(nullptr, 0, nullptr, "1", 1, nullptr, 0, nullptr) == ORES_VM_C_VALUE_REFUSED);
    CHECK(ores_vm_c_to_frame(nullptr, 0, nullptr, "1", 1, nullptr, 5, &length) == ORES_VM_C_VALUE_REFUSED);
    ores_vm_c_types_free(nullptr);
}

double seconds(const std::function<void()>& f) {
    const auto start = std::chrono::steady_clock::now();
    f();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// A reply is small, but the names in its type are as long as the tenant likes.
void a_small_reply_cannot_become_a_large_text() {
    const std::string name(60000, 'n');
    const Typed loud{"[class A{val " + name + ":int;}]", "A[T[I]]"}, quiet{"[enum E{A{},B{" + name + ":int;}}]", "A[T[I,I]]"};
    const std::size_t count = 100000;
    const std::string head = {static_cast<char>(0xDD), 0, 1, static_cast<char>(0x86), static_cast<char>(0xA0)};
    const auto reply = [&](const Types& t, const std::string& element) {
        std::string frame = t.to_frame("[]").out;
        frame.pop_back();
        frame += head;
        for (std::size_t i = 0; i < count; ++i) frame += element;
        return frame;
    };
    const Types l = echo(loud), q = echo(quiet);
    const std::string a = reply(l, "\x91\x07"), b = reply(q, {static_cast<char>(0x92), 0, 7});
    const double took = seconds([&] {
        const Answer shown = l.from_frame(a), hidden = q.from_frame(b);
        CHECK(shown.out.size() < 200000 && shown.out.find("longer than 16 MiB as JSON") != std::string::npos);
        CHECK(hidden.ok() && hidden.out.size() == count * 4 + 1);
    });
    std::printf("  %.2f s\n", took);
    CHECK(took < 20);
    // A count that the frame has no bytes for does nothing first.
    std::string frame = echo({"[int]", "A[I]"}).to_frame("[]").out;
    frame.pop_back();
    CHECK(!echo({"[int]", "A[I]"}).from_frame(frame + "\xDD\xFF\xFF\xFF\xFF\x01").ok());
}

// The tenant chooses how long its types and its replies are. The time is for both added up, not multiplied. When every
// value went through all cases, a reply of a megabyte could take minutes.
double there_and_back(std::size_t cases, std::size_t count) {
    std::string bare = "enum E{", fields = "class C{", shape = "T[", object = "{";
    for (std::size_t i = 0; i < cases; ++i) {
        const std::string n = std::to_string(i);
        bare += (i ? ",C" : "C") + n + "{}";
        fields += "val f" + n + ":int;";
        shape += i ? ",I" : "I";
        object += (i ? ",\"f" : "\"f") + n + "\":1";
    }
    const auto list = [&](const std::string& value) {
        std::string out = "[" + value;
        for (std::size_t i = 1; i < count; ++i) out += "," + value;
        return out + "]";
    };
    const std::string last = list("\"C" + std::to_string(cases - 1) + "\"");
    const Typed one_field{"[" + bare + ",Z{a:int;}}]", "A[T[I,I]]"};
    const std::vector<std::pair<Typed, std::string>> all = {{{"[" + bare + "}]", "A[I]"}, last}, {one_field, last},
        {one_field, list("{\"Z\":{\"a\":7}}")}, {{fields + "}", shape + "]"}, object + "}"}};
    return seconds([&] {
        for (const auto& [type, value] : all) {
            const Types t = echo(type);
            CHECK(t.opened.ok());
            const Answer frame = t.to_frame(value);
            CHECK(frame.ok() && t.from_frame(frame.out).out == value);
        }
    });
}
void long_types_and_long_replies_do_not_multiply() {
    const double short_type = there_and_back(2, 25000), long_type = there_and_back(20000, 25000);
    std::printf("  %.3f s with 2 cases, %.3f s with 20000\n", short_type, long_type);
    CHECK(long_type < 1 + 30 * short_type);

    // Without a name the value is tried with each type, so there is a limit on those.
    std::vector<std::pair<Typed, std::string>> many;
    for (int i = 0; i < 65; ++i) many.push_back({{"class M" + std::to_string(i) + "{val f" + std::to_string(i) + ":int;}", "T[I]"}, "null"});
    const Types over(file({{"null", many}}));
    CHECK(over.to_frame("{\"f0\":1}").out.find("name the type in full") != std::string::npos);
    CHECK(over.to_frame("{\"f64\":1}", "M64").ok());
    many.pop_back();
    CHECK(Types(file({{"null", many}})).to_frame("{\"f63\":1}").ok());
    // And on the JSON itself: of a value, and of the file.
    const std::string space((std::size_t{16} << 20) + 1, ' ');
    CHECK(over.to_frame(space).out.find("longer than 16 MiB as JSON") != std::string::npos);
    CHECK(Types(space.substr(0, (std::size_t{4} << 20) + 1)).opened.out.find("longer than 4 MiB as JSON") != std::string::npos);
}

// Each value has one form, and only what has that form is a reply.
void replies_in_a_form_that_no_actor_writes() {
    const auto refused = [](const Typed& type, const char* json, const Bytes& payload, const std::string& why) {
        const Types t = echo(type);
        std::string frame = t.to_frame(json).out.substr(0, 4 + 77 + 2 + 32);
        frame.append(payload.begin(), payload.end());
        const Answer a = t.from_frame(frame);
        CHECK(a.result == ORES_VM_C_VALUE_REFUSED);
        same(a.out, (type.type[0] == 'e' ? "E" : type.type) + ": " + why, json);
    };
    const std::string no = "not a value of its type";
    const auto many = [](Bytes head, std::size_t n, std::uint8_t byte) { head.insert(head.end(), n, byte); return head; };
    for (const Bytes& n : {Bytes{0xCC, 127}, {0xCD, 0, 255}, {0xCE, 0, 0, 255, 255}, {0xCF, 0, 0, 0, 0, 255, 255, 255, 255}, {0xD0, 0xE0}, {0xD0, 1},
                           {0xD1, 0xFF, 0x80}, {0xD2, 0xFF, 0xFF, 0x80, 0}, {0xD3, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0, 0, 0},
                           {0xCF, 0x80, 0, 0, 0, 0, 0, 0, 0}, {0xCA, 0, 0, 0, 0}, {0xC0}, {0xC3}})
        refused({"int", "I"}, "1", n, no);
    for (const Bytes& l : {many({0xDC, 0, 15}, 15, 1), many({0xDD, 0, 0, 255, 255}, 65535, 1), {0xDD, 0xFF, 0xFF, 0xFF, 0xFF, 1}, {0x81, 1}})
        refused({"[int]", "A[I]"}, "[]", l, no);
    for (const Bytes& s : {many({0xD9, 31}, 31, 'a'), many({0xDA, 0, 255}, 255, 'a'), many({0xDB, 0, 0, 255, 255}, 65535, 'a'), {0xC4, 1, 'a'}, {0xA2, 'a'}})
        refused({"String", "S"}, "\"\"", s, no);
    for (const Bytes& s : {Bytes{0xA2, 0xC1, 0xBF}, {0xA3, 0xE0, 0x9F, 0xBF}, {0xA4, 0xF0, 0x8F, 0xBF, 0xBF}, {0xA4, 0xF4, 0x90, 0x80, 0x80}, {0xA3, 0xED, 0xA0, 0x80},
                           {0xA1, 0x80}, {0xA2, 0xE2, 0x82}})
        refused({"String", "S"}, "\"\"", s, "a text that is not UTF-8");
    refused({"Option<int>", "O[I]"}, "\"None\"", {0x92, 1, 2}, no);
    refused({"enum E{A{},B{}}", "I"}, "\"A\"", {2}, "a case that the enum does not have");
    refused({"enum E{A{},B{}}", "I"}, "\"A\"", {0xFF}, "a case that the enum does not have");
}

// ------------------------------------------------ random types and values

struct Random {
    std::uint64_t state;
    std::uint64_t next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    }
    int below(int n) { return static_cast<int>(next() % static_cast<std::uint64_t>(n)); }
};
struct Made {
    Typed typed;
    std::function<std::string(Random&)> value; // as the core writes it
    std::string cells = {};                    // what it takes in an enum, or nothing if it cannot be there
};
// The cells of an enum: which case it is, and then as many of each form as the case that needs most of them, in the order in
// which they are first needed. So the n-th number of every case is in the same cell.
std::string cells_of(const std::vector<std::string>& cases) {
    std::string cells = "I";
    std::size_t numbers = 0, texts = 0;
    for (const std::string& one : cases) {
        std::size_t of_numbers = 0, of_texts = 0;
        for (const char form : one) {
            if (form == 'S' ? ++of_texts <= texts : ++of_numbers <= numbers) continue;
            ++(form == 'S' ? texts : numbers);
            cells += form;
        }
    }
    return cells;
}
std::string list_of_cells(const std::string& cells) {
    std::string out = "T[I";
    for (std::size_t i = 1; i < cells.size(); ++i) (out += ',') += cells[i];
    return out + "]";
}
std::string joined(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& part : parts) out += (out.empty() ? "" : ",") + part;
    return out;
}
Made make(Random& r, int depth) {
    switch (r.below(depth > 0 ? 11 : 5)) {
    case 0: case 1: return {{"int", "I"}, [](Random& v) { return std::to_string(static_cast<std::int64_t>(v.next()) >> v.below(64)); }, "I"};
    case 2: return {{"bool", "B"}, [](Random& v) { return v.below(2) ? "true" : "false"; }, "I"};
    case 3: return {{"String", "S"}, [](Random& v) {
        static const char* const pieces[] = {"a", "\xC3\xBC", "\xF0\x9F\x98\x80", "\\n", "\\\"", " ", "\\u0001", "{"};
        std::string out = "\"";
        for (int n = v.below(v.below(8) ? 6 : 300); n > 0; --n) out += pieces[v.below(8)];
        return out + "\"";
    }, "S"};
    case 4: return r.below(2) ? Made{{"void", "N"}, [](Random&) { return "null"; }}
                              : Made{{"[ActorRef<A>]", "A[I]"}, [](Random&) { return "[]"; }};
    case 5: {
        const Made of = make(r, depth - 1);
        return {{"[" + of.typed.type + "]", "A[" + of.typed.shape + "]"}, [of](Random& v) {
            std::vector<std::string> parts;
            for (int n = v.below(v.below(6) ? 4 : 20); n > 0; --n) parts.push_back(of.value(v));
            return "[" + joined(parts) + "]";
        }};
    }
    case 6: {
        const Made of = make(r, depth - 1);
        return {{"Option<" + of.typed.type + ">", "O[" + of.typed.shape + "]"}, [of](Random& v) {
            return v.below(2) ? "\"None\"" : "{\"Some\":" + of.value(v) + "}";
        }};
    }
    case 7: {
        const Made yes = make(r, depth - 1), no = make(r, depth - 1);
        return {{"Result<" + yes.typed.type + "," + no.typed.type + ">", "R[" + yes.typed.shape + "," + no.typed.shape + "]"},
                [yes, no](Random& v) { return v.below(2) ? "{\"Ok\":" + yes.value(v) + "}" : "{\"Err\":" + no.value(v) + "}"; }};
    }
    default: break;
    }
    const bool is_class = r.below(2) != 0;
    std::vector<std::vector<Made>> cases;
    std::string type, shape;
    std::vector<std::string> cells;
    for (int n = is_class ? 1 : 1 + r.below(4), i = 0; i < n; ++i) {
        cases.emplace_back();
        cells.emplace_back();
        if (!is_class) type += std::string(i ? "," : "") + "C" + std::to_string(i) + "{";
        for (int m = r.below(4), k = 0; k < m; ++k) {
            Made made = make(r, depth - 1);
            while (!is_class && made.cells.empty()) made = make(r, 0);
            cells.back() += made.cells;
            cases.back().push_back(std::move(made));
            const Made& field = cases.back().back();
            type += std::string(is_class ? r.below(2) ? "val " : "let " : "") + "f" + std::to_string(k) + ":" + field.typed.type + ";";
            shape += (shape.empty() ? "" : ",") + field.typed.shape;
        }
        if (!is_class) type += "}";
    }
    const auto fields = [](const std::vector<Made>& of, Random& v) {
        std::vector<std::string> parts;
        for (std::size_t k = 0; k < of.size(); ++k) parts.push_back("\"f" + std::to_string(k) + "\":" + of[k].value(v));
        return "{" + joined(parts) + "}";
    };
    if (is_class) return {{"class K{" + type + "}", "T[" + shape + "]"}, [=](Random& v) { return fields(cases[0], v); }};
    const std::string all = cells_of(cells);
    if (all.size() > 32) return make(r, 0);
    return {{"enum E{" + type + "}", all == "I" ? all : list_of_cells(all)}, [=](Random& v) {
        const auto i = static_cast<std::size_t>(v.below(static_cast<int>(cases.size())));
        const std::string name = "\"C" + std::to_string(i) + "\"";
        return cases[i].empty() ? name : "{" + name + ":" + fields(cases[i], v) + "}";
    }, all};
}

void random_values_come_back(int types) {
    Random r{0x9E3779B97F4A7C15u};
    int damaged = 0, still_values = 0;
    for (int i = 0; i < types; ++i) {
        const Made made = make(r, 4);
        const Types t = echo(made.typed);
        same(t.opened.out, "", made.typed.type);
        for (int k = 0; k < 5; ++k) {
            const std::string json = made.value(r);
            const Answer frame = t.to_frame(json);
            if (!frame.ok()) same(frame.out, "a frame", made.typed.type + "  " + json);
            const Answer back = t.from_frame(frame.out);
            same(back.out, json, made.typed.type);
            // Damaged replies are refused, or they are another value of the type. That value has a frame of its own.
            const std::size_t prefix = 4 + 77 + 2 + 32;
            CHECK(frame.out.size() > prefix);
            for (int n = 0; n < 10; ++n) {
                std::string bytes = frame.out;
                for (int changes = 1 + r.below(3); changes > 0; --changes) {
                    const std::size_t at = prefix + static_cast<std::size_t>(r.below(static_cast<int>(bytes.size() - prefix + 1)));
                    const char byte = static_cast<char>(r.below(3) ? 0x80 + r.below(0x80) : r.below(256));
                    const int how = r.below(3);
                    if (how == 0 || at == bytes.size()) bytes.insert(at, 1, byte);
                    else if (how == 1 && bytes.size() > prefix + 1) bytes.erase(at, 1);
                    else bytes[at] = byte;
                }
                ++damaged;
                const Answer other = t.from_frame(bytes);
                if (!other.ok()) continue;
                ++still_values;
                const Answer again = t.to_frame(other.out);
                CHECK(again.ok());
                same(t.from_frame(again.out).out, other.out, made.typed.type);
            }
        }
    }
    CHECK(still_values > damaged / 100 && still_values < damaged);
    std::printf("  %d types, %d damaged frames, %d of them still values\n", types, damaged, still_values);
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 2 || argc == 3); // FRAMES_TSV [TYPES]
#define RUN(call)                     \
    do {                              \
        std::puts("[ RUN  ] " #call); \
        std::fflush(stdout);          \
        call;                         \
    } while (0)
    RUN(frames_of_another_encoder(argv[1]));
    RUN(values_that_do_not_fit());
    RUN(one_actor_with_several_types());
    RUN(files_that_are_not_right());
    RUN(replies_in_a_form_that_no_actor_writes());
    RUN(a_small_reply_cannot_become_a_large_text());
    RUN(long_types_and_long_replies_do_not_multiply());
    RUN(random_values_come_back(argc == 3 ? std::atoi(argv[2]) : 2000));
    std::puts("TYPES_PASS");
}
