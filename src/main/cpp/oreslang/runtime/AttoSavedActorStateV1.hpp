#pragma once
// The bytes of a saved actor: its state, and the messages to and from it.
// atto-source.java and atto-source.net read and write the same bytes and give a
// state type the same name, so each can continue an actor that another saved. Do
// not change what is written here.
//
// Trusted host code. Nothing here knows the actor runtime.
#include "EventSourcedStorageV2.hpp" // sha256

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace atto::saved_actor_v1 {
using Bytes = std::vector<std::uint8_t>;

/// The message says why, for an operator.
struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};
/// A saved state can have this many bytes. Java refuses to read more.
inline constexpr std::size_t max_state_bytes = 1u << 20;

inline std::string hex(const atto::event_sourced_v1::Digest &digest) {
    std::string out;
    for (const auto byte : digest)
        for (const int half : {byte >> 4, byte & 15})
            out.push_back("0123456789abcdef"[half]);
    return out;
}
inline std::string sha256_hex(const Bytes &bytes) { return hex(atto::event_sourced_v1::sha256(bytes)); }
inline std::string sha256_hex(const std::string &text) { return hex(atto::event_sourced_v1::sha256(text)); }

inline bool valid_utf8(std::string_view text) {
    for (std::size_t i = 0; i < text.size();) {
        const auto at = [&](std::size_t k) { return static_cast<std::uint8_t>(text[k]); };
        const auto first = at(i);
        const std::size_t more = first < 0x80 ? 0 : first >= 0xc2 && first < 0xe0 ? 1 : first >= 0xe0 && first < 0xf0 ? 2 : first >= 0xf0 && first < 0xf5 ? 3 : 4;
        if (more == 4 || text.size() - i <= more)
            return false;
        for (std::size_t k = 1; k <= more; ++k)
            if ((at(i + k) & 0xc0) != 0x80)
                return false;
        // Too long a form, half of a surrogate pair, or past the last character.
        if ((first == 0xe0 && at(i + 1) < 0xa0) || (first == 0xed && at(i + 1) > 0x9f) ||
            (first == 0xf0 && at(i + 1) < 0x90) || (first == 0xf4 && at(i + 1) > 0x8f))
            return false;
        i += more + 1;
    }
    return true;
}

class Writer {
    Bytes out_;

  public:
    Bytes take() { return std::move(out_); }
    void room(std::size_t more) const {
        if (more > max_state_bytes || out_.size() > max_state_bytes - more)
            throw Error("the actor's state is larger than 1 MiB");
    }
    void raw(const void *data, std::size_t bytes) {
        room(bytes);
        const auto *const from = static_cast<const std::uint8_t *>(data);
        out_.insert(out_.end(), from, from + bytes);
    }
    void number(std::uint64_t value, int bytes) {
        room(static_cast<std::size_t>(bytes));
        while (bytes-- > 0)
            out_.push_back(static_cast<std::uint8_t>(value >> (8 * bytes)));
    }
    void name(std::string_view text) {
        if (text.size() > UINT16_MAX)
            throw Error("a name in the actor's state is too long to be saved");
        number(text.size(), 2);
        raw(text.data(), text.size());
    }
};
class Reader {
    const std::uint8_t *at_, *end_;

  public:
    explicit Reader(const Bytes &bytes) : at_(bytes.data()), end_(bytes.data() + bytes.size()) {}
    std::size_t left() const { return static_cast<std::size_t>(end_ - at_); }
    std::string_view raw(std::size_t bytes) {
        if (bytes > left())
            throw Error("the saved state is not readable");
        const std::string_view found(reinterpret_cast<const char *>(at_), bytes);
        at_ += bytes;
        return found;
    }
    std::uint64_t number(int bytes) {
        std::uint64_t value = 0;
        for (const char byte : raw(static_cast<std::size_t>(bytes)))
            value = value << 8 | static_cast<std::uint8_t>(byte);
        return value;
    }
    std::string_view name() { return raw(number(2)); }
};

