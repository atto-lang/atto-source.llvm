#pragma once
// The stored format of event-sourced actors, shared with every Atto compiler.
// It follows "Event-sourced actor storage v2" in atto-spec. Do not change what it
// writes: other compilers and atto-eventlog.rs read and write the same files.
// This is trusted host code. All calls block, and a Store has one user at a time.
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace atto::event_sourced_v1 {
using Bytes = std::vector<std::uint8_t>;
using Digest = std::array<std::uint8_t, 32>;

/// Bytes in one append, and in one event, effect, reply or saved state.
inline constexpr std::size_t MAX_BYTES = 1u << 20, MAX_ITEM = 64u << 10;
/// Events, or effects, in one append.
inline constexpr std::size_t MAX_EVENTS = 256;
/// Streams that one commit can change.
inline constexpr std::size_t MAX_STREAMS = 64;
/// One read returns no more than this, and the event that reaches the limit.
inline constexpr std::size_t MAX_PAGE_EVENTS = 1024, MAX_PAGE_BYTES = 8u << 20;
/// The form of a saved state.
inline constexpr std::uint32_t SNAPSHOT_SCHEMA = 1;

/// The message is a code such as STALE_EPOCH.
struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};
[[noreturn]] inline void fail(const std::string& code) { throw Error(code); }
/// An error of one part of a commit that changes several streams.
struct PartError : Error {
    std::size_t part;
    PartError(std::size_t which, const std::string& code) : Error(code), part(which) {}
};

inline void put32(Bytes& out, std::uint64_t n) {
    if (n > UINT32_MAX) fail("TOO_LARGE");
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<std::uint8_t>(n >> shift));
}
inline void put64(Bytes& out, std::uint64_t n) {
    for (int shift = 56; shift >= 0; shift -= 8) out.push_back(static_cast<std::uint8_t>(n >> shift));
}
template <class Text> void put_prefixed(Bytes& out, const Text& bytes) {
    put32(out, bytes.size());
    out.insert(out.end(), bytes.begin(), bytes.end());
}

