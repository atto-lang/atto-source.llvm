#include "oreslang/runtime/TenantVmTypes.hpp"
#include "oreslang/runtime/TenantVmGuestLoader.hpp"
#include "oreslang/runtime/TenantVmJson.hpp"

#include <algorithm>
#include <cstring>
#include <functional>
#include <limits>
#include <set>
#include <utility>

namespace oreslang::runtime::vm {
namespace {

using Bytes = std::vector<std::uint8_t>;

// Says where in the value it went wrong, from the outside in.
[[noreturn]] void refuse_in(const std::string& part, const ValueRefused& inner) {
    const std::string why = inner.what();
    const bool deeper = !why.empty() && (why[0] == '.' || why[0] == '[');
    refuse(part + (deeper ? "" : ": ") + why);
}
template <class F>
auto within(const char* before, const std::string& name, F f) {
    try {
        return f();
    } catch (const ValueRefused& inner) {
        refuse_in(before + name, inner);
    }
}
template <class F>
void at_index(std::size_t at, F f) {
    try {
        f();
    } catch (const ValueRefused& inner) {
        refuse_in("[" + std::to_string(at) + "]", inner);
    }
}

// Refuses to grow past the limit, so that a short reply with long names in its type cannot fill the host's memory.
class JsonWriter {
public:
    std::string out;
    void raw(const std::string& s) {
        if (s.size() > ActorTypes::kMaxJsonBytes - out.size()) refuse("longer than 16 MiB as JSON");
        out += s;
    }
    void string(const std::string& s) { raw(quoted(s)); }
};

// ------------------------------------------------------------------ types

struct Type {
    enum Kind { Int, Ref, Bool, Text, Nothing, Array, Option, Result, Class, Enum, Arguments } kind = Int;
    struct Part; // a field, a case, an element
    std::string name; // of a class or an enum
    std::vector<Part> parts;

    // Of a class and an enum, found once. A reply of a megabyte can hold a million values of an enum with a hundred
    // thousand cases, so nothing that is done for each value may go through all parts.
    std::vector<std::uint32_t> by_name; // the parts, sorted by name
    // An enum takes one value in a frame, or if a case has fields, a list of cells: an I for which case it is, and then an I or
    // an S for each that a case needs. The cases share them, and a cell that a case does not use is 0 or "".
    std::string cells = "I";
    static constexpr std::size_t kMaxCells = 32;
    bool lay_out();
    void find_out();
    const Part* part(const std::string& wanted) const;
    bool has_fields() const { return cells.size() > 1; } // an enum with at least one field in one of its cases
};
using Places = std::vector<std::uint8_t>; // which cells of an enum a value is in
struct Type::Part {
    std::string name;
    Type type;     // of a case: a Class with its fields
    Places places; // of a field of a case
};
void Type::find_out() {
    for (std::uint32_t i = 0; i < parts.size(); ++i) by_name.push_back(i);
    std::sort(by_name.begin(), by_name.end(), [&](std::uint32_t a, std::uint32_t b) { return parts[a].name < parts[b].name; });
}
// As `define_enum` in the nominal compiler: each field in turn takes the first cells of its form that its case does not use
// yet, and new ones if there are none. An enum in an enum has no list of its own. False if an enum cannot have such fields.
bool Type::lay_out() {
    for (Part& one : parts) {
        std::uint32_t used = 1;
        for (Part& field : one.type.parts) {
            const Type& of = field.type;
            const bool number = of.kind == Int || of.kind == Bool || of.kind == Ref;
            if (!number && of.kind != Text && of.kind != Enum) return false;
            for (const char form : of.kind == Enum ? of.cells : std::string(number ? "I" : "S")) {
                std::size_t at = 0;
                while (at < cells.size() && (cells[at] != form || (used >> at & 1))) ++at;
                if (at == kMaxCells) return false;
                if (at == cells.size()) cells += form;
                used |= std::uint32_t{1} << at;
                field.places.push_back(static_cast<std::uint8_t>(at));
            }
        }
    }
    return true;
}
const Type::Part* Type::part(const std::string& wanted) const {
    const auto at = std::lower_bound(by_name.begin(), by_name.end(), wanted, [&](std::uint32_t i, const std::string& s) { return parts[i].name < s; });
    return at != by_name.end() && parts[*at].name == wanted ? &parts[*at] : nullptr;
}

// Reads what `contract_type` in the nominal compiler writes: `class Line{val text:String;val total:int;}`.
class TypeReader {
public:
    explicit TypeReader(const std::string& text) : text_(text) {}
    Type read() {
        Type out;
        if (word("init ")) {
            out.kind = Type::Arguments;
            out.name = "init";
            name();
            need('(');
            list(out, ')', kMaxDepth);
        } else {
            out = type(kMaxDepth);
        }
        if (at_ != text_.size()) bad();
        return out;
    }

private:
    [[noreturn]] void bad() const { refuse("not a type that a message can have: " + text_.substr(0, 200)); }
    bool word(const char* w) {
        const std::size_t n = std::strlen(w);
        if (text_.compare(at_, n, w) != 0) return false;
        at_ += n;
        return true;
    }
    bool take(char c) {
        if (at_ == text_.size() || text_[at_] != c) return false;
        ++at_;
        return true;
    }
    void need(char c) { if (!take(c)) bad(); }