/// One state cell of a running actor: a number, or a text. A double is the number with its bits.
struct Cell {
    std::int64_t number = 0;
    std::string text;
    bool operator==(const Cell &other) const { return number == other.number && text == other.text; }
};
/// The elements of an array, or of one column: numbers as in a cell, or texts.
struct Column {
    std::vector<std::int64_t> numbers;
    std::vector<std::string> texts;
    Column() = default;
    Column(std::vector<std::int64_t> all) : numbers(std::move(all)) {}
    Column(std::initializer_list<std::int64_t> all) : numbers(all) {}
    explicit Column(std::vector<std::string> all) : texts(std::move(all)) {}
    std::size_t size() const { return numbers.size() + texts.size(); } // one of them is empty
    bool operator==(const Column &other) const { return numbers == other.numbers && texts == other.texts; }
};
/// The value of one field. An array has a column for each `[...]` of its contract,
/// in that order, and no cells.
struct Value {
    std::vector<Cell> cells;
    std::vector<Column> columns;
    bool operator==(const Value &other) const { return cells == other.cells && columns == other.columns; }
};

/// A field's type, read from the contract that the compiler writes, for example
/// `enum Level{Low{},High{by:int;}}` (nominal_mail.rs, contract_type).
struct Type {
    enum class Kind { number, flag, text, real, choice, array, inverted };
    struct Part {
        std::string name; // empty for a payload value without one, and for an Array
        std::shared_ptr<const Type> type;
        std::vector<std::size_t> cells; // of an enum's payload, among the enum's own cells
    };
    struct Case {
        std::string name;
        std::vector<Part> parts;
        std::vector<std::size_t> saved; // the order in saved bytes: by name, because a record has none in Java
    };
    Kind kind = Kind::number;
    std::string name;             // as in a state descriptor. Behind a declared name is a hash of the definition
    std::vector<bool> text_cells; // for each cell, whether it is a String. An array has none
    std::vector<Case> cases;      // of an enum
    std::vector<Part> columns;    // of an array
    std::vector<std::size_t> saved;
    bool plain() const { return kind == Kind::choice && text_cells.size() == 1; }
};
using TypeRef = std::shared_ptr<const Type>;

/// Reads one type at the start of `rest`. Throws for one that cannot be saved.
class TypeReader {
    std::string_view rest_;
    [[noreturn]] static void no(std::string_view what) { throw Error(std::string(what) + " cannot be saved"); }