template <class Text> Digest sha256(const Text& input) {
    static constexpr std::uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    std::uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    Bytes data(input.begin(), input.end());
    const std::uint64_t bits = static_cast<std::uint64_t>(data.size()) * 8;
    data.push_back(0x80);
    while (data.size() % 64 != 56) data.push_back(0);
    put64(data, bits);
    const auto turn = [](std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
    for (std::size_t at = 0; at < data.size(); at += 64) {
        std::uint32_t w[64], s[8];
        for (std::size_t i = 0; i < 16; ++i)
            w[i] = static_cast<std::uint32_t>(data[at + 4 * i]) << 24 | static_cast<std::uint32_t>(data[at + 4 * i + 1]) << 16 |
                   static_cast<std::uint32_t>(data[at + 4 * i + 2]) << 8 | data[at + 4 * i + 3];
        for (int i = 16; i < 64; ++i)
            w[i] = w[i - 16] + w[i - 7] + (turn(w[i - 15], 7) ^ turn(w[i - 15], 18) ^ (w[i - 15] >> 3)) +
                   (turn(w[i - 2], 17) ^ turn(w[i - 2], 19) ^ (w[i - 2] >> 10));
        std::memcpy(s, h, sizeof s);
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t a = s[7] + (turn(s[4], 6) ^ turn(s[4], 11) ^ turn(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + K[i] + w[i];
            const std::uint32_t b = (turn(s[0], 2) ^ turn(s[0], 13) ^ turn(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            std::memmove(s + 1, s, 7 * sizeof *s);
            s[4] += a;
            s[0] = a + b;
        }
        for (int i = 0; i < 8; ++i) h[i] += s[i];
    }
    Digest out{};
    for (std::size_t i = 0; i < 32; ++i) out[i] = static_cast<std::uint8_t>(h[i / 4] >> (24 - 8 * (i % 4)));
    return out;
}
template <class Text> std::string hex(const Text& bytes) {
    std::string out;
    for (const std::uint8_t b : bytes) {
        out += "0123456789abcdef"[b >> 4];
        out += "0123456789abcdef"[b & 15];
    }
    return out;
}

/// One number or piece of text. Compiled actors use the same layout. A bool is 0 or
/// 1, and a string has its length in `number`. The text is not owned.
struct Cell {
    std::int64_t number;
    const char* text;
};

/// A row of cells and the encoded value that their text points into.
/// It can move but not copy, because a copy would point into the original.
struct Value {
    Bytes bytes;
    std::vector<Cell> cells;
    Value() = default;
    Value(Bytes encoded, std::size_t width) : bytes(std::move(encoded)), cells(width, Cell{0, nullptr}) {}
    Value(Value&&) = default;
    Value& operator=(Value&&) = default;
};

inline bool is_utf8(std::string_view s) {
    for (std::size_t i = 0; i < s.size();) {
        const auto byte = [&](std::size_t at) { return at < s.size() ? static_cast<std::uint8_t>(s[at]) : 0u; };
        const std::uint32_t first = byte(i);
        if (first < 0x80) { ++i; continue; }
        const std::size_t length = first >= 0xF0 ? 4 : first >= 0xE0 ? 3 : 2;
        if (first < 0xC2 || first > 0xF4) return false;
        std::uint32_t point = first & (0x7Fu >> length);
        for (std::size_t j = 1; j < length; ++j) {
            if ((byte(i + j) & 0xC0) != 0x80) return false;
            point = point << 6 | (byte(i + j) & 0x3F);
        }
        if ((length == 3 && point < 0x800) || (length == 4 && point < 0x10000) || point > 0x10FFFF ||
            (point >= 0xD800 && point <= 0xDFFF)) return false;
        i += length;
    }
    return true;
}

/// A type in its stored text form, such as "record\nbalance:int,closed:bool\n".
class Type {
public:
    enum class Kind { Int, Bool, Text };
    struct Case {
        std::string name;
        std::vector<std::pair<std::string, Kind>> fields;
    };

    explicit Type(std::string stored) : text_(std::move(stored)) {
        std::string_view rest = text_;
        if (const auto kind = scalar(rest)) { cases_ = {{"", {{"", *kind}}}}; return; }
        const auto line = [&] {
            const auto end = rest.find('\n');
            if (end == rest.npos) bad();
            const auto found = rest.substr(0, end);
            rest.remove_prefix(end + 1);
            return found;
        };
        const auto form = line();
        if (form == "record") {
            form_ = Form::Record;
            cases_.push_back({"", fields(line())});
        } else if (form == "enum") {
            form_ = Form::Enum;
            do {
                const auto one = line();
                const auto open = one.find('{');
                if (open == one.npos || one.back() != '}' || !is_name(one.substr(0, open)) || cases_.size() == 256) bad();
                const auto inside = one.substr(open + 1, one.size() - open - 2);
                for (const auto& other : cases_) if (other.name == one.substr(0, open)) bad();
                cases_.push_back({std::string(one.substr(0, open)), inside.empty() ? decltype(Case::fields){} : fields(inside)});
            } while (!rest.empty());
        } else bad();
        if (!rest.empty()) bad();
    }

    const std::string& text() const { return text_; }
    bool is_enum() const { return form_ == Form::Enum; }
    /// Cells that can hold any value. The compiler computes the same number.
    std::size_t width() const {
        std::size_t most = 0;
        for (const auto& one : cases_) most = std::max(most, one.fields.size());
        return most + 1;
    }
    /// The fields of a case, counted from 1, in stored order. A record and a plain value
    /// have one case. Null if there is no such case.
    const std::vector<std::pair<std::string, Kind>>* fields_of(std::int64_t position) const {
        if (position < 1 || static_cast<std::uint64_t>(position) > cases_.size()) return nullptr;
        return &cases_[static_cast<std::size_t>(position - 1)].fields;
    }
    /// True if this enum only adds cases after the older one's.
    bool extends(const Type& older) const {
        return text_ == older.text_ ||
               (form_ == Form::Enum && older.form_ == Form::Enum && text_.compare(0, older.text_.size(), older.text_) == 0);
    }

    /// Fails unless the bytes are exactly one value in its only encoding.
    Value decode(Bytes bytes) const {
        Value value(std::move(bytes), width());
        std::size_t at = 0;
        const auto take = [&](std::size_t count) {
            if (count > value.bytes.size() - at) fail("CORRUPT_VALUE");
            std::uint64_t n = 0;
            for (std::size_t i = 0; i < count; ++i) n = n << 8 | value.bytes[at++];
            return n;
        };
        const std::uint64_t position = form_ == Form::Enum ? take(4) : 1;
        if (position < 1 || position > cases_.size()) fail("UNKNOWN_CASE");
        value.cells[0].number = static_cast<std::int64_t>(position);
        std::size_t next = 1;
        for (const auto& field : cases_[position - 1].fields) {
            Cell& cell = value.cells[next++];
            if (field.second == Kind::Int) cell.number = static_cast<std::int64_t>(take(8));
            else if (field.second == Kind::Bool) {
                cell.number = static_cast<std::int64_t>(take(1));
                if (cell.number > 1) fail("CORRUPT_VALUE");
            } else {
                const std::uint64_t length = take(4);
                if (length > value.bytes.size() - at) fail("CORRUPT_VALUE");
                cell = {static_cast<std::int64_t>(length), reinterpret_cast<const char*>(value.bytes.data() + at)};
                if (!is_utf8({cell.text, static_cast<std::size_t>(length)})) fail("CORRUPT_VALUE");
                at += length;
            }
        }
        if (at != value.bytes.size()) fail("CORRUPT_VALUE");
        return value;
    }

    Bytes encode(const Cell* cells) const {
        Bytes out;
        if (form_ == Form::Enum) put32(out, static_cast<std::uint64_t>(cells[0].number));
        put_fields(out, cells);
        return out;
    }

    /// The bytes that identify a command. They name the case and its fields, so a
    /// changed command type cannot match an old command.
    Bytes identity(const Cell* cells) const {
        if (text_ == "int") return encode(cells);
        Bytes out;
        if (form_ == Form::Scalar) put_prefixed(out, text_);
        else {
            const Case& one = case_of(cells);
            std::string shape = (form_ == Form::Enum ? "enum " : "record ") + one.name + "{";
            for (const auto& field : one.fields) shape += field.first + ":" + name(field.second) + ",";
            put_prefixed(out, shape + "}");
        }
        put_fields(out, cells);
        return out;
    }

private:
    enum class Form { Scalar, Record, Enum };

    [[noreturn]] static void bad() { fail("UNSUPPORTED_TYPE"); }
    static const char* name(Kind kind) { return kind == Kind::Int ? "int" : kind == Kind::Bool ? "bool" : "string"; }
    static std::optional<Kind> scalar(std::string_view word) {
        for (const Kind kind : {Kind::Int, Kind::Bool, Kind::Text}) if (word == name(kind)) return kind;
        return std::nullopt;
    }
    static bool is_name(std::string_view s) {
        if (s.empty() || (s[0] >= '0' && s[0] <= '9')) return false;
        for (const char c : s)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
        return true;
    }
    static decltype(Case::fields) fields(std::string_view list) {
        decltype(Case::fields) out;
        for (bool more = true; more;) {
            const auto comma = list.find(',');
            more = comma != list.npos;
            const auto field = list.substr(0, comma);
            if (more) list.remove_prefix(comma + 1);
            const auto colon = field.find(':');
            if (colon == field.npos || !is_name(field.substr(0, colon)) || out.size() == 64) bad();
            const auto kind = scalar(field.substr(colon + 1));
            if (!kind) bad();
            for (const auto& other : out) if (other.first == field.substr(0, colon)) bad();
            out.emplace_back(field.substr(0, colon), *kind);
        }
        return out;
    }
    const Case& case_of(const Cell* cells) const {
        const std::int64_t position = cells[0].number;
        if (position < 1 || static_cast<std::uint64_t>(position) > cases_.size()) fail("UNKNOWN_CASE");
        return cases_[static_cast<std::size_t>(position - 1)];
    }
    void put_fields(Bytes& out, const Cell* cells) const {
        const Cell* cell = cells;
        for (const auto& field : case_of(cells).fields) {
            ++cell;
            if (field.second == Kind::Int) put64(out, static_cast<std::uint64_t>(cell->number));
            else if (field.second == Kind::Bool) out.push_back(cell->number != 0);
            else put_prefixed(out, std::string_view(cell->number ? cell->text : "", static_cast<std::size_t>(cell->number)));
            if (out.size() > MAX_BYTES) fail("TOO_LARGE");
        }
    }

    std::string text_;
    Form form_ = Form::Scalar;
    std::vector<Case> cases_;
};

struct Stream {
    std::string tenant, space, type, key;

    /// The stored ID. Names are ASCII here, because this host cannot check that other
    /// text is NFC.
    Bytes id() const {
        Bytes out{1};
        for (const std::string* part : {&tenant, &space, &type}) put_prefixed(out, checked(*part));
        out.push_back(1);  // The key is text.
        put_prefixed(out, checked(key));
        return out;
    }
    static const std::string& checked(const std::string& name) {
        bool blank = true;
        for (const char c : name) {
            if (c < 32 || c > 126) fail("INVALID_NAME");
            blank &= c == ' ';
        }
        if (blank || name.size() > 128) fail("INVALID_NAME");
        return name;
    }
};

/// The digest of a name and its parts. Parts cannot run into each other, because each
/// one has its length in front.
template <class... Part> Digest digest(std::string_view name, const Part&... parts) {
    Bytes out(name.begin(), name.end());
    out.push_back(0);
    const auto put = [&](const auto& part) {
        if constexpr (std::is_integral_v<std::decay_t<decltype(part)>>) {
            put64(out, sizeof(part));
            if constexpr (sizeof(part) == 4) put32(out, static_cast<std::uint32_t>(part));
            else put64(out, static_cast<std::uint64_t>(part));
        } else {
            put64(out, part.size());
            out.insert(out.end(), part.begin(), part.end());
        }
    };
    (put(parts), ...);
    return sha256(out);
}
inline Digest digest_all(std::string_view name, const std::vector<Bytes>& parts) {
    Bytes out(name.begin(), name.end());
    out.push_back(0);
    for (const Bytes& part : parts) {
        put64(out, part.size());
        out.insert(out.end(), part.begin(), part.end());
    }
    return sha256(out);
}

struct Event {
    /// 0 declares a type. Otherwise the enum case, counted from 1.
    std::uint32_t kind, schema;
    Bytes payload;
};
/// The stored answer to one command.
struct Receipt {
    /// The version after the command.
    std::int64_t version;
    Bytes reply;
    bool duplicate;
};
struct Append {
    std::string operation;
    Bytes request;
    /// The version that the command was decided against.
    std::int64_t expected = 0;
    std::vector<Event> events;
    Bytes reply;
    std::vector<Bytes> outbox;
    /// The state after the command, if it should be saved as well.
    std::optional<Bytes> snapshot;

    bool fits() const {
        std::size_t total = 0;
        bool small = !operation.empty() && operation.size() <= 128 && events.size() <= MAX_EVENTS && outbox.size() <= MAX_EVENTS;
        const auto add = [&](const Bytes& item) { total += item.size(); small &= item.size() <= MAX_ITEM; };
        add(request);
        add(reply);
        for (const Event& event : events) add(event.payload);
        for (const Bytes& item : outbox) add(item);
        return small && total <= MAX_BYTES;
    }
};
/// What one commit does to one of its streams.
struct Part {
    Bytes stream;
    std::int64_t epoch = 0;
    Append append;
};
/// The limits of one append hold for all parts together.
inline bool fit_together(const std::vector<Part>& parts) {
    std::size_t events = 0, effects = 0, bytes = parts.empty() ? 0 : parts[0].append.request.size();
    for (const Part& part : parts) {
        const Append& a = part.append;
        if (!a.fits()) return false;
        events += a.events.size();
        effects += a.outbox.size();
        bytes += a.reply.size();
        for (const Event& event : a.events) bytes += event.payload.size();
        for (const Bytes& item : a.outbox) bytes += item.size();
    }
    return events <= MAX_EVENTS && effects <= MAX_EVENTS && bytes <= MAX_BYTES;
}
struct Snapshot {
    std::int64_t version;
    std::uint32_t schema;
    Bytes state;
};
struct Taken {
    std::int64_t epoch = 0, head = 0;
    std::optional<Snapshot> snapshot;
};
/// Events in order. Ask for the next ones if there can be more.
struct Page {
    bool more = false;
    std::vector<Event> events;
};
/// Something to send that no receiver has confirmed. It names itself with `id`.
struct Effect {
    std::int64_t entry = 0;
    std::string operation;
    std::int64_t position = 0;
    /// The same each time the effect is sent, and different for every other effect.
    std::string id;
    std::string type;
    Bytes value;
};

inline std::string effect_id(const Bytes& stream, const std::string& operation, std::int64_t position) {
    return hex(digest("atto-effect-v1", stream, operation, position));
}

/// Reads an effect as it is in the outbox: its type and then its value.
inline Effect stored_effect(const Bytes& stream, std::int64_t entry, std::string operation, std::int64_t position, const Bytes& payload) {
    std::size_t length = 0;
    for (std::size_t i = 0; i < 4 && i < payload.size(); ++i) length = length << 8 | payload[i];
    if (payload.size() < 4 || length > payload.size() - 4) fail("CORRUPT_JOURNAL");
    const auto value = payload.begin() + 4 + static_cast<std::ptrdiff_t>(length);
    Effect effect;
    effect.entry = entry;
    effect.operation = std::move(operation);
    effect.position = position;
    effect.id = effect_id(stream, effect.operation, position);
    effect.type.assign(payload.begin() + 4, value);
    effect.value.assign(value, payload.end());
    return effect;
}

/// How a journal names a request.
inline Digest request_digest(const Bytes& request) { return digest("atto-journal-request-v1", request); }

/// A transaction over streams in different journals. It has this name in all of them.
struct TransactionName {
    std::string operation;
    Digest request;
};
enum class Decision { None, Committed, Cancelled };
struct Settled {
    Decision decision = Decision::None;
    /// Only after a decision.
    Receipt receipt{0, {}, false};
};
/// What a stream waits for, and where the decision is.
struct InDoubt {
    TransactionName name;
    Bytes home;
};

/// A journal that keeps the actors of one tenant. Store is one file on this computer.
/// Every call blocks until the data is safe, and throws Error if it fails.
class Storage {
public:
    Storage() = default;
    virtual ~Storage() = default;
    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

    virtual const std::string& tenant() const = 0;
    /// Makes the caller the only owner, with a new epoch. After this, earlier owners
    /// cannot write. The error HELD means that the last owner is still there. Nothing
    /// changed then, so try again later.
    virtual Taken take(const Bytes& stream) = 0;
    /// The checked events after a version, up to a limit.
    virtual Page read(const Bytes& stream, std::int64_t epoch, std::int64_t after) = 0;
    /// The stored answer to an operation, or nothing if it is new.
    virtual std::optional<Receipt> find_operation(const Bytes& stream, std::int64_t epoch, const std::string& operation, const Bytes& request) = 0;
    /// Stores everything about one command, or nothing. A command that is stored
    /// already gives its first answer. The error COMMIT_FAILED means that the command
    /// can be stored or still get there. Only a repeat that succeeds settles it. TOO_LARGE
    /// means that this command is not stored, also not by an earlier attempt. The saved
    /// state can be left out, because a start also works without it.
    virtual Receipt append(const Bytes& stream, std::int64_t epoch, const Append& append) = 0;
    /// Stores one command that changes several streams, or nothing at all. The parts have
    /// different streams, and the same operation and request. The result has one receipt for
    /// each part, in their order. The errors are those of append(), and a PartError says
    /// which part has the problem.
    virtual std::vector<Receipt> append_all(const std::vector<Part>&) { fail("NOT_SUPPORTED"); }
    /// The stored answers to append_all(), or nothing if the operation is new.
    virtual std::optional<std::vector<Receipt>> find_operation_all(const std::vector<Part>&) { fail("NOT_SUPPORTED"); }
    /// Streams in different journals change together in these steps. One stream is the home.
    /// The others promise their change with prepare(). Then the home decides, with append() or
    /// cancel(), and the others follow with commit_prepared() or cancel(). The rules are in
    /// docs/CONTRACT.md of atto-eventlog.rs. EventSourcedJournalsV1.hpp does all of it.
    ///
    /// Stores a change that nobody sees yet. Until the decision, the stream takes no other
    /// command and gives STREAM_RESERVED. `home` is for the one who has to find the decision.
    virtual Settled prepare(const Part&, const Bytes&) { fail("NOT_SUPPORTED"); }
    /// Makes a promised change visible. The home has committed.
    virtual Receipt commit_prepared(const Bytes&, std::int64_t, const TransactionName&) { fail("NOT_SUPPORTED"); }
    /// In the home, this decides that the transaction is cancelled, for good. In the others,
    /// it follows that. OPERATION_CONFLICT means that it is committed.
    virtual Receipt cancel(const Bytes&, std::int64_t, const TransactionName&, const Bytes&) { fail("NOT_SUPPORTED"); }
    /// What the stream waits for. Anyone can ask.
    virtual std::optional<InDoubt> in_doubt(const Bytes&) { return std::nullopt; }
    /// The streams of this tenant that wait for a decision, in their order, after a stream or
    /// nothing, and up to a limit. Anyone can ask. It can come from a node that is behind.
    virtual std::vector<Bytes> waiting(const Bytes&, std::size_t) { fail("NOT_SUPPORTED"); }
    /// What the home has decided. None can change, and can come from a node that is behind.
    virtual Settled decision(const Bytes&, const TransactionName&) { fail("NOT_SUPPORTED"); }
    /// Runs each work, and then makes everything that they stored safe at once. A work that
    /// fails undoes only what it did itself. It must not throw. After an error, nothing of
    /// any work is known to be stored or not, as after COMMIT_FAILED.
    virtual void together(const std::vector<std::function<void()>>& works) {
        for (const auto& work : works) work();
    }
    /// Saves the state at the newest version, so that the next owner reads fewer events.
    virtual void save_snapshot(const Bytes& stream, std::int64_t epoch, std::int64_t version, const Bytes& state) = 0;
    /// Effects that are not confirmed, oldest first, after an entry and up to a limit.
    virtual std::vector<Effect> pending(const Bytes& stream, std::int64_t epoch, std::int64_t after) = 0;
    /// Records that the receiver has stored an effect. Repeating it does no harm.
    virtual void confirm(const Bytes& stream, std::int64_t epoch, const std::string& operation, std::int64_t position) = 0;
    /// Says that the owners here are still there. Only needed if take() can give HELD.
    virtual void renew() {}
    /// The actors are spread over several journals, and this is one of them. Programs that know
    /// of only one must not open it any more, or they would start an actor again that lives
    /// elsewhere. Throws JOURNAL_ORDER if it already has actors.
    virtual void one_of_several() {}
    /// Lets the next owner take the stream at once.
    virtual void release(const Bytes&, std::int64_t) {}
};

/// The journal of atto-eventlog.rs in one SQLite file on a local disk. Both programs
/// can use the same file. Its rules are in docs/CONTRACT.md there.
class Store : public Storage {
public:
    /// Without `several`, this refuses a file that is one of several journals.
    Store(const std::string& file, std::string tenant, bool several = false) : tenant_(std::move(tenant)) {
        Stream::checked(tenant_);
        if (file.empty() || file[0] != '/' || file.find('\0') != file.npos) fail("INVALID_PATH");
        if (sqlite3_open_v2(file.c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr) != SQLITE_OK) {
            sqlite3_close(db_);
            fail("SQLITE_OPEN_FAILED");
        }
        try {
            check(sqlite3_busy_timeout(db_, 5000));
            // On macOS, only fullfsync makes the drive write out its own cache.
            use_log();
            for (const char* sql : {"PRAGMA synchronous=FULL", "PRAGMA fullfsync=ON", "PRAGMA foreign_keys=ON"}) run(sql);
            if (number("SELECT journal_mode='wal' FROM pragma_journal_mode") != 1 || number("PRAGMA synchronous") != 2 || number("PRAGMA fullfsync") != 1)
                fail("SQLITE_NOT_DURABLE");
            write([&] {
                const std::int64_t format = number("PRAGMA user_version"), tables = number("SELECT count(*) FROM sqlite_master");
                if (format == 0 && tables == 0) {
                    for (const char* sql : SCHEMA) run(sql);
                    run("PRAGMA user_version=1");
                } else if (format == SEVERAL && tables != 0) {
                    if (!several) fail("ONE_OF_SEVERAL_JOURNALS");
                } else if (format != 1 || tables == 0) fail("NOT_A_JOURNAL");
                for (const char* sql : LATER) run(sql);  // Older files do not have these.
                return 0;
            });
        } catch (...) {
            sqlite3_close(db_);
            throw;
        }
    }
    ~Store() override { sqlite3_close(db_); }

    const std::string& tenant() const override { return tenant_; }

    void one_of_several() override {
        write([&] {
            if (number("PRAGMA user_version") == SEVERAL) return 0;
            if (number("SELECT count(*) FROM streams") != 0) fail("JOURNAL_ORDER: a journal with actors cannot become one of several");
            run(("PRAGMA user_version=" + std::to_string(SEVERAL)).c_str());
            return 0;
        });
    }

    /// Never gives HELD. Earlier owners can also not read after this.
    Taken take(const Bytes& stream) override {
        return write([&] {
            const auto now = find(stream);
            Taken out;
            out.epoch = now ? now->epoch + 1 : 1;
            out.head = now ? now->head : 0;
            if (now) changed(Query(db_, "UPDATE streams SET epoch=? WHERE id=?").bind(out.epoch).bind(stream));
            else changed(Query(db_, "INSERT INTO streams VALUES(?,?,0,?)").bind(stream).bind(out.epoch).bind(genesis(stream)));
            out.snapshot = snapshot(stream);
            return out;
        });
    }

    Page read(const Bytes& stream, std::int64_t epoch, std::int64_t after) override {
        return transaction("BEGIN", [&] {
            const Head now = owned(stream, epoch);
            if (after < 0 || after > now.head) fail("INVALID_POSITION");
            Digest chain = genesis(stream);
            if (after > 0) {
                const auto found = event_digest(stream, after);
                if (!found) fail("CORRUPT_JOURNAL");
                chain = *found;
            }
            Page page;
            Query q(db_, "SELECT sequence,epoch,operation,kind,schema,payload,digest FROM events WHERE stream=? AND sequence>? ORDER BY sequence");
            q.bind(stream).bind(after);
            std::int64_t last = after;
            bool full = false;
            for (std::size_t bytes = 0; !full && q.row();) {
                Event event{q.small(3), q.small(4), q.blob(5)};
                chain = event_digest(chain, ++last, q.number(1), q.text(2), event);
                if (q.number(0) != last || q.digest(6) != chain) fail("CORRUPT_JOURNAL");
                bytes += event.payload.size();
                page.events.push_back(std::move(event));
                full = page.events.size() == MAX_PAGE_EVENTS || bytes >= MAX_PAGE_BYTES;
            }
            if (last > now.head || (!full && last != now.head) || (last == now.head && chain != now.digest)) fail("CORRUPT_JOURNAL");
            page.more = last != now.head;
            return page;
        });
    }

    std::optional<Receipt> find_operation(const Bytes& stream, std::int64_t epoch, const std::string& operation, const Bytes& request) override {
        return write([&] {
            owned(stream, epoch);
            return lookup(stream, operation, request_digest(request));
        });
    }

    Receipt append(const Bytes& stream, std::int64_t epoch, const Append& a) override {
        if (!a.fits()) fail("TOO_LARGE");
        return write([&] {
            const Head now = owned(stream, epoch);
            const Digest request = request_digest(a.request);
            if (auto old = lookup(stream, a.operation, request)) return std::move(*old);
            if (promised(stream)) fail("STREAM_RESERVED");
            if (now.head != a.expected) fail("VERSION_CONFLICT");
            return insert(stream, a, now, request);
        });
    }

    std::vector<Receipt> append_all(const std::vector<Part>& parts) override {
        if (!fit_together(parts)) fail("TOO_LARGE");
        const Digest request = request_to_all(parts);
        return write([&] {
            const std::vector<Head> now = owned_all(parts);
            if (auto old = lookup_all(parts, request)) return std::move(*old);
            for (std::size_t i = 0; i < parts.size(); ++i) {
                if (promised(parts[i].stream)) throw PartError(i, "STREAM_RESERVED");
                if (now[i].head != parts[i].append.expected) throw PartError(i, "VERSION_CONFLICT");
            }
            std::vector<Receipt> out;
            for (std::size_t i = 0; i < parts.size(); ++i) out.push_back(insert(parts[i].stream, parts[i].append, now[i], request));
            return out;
        });
    }

    std::optional<std::vector<Receipt>> find_operation_all(const std::vector<Part>& parts) override {
        const Digest request = request_to_all(parts);
        return write([&] {
            owned_all(parts);
            return lookup_all(parts, request);
        });
    }

    Settled prepare(const Part& part, const Bytes& home) override {
        const Append& a = part.append;
        if (!a.fits() || home.size() > MAX_ITEM) fail("TOO_LARGE");
        const Digest request = request_digest(a.request);
        return write([&] {
            const Head now = owned(part.stream, part.epoch);
            Settled old = decided(part.stream, {a.operation, request});
            if (old.decision != Decision::None) return old;
            if (const auto other = promised(part.stream)) {
                if (other->name.operation != a.operation) fail("STREAM_RESERVED");
                if (other->name.request != request) fail("OPERATION_CONFLICT");
                return old;
            }
            if (now.head != a.expected) fail("VERSION_CONFLICT");
            const Bytes change = put_change(a);
            changed(Query(db_, "INSERT INTO prepared VALUES(?,?,?,?,?,?,?)").bind(part.stream).bind(a.operation).bind(request).bind(a.expected)
                        .bind(home).bind(change).bind(promise_digest(part.stream, {a.operation, request}, a.expected, home, change)));
            return old;
        });
    }

    Receipt commit_prepared(const Bytes& stream, std::int64_t epoch, const TransactionName& name) override {
        return write([&] {
            const Head now = owned(stream, epoch);
            Settled old = decided(stream, name);
            if (old.decision == Decision::Committed) return std::move(old.receipt);
            if (old.decision == Decision::Cancelled) fail("OPERATION_CONFLICT");
            auto waiting = promised(stream);
            if (!waiting || waiting->name.operation != name.operation) fail("NOT_PREPARED");
            if (waiting->name.request != name.request) fail("OPERATION_CONFLICT");
            // Nothing else could move the head.
            if (waiting->change.expected != now.head) fail("CORRUPT_JOURNAL");
            forget_promise(stream);
            return insert(stream, waiting->change, now, name.request);
        });
    }

    Receipt cancel(const Bytes& stream, std::int64_t epoch, const TransactionName& name, const Bytes& reply) override {
        Append none;
        none.operation = name.operation;
        none.reply = reply;
        if (!none.fits()) fail("TOO_LARGE");
        return write([&] {
            const Head now = owned(stream, epoch);
            Settled old = decided(stream, name);
            if (old.decision == Decision::Cancelled) return std::move(old.receipt);
            if (old.decision == Decision::Committed) fail("OPERATION_CONFLICT");
            if (const auto waiting = promised(stream); waiting && waiting->name.operation == name.operation) {
                if (waiting->name.request != name.request) fail("OPERATION_CONFLICT");
                forget_promise(stream);
            }
            return insert(stream, none, now, cancelled(name.request));
        });
    }

    std::optional<InDoubt> in_doubt(const Bytes& stream) override {
        return transaction("BEGIN", [&]() -> std::optional<InDoubt> {
            auto found = promised(stream);
            if (!found) return std::nullopt;
            return InDoubt{std::move(found->name), std::move(found->home)};
        });
    }

    std::vector<Bytes> waiting(const Bytes& after, std::size_t most) override {
        Bytes mine{1};
        put_prefixed(mine, tenant_);
        return transaction("BEGIN", [&] {
            std::vector<Bytes> out;
            Query q(db_, "SELECT stream FROM prepared WHERE stream>? AND substr(stream,1,?)=? ORDER BY stream LIMIT ?");
            q.bind(std::max(after, mine)).bind(static_cast<std::int64_t>(mine.size())).bind(mine).bind(static_cast<std::int64_t>(most));
            while (q.row()) out.push_back(q.blob(0));
            return out;
        });
    }

    Settled decision(const Bytes& home, const TransactionName& name) override {
        return transaction("BEGIN", [&] {
            if (!find(home)) fail("UNKNOWN_STREAM");
            return decided(home, name);
        });
    }

    void save_snapshot(const Bytes& stream, std::int64_t epoch, std::int64_t version, const Bytes& state) override {
        write([&] {
            const Head now = owned(stream, epoch);
            if (now.head != version || version < 1) fail("VERSION_CONFLICT");
            save(stream, epoch, version, now.digest, state);
            return 0;
        });
    }

    std::vector<Effect> pending(const Bytes& stream, std::int64_t epoch, std::int64_t after) override {
        return transaction("BEGIN", [&] {
            owned(stream, epoch);
            Query q(db_, "SELECT entry,operation,position,payload FROM outbox WHERE stream=? AND delivered=0 AND entry>? ORDER BY entry LIMIT 256");
            q.bind(stream).bind(after);
            std::vector<Effect> out;
            while (q.row()) out.push_back(stored_effect(stream, q.number(0), q.text(1), q.number(2), q.blob(3)));
            return out;
        });
    }

    void confirm(const Bytes& stream, std::int64_t epoch, const std::string& operation, std::int64_t position) override {
        write([&] {
            owned(stream, epoch);
            Query q(db_, "UPDATE outbox SET delivered=1 WHERE stream=? AND operation=? AND position=?");
            q.bind(stream).bind(operation).bind(position).row();
            if (sqlite3_changes(db_) != 1) fail("UNKNOWN_EFFECT");
            return 0;
        });
    }

    /// One disk write for all of them.
    void together(const std::vector<std::function<void()>>& works) override {
        write([&] {
            grouped_ = true;
            try {
                for (const auto& work : works) work();
            } catch (...) {
                grouped_ = false;
                throw;
            }
            grouped_ = false;
            // After some errors, SQLite itself has undone all of it. Then the commit fails.
            return 0;
        });
    }

private:
    struct Head {
        std::int64_t epoch, head;
        Digest digest;
    };

    static void check(int code) {
        if (code != SQLITE_OK && code != SQLITE_ROW && code != SQLITE_DONE) fail("SQLITE_FAILURE");
    }

    class Query {
    public:
        Query(sqlite3* db, const char* sql) { check(sqlite3_prepare_v2(db, sql, -1, &q_, nullptr)); }
        ~Query() { sqlite3_finalize(q_); }
        Query(const Query&) = delete;
        Query& operator=(const Query&) = delete;
        Query& bind(const std::string& text) {
            check(sqlite3_bind_text(q_, ++bound_, text.data(), static_cast<int>(text.size()), SQLITE_TRANSIENT));
            return *this;
        }
        Query& bind(std::int64_t number) {
            check(sqlite3_bind_int64(q_, ++bound_, number));
            return *this;
        }
        Query& bind(std::uint32_t number) { return bind(static_cast<std::int64_t>(number)); }
        Query& bind(const Bytes& bytes) { return blob(bytes.data(), bytes.size()); }
        Query& bind(const Digest& bytes) { return blob(bytes.data(), bytes.size()); }
        bool row() {
            const int code = sqlite3_step(q_);
            check(code);
            return code == SQLITE_ROW;
        }
        std::int64_t number(int column) { return expect(column, SQLITE_INTEGER), sqlite3_column_int64(q_, column); }
        std::uint32_t small(int column) {
            const std::int64_t n = number(column);
            if (n < 0 || n > UINT32_MAX) fail("CORRUPT_JOURNAL");
            return static_cast<std::uint32_t>(n);
        }
        std::string text(int column) {
            expect(column, SQLITE_TEXT);
            const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(q_, column));
            return {text, static_cast<std::size_t>(sqlite3_column_bytes(q_, column))};
        }
        Bytes blob(int column) {
            expect(column, SQLITE_BLOB);
            const auto* bytes = static_cast<const std::uint8_t*>(sqlite3_column_blob(q_, column));
            return Bytes(bytes, bytes + sqlite3_column_bytes(q_, column));
        }
        Digest digest(int column) {
            const Bytes bytes = blob(column);
            Digest out;
            if (bytes.size() != out.size()) fail("CORRUPT_JOURNAL");
            std::copy(bytes.begin(), bytes.end(), out.begin());
            return out;
        }

    private:
        void expect(int column, int type) {
            if (sqlite3_column_type(q_, column) != type) fail("CORRUPT_JOURNAL");
        }
        Query& blob(const std::uint8_t* bytes, std::size_t size) {
            // An empty vector may have no address, and SQLite would store NULL.
            check(sqlite3_bind_blob(q_, ++bound_, size ? static_cast<const void*>(bytes) : "", static_cast<int>(size), SQLITE_TRANSIENT));
            return *this;
        }
        sqlite3_stmt* q_ = nullptr;
        int bound_ = 0;
    };

    /// While another program gives a new file its write-ahead log, SQLite says that the file is
    /// busy and does not wait. So this waits, as long as for any other lock.
    void use_log() {
        for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);;) {
            const int code = sqlite3_exec(db_, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
            if ((code & 0xff) != SQLITE_BUSY || std::chrono::steady_clock::now() > end) return check(code);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    void run(const char* sql) { check(sqlite3_exec(db_, sql, nullptr, nullptr, nullptr)); }
    std::int64_t number(const char* sql) {
        Query q(db_, sql);
        return q.row() ? q.number(0) : 0;
    }
    /// Runs a statement that must change one row.
    void changed(Query& q) {
        if (q.row() || sqlite3_changes(db_) != 1) fail("SQLITE_WRITE_SUPPRESSED");
    }

    template <class Work> auto transaction(const char* begin, Work work) -> decltype(work()) {
        if (grouped_) return step(std::move(work));
        run(begin);
        try {
            auto out = work();
            // After a failed commit, the file can still hold all of the transaction.
            if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) fail("COMMIT_FAILED");
            return out;
        } catch (...) {
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    }
    /// The same inside of together().
    template <class Work> auto step(Work work) -> decltype(work()) {
        run("SAVEPOINT step");
        try {
            auto out = work();
            run("RELEASE step");
            return out;
        } catch (...) {
            sqlite3_exec(db_, "ROLLBACK TO step", nullptr, nullptr, nullptr);
            sqlite3_exec(db_, "RELEASE step", nullptr, nullptr, nullptr);
            throw;
        }
    }
    /// Waits for every other writer first.
    template <class Work> auto write(Work work) -> decltype(work()) { return transaction("BEGIN IMMEDIATE", std::move(work)); }

    std::optional<Head> find(const Bytes& stream) {
        Query q(db_, "SELECT epoch,head,digest FROM streams WHERE id=?");
        if (!q.bind(stream).row()) return std::nullopt;
        return Head{q.number(0), q.number(1), q.digest(2)};
    }
    Head owned(const Bytes& stream, std::int64_t epoch) {
        const auto now = find(stream);
        if (!now || now->epoch != epoch) fail("STALE_EPOCH");
        return *now;
    }
    std::optional<Digest> event_digest(const Bytes& stream, std::int64_t version) {
        Query q(db_, "SELECT digest FROM events WHERE stream=? AND sequence=?");
        if (!q.bind(stream).bind(version).row()) return std::nullopt;
        return q.digest(0);
    }
    std::optional<Receipt> lookup(const Bytes& stream, const std::string& operation, const Digest& request) {
        Query q(db_, "SELECT request,head,reply FROM operations WHERE stream=? AND operation=?");
        if (!q.bind(stream).bind(operation).row()) return std::nullopt;
        if (q.digest(0) != request) fail("OPERATION_CONFLICT");
        return Receipt{q.number(1), q.blob(2), true};
    }

    /// The receipt that ends a transaction in this stream, either way.
    Settled decided(const Bytes& stream, const TransactionName& name) {
        Query q(db_, "SELECT request,head,reply FROM operations WHERE stream=? AND operation=?");
        if (!q.bind(stream).bind(name.operation).row()) return {};
        const Digest found = q.digest(0);
        if (found != name.request && found != cancelled(name.request)) fail("OPERATION_CONFLICT");
        return {found == name.request ? Decision::Committed : Decision::Cancelled, Receipt{q.number(1), q.blob(2), true}};
    }
    struct Promised {
        TransactionName name;
        Bytes home;
        /// Without the request.
        Append change;
    };
    std::optional<Promised> promised(const Bytes& stream) {
        Query q(db_, "SELECT operation,request,expected,home,change,digest FROM prepared WHERE stream=?");
        if (!q.bind(stream).row()) return std::nullopt;
        Promised out{{q.text(0), q.digest(1)}, q.blob(3), {}};
        const Bytes change = q.blob(4);
        if (q.digest(5) != promise_digest(stream, out.name, q.number(2), out.home, change)) fail("CORRUPT_JOURNAL");
        out.change = read_change(change);
        out.change.operation = out.name.operation;
        out.change.expected = q.number(2);
        return out;
    }
    void forget_promise(const Bytes& stream) { changed(Query(db_, "DELETE FROM prepared WHERE stream=?").bind(stream)); }

    /// The reply, the events and the outbox, as atto-eventlog.rs writes them.
    static Bytes put_change(const Append& a) {
        Bytes out;
        put_prefixed(out, a.reply);
        put32(out, static_cast<std::uint32_t>(a.events.size()));
        for (const Event& event : a.events) {
            put32(out, event.kind);
            put32(out, event.schema);
            put_prefixed(out, event.payload);
        }
        put32(out, static_cast<std::uint32_t>(a.outbox.size()));
        for (const Bytes& item : a.outbox) put_prefixed(out, item);
        return out;
    }
    static Append read_change(const Bytes& bytes) {
        std::size_t at = 0;
        const auto number = [&] {
            if (bytes.size() - at < 4) fail("CORRUPT_JOURNAL");
            std::uint32_t out = 0;
            for (int i = 0; i < 4; ++i) out = out << 8 | bytes[at++];
            return out;
        };
        const auto item = [&] {
            const std::size_t size = number();
            if (bytes.size() - at < size) fail("CORRUPT_JOURNAL");
            const auto from = bytes.begin() + static_cast<std::ptrdiff_t>(at);
            at += size;
            return Bytes(from, from + static_cast<std::ptrdiff_t>(size));
        };
        Append out;
        out.reply = item();
        for (std::uint32_t left = number(); left > 0; --left) {
            const std::uint32_t kind = number(), schema = number();
            out.events.push_back({kind, schema, item()});
        }
        for (std::uint32_t left = number(); left > 0; --left) out.outbox.push_back(item());
        if (at != bytes.size()) fail("CORRUPT_JOURNAL");
        return out;
    }

    /// Writes all rows of one command.
    Receipt insert(const Bytes& stream, const Append& a, const Head& now, const Digest& request) {
        std::int64_t version = now.head;
        Digest chain = now.digest;
        for (const Event& event : a.events) {
            chain = event_digest(chain, ++version, now.epoch, a.operation, event);
            changed(Query(db_, "INSERT INTO events VALUES(?,?,?,?,?,?,?,?)").bind(stream).bind(version).bind(now.epoch).bind(a.operation)
                        .bind(event.kind).bind(event.schema).bind(event.payload).bind(chain));
        }
        changed(Query(db_, "INSERT INTO operations VALUES(?,?,?,?,?,?)").bind(stream).bind(a.operation).bind(request)
                    .bind(version).bind(static_cast<std::int64_t>(a.events.size())).bind(a.reply));
        std::int64_t position = 0;
        for (const Bytes& item : a.outbox)
            changed(Query(db_, "INSERT INTO outbox(stream,operation,position,payload) VALUES(?,?,?,?)").bind(stream).bind(a.operation).bind(position++).bind(item));
        changed(Query(db_, "UPDATE streams SET head=?,digest=? WHERE id=?").bind(version).bind(chain).bind(stream));
        if (a.snapshot) save(stream, now.epoch, version, chain, *a.snapshot);
        return Receipt{version, a.reply, false};
    }
    template <class Work> static auto in_part(std::size_t part, Work work) -> decltype(work()) {
        try {
            return work();
        } catch (const Error& error) { throw PartError(part, error.what()); }
    }
    std::vector<Head> owned_all(const std::vector<Part>& parts) {
        std::vector<Head> out;
        for (std::size_t i = 0; i < parts.size(); ++i) out.push_back(in_part(i, [&] { return owned(parts[i].stream, parts[i].epoch); }));
        return out;
    }
    /// All receipts, or nothing if there is none.
    std::optional<std::vector<Receipt>> lookup_all(const std::vector<Part>& parts, const Digest& request) {
        std::vector<Receipt> out;
        std::size_t missing = parts.size();
        for (std::size_t i = 0; i < parts.size(); ++i) {
            auto found = in_part(i, [&] { return lookup(parts[i].stream, parts[i].append.operation, request); });
            if (found) out.push_back(std::move(*found));
            else if (missing == parts.size()) missing = i;
        }
        if (out.empty()) return std::nullopt;
        // They were stored together, and the digest names all streams. So one that is
        // missing was lost.
        if (out.size() != parts.size()) throw PartError(missing, "CORRUPT_JOURNAL");
        return out;
    }

    /// Nothing if there is none, or if it does not belong to the event that it names.
    std::optional<Snapshot> snapshot(const Bytes& stream) {
        Query q(db_, "SELECT sequence,epoch,schema,state,digest FROM snapshots WHERE stream=?");
        if (!q.bind(stream).row()) return std::nullopt;
        Snapshot out{q.number(0), q.small(2), q.blob(3)};
        const auto event = event_digest(stream, out.version);
        if (!event || q.digest(4) != snapshot_digest(*event, out.version, q.number(1), out.schema, out.state)) return std::nullopt;
        return out;
    }
    void save(const Bytes& stream, std::int64_t epoch, std::int64_t version, const Digest& event, const Bytes& state) {
        if (state.size() > MAX_ITEM) fail("TOO_LARGE");
        changed(Query(db_, "INSERT OR REPLACE INTO snapshots VALUES(?,?,?,?,?,?)").bind(stream).bind(version).bind(epoch).bind(SNAPSHOT_SCHEMA)
                    .bind(state).bind(snapshot_digest(event, version, epoch, SNAPSHOT_SCHEMA, state)));
    }

    static Digest genesis(const Bytes& stream) { return digest("atto-journal-genesis-v1", stream); }
    /// The same request, cancelled for good.
    static Digest cancelled(const Digest& request) { return digest("atto-journal-cancelled-v1", request); }
    static Digest promise_digest(const Bytes& stream, const TransactionName& name, std::int64_t expected, const Bytes& home, const Bytes& change) {
        return digest("atto-journal-promise-v1", stream, name.operation, name.request, expected, home, change);
    }
    /// A digest of the request that covers all streams, in any order.
    static Digest request_to_all(const std::vector<Part>& parts) {
        if (parts.empty() || parts.size() > MAX_STREAMS) fail("INVALID_PARTS");
        const Append& first = parts[0].append;
        std::vector<Bytes> streams;
        for (const Part& part : parts) {
            if (part.append.operation != first.operation || part.append.request != first.request) fail("INVALID_PARTS");
            streams.push_back(part.stream);
        }
        std::sort(streams.begin(), streams.end());
        if (std::adjacent_find(streams.begin(), streams.end()) != streams.end()) fail("INVALID_PARTS");
        const Digest request = request_digest(first.request);
        streams.insert(streams.begin(), Bytes(request.begin(), request.end()));
        return digest_all("atto-journal-request-to-all-v1", streams);
    }
    static Digest event_digest(const Digest& previous, std::int64_t version, std::int64_t epoch, const std::string& operation, const Event& event) {
        return digest("atto-journal-event-v1", previous, version, epoch, operation, event.kind, event.schema, event.payload);
    }
    static Digest snapshot_digest(const Digest& event, std::int64_t version, std::int64_t epoch, std::uint32_t schema, const Bytes& state) {
        return digest("atto-journal-snapshot-v1", event, version, epoch, schema, state);
    }

    /// The user_version of a file that is one of several. atto-eventlog.rs uses 1 to 3.
    static constexpr std::int64_t SEVERAL = 16;
    static constexpr const char* LATER[] = {
        "CREATE TABLE IF NOT EXISTS snapshots( stream BLOB PRIMARY KEY REFERENCES streams(id), sequence INTEGER NOT NULL, epoch INTEGER NOT NULL, schema INTEGER NOT NULL, state BLOB NOT NULL, digest BLOB NOT NULL ) WITHOUT ROWID",
        "CREATE TABLE IF NOT EXISTS prepared( stream BLOB PRIMARY KEY REFERENCES streams(id), operation TEXT NOT NULL, request BLOB NOT NULL, expected INTEGER NOT NULL, home BLOB NOT NULL, change BLOB NOT NULL, digest BLOB NOT NULL ) WITHOUT ROWID",
        "CREATE TRIGGER IF NOT EXISTS prepared_streams_wait BEFORE UPDATE OF head ON streams WHEN NEW.head<>OLD.head AND EXISTS(SELECT 1 FROM prepared WHERE stream=NEW.id) BEGIN SELECT RAISE(ABORT,'the stream waits for a transaction'); END",
    };
    static constexpr const char* SCHEMA[] = {
        "CREATE TABLE streams( id BLOB PRIMARY KEY, epoch INTEGER NOT NULL, head INTEGER NOT NULL, digest BLOB NOT NULL ) WITHOUT ROWID",
        "CREATE TABLE events( stream BLOB NOT NULL REFERENCES streams(id), sequence INTEGER NOT NULL, epoch INTEGER NOT NULL, operation TEXT NOT NULL, kind INTEGER NOT NULL, schema INTEGER NOT NULL, payload BLOB NOT NULL, digest BLOB NOT NULL, PRIMARY KEY(stream,sequence))",
        "CREATE TABLE operations( stream BLOB NOT NULL REFERENCES streams(id), operation TEXT NOT NULL, request BLOB NOT NULL, head INTEGER NOT NULL, events INTEGER NOT NULL, reply BLOB NOT NULL, PRIMARY KEY(stream,operation))",
        "CREATE TABLE outbox( entry INTEGER PRIMARY KEY AUTOINCREMENT, stream BLOB NOT NULL, operation TEXT NOT NULL, position INTEGER NOT NULL, payload BLOB NOT NULL, delivered INTEGER NOT NULL DEFAULT 0, UNIQUE(stream,operation,position), FOREIGN KEY(stream,operation) REFERENCES operations(stream,operation))",
        "CREATE INDEX outbox_pending ON outbox(stream,entry) WHERE delivered=0",
        "CREATE TRIGGER events_no_update BEFORE UPDATE ON events BEGIN SELECT RAISE(ABORT,'events are append-only'); END",
        "CREATE TRIGGER events_no_delete BEFORE DELETE ON events BEGIN SELECT RAISE(ABORT,'events are append-only'); END",
        "CREATE TRIGGER operations_no_update BEFORE UPDATE ON operations BEGIN SELECT RAISE(ABORT,'receipts are permanent'); END",
        "CREATE TRIGGER operations_no_delete BEFORE DELETE ON operations BEGIN SELECT RAISE(ABORT,'receipts are permanent'); END",
    };

    sqlite3* db_ = nullptr;
    /// Inside of together().
    bool grouped_ = false;
    std::string tenant_;
};
}  // namespace atto::event_sourced_v1