    std::string name() {
        const std::size_t start = at_;
        while (at_ < text_.size() && static_cast<std::uint8_t>(text_[at_]) > ' ' && !std::strchr("{}()[]<>:;,\"\\", text_[at_])) ++at_;
        if (at_ == start) bad();
        return text_.substr(start, at_ - start);
    }
    // One with the types it is made for, such as ActorTargets<int>.
    std::string full_name(int depth) {
        const std::size_t start = at_;
        name();
        if (take('<')) {
            Type ignored;
            list(ignored, '>', depth);
        }
        return text_.substr(start, at_ - start);
    }
    void list(Type& out, char end, int depth) {
        if (take(end)) return;
        do out.parts.push_back({"", type(depth - 1), {}}); while (take(','));
        need(end);
    }
    Type only(Type::Kind kind, std::size_t count, char end, int depth) {
        Type out;
        out.kind = kind;
        list(out, end, depth);
        if (out.parts.size() != count) bad();
        return out;
    }
    // `bindings`: each field of a class says let or val, those of an enum's case do not.
    void fields(Type& out, bool bindings, int depth) {
        need('{');
        std::set<std::string> names;
        while (!take('}')) {
            if (bindings && !word("val ") && !word("let ")) bad();
            Type::Part field;
            field.name = name();
            if (!names.insert(field.name).second) bad();
            need(':');
            field.type = type(depth - 1);
            need(';');
            out.parts.push_back(std::move(field));
        }
        out.find_out();
    }

    Type type(int depth) {
        if (depth <= 0) refuse("a type that is nested too deep");
        Type out;
        if (take('[')) return only(Type::Array, 1, ']', depth);
        if (word("Option<")) return only(Type::Option, 1, '>', depth);
        if (word("Result<")) return only(Type::Result, 2, '>', depth);
        if (word("ActorRef<")) {
            out.kind = Type::Ref;
            out.name = name();
            need('>');
        } else if (word("class ")) {
            out.kind = Type::Class;
            out.name = full_name(depth);
            fields(out, true, depth);
        } else if (word("enum ")) {
            out.kind = Type::Enum;
            out.name = full_name(depth);
            need('{');
            std::set<std::string> names;
            do {
                Type::Part one;
                one.name = name();
                if (!names.insert(one.name).second) bad();
                one.type.kind = Type::Class;
                fields(one.type, false, depth);
                out.parts.push_back(std::move(one));
            } while (take(','));
            need('}');
            if (!out.lay_out()) bad();
            out.find_out();
        } else {
            out.name = name();
            if (out.name == "int") out.kind = Type::Int;
            else if (out.name == "bool") out.kind = Type::Bool;
            else if (out.name == "String") out.kind = Type::Text;
            else if (out.name == "void") out.kind = Type::Nothing;
            else bad();
        }
        return out;
    }