    static std::vector<std::size_t> by_name(const std::vector<Type::Part> &parts) {
        std::vector<std::size_t> order(parts.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return parts[a].name < parts[b].name; });
        return order;
    }
    static std::string hashed(const std::string &name, const std::string &definition) {
        return name + "#" + sha256_hex(definition).substr(0, 32);
    }
    static TypeRef scalar(Type::Kind kind, const char *name) {
        auto type = std::make_shared<Type>();
        type->kind = kind;
        type->name = name;
        type->text_cells = {kind == Type::Kind::text};
        return type;
    }
    // Each payload value takes the first cells of its kinds that its case does not
    // use yet, as in nominal_enum.rs.
    static std::vector<std::size_t> place(std::vector<bool> &cells, std::vector<bool> &used, const std::vector<bool> &kinds) {
        std::vector<std::size_t> places;
        for (const bool text : kinds) {
            std::size_t cell = 0;
            while (cell < cells.size() && (used[cell] || cells[cell] != text))
                ++cell;
            if (cell == cells.size()) {
                cells.push_back(text);
                used.push_back(false);
            }
            used[cell] = true;
            places.push_back(cell);
        }
        return places;
    }
    TypeRef choice(int depth) {
        auto type = std::make_shared<Type>();
        type->kind = Type::Kind::choice;
        type->text_cells = {false};
        const std::string name(until('{'));
        std::string definition = "atto-state-enum-v1\n" + name + "\n";
        do {
            Type::Case one;
            one.name = until('{');
            std::vector<bool> used(type->text_cells.size(), false);
            used[0] = true;
            while (!eat("}")) {
                Type::Part part;
                part.name = until(':');
                part.type = read(depth + 1);
                if (!eat(";") || part.type->kind == Type::Kind::array || part.type->kind == Type::Kind::inverted)
                    no("an enum with this payload");
                part.cells = place(type->text_cells, used, part.type->text_cells);
                one.parts.push_back(std::move(part));
            }
            one.saved = by_name(one.parts);
            const bool record = std::any_of(one.parts.begin(), one.parts.end(), [](const auto &part) { return !part.name.empty(); });
            definition += one.name + "=" + std::to_string(type->cases.size() + 1) + (record ? "{" : "(");
            for (const auto i : one.saved)
                definition += (one.parts[i].name.empty() ? "value" : one.parts[i].name) + ":" + one.parts[i].type->name + ",";
            definition += "\n";
            type->cases.push_back(std::move(one));
        } while (eat(","));
        if (!eat("}"))
            no("this enum");
        type->name = hashed(name, definition);
        return type;
    }
    TypeRef column(int depth) {
        const auto type = read(depth + 1);
        if (!eat("]") || (type->kind == Type::Kind::choice ? !type->plain() : type->kind >= Type::Kind::array))
            no("an array of this type");
        return type;
    }
    TypeRef inverted(int depth) {
        auto type = std::make_shared<Type>();
        type->kind = Type::Kind::inverted;
        const std::string name(until('{'));
        std::string definition = "atto-state-class-v1\n" + name + "\n";
        while (!eat("}")) {
            Type::Part part;
            if (!eat("val $") && !eat("let $"))
                no("this InvertedArray");
            part.name = until(':');
            if (!eat("["))
                no("this InvertedArray");
            part.type = column(depth);
            if (!eat(";"))
                no("this InvertedArray");
            type->columns.push_back(std::move(part));
        }
        if (type->columns.empty())
            no("an InvertedArray without columns");
        type->saved = by_name(type->columns);
        for (const auto i : type->saved)
            definition += type->columns[i].name + ":" + type->columns[i].type->name + ",";
        type->name = "InvertedArray<" + hashed(name, definition + "\n") + ">";
        return type;
    }

  public:
    explicit TypeReader(std::string_view text) : rest_(text) {}
    bool done() const { return rest_.empty(); }
    bool eat(std::string_view word) {
        const bool found = rest_.substr(0, word.size()) == word;
        if (found)
            rest_.remove_prefix(word.size());
        return found;
    }
    std::string_view until(char end) {
        const auto at = rest_.find(end);
        if (at == std::string_view::npos)
            no("this type");
        const auto found = rest_.substr(0, at);
        rest_.remove_prefix(at + 1);
        return found;
    }
    TypeRef read(int depth = 0) {
        const auto word = [&](std::string_view name) {
            return rest_.substr(0, name.size()) == name && (rest_.size() == name.size() || rest_[name.size()] == ';' || rest_[name.size()] == ']') && eat(name);
        };
        if (depth > 32)
            no("a type with this many levels");
        if (word("int"))
            return scalar(Type::Kind::number, "int");
        if (word("bool"))
            return scalar(Type::Kind::flag, "bool");
        if (word("String"))
            return scalar(Type::Kind::text, "String");
        if (word("double"))
            return scalar(Type::Kind::real, "double");
        if (eat("enum "))
            return choice(depth);
        if (eat("class $InvertedArray."))
            return inverted(depth);
        if (eat("[")) {
            auto type = std::make_shared<Type>();
            type->kind = Type::Kind::array;
            type->columns.push_back({"", column(depth), {}});
            type->saved = {0};
            type->name = "Array<" + type->columns[0].type->name + ">";
            return type;
        }
        no(rest_.substr(0, 9) == "ActorRef<" ? "E_NON_PERSISTABLE_STATE: an ActorRef" : "a value of type " + std::string(rest_.substr(0, rest_.find_first_of("{};]"))));
    }
};

struct Field {
    std::string name;
    TypeRef type;
    bool fixed = false; // `val`
    bool same(const Field &other) const { return name == other.name && type->name == other.type->name; }
};

/// The state type of one version of an actor.
struct State {
    std::vector<Field> fields;
    std::string descriptor; // what a store keeps, so that a later version knows the fields
    std::string schema;     // the name of this state type in a store

    /// `contract` is the `state` text of AttoSourceMailContractV1: `let count:int;val name:String;`
    static State read(std::string_view actor, std::string_view contract) {
        State state;
        TypeReader in(contract);
        state.descriptor = "atto.actor.state.v1|" + std::string(actor) + "|";
        while (!in.done()) {
            Field field;
            field.fixed = in.eat("val ");
            if (!field.fixed && !in.eat("let "))
                throw Error("the contract of actor " + std::string(actor) + " is not readable");
            field.name = in.until(':');
            try {
                field.type = in.read();
                if (!in.eat(";"))
                    throw Error("its type cannot be saved");
            } catch (const Error &why) {
                throw Error("field " + field.name + " of actor " + std::string(actor) + ": " + why.what());
            }
            state.descriptor += std::to_string(state.fields.size()) + ":" + field.name + ":" + field.type->name + (field.fixed ? ":let|" : ":mut|");
            state.fields.push_back(std::move(field));
        }
        state.schema = "state:" + sha256_hex(state.descriptor);
        return state;
    }
};

/// `text` is that of AttoSourceMailFieldV1: `name:type`.
inline Field read_field(std::string_view text) {
    TypeReader in(text);
    Field field;
    field.name = in.until(':');
    field.type = in.read();
    if (!in.done())
        throw Error("the type of field " + field.name + " is not readable");
    return field;
}

/// The names and types in a descriptor that a store kept.
inline std::vector<std::pair<std::string, std::string>> described(std::string_view actor, std::string_view descriptor) {
    std::vector<std::pair<std::string, std::string>> fields;
    const std::string start = "atto.actor.state.v1|" + std::string(actor) + "|";
    bool good = descriptor.substr(0, start.size()) == start;
    for (auto rest = good ? descriptor.substr(start.size()) : std::string_view{}; good && !rest.empty();) {
        const auto end = rest.find('|');
        const auto field = rest.substr(0, end);
        const auto a = field.find(':'), b = a == field.npos ? a : field.find(':', a + 1), c = field.rfind(':');
        good = end != rest.npos && b != field.npos && c > b && field.substr(0, a) == std::to_string(fields.size()) &&
               (field.substr(c) == ":mut" || field.substr(c) == ":let");
        if (good) {
            fields.emplace_back(field.substr(a + 1, b - a - 1), field.substr(b + 1, c - b - 1));
            rest.remove_prefix(end + 1);
        }
    }
    if (!good)
        throw Error("the saved state was described in a way that is not readable, or belongs to another actor type");
    return fields;
}