    const std::string& text_;
    std::size_t at_ = 0;
};

// How a value of the type is laid out in a frame. The compiler writes this too, and both have to agree.
void add_shape(std::string& out, const Type& type) {
    const auto parts = [&](const Type& of) {
        for (const Type::Part& part : of.parts) {
            if (&part != &of.parts.front()) out += ',';
            add_shape(out, part.type);
        }
    };
    switch (type.kind) {
    case Type::Int: case Type::Ref: out += 'I'; return;
    case Type::Bool: out += 'B'; return;
    case Type::Text: out += 'S'; return;
    case Type::Nothing: out += 'N'; return;
    case Type::Array: out += "A["; parts(type); break;
    case Type::Option: out += "O["; parts(type); break;
    case Type::Result: out += "R["; parts(type); break;
    case Type::Class: case Type::Arguments: out += "T["; parts(type); break;
    case Type::Enum:
        if (!type.has_fields()) { out += 'I'; return; }
        out += 'T';
        for (std::size_t i = 0; i < type.cells.size(); ++i) { out += i ? ',' : '['; out += type.cells[i]; }
        break;
    }
    out += ']';
}

// ------------------------------------------------ MessagePack, shortest forms only

class FrameWriter {
public:
    Bytes out;
    std::function<std::int64_t(const std::string& actor, std::int64_t n)> target; // what {"ActorRef": n} stands for
    // The first byte of the number. From 0xCC on, 1, 2, 4 or 8 more bytes follow.
    static std::uint8_t first_byte(std::int64_t n) {
        if (n >= -32 && n < 128) return static_cast<std::uint8_t>(n);
        if (n >= 0) return n < 1 << 8 ? 0xCC : n < 1 << 16 ? 0xCD : n < std::int64_t{1} << 32 ? 0xCE : 0xCF;
        return n >= -(1 << 7) ? 0xD0 : n >= -(1 << 15) ? 0xD1 : n >= -(std::int64_t{1} << 31) ? 0xD2 : 0xD3;
    }
    void integer(std::int64_t n) {
        const std::uint8_t first = first_byte(n);
        if (first < 0x80 || first >= 0xE0) out.push_back(first);
        else form(first, static_cast<std::uint64_t>(n), 1 << (first & 3));
    }
    void list(std::size_t count) {
        if (count < 16) out.push_back(static_cast<std::uint8_t>(0x90 | count));
        else if (count < 1 << 16) form(0xDC, count, 2);
        else form(0xDD, count, 4);
    }
    void text(const std::string& s) {
        if (s.size() > std::numeric_limits<std::uint32_t>::max()) refuse("longer than a message can be");
        if (s.size() < 32) out.push_back(static_cast<std::uint8_t>(0xA0 | s.size()));
        else if (s.size() < 1 << 8) form(0xD9, s.size(), 1);
        else if (s.size() < 1 << 16) form(0xDA, s.size(), 2);
        else form(0xDB, s.size(), 4);
        out.insert(out.end(), s.begin(), s.end());
    }
    void boolean(bool b) { out.push_back(b ? 0xC3 : 0xC2); }
    void nothing() { out.push_back(0xC0); }

private:
    void form(std::uint8_t first, std::uint64_t n, int size) {
        out.push_back(first);
        while (size--) out.push_back(static_cast<std::uint8_t>(n >> (8 * size)));
    }
};

class FrameReader {
public:
    FrameReader(const std::uint8_t* at, const std::uint8_t* end) : at_(at), end_(end) {}
    bool done() const { return at_ == end_; }
    std::int64_t integer() {
        const unsigned first = byte();
        if (first < 0x80) return first;
        if (first >= 0xE0) return static_cast<std::int64_t>(first) - 256;
        if (first < 0xCC || first > 0xD3) bad();
        const int size = 1 << (first & 3);
        const std::uint64_t n = number(size);
        std::int64_t out = 0;
        if (first < 0xD0) {
            out = static_cast<std::int64_t>(n); // one too large for an int is negative now, and refused below
        } else {
            const int unused = 64 - 8 * size;
            out = static_cast<std::int64_t>(n << unused) >> unused;
        }
        if (FrameWriter::first_byte(out) != first) bad();
        return out;
    }
    // Each element takes at least one byte, so a count beyond that is refused before anything is done for it.
    std::size_t list() {
        const unsigned first = byte();
        std::uint64_t n = 0;
        if ((first & 0xF0) == 0x90) n = first & 15;
        else if (first == 0xDC) { if ((n = number(2)) < 16) bad(); }
        else if (first == 0xDD) { if ((n = number(4)) < 1 << 16) bad(); }
        else bad();
        if (n > left()) bad();
        return static_cast<std::size_t>(n);
    }
    void list_of(std::size_t count) { if (list() != count) bad(); }
    std::string text() {
        const unsigned first = byte();
        std::uint64_t n = 0;
        if ((first & 0xE0) == 0xA0) n = first & 31;
        else if (first == 0xD9) { if ((n = number(1)) < 32) bad(); }
        else if (first == 0xDA) { if ((n = number(2)) < 1 << 8) bad(); }
        else if (first == 0xDB) { if ((n = number(4)) < 1 << 16) bad(); }
        else bad();
        if (n > left()) bad();
        std::string out(reinterpret_cast<const char*>(at_), static_cast<std::size_t>(n));
        at_ += n;
        if (!valid_utf8(out)) refuse("a text that is not UTF-8");
        return out;
    }
    bool boolean() {
        const unsigned b = byte();
        if (b != 0xC2 && b != 0xC3) bad();
        return b == 0xC3;
    }
    void nothing() { if (byte() != 0xC0) bad(); }

private:
    [[noreturn]] void bad() const { refuse("not a value of its type"); }
    std::size_t left() const { return static_cast<std::size_t>(end_ - at_); }
    unsigned byte() {
        if (at_ == end_) bad();
        return *at_++;
    }
    std::uint64_t number(int size) {
        std::uint64_t n = 0;
        while (size--) n = n << 8 | byte();
        return n;
    }
    const std::uint8_t* at_;
    const std::uint8_t* const end_;
};

// -------------------------------------------------------- values of a type

// What one cell of an enum holds.
struct Cell {
    std::int64_t number = 0;
    std::string text;
};
Places all_cells(const Type& type) {
    Places all(type.cells.size());
    for (std::size_t i = 0; i < all.size(); ++i) all[i] = static_cast<std::uint8_t>(i);
    return all;
}
// A field has its places in the cells of its own enum, and that enum can be a field as well.
Places within_outer(const Places& outer, const Places& field) {
    Places out;
    for (const std::uint8_t at : field) out.push_back(outer[at]);
    return out;
}

void write(FrameWriter& out, const Type& type, const Json& value);

template <class Each> // (field, its value)
void each_field(const Type& type, const Json& value, Each each) {
    if (value.kind != Json::Object) refuse("needs an object");
    std::vector<const Json*> given(type.parts.size());
    const std::string* unknown = nullptr;
    for (const auto& member : value.members) {
        const Type::Part* const field = type.part(member.first);
        if (field) given[static_cast<std::size_t>(field - type.parts.data())] = &member.second;
        else if (!unknown) unknown = &member.first;
    }
    for (std::size_t i = 0; i < given.size(); ++i) {
        const Type::Part& field = type.parts[i];
        if (!given[i]) refuse("." + field.name + " is missing");
        within(".", field.name, [&] { each(field, *given[i]); });
    }
    if (unknown) refuse("has no field \"" + *unknown + "\"");
}

std::int64_t target_of(const FrameWriter& out, const Type& type, const Json& value) {
    if (!out.target) refuse("an ActorRef has no JSON, because it lets its holder send");
    if (value.kind != Json::Object || value.members.size() != 1 || value.members[0].first != "ActorRef" || value.members[0].second.kind != Json::Int)
        refuse("needs {\"ActorRef\": number}");
    return out.target(type.name, value.members[0].second.number);
}
void need(const Json& value, Json::Kind kind, const char* what) { if (value.kind != kind) refuse(std::string("needs ") + what); }

std::size_t chosen_case(const Type& type, const Json& value) {
    const bool bare = value.kind == Json::Text;
    if (!bare && (value.kind != Json::Object || value.members.size() != 1)) refuse("needs \"Case\" or {\"Case\": {...}}");
    const std::string& name = bare ? value.text : value.members[0].first;
    const Type::Part* const chosen = type.part(name);
    if (!chosen) refuse("has no case \"" + name + "\"");
    if (bare != chosen->type.parts.empty()) refuse("the case " + name + (bare ? " needs its fields" : " has no fields, so it is only \"" + name + "\""));
    return static_cast<std::size_t>(chosen - type.parts.data());
}

void fill_cells(const FrameWriter& out, std::vector<Cell>& cells, const Places& places, const Type& type, const Json& value) {
    Cell& first = cells[places[0]];
    switch (type.kind) {
    case Type::Int: need(value, Json::Int, "an integer"); first.number = value.number; return;
    case Type::Ref: first.number = target_of(out, type, value); return;
    case Type::Bool: need(value, Json::Bool, "true or false"); first.number = value.number != 0; return;
    case Type::Text: need(value, Json::Text, "a string"); first.text = value.text; return;
    default: break; // lay_out takes nothing else but enums
    }
    const std::size_t index = chosen_case(type, value);
    first.number = static_cast<std::int64_t>(index);
    const Type::Part& chosen = type.parts[index];
    if (chosen.type.parts.empty()) return;
    within(".", chosen.name, [&] {
        each_field(chosen.type, value.members[0].second, [&](const Type::Part& field, const Json& given) {
            fill_cells(out, cells, within_outer(places, field.places), field.type, given);
        });
    });
}

void write_enum(FrameWriter& out, const Type& type, const Json& value) {
    if (!type.has_fields()) return out.integer(static_cast<std::int64_t>(chosen_case(type, value)));
    std::vector<Cell> cells(type.cells.size());
    fill_cells(out, cells, all_cells(type), type, value);
    out.list(cells.size());
    for (std::size_t i = 0; i < cells.size(); ++i) type.cells[i] == 'S' ? out.text(cells[i].text) : out.integer(cells[i].number);
}

void write(FrameWriter& out, const Type& type, const Json& value) {
    const auto only = [&](const char* name) -> const Json* {
        return value.kind == Json::Object && value.members.size() == 1 && value.members[0].first == name ? &value.members[0].second : nullptr;
    };
    switch (type.kind) {
    case Type::Int: need(value, Json::Int, "an integer"); return out.integer(value.number);
    case Type::Ref: return out.integer(target_of(out, type, value));
    case Type::Bool: need(value, Json::Bool, "true or false"); return out.boolean(value.number != 0);
    case Type::Text: need(value, Json::Text, "a string"); return out.text(value.text);
    case Type::Nothing: need(value, Json::Null, "null"); return out.nothing();
    case Type::Array:
        need(value, Json::List, "an array");
        out.list(value.items.size());
        for (std::size_t i = 0; i < value.items.size(); ++i) at_index(i, [&] { write(out, type.parts[0].type, value.items[i]); });
        return;
    case Type::Option: {
        if (value.kind == Json::Text && value.text == "None") return out.list(0);
        const Json* const some = only("Some");
        if (!some) refuse("needs \"None\" or {\"Some\": value}");
        out.list(1);
        return within(".", "Some", [&] { write(out, type.parts[0].type, *some); });
    }
    case Type::Result: {
        const Json *const ok = only("Ok"), *const err = only("Err");
        if (!ok && !err) refuse("needs {\"Ok\": value} or {\"Err\": value}");
        out.list(2);
        out.boolean(ok != nullptr);
        return within(".", ok ? "Ok" : "Err", [&] { write(out, type.parts[ok ? 0 : 1].type, ok ? *ok : *err); });
    }
    case Type::Class:
        out.list(type.parts.size());
        return each_field(type, value, [&](const Type::Part& field, const Json& given) { write(out, field.type, given); });
    case Type::Arguments:
        need(value, Json::List, "an array with the arguments");
        if (value.items.size() != type.parts.size())
            refuse("takes " + std::to_string(type.parts.size()) + " arguments, not " + std::to_string(value.items.size()));
        out.list(type.parts.size());
        for (std::size_t i = 0; i < value.items.size(); ++i) at_index(i, [&] { write(out, type.parts[i].type, value.items[i]); });
        return;
    case Type::Enum: return write_enum(out, type, value);
    }
}

void read(JsonWriter& out, const Type& type, FrameReader& in);

template <class Each>
void show_fields(JsonWriter& out, const Type& type, Each each) {
    const char* before = "{";
    for (const Type::Part& field : type.parts) {
        out.raw(before);
        out.string(field.name);
        out.raw(":");
        within(".", field.name, [&] { each(field); });
        before = ",";
    }
    out.raw(type.parts.empty() ? "{}" : "}");
}

void show_cells(JsonWriter& out, const std::vector<Cell>& cells, const Places& places, const Type& type) {
    const Cell& first = cells[places[0]];
    switch (type.kind) {
    case Type::Int: return out.raw(std::to_string(first.number));
    case Type::Bool:
        if (first.number != 0 && first.number != 1) refuse("not a value of its type");
        return out.raw(first.number ? "true" : "false");
    case Type::Text: return out.string(first.text);
    case Type::Ref: refuse("an ActorRef has no JSON, because it lets its holder send");
    default: break;
    }
    if (static_cast<std::uint64_t>(first.number) >= type.parts.size()) refuse("a case that the enum does not have");
    const Type::Part& chosen = type.parts[static_cast<std::size_t>(first.number)];
    if (chosen.type.parts.empty()) return out.string(chosen.name);
    out.raw("{");
    out.string(chosen.name);
    out.raw(":");
    within(".", chosen.name, [&] {
        show_fields(out, chosen.type, [&](const Type::Part& field) { show_cells(out, cells, within_outer(places, field.places), field.type); });
    });
    out.raw("}");
}

void read(JsonWriter& out, const Type& type, FrameReader& in) {
    const auto wrapped = [&](const char* name, const Type& inner) {
        out.raw(std::string("{\"") + name + "\":");
        within(".", name, [&] { read(out, inner, in); });
        out.raw("}");
    };
    switch (type.kind) {
    case Type::Int: return out.raw(std::to_string(in.integer()));
    case Type::Ref:
        in.integer();
        refuse("an ActorRef has no JSON, because it lets its holder send");
    case Type::Bool: return out.raw(in.boolean() ? "true" : "false");
    case Type::Text: return out.string(in.text());
    case Type::Nothing: in.nothing(); return out.raw("null");
    case Type::Array: {
        const std::size_t count = in.list();
        out.raw("[");
        for (std::size_t i = 0; i < count; ++i) {
            if (i) out.raw(",");
            read(out, type.parts[0].type, in);
        }
        return out.raw("]");
    }
    case Type::Option: {
        const std::size_t count = in.list();
        if (count > 1) refuse("not a value of its type");
        return count ? wrapped("Some", type.parts[0].type) : out.string("None");
    }
    case Type::Result: {
        in.list_of(2);
        return in.boolean() ? wrapped("Ok", type.parts[0].type) : wrapped("Err", type.parts[1].type);
    }
    case Type::Class:
        in.list_of(type.parts.size());
        return show_fields(out, type, [&](const Type::Part& field) { read(out, field.type, in); });
    case Type::Arguments: refuse("not a reply");
    case Type::Enum: {
        std::vector<Cell> cells(type.cells.size());
        if (type.has_fields()) in.list_of(cells.size());
        for (std::size_t i = 0; i < cells.size(); ++i) {
            if (type.cells[i] == 'S') cells[i].text = in.text();
            else cells[i].number = in.integer();
        }
        show_cells(out, cells, all_cells(type), type);
        return;
    }
    }
}

// --------------------------------------------------------------- the file

struct Wire {
    std::string text; // the type in full
    Type type;
    Bytes prefix; // of every frame with a value of this type
    bool is_named(const std::string& name) const { return name == type.name || name == text; }
    const std::string& short_name() const { return type.name.empty() ? text : type.name; }
};

const Json& member(const Json& of, const char* name, Json::Kind kind) {
    const Json* const found = of.find(name);
    if (!found || found->kind != kind) refuse(std::string("no \"") + name + "\" as it should be");
    return *found;
}

Wire read_wire(const Json& json) {
    Wire out;
    out.text = member(json, "type", Json::Text).text;
    out.type = TypeReader(out.text).read();
    const std::string& schema = member(json, "schema", Json::Text).text;
    if (schema != "atto.type.v1." + sha256_hex(out.text.data(), out.text.size())) refuse("the schema is not of this type");
    std::string shape;
    add_shape(shape, out.type);
    if (shape != member(json, "shape", Json::Text).text) refuse("the shape is not of this type");
    shape.insert(0, "oreslang.actor.shape.v2/");
    const std::string digest = sha256_hex(shape.data(), shape.size());
    FrameWriter prefix;
    prefix.list(4);
    prefix.integer(2);
    prefix.text(schema);
    prefix.out.insert(prefix.out.end(), {0xC4, 32});
    for (std::size_t i = 0; i < digest.size(); i += 2)
        prefix.out.push_back(static_cast<std::uint8_t>(std::stoul(digest.substr(i, 2), nullptr, 16)));
    out.prefix = std::move(prefix.out);
    return out;
}

struct Actor {
    std::string name;
    std::unique_ptr<Wire> init;
    std::vector<Wire> receives, replies;
};

Bytes frame(const Wire& wire, const Json& value, const FrameWriter& like) {
    FrameWriter out = like;
    out.out = wire.prefix;
    write(out, wire.type, value);
    return std::move(out.out);
}

constexpr int kMaxTried = 64; // types for one value, because each of them reads it again

Bytes choose_frame(const Actor& actor, const std::string& type, const Json& value, const FrameWriter& like) {
    if (type == "init") {
        if (!actor.init) refuse(actor.name + " has no init");
        return within("", "init", [&] { return frame(*actor.init, value, like); });
    }
    Bytes out;
    const Wire* fits = nullptr;
    std::string why;
    int tried = 0;
    for (const Wire& wire : actor.receives) {
        if (!type.empty() && !wire.is_named(type)) continue;
        if (++tried > kMaxTried) refuse("it could be too many types, so name the type in full");
        Bytes one;
        try {
            one = within("", wire.short_name(), [&] { return frame(wire, value, like); });
        } catch (const ValueRefused& refused) {
            why += (why.empty() ? "" : "; ") + std::string(refused.what());
            continue;
        }
        if (fits) refuse("it can be " + fits->short_name() + " or " + wire.short_name() + ", so name the type in full");
        fits = &wire;
        out = std::move(one);
    }
    if (!fits) refuse(why.empty() ? actor.name + " does not receive " + (type.empty() ? "messages" : type) : why);
    return out;
}

Json read_json(const std::string& text, std::size_t most) {
    if (text.size() > most) refuse("longer than " + std::to_string(most >> 20) + " MiB as JSON");
    return JsonReader(text).read();
}

// The type that the frame says it has, or null.
const Wire* wire_of(const std::vector<Wire>& wires, const std::uint8_t* frame, std::size_t length) {
    for (const Wire& wire : wires)
        if (length >= wire.prefix.size() && std::memcmp(frame, wire.prefix.data(), wire.prefix.size()) == 0) return &wire;
    return nullptr;
}
void read_frame(JsonWriter& out, const Wire& wire, const std::uint8_t* frame, std::size_t length) {
    FrameReader in(frame + wire.prefix.size(), frame + length);
    within("", wire.short_name(), [&] { read(out, wire.type, in); });
    if (!in.done()) refuse("more bytes than the value has");
}
} // namespace

struct ActorTypes::Data {
    std::vector<Actor> kinds; // main is the last one, if there is one
    const Actor& at(std::uint32_t kind) const {
        if (kind >= kinds.size()) refuse("there is no actor " + std::to_string(kind));
        return kinds[kind];
    }
};

ActorTypes::ActorTypes(const std::string& actors_json, const std::string& library_sha256) : data_(std::make_unique<Data>()) {
    const Json file = read_json(actors_json, kMaxFileBytes);
    if (member(file, "schema", Json::Text).text != "atto-tenant-vm-actors-v1") refuse("not an actors.json of version 1");
    if (member(file, "library_sha256", Json::Text).text != library_sha256) refuse("it is about another library");
    for (const Json& json : member(file, "actors", Json::List).items) {
        Actor actor;
        actor.name = member(json, "name", Json::Text).text;
        within("", actor.name, [&] {
            const Json* const init = json.find("init");
            if (!init) refuse("no \"init\"");
            if (init->kind != Json::Null) actor.init = std::make_unique<Wire>(read_wire(*init));
            for (const Json& one : member(json, "receives", Json::List).items) {
                actor.receives.push_back(read_wire(member(one, "message", Json::Object)));
                const Json* const reply = one.find("reply");
                if (!reply) refuse("no \"reply\"");
                if (reply->kind != Json::Null) actor.replies.push_back(read_wire(*reply));
            }
        });
        data_->kinds.push_back(std::move(actor));
    }
    const Json* const main = file.find("main");
    if (!main) refuse("no \"main\"");
    if (main->kind != Json::Null) {
        Actor actor;
        actor.name = "main";
        actor.replies.push_back(read_wire(*main));
        data_->kinds.push_back(std::move(actor));
    }
}
ActorTypes::~ActorTypes() = default;

Bytes ActorTypes::to_frame(std::uint32_t kind, const std::string& type, const std::string& json) const {
    return choose_frame(data_->at(kind), type, read_json(json, kMaxJsonBytes), {});
}

Bytes ActorTypes::to_frame(std::uint32_t kind, const std::string& type, const std::string& json, const std::vector<Target>& targets) const {
    FrameWriter like;
    like.target = [&](const std::string& actor, std::int64_t n) {
        if (n < 0 || static_cast<std::uint64_t>(n) >= targets.size()) refuse("there is no target " + std::to_string(n));
        const Target& target = targets[static_cast<std::size_t>(n)];
        const std::string& name = data_->at(target.kind).name;
        if (name != actor) refuse("needs an actor " + actor + ", and target " + std::to_string(n) + " is a " + name);
        return static_cast<std::int64_t>(target.ref);
    };
    return choose_frame(data_->at(kind), type, read_json(json, kMaxJsonBytes), like);
}

std::string ActorTypes::from_frame(std::uint32_t kind, const std::uint8_t* frame, std::size_t length) const {
    const Actor& actor = data_->at(kind);
    const Wire* const wire = wire_of(actor.replies, frame, length);
    if (!wire) refuse("not a reply of " + actor.name);
    JsonWriter out;
    read_frame(out, *wire, frame, length);
    return std::move(out.out);
}

std::string ActorTypes::message_from_frame(std::uint32_t kind, const std::uint8_t* frame, std::size_t length) const {
    const Actor& actor = data_->at(kind);
    const Wire* const wire = wire_of(actor.receives, frame, length);
    if (!wire) refuse("not a message for " + actor.name);
    JsonWriter out;
    out.raw("{\"type\":");
    out.string(wire->short_name());
    out.raw(",\"value\":");
    read_frame(out, *wire, frame, length);
    out.raw("}");
    return std::move(out.out);
}
} // namespace oreslang::runtime::vm