namespace detail {
/// The bytes of one element of a column. A text has its length there, and its bytes behind it.
inline std::size_t width(const Type &type) {
    using Kind = Type::Kind;
    return type.kind == Kind::number || type.kind == Kind::real ? 8 : type.kind == Kind::text ? 4 : type.kind == Kind::flag ? 1 : 2;
}
/// The number before a value or a column. 5 is a reference to an actor in Java, 6 and 7 are arrays.
inline std::uint8_t tag(const Type &type) {
    using Kind = Type::Kind;
    return type.kind == Kind::number ? 1 : type.kind == Kind::flag ? 2 : type.kind == Kind::text ? 3 : type.kind == Kind::real ? 8 : 4;
}
inline void write_text(Writer &out, const std::string &text) {
    if (!valid_utf8(text))
        throw Error("a String in the actor's state is not UTF-8 and cannot be saved");
    out.number(text.size(), 4);
    out.raw(text.data(), text.size());
}

/// `places` are the cells of this value among those of the whole field.
inline void write(Writer &out, const Type &type, const Value &value, const std::vector<std::size_t> &places) {
    using Kind = Type::Kind;
    switch (type.kind) {
    case Kind::number:
    case Kind::real:
        out.number(tag(type), 1);
        out.number(static_cast<std::uint64_t>(value.cells.at(places[0]).number), 8);
        return;
    case Kind::flag:
        out.number(2, 1);
        out.number(value.cells.at(places[0]).number != 0, 1);
        return;
    case Kind::text:
        out.number(3, 1);
        write_text(out, value.cells.at(places[0]).text);
        return;
    case Kind::choice: {
        const auto at = static_cast<std::uint64_t>(value.cells.at(places[0]).number);
        if (at >= type.cases.size())
            throw Error("the actor's state holds an enum value without a case");
        const auto &one = type.cases[at];
        out.number(4, 1);
        out.name(one.name);
        for (const auto i : one.saved) {
            std::vector<std::size_t> inner;
            for (const auto cell : one.parts[i].cells)
                inner.push_back(places[cell]);
            write(out, *one.parts[i].type, value, inner);
        }
        return;
    }
    case Kind::array:
    case Kind::inverted:
        break;
    }
    const bool inverted = type.kind == Kind::inverted;
    if (value.columns.size() != type.columns.size())
        throw Error("the actor's state does not fit its contract");
    out.number(inverted ? 7 : 6, 1);
    if (inverted)
        out.number(type.columns.size(), 2);
    for (const auto i : type.saved) {
        const auto &column = type.columns[i];
        const auto &[numbers, texts] = value.columns[i];
        const auto count = value.columns[0].size();
        if (value.columns[i].size() != count || !(column.type->kind == Kind::text ? numbers.empty() : texts.empty()))
            throw Error("the columns of an InvertedArray differ in length, or do not fit their contract");
        if (inverted)
            out.name(column.name);
        out.number(tag(*column.type), 1);
        const auto bytes = width(*column.type);
        if (count > max_state_bytes) // before the product below
            out.room(count);
        out.room(count * bytes);
        out.number(count, 4);
        for (const auto &text : texts)
            write_text(out, text);
        if (column.type->kind == Kind::choice) {
            out.number(column.type->cases.size(), 2);
            for (const auto &one : column.type->cases)
                out.name(one.name);
        }
        for (const auto number : numbers) {
            if (column.type->kind == Kind::choice && static_cast<std::uint64_t>(number) >= column.type->cases.size())
                throw Error("the actor's state holds an enum value without a case");
            out.number(column.type->kind == Kind::flag ? number != 0 : static_cast<std::uint64_t>(number), static_cast<int>(bytes));
        }
    }
}
inline void read(Reader &in, const Type &type, Value &value, const std::vector<std::size_t> &places) {
    using Kind = Type::Kind;
    const auto expect = [](bool good) {
        if (!good)
            throw Error("the saved state is not readable");
    };
    const auto kind = in.number(1);
    switch (type.kind) {
    case Kind::number:
    case Kind::real:
        expect(kind == tag(type));
        value.cells.at(places[0]).number = static_cast<std::int64_t>(in.number(8));
        return;
    case Kind::flag:
        expect(kind == 2);
        value.cells.at(places[0]).number = in.number(1) != 0;
        return;
    case Kind::text:
        expect(kind == 3);
        value.cells.at(places[0]).text = in.raw(in.number(4));
        expect(valid_utf8(value.cells[places[0]].text));
        return;
    case Kind::choice: {
        expect(kind == 4);
        const auto name = in.name();
        const auto found = std::find_if(type.cases.begin(), type.cases.end(), [&](const auto &one) { return one.name == name; });
        expect(found != type.cases.end());
        value.cells.at(places[0]).number = found - type.cases.begin();
        for (const auto i : found->saved) {
            std::vector<std::size_t> inner;
            for (const auto cell : found->parts[i].cells)
                inner.push_back(places[cell]);
            read(in, *found->parts[i].type, value, inner);
        }
        return;
    }
    case Kind::array:
    case Kind::inverted:
        break;
    }
    const bool inverted = type.kind == Kind::inverted;
    expect(kind == (inverted ? 7u : 6u) && (!inverted || in.number(2) == type.columns.size()));
    value.columns.resize(type.columns.size());
    for (const auto i : type.saved) {
        const auto &column = *type.columns[i].type;
        if (inverted)
            expect(in.name() == type.columns[i].name);
        expect(in.number(1) == tag(column));
        const auto count = in.number(4);
        if (column.kind == Kind::choice) {
            expect(in.number(2) == column.cases.size());
            for (const auto &one : column.cases)
                expect(in.name() == one.name);
        }
        expect(count <= in.left() / width(column));
        if (column.kind == Kind::text) {
            auto &texts = value.columns[i].texts;
            texts.reserve(count);
            for (std::uint64_t n = 0; n < count; ++n) {
                texts.emplace_back(in.raw(in.number(4)));
                expect(valid_utf8(texts.back()));
            }
            continue;
        }
        auto &numbers = value.columns[i].numbers;
        numbers.reserve(count);
        for (std::uint64_t n = 0; n < count; ++n) {
            const auto number = in.number(static_cast<int>(width(column)));
            expect(column.kind != Kind::choice || number < column.cases.size());
            numbers.push_back(static_cast<std::int64_t>(number));
        }
    }
}
inline std::vector<std::size_t> own_places(const Type &type) {
    std::vector<std::size_t> places(type.text_cells.size());
    std::iota(places.begin(), places.end(), std::size_t{0});
    return places;
}
} // namespace detail

/// Throws if a value cannot be saved, or if all of it is larger than 1 MiB.
inline Bytes encode(const std::vector<Field> &fields, const std::vector<Value> &values) {
    if (fields.size() != values.size())
        throw Error("the actor's state does not fit its contract");
    Writer out;
    out.raw("ATTOAS01", 8);
    out.number(fields.size(), 4);
    for (std::size_t i = 0; i < fields.size(); ++i) {
        out.name(fields[i].name);
        detail::write(out, *fields[i].type, values[i], detail::own_places(*fields[i].type));
    }
    return out.take();
}
/// Accepts exactly what `encode` writes for these fields.
inline std::vector<Value> decode(const std::vector<Field> &fields, const Bytes &bytes) {
    Reader in(bytes);
    const bool known = in.raw(8) == "ATTOAS01";
    if (!known || in.number(4) != fields.size())
        throw Error(known ? "the saved state does not have the fields of its description" : "the saved state is not readable");
    std::vector<Value> values;
    for (const auto &field : fields) {
        if (in.name() != field.name)
            throw Error("the saved state does not have the fields of its description");
        Value value;
        value.cells.resize(field.type->text_cells.size());
        detail::read(in, *field.type, value, detail::own_places(*field.type));
        values.push_back(std::move(value));
    }
    if (in.left() || encode(fields, values) != bytes)
        throw Error("the saved state is not readable");
    return values;
}

/// A message to an actor, or an output of one. The type `none` only ever means that
/// bytes were not readable here; it is never written.
struct Mail {
    enum class Kind { none, number, flag, text } kind = Kind::none;
    std::int64_t number = 0; // also of a bool
    std::string text;
    bool operator==(const Mail &other) const { return kind == other.kind && number == other.number && text == other.text; }
};
inline Bytes encode(const Mail &mail) {
    if (mail.kind == Mail::Kind::text) {
        if (!valid_utf8(mail.text))
            throw Error("the message is not UTF-8 and cannot be saved");
        Bytes out{'S'};
        out.insert(out.end(), mail.text.begin(), mail.text.end());
        return out;
    }
    if (mail.kind == Mail::Kind::flag)
        return {'B', static_cast<std::uint8_t>(mail.number != 0)};
    if (mail.kind != Mail::Kind::number)
        throw Error("the message cannot be saved");
    Bytes out{'I'};
    for (int shift = 56; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(static_cast<std::uint64_t>(mail.number) >> shift));
    return out;
}
/// Another backend may have stored a message of a type that is not supported here.
inline Mail decode_mail(const Bytes &bytes) {
    Mail mail;
    if (bytes.size() == 9 && bytes[0] == 'I') {
        mail.kind = Mail::Kind::number;
        std::uint64_t number = 0;
        for (std::size_t i = 1; i < 9; ++i)
            number = number << 8 | bytes[i];
        mail.number = static_cast<std::int64_t>(number);
    } else if (bytes.size() == 2 && bytes[0] == 'B' && bytes[1] <= 1) {
        mail.kind = Mail::Kind::flag;
        mail.number = bytes[1];
    } else if (!bytes.empty() && bytes[0] == 'S') {
        mail.text.assign(bytes.begin() + 1, bytes.end());
        if (valid_utf8(mail.text))
            mail.kind = Mail::Kind::text;
        else
            mail.text.clear();
    }
    return mail;
}
} // namespace atto::saved_actor_v1
