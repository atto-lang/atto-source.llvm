// General actors, included by NativeSourceRootV1.cpp.
//
// Everything below "lane state" is touched only by code running on the
// actor's scheduler lane. The mailbox fields are guarded by mailbox_mutex.
// One coalesced DATA kick asks the lane to look at its mailbox; resumptions
// arrive as generation-fenced wakes and never run another actor's frame.
void wipe(void *data, size_t bytes) {
    if (!bytes)
        return;
    std::memset(data, 0, bytes);
    __asm__ __volatile__("" : : "r"(data) : "memory");
}
void wipe(ores::source_transfer::FrozenValue &value) {
    wipe(value.text.data(), value.text.size());
    value.text.clear();
    value.scalar = 0;
    for (auto &child : value.children)
        wipe(child);
}
#include "AttoSourceMailTypesV1.inc"
bool mail_is_array(uint64_t kind) {
    return kind == ORES_SOURCE_MAIL_STATE_ARRAY || kind == ORES_SOURCE_MAIL_STATE_TEXT_ARRAY;
}
// Of the arrays among these cells, in order: does it hold text?
std::vector<bool> mail_array_kinds(const uint64_t *kinds, size_t count) {
    std::vector<bool> text;
    for (size_t i = 0; i < count; ++i)
        if (mail_is_array(kinds[i]))
            text.push_back(kinds[i] == ORES_SOURCE_MAIL_STATE_TEXT_ARRAY);
    return text;
}
// Which array of its actor is in this cell?
size_t mail_array_at(const uint64_t *kinds, size_t cell) {
    return static_cast<size_t>(std::count_if(kinds, kinds + cell, mail_is_array));
}
// The text in the arrays of one incarnation. Each element has its own copy in
// the actor's heap. Until the turn ends, both the text that it wrote and the
// committed text that it replaced are there.
class MailTexts {
    atto::runtime::ActorMemory &memory_;
    std::unordered_set<int64_t> made_; // by this turn, and still in an array
    std::vector<int64_t> lost_;        // committed text that is in no array any more
    bool full_ = false;
    AttoIntArrayTextV1 access_{this, &MailTexts::keep, &MailTexts::show, &MailTexts::lose};

    static int keep(void *self, int64_t text, int64_t *out) {
        auto &texts = *static_cast<MailTexts *>(self);
        const char *data = nullptr;
        size_t bytes = 0;
        int64_t cell = 0;
        if (!ores_string_region_view(text, &data, &bytes) || !texts.memory_.keep_text({data, bytes}, cell)) {
            texts.full_ = true;
            return 0;
        }
        if (cell)
            texts.made_.insert(cell);
        *out = cell;
        return 1;
    }
    static int64_t show(void *self, int64_t cell) {
        auto &texts = *static_cast<MailTexts *>(self);
        const auto text = publish_string(texts.memory_.kept_text(cell));
        texts.full_ = texts.full_ || !text;
        return text;
    }
    static void lose(void *self, int64_t cell) {
        auto &texts = *static_cast<MailTexts *>(self);
        if (texts.made_.erase(cell))
            texts.memory_.free_text(cell);
        else if (cell)
            texts.lost_.push_back(cell);
    }

  public:
    explicit MailTexts(atto::runtime::ActorMemory &memory) : memory_(memory) {}
    MailTexts(const MailTexts &) = delete;
    MailTexts &operator=(const MailTexts &) = delete;
    const AttoIntArrayTextV1 *access() const { return &access_; }
    // False once the heap or the turn had no room for a text. The turn must fail then.
    bool fits() const { return !full_; }
    std::string_view view(int64_t cell) const { return memory_.kept_text(cell); }
    bool take(std::string_view text, int64_t &cell) { return memory_.keep_text(text, cell); }
    void commit() {
        for (const auto cell : lost_)
            memory_.free_text(cell);
        lost_.clear();
        made_.clear();
    }
    void rollback() {
        for (const auto cell : made_)
            memory_.free_text(cell);
        lost_.clear();
        made_.clear();
        full_ = false;
    }
};
// Arrays of one incarnation. `live` is what the source reads and writes.
// `saved` holds the committed elements of the arrays that this turn changed.
// Both are in the actor's own heap, like the arrays of its turns, so elements
// can change hands. They have to be gone before that heap is.
class MailArrays {
  public:
    class Copy {
        OresNativeIntArrayRegion *region_ = nullptr;
        std::vector<OresNativeIntArrayHandle> tokens_;

      public:
        Copy() = default;
        Copy(const Copy &) = delete;
        Copy &operator=(const Copy &) = delete;
        ~Copy() {
            for (const auto token : tokens_)
                oreslang_int_array_drop(region_, token);
            if (region_)
                oreslang_int_array_region_close(region_);
        }
        bool open(size_t count, const AttoRegionMemoryV1 *memory) {
            if (oreslang_int_array_try_region_open_cli_in(&region_, memory) != ORES_NATIVE_ARRAY_OK)
                return false;
            tokens_.reserve(count);
            for (size_t i = 0; i < count; ++i)
                if (!add())
                    return false;
            return true;
        }
        bool add() {
            OresNativeIntArrayHandle token = 0;
            if (oreslang_int_array_try_new(region_, &token) != ORES_NATIVE_ARRAY_OK)
                return false;
            tokens_.push_back(token);
            return true;
        }
        OresNativeIntArrayRegion *region() const { return region_; }
        const std::vector<OresNativeIntArrayHandle> &tokens() const { return tokens_; }
        size_t bytes(size_t at) const { return atto_int_array_view(region_, tokens_[at])->length * sizeof(int64_t); }
        // Releases the storage of one array. Its free slot serves the new one.
        void clear(size_t at) {
            oreslang_int_array_drop(region_, tokens_[at]);
            require(oreslang_int_array_try_new(region_, &tokens_[at]) == ORES_NATIVE_ARRAY_OK);
        }
        bool exchange(size_t at, OresNativeIntArrayRegion *region, OresNativeIntArrayHandle token) {
            return oreslang_int_array_try_exchange(region_, tokens_[at], region, token) == ORES_NATIVE_ARRAY_OK;
        }
        bool copy(size_t at, const Copy &from) { return copy(at, from, at); }
        bool copy(size_t at, const Copy &from, size_t other) {
            return oreslang_int_array_try_copy_from(from.region_, from.tokens_[other], region_, tokens_[at]) ==
                   ORES_NATIVE_ARRAY_OK;
        }
    };
    // The elements outside any heap.
    struct Kept {
        struct Text {
            std::unique_ptr<char[]> data; // none when it is empty
            size_t bytes = 0;
        };
        Copy elements;                        // of an array of text only how many there are
        std::vector<bool> text;               // which arrays hold text
        std::vector<std::vector<Text>> texts; // of those, and empty for the others
    };

  private:
    MailTexts texts_; // the arrays use it, so it goes after them
    Copy live_, saved_;
    std::vector<bool> changed_, text_;

    // Runs `keep`, and once more without the storage of earlier turns.
    template <typename Keep> bool save(size_t at, Keep keep) {
        if (changed_[at])
            return true;
        if (!keep()) {
            for (size_t i = 0; i < size(); ++i)
                if (!changed_[i])
                    saved_.clear(i);
            if (!keep())
                return false;
        }
        changed_[at] = true;
        return true;
    }
    // Fills an empty array of text with text(0) to text(count - 1).
    template <typename Text> bool take_texts(size_t at, size_t count, Text text) {
        // Elements without text first, as for the next incarnation. Then each text.
        Copy empty;
        if (!empty.open(1, nullptr) || oreslang_int_array_try_reserve(empty.region(), empty.tokens()[0], count) != ORES_NATIVE_ARRAY_OK)
            return false;
        for (size_t i = 0; i < count; ++i)
            if (oreslang_int_array_try_add(empty.region(), empty.tokens()[0], 0) != ORES_NATIVE_ARRAY_OK)
                return false;
        if (!live_.copy(at, empty, 0))
            return false;
        const auto &view = *atto_int_array_view(live_.region(), live_.tokens()[at]);
        for (size_t i = 0; i < count; ++i)
            if (!texts_.take(text(i), view.values[i]))
                return false;
        return true;
    }

  public:
    explicit MailArrays(atto::runtime::ActorMemory &memory) : texts_(memory) {}
    // One array for each element of `text`, which tells whether it holds text.
    static std::unique_ptr<MailArrays> open(const std::vector<bool> &text, atto::runtime::ActorMemory &memory) {
        auto arrays = std::make_unique<MailArrays>(memory);
        arrays->changed_.assign(text.size(), false);
        arrays->text_ = text;
        if (!arrays->live_.open(text.size(), memory.regions()) || !arrays->saved_.open(text.size(), memory.regions()))
            return nullptr;
        for (size_t i = 0; i < text.size(); ++i)
            if (text[i])
                atto_int_array_hold_text(arrays->live_.region(), arrays->live_.tokens()[i], arrays->texts_.access());
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL >= 2
        for (const auto token : arrays->live_.tokens())
            arrays->seen_.emplace_back().view = atto_int_array_view(arrays->live_.region(), token);
#endif
        return arrays;
    }
    size_t size() const { return changed_.size(); }
    bool fits() const { return texts_.fits(); }
    void attach(int64_t *region, int64_t *tokens) const {
        *region = static_cast<int64_t>(reinterpret_cast<uintptr_t>(live_.region()));
        for (size_t i = 0; i < size(); ++i)
            tokens[i] = static_cast<int64_t>(live_.tokens()[i]);
    }
    bool touch(size_t at) {
        return save(at, [&] { return saved_.copy(at, live_); });
    }
    // A hook's array names text of its turn, so each element is written anew.
    bool assign_text(size_t at, OresNativeIntArrayRegion *region, OresNativeIntArrayHandle token) {
        if (!touch(at) || oreslang_int_array_try_clear(live_.region(), live_.tokens()[at]) != ORES_NATIVE_ARRAY_OK)
            return false;
        const size_t length = oreslang_int_array_length(region, token);
        for (size_t i = 0; i < length; ++i)
            if (oreslang_int_array_try_add(live_.region(), live_.tokens()[at], oreslang_int_array_get(region, token, i)) !=
                ORES_NATIVE_ARRAY_OK)
                return false;
        return true;
    }
    // The old elements move to `saved`, or back to the hook that ends soon.
    bool assign(size_t at, OresNativeIntArrayRegion *region, OresNativeIntArrayHandle token) {
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL >= 2
        seen_[at].replace();
#endif
        const bool done = region != live_.region() && text_[at] ? assign_text(at, region, token) :
                          region != live_.region() &&
                          save(at, [&] { return saved_.exchange(at, live_.region(), live_.tokens()[at]); }) &&
                          live_.exchange(at, region, token);
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL >= 2
        seen_[at].replace();
#endif
        return done;
    }
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    bool changed(size_t at) const { return changed_[at]; }
    // The elements as one number, without those of an unfinished turn.
    int64_t digest(size_t at, bool committed) const {
        const Copy &copy = committed && changed_[at] ? saved_ : live_;
        const auto &view = *atto_int_array_view(copy.region(), copy.tokens()[at]); // not seen as a read of the turn
        if (text_[at]) { // where a text is differs between runs
            std::vector<uint64_t> texts;
            for (size_t i = 0; i < view.length; ++i) {
                const auto text = texts_.view(view.values[i]);
                texts.push_back(atto_schedule_digest(text.data(), text.size()));
            }
            return texts.empty() ? 0 : static_cast<int64_t>(atto_schedule_digest(texts.data(), texts.size() * sizeof(uint64_t)));
        }
        return view.length ? static_cast<int64_t>(atto_schedule_digest(view.values, view.length * sizeof(int64_t))) : 0;
    }
#endif
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL >= 2
  private:
    bool same(size_t at, int64_t a, int64_t b) const { return a == b || (text_[at] && texts_.view(a) == texts_.view(b)); }
    // What this turn did to one array so far.
    struct Seen {
        const AttoIntArrayView *view = nullptr; // stays valid, unlike the elements
        std::vector<uint8_t> elements;          // 1 read, 2 written, 4 changed
        bool length_read = false, length_written = false;
        bool asked = false; // the length was loaded, perhaps only to check an index
        void mark(size_t at, uint8_t what) {
            if (elements.size() <= at)
                elements.resize(at + 1);
            elements[at] |= what;
        }
        void replace() {
            for (size_t i = 0; i < view->length; ++i)
                mark(i, 2);
            length_written = true;
        }
    };
    std::vector<Seen> seen_;

  public:
    static void see(void *arrays, const void *address, int how) {
        const auto at = reinterpret_cast<uintptr_t>(address);
        const bool write = how & ATTO_SCHEDULE_WRITE;
        for (auto &seen : static_cast<MailArrays *>(arrays)->seen_) {
            if (at == reinterpret_cast<uintptr_t>(&seen.view->length)) {
                if (write)
                    seen.length_written = true;
                else if (seen.asked)
                    seen.length_read = true; // the check comes last, so the one before was no check
                else
                    seen.asked = true;
                return;
            }
            const auto first = reinterpret_cast<uintptr_t>(seen.view->values);
            if (at >= first && at - first < seen.view->length * sizeof(int64_t)) {
                if (how & ATTO_SCHEDULE_CHECKED)
                    seen.asked = false;
                seen.mark((at - first) / sizeof(int64_t), write ? 2 : 1);
                return;
            }
        }
    }
    // Names the ranges used since the last call: first(-1) is the length.
    template <typename Tell> void tell(size_t at, Tell tell) {
        auto &seen = seen_[at];
        const size_t length = seen.view->length;
        size_t before = length;
        if (changed_[at]) { // also by code without the hooks
            before = oreslang_int_array_length(saved_.region(), saved_.tokens()[at]);
            for (size_t i = 0; i < std::max(before, length); ++i)
                if (i >= before || i >= length ||
                    !same(at, oreslang_int_array_get(saved_.region(), saved_.tokens()[at], i), seen.view->values[i]))
                    seen.mark(i, 2 | 4);
            seen.length_written = seen.length_written || before != length;
        }
        // Whoever reads all of several elements depends on how many there are.
        const auto read = [](uint8_t what) { return (what & 1) != 0; };
        seen.length_read = seen.length_read || seen.asked ||
            (length > 1 && seen.elements.size() == length && std::all_of(seen.elements.begin(), seen.elements.end(), read));
        const bool resized = before != length;
        for (const auto [mask, what, tag, whole] : {std::tuple{1, 1, 'r', seen.length_read},
                                                    std::tuple{6, 2, 'v', seen.length_written && !resized},
                                                    std::tuple{4, 4, 'w', seen.length_written && resized}}) {
            if (whole)
                tell(tag, -1, -1);
            for (size_t i = 0; i < seen.elements.size(); ++i) {
                const size_t first = i;
                while (i < seen.elements.size() && (seen.elements[i] & mask) == what)
                    ++i;
                if (i > first)
                    tell(tag, static_cast<long long>(first), static_cast<long long>(i) - 1);
            }
        }
        seen.elements.clear();
        seen.length_read = seen.length_written = seen.asked = false;
    }
#endif
    // Whether the turn changed any array.
    bool commit() {
        const bool any = std::find(changed_.begin(), changed_.end(), true) != changed_.end();
        texts_.commit();
        changed_.assign(size(), false);
        return any;
    }
    std::vector<int64_t> elements(size_t at) const {
        std::vector<int64_t> found(oreslang_int_array_length(live_.region(), live_.tokens()[at]));
        for (size_t i = 0; i < found.size(); ++i)
            found[i] = oreslang_int_array_get(live_.region(), live_.tokens()[at], i);
        return found;
    }
    std::vector<std::string> texts(size_t at) const {
        const auto &view = *atto_int_array_view(live_.region(), live_.tokens()[at]);
        std::vector<std::string> found;
        found.reserve(view.length);
        for (size_t i = 0; i < view.length; ++i)
            found.emplace_back(texts_.view(view.values[i]));
        return found;
    }
    // Fills an array that is empty and that no turn has seen. An array of text takes `texts`.
    bool load(size_t at, const std::vector<int64_t> &elements, const std::vector<std::string> &texts) {
        if (text_[at])
            return take_texts(at, texts.size(), [&](size_t i) { return std::string_view(texts[i]); });
        if (oreslang_int_array_try_reserve(live_.region(), live_.tokens()[at], elements.size()) != ORES_NATIVE_ARRAY_OK)
            return false;
        return std::all_of(elements.begin(), elements.end(), [&](int64_t element) {
            return oreslang_int_array_try_add(live_.region(), live_.tokens()[at], element) == ORES_NATIVE_ARRAY_OK;
        });
    }
    // Copies array `from` of another heap into an array that is empty and that no turn has seen.
    bool carry(size_t at, const MailArrays &other, size_t from) {
        const auto &view = *atto_int_array_view(other.live_.region(), other.live_.tokens()[from]);
        if (text_[at] != other.text_[from] || atto_int_array_view(live_.region(), live_.tokens()[at])->length)
            return false;
        if (!text_[at])
            return live_.copy(at, other.live_, from);
        return take_texts(at, view.length, [&](size_t i) { return other.texts_.view(view.values[i]); });
    }
    void rollback() {
        for (size_t i = 0; i < size(); ++i)
            if (changed_[i])
                require(live_.exchange(i, saved_.region(), saved_.tokens()[i]));
        texts_.rollback();
        commit();
    }
    // Copies the texts of one array, and with `memory` takes each out of that heap
    // before the next one is copied. `bytes` is what they take.
    bool keep_texts(size_t at, Kept &kept, size_t &bytes, atto::runtime::ActorMemory *memory) const {
        const auto &view = *atto_int_array_view(live_.region(), live_.tokens()[at]);
        auto &texts = kept.texts[at];
        texts.resize(view.length);
        for (size_t i = 0; i < view.length; ++i) {
            const auto text = texts_.view(view.values[i]);
            if (text.empty())
                continue;
            texts[i].data.reset(new (std::nothrow) char[text.size()]);
            if (!texts[i].data)
                return false;
            std::memcpy(texts[i].data.get(), text.data(), text.size());
            bytes += texts[i].bytes = text.size();
            if (memory) {
                memory->free_text(std::exchange(view.values[i], 0));
                memory->freed(texts[i].bytes);
            }
        }
        return true;
    }
    // Moves the committed elements out of a heap that is about to end, one array
    // after the other. `bytes` is what they take. False when there is no memory.
    bool take(atto::runtime::ActorMemory &memory, Kept &kept, size_t &bytes) {
        rollback();
        for (size_t i = 0; i < size(); ++i)
            saved_.clear(i);
        if (!kept.elements.open(size(), nullptr))
            return false;
        kept.text = text_;
        kept.texts.resize(size());
        for (size_t i = 0; i < size(); ++i) {
            const auto moved = live_.bytes(i);
            if ((text_[i] && !keep_texts(i, kept, bytes, &memory)) || !kept.elements.copy(i, live_))
                return false;
            live_.clear(i);
            memory.freed(moved);
            bytes += moved;
        }
        return true;
    }
    // Copies the elements between two turns. False when there is no memory.
    bool copy(Kept &kept, size_t &bytes) const {
        if (!kept.elements.open(size(), nullptr))
            return false;
        kept.text = text_;
        kept.texts.resize(size());
        for (size_t i = 0; i < size(); ++i) {
            if ((text_[i] && !keep_texts(i, kept, bytes, nullptr)) || !kept.elements.copy(i, live_))
                return false;
            bytes += live_.bytes(i);
        }
        return true;
    }
    // The next incarnation's arrays, in its heap. Null when there is no room.
    static std::unique_ptr<MailArrays> open(Kept &kept, atto::runtime::ActorMemory &memory, atto::runtime::ActorMemory::Charge &charge) {
        auto next = open(kept.text, memory);
        for (size_t i = 0; next && i < next->size(); ++i) {
            charge.give(kept.elements.bytes(i));
            if (!next->live_.copy(i, kept.elements))
                return nullptr;
            kept.elements.clear(i);
            const auto &copied = *atto_int_array_view(next->live_.region(), next->live_.tokens()[i]);
            for (size_t j = 0; j < kept.texts[i].size(); ++j) {
                auto &text = kept.texts[i][j];
                charge.give(text.bytes);
                if (!next->texts_.take({text.data.get(), text.bytes}, copied.values[j]))
                    return nullptr;
                text.data.reset();
            }
        }
        return next;
    }
};
// One compiled guest: the program itself, or an actor image loaded later.
// Everything but the lease count is fixed before other threads see it.
// What the receives of one actor type came to on one image. A failed start or
// tear_down hook and a refused change of code count as failures as well.
struct MailEvidence {
    uint64_t completed = 0, failed = 0;
};
struct MailImage {
    uint64_t id = 0;
    void *library = nullptr; // the program itself has none
    std::string sha256;
    std::vector<const OresSourceMailActorDescriptorV1 *> descriptors;
    const AttoSourceMailContractV1 *contracts = nullptr; // only in a program that takes upgrades
    const AttoSourceMailSchemaV1 *schemas = nullptr;     // missing from an image built before migrations existed
    const AttoSourceMailArgumentsV1 *arguments = nullptr; // missing from an object of an older compiler
    const AttoSourceMailCodeV1 *code = nullptr;           // the same
    const AttoSourceMailOutsideV1 *outside = nullptr;     // the same
    std::vector<OresSourceGenericActorDescriptorV1> request_actors; // empty for the program, whose context has them
    std::vector<OresSourceGenericActorDescriptorV2> request_actors_v2; // the same
    std::vector<size_t> types; // the process-wide number of each descriptor's actor name
    std::vector<const OresSourceMailActorDescriptorV1 *> by_type;
    std::vector<const MailType *> messages_by_type; // empty in a program that takes no upgrades
    mutable std::atomic<size_t> leases{0};
    mutable std::vector<MailEvidence> evidence; // by type; guarded by mailbox_mutex
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    mutable std::optional<MailSitesId> sites; // guarded by mailbox_mutex
#endif
    const OresSourceMailActorDescriptorV1 *find(size_t type) const {
        return type < by_type.size() ? by_type[type] : nullptr;
    }
    const MailType *message_type(size_t type) const {
        return type < messages_by_type.size() ? messages_by_type[type] : nullptr;
    }
};
MailEvidence &mail_evidence_locked(const MailImage &image, size_t type) {
    if (image.evidence.size() <= type)
        image.evidence.resize(type + 1);
    return image.evidence[type];
}
// Keeps an image loaded. An actor holds one for the code it is on, one for
// the code it was told to use, and one for each frame. Text literals point
// into the image, so a frame gives up its lease after its regions.
class MailLease {
    const MailImage *image_ = nullptr;

  public:
    MailLease() = default;
    explicit MailLease(const MailImage &image) : image_(&image) { image.leases.fetch_add(1, std::memory_order_relaxed); }
    MailLease(const MailLease &other) : image_(other.image_) {
        if (image_)
            image_->leases.fetch_add(1, std::memory_order_relaxed);
    }
    MailLease(MailLease &&other) noexcept : image_(std::exchange(other.image_, nullptr)) {}
    MailLease &operator=(MailLease other) noexcept {
        std::swap(image_, other.image_);
        return *this;
    }
    ~MailLease() {
        if (image_)
            image_->leases.fetch_sub(1, std::memory_order_release);
    }
    const MailImage *get() const { return image_; }
};
struct MailCode {
    MailLease image;
    const OresSourceMailActorDescriptorV1 *descriptor = nullptr;
    const MailType *message_type(size_t type) const { return image.get()->message_type(type); }
};
// Which code the actors of one type run while an operator rolls it out.
struct MailRollout {
    std::shared_ptr<MailImage> stable, candidate;
    MailLease keep_stable, keep_candidate;
    uint64_t salt = 0, generation = 0;
    uint32_t share = 0;    // of 10000
    uint64_t argument = 0; // see rollout_key_locked
    bool cancel = false;   // as MailActor::drain_cancel
};
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
// Text state appears in a schedule trace as a digest.
inline int64_t mail_digest(bool text, int64_t number, std::string_view view) {
    if (text)
        return view.empty() ? 0 : static_cast<int64_t>(atto_schedule_digest(view.data(), view.size()));
    return number;
}
#endif
enum class MailRole { start, receive, tear_down, migrate, task };
// What follows when a receive or hook has thrown and the other frames have run
// their cleanup.
enum class MailAfter { nothing, restart, fail_start, fail };
// The tear_down hook of an actor. When the program fails, the actor waits with
// it until no receive is left anywhere and all newer actors have ended.
enum class MailDown { no, waits, due, runs, over };
struct MailFrame {
    MailLease image; // first, so that it is released last
    std::unique_ptr<OresSourceTaskContextV1> task;
    MailRole role = MailRole::receive;
    size_t children = 0;     // its tasks that have not ended
    bool waits = false;      // for its tasks, which put it back on the lane
    bool closing = false;    // it returned `status` and waits for its tasks
    bool cut = false;        // its actor was told to end, and its cleanup has yet to begin
    int64_t status = 0;
    MailAnswer answer{};     // what the receive owes to the caller of a request
    std::optional<ores::source_transfer::FrozenValue> reply{}; // the answer, until the receive has ended well
};
// How one version's state cells become another's.
struct MailPlan {
    bool same = false;                              // nothing to do
    const OresSourceMailCallbacksV1 *hook = nullptr; // a migration block; otherwise cells are copied
    const MailImage *owner = nullptr;               // the image that the block belongs to
    std::vector<size_t> read, write;                // field i of the block, or of the copy, is this cell
    std::vector<std::pair<size_t, const AttoSourceMailFieldV1 *>> defaults;
};
// A migration that is running. The actor's `memory` is already the new heap.
struct MailMove {
    MailCode to;
    uint64_t generation = 0;
    MailPlan plan;
    std::unique_ptr<atto::runtime::ActorMemory> old;
    std::unique_ptr<MailArrays> old_arrays; // in `old`, so they go first
    bool forward = false; // away from code that failed for good (mail_fall_forward)
    bool late = false;    // the time for the change was over: what only the old code can read is lost with the switch
};
// The state of an actor outside any heap.
struct MailState {
    atto::runtime::ActorMemory::Saved cells;
    MailArrays::Kept elements;
    bool arrays = false;
};
// An upgrade on trial: the code that had proven itself, and the state that the
// actor had when it left that code. It can go back to both until its present code
// has proven itself as well (AttoSourceActorTrialV1.inc).
struct MailTrial {
    MailCode from;
    MailState state;
    uint64_t good = 0;  // receives that the present code completed since it last failed
    uint64_t began = 0; // when the actor got that code, or when it last failed
};
struct MailSample;
// The runtime's side of a saved actor (AttoSavedActorsV1.h). Such an actor is no
// key of its own: its host loads it with the state of one key and one message,
// takes the new state when everything has ended, and loads the next key.
// Guarded by mailbox_mutex.
// A value that a saved actor gave to self.send.
struct MailOutput {
    uint64_t kind;
    int64_t number;
    std::string text;
};
constexpr size_t mail_outputs = 4096; // of one message, as in atto-source.net
constexpr const char *mail_taken_back = "the message was taken back";
struct MailLane {
    bool convert = false;       // run the migration block of `move` first
    const char *failed = nullptr; // what failed. Nothing of this turn is kept then
    bool cancelled = false;       // it fails next, with mail_taken_back
    std::condition_variable rested; // `life.spawned()` is false again
    // What `convert` reads, when no loaded version has that state.
    OresSourceMailActorDescriptorV1 before{};
    std::vector<uint64_t> before_kinds;
    std::vector<MailOutput> outputs; // of this turn
};
constexpr size_t mail_capacity = 512, mail_live_receives = 64, mail_restarts = 3;
constexpr size_t mail_tasks = 128; // of one actor, until they are awaited
constexpr size_t mail_waits = mail_live_receives + mail_tasks + 8; // its frames, each with one wait
constexpr uint64_t mail_restart_window_ns = 10000000000ull;
#include "AttoSourceActorLifeV1.inc"
#include "AttoSourceActorBoundaryV1.inc"
struct MailActor {
    size_t capacity = mail_capacity;
    std::string name;
    size_t type = 0;
    // Guarded by mailbox_mutex.
    MailCode route; // the code its next turn starts with
    uint64_t generation = 1, adopted = 1; // changes of route, and the last one the lane took up
    uint64_t previous = 0;                // the image a rollback returns to
    uint64_t failed = 0;                  // the last generation whose migration failed
    uint64_t faults = 0;                  // failed receives and hooks of the routed code since the route last changed
    uint64_t drain_deadline = 0;
    bool drain_cancel = false; // what happens then: whoever changed the route last chose it
    uint64_t key = 0, key_argument = 0; // the key made from that constructor argument; 0: none yet
    size_t unread = 0;              // accepted messages that the route cannot read; the code handles them first
    bool cancelling = false;        // the time for the change is over: receives are given up, and unread mail once the code has changed
    bool moving = false;            // the route is other code: once unread is 0, no new receive starts, and the code changes when no frame is left
    std::unique_ptr<MailMove> move; // set and cleared by the lane, which alone uses what is in it
    uint64_t kept = 0;              // the image that `trial` can go back to, for others than the lane; 0: none
    std::atomic<uint64_t> changes{0}; // commits that changed the state since the trial began
    uint64_t may_lose = 0;          // so many of them may be lost if the change of route cannot carry them over
    bool restoring = false;         // the route asks for the state of the trial, not for the present one
    bool accepted = false;          // the trial is to end and its state to go
    std::deque<MailMessage> inbox;
    std::vector<OresNativeWakeTicket> waiters;
    uint64_t next_sequence = 0;
    size_t outstanding = 0; // accepted messages whose receive has not settled
    size_t reserved = 0;    // accepted messages of senders that have not committed
    size_t waiting_bytes = 0; // MailMessage::bytes of the inbox and the reserved messages
    MailLife life; // a reserved slot until spawned
    LocalActor *parent = nullptr; // whose receive or hook spawned it, until one of them has ended
    std::map<int64_t, LocalActor *, std::greater<>> children; // newest first
    MailDown down = MailDown::no;
    bool start_counted = false, kicked = false;
    bool stopping = false; // takes no more mail. An incarnation that follows is told to stop as well
    // Lane state.
    MailCode code; // what new frames run; follows route between turns
    std::unique_ptr<atto::runtime::ActorMemory> memory; // this incarnation's state and frames
    std::unique_ptr<MailArrays> arrays;                 // none without an array in state
    std::unique_ptr<MailTrial> trial;
    std::map<int64_t, MailFrame> frames;
    std::map<int64_t, std::unique_ptr<OresSourceTaskContextV1>> settled; // tasks that ended and that nobody has awaited
    std::deque<std::pair<int64_t, OresNativeWakeOutcome>> held;
    std::deque<uint64_t> failures;
    size_t receives = 0, tickets = 0;
    bool unwinding = false; // it ends or recovers, and the lane has marked the frames
    MailAfter after = MailAfter::nothing;  // not nothing: it recovers from a throw or raise
    std::optional<Failure> cause;          // of its last failure, if that was an error with a text
    bool cleanup_over = false;             // that cleanup ran out of time, or panicked
    OresNativeWakeTicket limit{};          // the timer of that cleanup
    uint64_t limits = 0;                   // such timers so far
    int64_t exclusive = 0; // the start or tear_down hook runs alone
    int64_t holder = 0;    // waits for output the source did not await
    bool restarted = false;
    std::unique_ptr<MailLane> lane; // of a saved actor, and then it never changes
    std::shared_ptr<MailSample> sample; // its running receive, if that is to be compared
    bool hidden = false;                // a copy that only compares (AttoSourceActorCompareV1.inc)
    bool completed = false;             // its receive
    const std::vector<MailOutgoing> *twin = nullptr; // what the running version sent
    std::optional<ores::source_transfer::FrozenValue> reply; // what the copy answered
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    MailEvents events;
#endif
#if defined(ATTO_SOURCE_ACTOR_BOUNDARY) && ATTO_SOURCE_ACTOR_BOUNDARY
    MailBoundary boundary;
#endif
};
// A message counts with its text and bytes, and with eight bytes for each value.
size_t mail_bytes(const ores::source_transfer::FrozenValue &value) {
    size_t bytes = sizeof(int64_t) + value.text.size() + (value.bytes ? value.bytes->bytes.size() : 0);
    for (const auto &child : value.children)
        bytes += mail_bytes(child);
    return bytes;
}
// The code that sent a message, and its statement as MailEvent::site.
const MailImage *mail_image_of([[maybe_unused]] const MailMessage &message) {
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    return message.image;
#else
    return nullptr;
#endif
}
uint64_t mail_site_of([[maybe_unused]] const MailMessage &message) {
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    return message.site;
#else
    return 0;
#endif
}
// Records what `actor` did, or with null what code outside general actors did.
// `image` is the code that did it: a suspended receive ends on its own code,
// also after the actor has moved on. The caller is on the actor's lane, or holds
// mailbox_mutex for null.
void mail_event([[maybe_unused]] OresSourceRootContextV1 &context, [[maybe_unused]] LocalActor *actor,
                [[maybe_unused]] const MailImage *image, [[maybe_unused]] MailEventKind kind, [[maybe_unused]] int64_t peer = 0,
                [[maybe_unused]] uint64_t value = 0, [[maybe_unused]] uint64_t site = 0) noexcept {
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    if (context.config.actor_events < 0)
        return;
    const bool own = actor && actor->mail;
    if (own && actor->mail->hidden)
        return;
    (own ? actor->mail->events : context.mail_events).add(context.mail_event_sequence, image ? image->id : 0, kind, peer, value, site);
#endif
}
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
// A statement of `image` as MailEvent::site. mailbox_mutex is held.
uint64_t mail_named_site_locked(const MailImage &image, const uint8_t *sites, uint64_t row) {
    if (!image.sites)
        std::memcpy(image.sites.emplace().data(), sites, sizeof(MailSitesId));
    return row + 1;
}
#endif
// Records that a turn or a hook of `actor` failed, with what its guest said.
void mail_failure_event([[maybe_unused]] OresSourceRootContextV1 &context, [[maybe_unused]] LocalActor &actor,
                        [[maybe_unused]] const MailImage &image, [[maybe_unused]] const MailFault &fault) {
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    if (context.config.actor_events < 0)
        return;
    uint64_t site = 0;
    if (fault.reason) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        site = mail_named_site_locked(image, fault.sites, fault.row);
    }
    actor.mail->events.add(context.mail_event_sequence, image.id, MailEventKind::panic_notice, 0, 0, site, static_cast<uint8_t>(fault.reason));
#endif
}
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
// A wait begins, or is over. Output that the source did not wait for is none.
// mailbox_mutex is held for main, and for a wait that begins.
void mail_wait_locked(OresSourceRootContextV1 &context, MailEvents &events, const MailImage &image, MailWait &wait, bool begins, bool output) {
    const auto said = std::exchange(wait.said, {});
    if (begins ? output : !wait.open)
        return;
    if (begins)
        wait.site = said.sites ? mail_named_site_locked(image, said.sites, said.row) : 0;
    wait.open = begins;
    events.add(context.mail_event_sequence, image.id, begins ? MailEventKind::suspend : MailEventKind::resume, 0, wait.mail, wait.site);
}
#endif
// Records that a receive or a hook of `actor` waits, or goes on. Its tasks have no such events.
void mail_wait_event([[maybe_unused]] OresSourceRootContextV1 &context, [[maybe_unused]] LocalActor &actor,
                [[maybe_unused]] MailFrame &frame, [[maybe_unused]] bool begins) {
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    if (context.config.actor_events < 0 || frame.role == MailRole::task || frame.role == MailRole::migrate)
        return;
    std::unique_lock<std::mutex> guard(context.mailbox_mutex, std::defer_lock);
    if (begins)
        guard.lock();
    mail_wait_locked(context, actor.mail->events, *frame.image.get(), frame.task->wait, begins, frame.task->pending.kind == PendingKind::write);
#endif
}
void mail_main_wait_event([[maybe_unused]] OresSourceRootContextV1 &context, [[maybe_unused]] bool begins) {
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    if (context.config.actor_events < 0 || !context.mail_program)
        return;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    mail_wait_locked(context, context.mail_events, *context.mail_program, context.mail_wait, begins, context.pending.kind == PendingKind::write);
#endif
}
// Records that main failed, before its actors are ended for it. A signal to the
// process is no failure of main. mailbox_mutex is held.
void mail_main_end_locked([[maybe_unused]] OresSourceRootContextV1 &context, [[maybe_unused]] bool success) {
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    const auto *image = context.mail_program;
    if (success || context.config.actor_events < 0 || !image || context.cancellation.load(std::memory_order_acquire))
        return;
    const auto &fault = context.mail_fault;
    const auto site = fault.reason ? mail_named_site_locked(*image, fault.sites, fault.row) : 0;
    context.mail_events.add(context.mail_event_sequence, image->id, MailEventKind::panic_notice, 0, 0, site, static_cast<uint8_t>(fault.reason));
#endif
}
void mail_sample_drop(OresSourceRootContextV1 &context, MailActor &mail);
void mail_boundary_route_locked(MailActor &mail);
void mail_kick_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    if (mail.kicked || actor.stopped || mail.hidden)
        return;
    mail.kicked = ores_native_actor_scheduler_try_send(actor_scheduler(context, actor), actor.ref, 0) == ORES_NATIVE_SEND_ACCEPTED;
    require(mail.kicked);
}
void mail_force_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &life = actor.mail->life;
    if (!life.spawned() && !life.given_up() && !actor.mail->lane)
        --context.mail_unspawned;
    life.shut_down();
    actor.mail->stopping = true;
    ATTO_BOUNDARY_LIFE(*actor.mail, shut(actor.mail->name));
    if (!life.ended())
        mail_kick_locked(context, actor);
}
// Ends a slot that was never spawned; its queued mail is refused.
void mail_drop_slot_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    if (!actor.mail->life.spawned() && !actor.mail->life.given_up())
        mail_force_locked(context, actor);
}
// The slots a finished or failed frame, or main (0), still holds.
void mail_drop_slots_locked(OresSourceRootContextV1 &context, int64_t owner) {
    if (!context.mail_unspawned)
        return;
    const auto made = context.mail_by_owner.find(owner);
    if (made == context.mail_by_owner.end())
        return;
    for (auto *actor : made->second)
        mail_drop_slot_locked(context, *actor);
}
void mail_stop_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    if (actor.mail->stopping)
        return;
    actor.mail->stopping = true;
    actor.mail->life.stop();
    ATTO_BOUNDARY_LIFE(*actor.mail, stop(actor.mail->name));
    mail_kick_locked(context, actor);
}
// Does the actor implement a protocol? Then only whoever started it talks to it.
bool mail_converses(const LocalActor &actor) {
    return actor.mail && actor.mail->code.descriptor && actor.mail->code.descriptor->serial & ATTO_SOURCE_MAIL_ACTOR_CONVERSES;
}
// The actors that only an ended task or turn could still talk to.
void mail_stop_conversations_locked(OresSourceRootContextV1 &context, int64_t owner) {
    const auto made = context.mail_by_owner.find(owner);
    if (made == context.mail_by_owner.end())
        return;
    for (auto *actor : made->second)
        if (mail_converses(*actor))
            mail_stop_locked(context, *actor);
    context.mail_by_owner.erase(made);
}
// The actors that an ended one spawned end as well, as if it had told them to:
// they take no more messages, handle what they have and run tear_down. A restart
// is no end. The next incarnation has the state, and with it its references.
void mail_stop_children_locked(OresSourceRootContextV1 &context, MailActor &mail) {
    for (const auto &[id, child] : mail.children) {
        (void)id;
        child->mail->parent = nullptr;
        mail_stop_locked(context, *child);
    }
    mail.children.clear();
}
void mail_wait_locked(LocalActor &actor, OresNativeWakeTicket ticket) {
    actor.mail->waiters.push_back(ticket);
}
// Waiters for ready and for done share one list. Each rechecks its own
// condition, and a retired waiter's ticket is refused by its generation.
void mail_notify_locked(OresSourceRootContextV1 &context, MailActor &mail) {
    for (auto &ticket : mail.waiters)
        (void)publish_wake(context, ticket, ORES_NATIVE_WAKE_READY);
    mail.waiters.clear();
}
void *mail_storage(LocalActor &actor, size_t bytes, size_t alignment, uint32_t &block) {
    return actor.mail->memory->allocate_frame(bytes, alignment, block);
}
const AttoRegionMemoryV1 *task_memory(const OresSourceTaskContextV1 &task) {
    return task.home ? task.home->mail->memory->regions() : nullptr;
}
// Which cells of the actor's current heap are text.
auto mail_is_text(const MailActor &mail) {
    return [kinds = (mail.move ? mail.move->to : mail.code).descriptor->state_kinds](size_t field) { return kinds[field] == ORES_SOURCE_MAIL_STATE_TEXT; };
}
// After main returns: first its cancelled tasks end, whose cleanup may still
// send, and every accepted message finishes. Then actors stop
// one at a time, newest first, so a child always ends before its creator.
bool mail_drained_locked(OresSourceRootContextV1 &context) {
    if (!children_finished(context, 0))
        return false;
    mail_drop_slots_locked(context, 0);
    if (context.mail_outstanding)
        return false;
    auto &ending = context.mail_ending;
    while (!ending.empty() && ending.back()->stopped)
        ending.pop_back();
    if (ending.empty())
        return true;
    mail_stop_locked(context, *ending.back());
    return false;
}
// Tasks or general actors that main has to wait for when it returns.
bool work_left(OresSourceRootContextV1 &context) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    return !children_finished(context, 0) || std::any_of(context.actors.begin(), context.actors.end(),
                       [](const auto &entry) { return entry.second.mail && !entry.second.stopped; });
}
void mail_settle_locked(OresSourceRootContextV1 &context, size_t count) {
    require(context.mail_outstanding >= count);
    context.mail_outstanding -= count;
    if (!context.mail_outstanding)
        publish_waiter(context, context.drain_waiter);
}
void mail_report(const OresSourceRootContextV1 &context, const LocalActor &actor, std::string_view event) {
    if (actor.mail->hidden)
        return;
    const std::string text = "actor " + actor.mail->name + " " + std::string(event) + "\n";
    if (context.stdio[2] >= 0)
        (void)!::write(context.stdio[2], text.data(), text.size());
}
// Until the switch, a new message must suit the old code and the new, so that
// the actor can still go either way. What only the new code reads is refused as
// FULL: the sender may try again.
bool mail_readable_now_locked(const MailActor &mail, const MailMessage &message) {
    return mail_readable(message, mail.code.message_type(mail.type)) &&
           (!mail.move || mail_readable(message, mail.move->to.message_type(mail.type)));
}
// An actor that failed for good leaves messages behind that it had accepted.
void mail_report_lost(const OresSourceRootContextV1 &context, const LocalActor &actor, size_t lost) {
    if (lost)
        mail_report(context, actor, "lost " + std::to_string(lost) + (lost == 1 ? " message" : " messages") + " that it had not received");
}
// What the actors left behind because main failed or the program was stopped. No
// actor runs any more.
void mail_report_unhandled(const OresSourceRootContextV1 &context) {
    const auto count = context.mail_unhandled;
    if (!count || context.stdio[2] < 0)
        return;
    const std::string text = std::to_string(count) + (count == 1 ? " message was" : " messages were") + " not handled, because " +
                             (context.cancellation.load(std::memory_order_acquire) ? "the program was stopped\n" : "main failed\n");
    (void)!::write(context.stdio[2], text.data(), text.size());
}
void mail_publish(OresSourceRootContextV1 &context, LocalActor &sender) {
    std::map<const LocalActor *, size_t> lost;
    std::unique_lock<std::mutex> guard(context.mailbox_mutex);
    for (auto &[target, message] : sender.outbox) {
        if (target->mail->life.ended()) {
            wipe(message.payload);
            if (target->termination_failed)
                ++lost[target];
            else if (context.retiring)
                ++context.mail_unhandled;
            continue;
        }
        --target->mail->reserved;
        ATTO_SCHEDULE_RECORD("P %lld %llu", (long long)target->id, (unsigned long long)message.sequence);
        mail_event(context, &sender, mail_image_of(message), MailEventKind::send, target->id, message.sequence, mail_site_of(message));
        target->mail->inbox.push_back(std::move(message));
        mail_kick_locked(context, *target);
    }
    sender.outbox.clear();
    guard.unlock();
    for (const auto &[target, count] : lost)
        mail_report_lost(context, *target, count);
}
void mail_discard(OresSourceRootContextV1 &context, LocalActor &sender) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    for (auto &[target, message] : sender.outbox) {
        ATTO_SCHEDULE_RECORD("X %lld %llu", (long long)target->id, (unsigned long long)message.sequence);
        if (target->mail->life.ended()) {
            wipe(message.payload);
            continue;
        }
        --target->mail->reserved;
        --target->mail->outstanding;
        target->mail->waiting_bytes -= message.bytes;
        if (target->mail->unread && !mail_readable(message, target->mail->route.message_type(target->mail->type))) {
            --target->mail->unread;
            mail_boundary_route_locked(*target->mail);
            mail_kick_locked(context, *target);
        }
        wipe(message.payload);
        mail_settle_locked(context, 1);
        if (target->mail->stopping)
            mail_kick_locked(context, *target);
    }
    sender.outbox.clear();
}
// State is written to a private copy, and sends wait in the outbox. An
// explicit suspension or a completed receive commits both; a failed turn
// restores the last committed values and its messages are never delivered.
bool mail_fits(const MailActor &mail) { return !mail.arrays || mail.arrays->fits(); }
void mail_commit(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    if (!actor.outbox.empty())
        mail_publish(context, actor);
    bool changed = mail.memory->commit(mail_is_text(mail));
    if (mail.arrays && mail.arrays->commit())
        changed = true;
    if (changed && mail.trial)
        mail.changes.fetch_add(1, std::memory_order_relaxed);
}
bool mail_captures(MailActor &mail, OresSourceTaskContextV1 &task, MailRole role, MailMessage &message,
                   const std::vector<ores::source_transfer::FrozenValue> &init) {
    const auto &descriptor = *mail.code.descriptor;
    const auto add = [&](const OresSourceValueLayoutV2 &layout, const ores::source_transfer::FrozenValue &value) {
        TaskCapture capture;
        if (!ores::source_transfer::thaw(layout, &task.access, value, capture.value))
            return false;
        task.captures.push_back(std::move(capture));
        return true;
    };
    if (role == MailRole::start) {
        for (uint64_t i = 0; i < descriptor.init_count; ++i)
            if (!add(descriptor.init_shapes[i], init[i]))
                return false;
    } else if (role == MailRole::receive) {
        if (!add(descriptor.messages[message.ordinal], message.payload))
            return false;
        for (const auto value : {message.sequence, message.ordinal}) {
            TaskCapture capture;
            capture.value = static_cast<int64_t>(value);
            task.captures.push_back(std::move(capture));
        }
    }
    return true;
}
// The frame's regions are attached and active_task names it.
void mail_drop_frame(OresSourceRootContextV1 &context, OresSourceTaskContextV1 &task, bool failed = true) {
    if (task.retire && task.guest_prepared)
        task.retire(&task);
    if (task.scratch) {
        (void)ores_record_region_scratch_end();
        (void)ores_string_region_scratch_end();
        task.scratch = false;
    }
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        if (context.mail_unspawned)
            mail_drop_slots_locked(context, task.id);
        if (task.pending.kind == PendingKind::actor_request)
            abandon_task_pending_locked(context, task);
        release_file_waiter_locked(context, task.pending);
        abandon_task_requests_locked(context, task.id);
        stop_request_actors_locked(context, task, failed);
        discard_threads_locked(context, task.id);
    }
    if (task.pending.kind == PendingKind::write) {
        std::lock_guard<std::recursive_mutex> guard(context.output_mutex);
        const auto owner = context.output_owners.find(task.pending.fd);
        if (owner != context.output_owners.end() && owner->second == task.id)
            context.output_owners.erase(owner);
    }
    require(ores_record_region_root_detach(task.records));
    require(ores_record_region_root_drop(task.records));
    task.records = nullptr;
    (void)ores_string_region_end();
    atto_int_array_region_memory(nullptr);
    task.bytes.clear();
    if (task.storage)
        task.home->mail->memory->release_frame(task.storage_block);
    task.storage = nullptr;
    task.storage_block = 0;
    if (task.frames.data)
        task.home->mail->memory->release_frame(task.frames.block);
    task.frames = {};
}
void mail_forget_frame(MailActor &mail, int64_t id) {
    const auto found = mail.frames.find(id);
    for (auto i = mail.settled.begin(); i != mail.settled.end();)
        i = i->second->owner_task == id ? mail.settled.erase(i) : std::next(i);
    if (found->second.role == MailRole::receive)
        --mail.receives;
    else if (found->second.role != MailRole::task)
        mail.exclusive = 0;
    if (mail.holder == id)
        mail.holder = 0;
    mail.frames.erase(found);
}
// Drops what a suspended frame still has.
void mail_release_frame(OresSourceRootContextV1 &context, OresSourceTaskContextV1 &task) {
    require(!active && !active_actor && !active_task);
    active_task = &task;
    {
        ores::source_bytes::Scope byte_scope(task.bytes);
        task_attach(task, false);
        mail_drop_frame(context, task);
    }
    active_task = nullptr;
}
// A frame that is cut has no turn of its own that could record its end.
void mail_cut_short([[maybe_unused]] const MailActor &mail, [[maybe_unused]] int64_t id, [[maybe_unused]] bool failed = false) {
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    const auto &frame = mail.frames.at(id);
    if (frame.role != MailRole::task && frame.role != MailRole::migrate && !frame.closing)
        atto_schedule_record("E %lld %d", (long long)id, failed ? 0 : 2);
#endif
}
// Cancels the armed wake of a suspended frame. What the frame waits for forgets
// the wake first: another thread may finish just now, and must not publish it too.
void mail_cancel_wake(OresSourceRootContextV1 &context, OresSourceTaskContextV1 &task) {
    if (!task.ticket.slot_generation)
        return;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    detach_waiters_locked(context, &task, task.pending);
    (void)publish_wake(context, task.ticket, ORES_NATIVE_WAKE_CANCELLED);
}
// A suspended frame that will never resume. Its armed wake is cancelled and
// still delivered once; the lane then finds no frame for it.
void mail_abandon_frame(OresSourceRootContextV1 &context, MailActor &mail, int64_t id, bool failed = false) {
    const auto &frame = mail.frames.at(id);
    auto &task = *frame.task;
    mail_cancel_wake(context, task);
    task.ticket = {};
    mail_cut_short(mail, id, failed);
    if (task.started && !frame.closing)
        mail_release_frame(context, task);
    mail_forget_frame(mail, id);
}
// A cleanup before a restart has a time limit. Its timer is a wake of the actor
// that belongs to no frame.
constexpr uint64_t mail_limit_slot = 1;
void mail_arm_limit(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    auto *const scheduler = own_scheduler(context, actor.ref);
    const auto generation = ++mail.limits;
    require(ores_native_actor_scheduler_reserve_wake(scheduler, actor.ref, actor.ref, mail_limit_slot, generation, 1, generation, &mail.limit));
    require(ores_native_actor_scheduler_transfer_wake(scheduler, mail.limit));
    ++mail.tickets;
    if (!ores_native_actor_scheduler_arm_wake_timer(scheduler, mail.limit, cleanup_deadline_ns))
        (void)publish_wake(context, mail.limit, ORES_NATIVE_WAKE_FAILED);
}
void mail_drop_limit(OresSourceRootContextV1 &context, MailActor &mail) {
    if (mail.limit.slot_generation)
        (void)publish_wake(context, mail.limit, ORES_NATIVE_WAKE_CANCELLED);
    mail.limit = {};
}
// The cleanup after a throw is over, or nothing of it is left to run.
void mail_recovered(OresSourceRootContextV1 &context, MailActor &mail) {
    mail.unwinding = mail.cleanup_over = false;
    mail.after = MailAfter::nothing;
    mail_drop_limit(context, mail);
}
size_t mail_abandon_all(OresSourceRootContextV1 &context, MailActor &mail) {
    const auto receives = mail.receives;
    mail.settled.clear();
    while (!mail.frames.empty())
        mail_abandon_frame(context, mail, mail.frames.begin()->first);
    mail.held.clear();
    return receives;
}
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
// Arrays are used in place, so what a turn did to them is recorded at its end.
void mail_trace_arrays(const MailActor &mail, int64_t frame) {
    const auto &descriptor = *mail.code.descriptor;
    for (size_t i = 0, at = 0; mail.arrays && i < descriptor.state_count; ++i) {
        if (!mail_is_array(descriptor.state_kinds[i]))
            continue;
#if ATTO_SCHEDULE_CONTROL >= 2
        mail.arrays->tell(at, [&](char tag, long long first, long long last) {
            atto_schedule_record("%c %lld %zu %lld %lld", tag, (long long)frame, i, first, last);
        });
#endif
        if (mail.arrays->changed(at))
            atto_schedule_record("W %lld %zu %lld", (long long)frame, i, (long long)mail.arrays->digest(at, false));
        ++at;
    }
}
#endif
// The program has failed. Once no actor has a receive left, they run tear_down
// one at a time, the newest first, so a child always before its creator.
void mail_pass_down_locked(OresSourceRootContextV1 &context) {
    if (!context.retiring)
        return;
    LocalActor *next = nullptr;
    for (auto found = context.actors.rbegin(); found != context.actors.rend(); ++found) {
        auto &actor = found->second;
        if (!actor.mail || !actor.mail->life.shut())
            continue;
        if (actor.mail->down != MailDown::waits)
            return;
        if (!next)
            next = &actor;
    }
    if (!next)
        return;
    next->mail->down = MailDown::due;
    mail_kick_locked(context, *next);
}
// An empty state for this code. The actor has no heap afterwards if there is no room.
void mail_make_state(MailActor &mail, const OresSourceMailActorDescriptorV1 &descriptor) {
    const auto arrays = mail_array_kinds(descriptor.state_kinds, descriptor.state_count);
    mail.memory = atto::runtime::ActorMemory::create(descriptor.state_count);
    if (!mail.memory || arrays.empty())
        return;
    mail.arrays = MailArrays::open(arrays, *mail.memory);
    if (!mail.arrays)
        mail.memory.reset();
}
// A migration has built this state.
void mail_settle_state(MailActor &mail) {
    mail.memory->commit(mail_is_text(mail));
    if (mail.arrays)
        mail.arrays->commit();
}
// Carries the array in cell `from` of the old state to cell `to` of the new one.
bool mail_carry_array(MailActor &mail, size_t from, size_t to) {
    const auto *before = mail.code.descriptor->state_kinds, *after = mail.move->to.descriptor->state_kinds;
    return mail.arrays && mail.move->old_arrays && before[from] == after[to] &&
           mail.arrays->carry(mail_array_at(after, to), *mail.move->old_arrays, mail_array_at(before, from));
}
// A turn of a saved actor failed. The saved state stands.
void mail_lane_failed(OresSourceRootContextV1 &context, LocalActor &actor, const char *what) {
    auto &mail = *actor.mail;
    mail_discard(context, actor);
    (void)mail_abandon_all(context, mail);
    mail_recovered(context, mail);
    mail.arrays.reset();
    mail.memory.reset();
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    mail.lane->failed = what;
    mail.lane->outputs.clear();
    for (auto &message : mail.inbox) // one that a migration came before. The file still has it
        wipe(message.payload);
    mail.inbox.clear();
    mail.waiting_bytes = 0;
    mail_settle_locked(context, std::exchange(mail.outstanding, 0) + std::exchange(mail.start_counted, false));
}
void mail_lane_moved(OresSourceRootContextV1 &context, LocalActor &actor, bool done) {
    auto &mail = *actor.mail;
    if (done)
        mail_settle_state(mail);
    mail.code = mail.move->to;
    mail.move.reset();
    if (!done)
        mail_lane_failed(context, actor, "the migration block failed");
}
// Has all of the turn ended? No wake can name a frame of it then either.
bool mail_lane_rests_locked(const MailActor &mail) {
    return mail.after == MailAfter::nothing && mail.frames.empty() && !mail.tickets &&
           (mail.lane->failed || (!mail.lane->convert && mail.life.runs() && mail.inbox.empty()));
}
void mail_end(OresSourceRootContextV1 &context, LocalActor &actor, bool failed) {
    auto &mail = *actor.mail;
    if (mail.lane && failed)
        return mail_lane_failed(context, actor, "on_start failed");
    (void)mail_abandon_all(context, mail);
    mail_drop_limit(context, mail);
    mail_discard(context, actor);
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    for (size_t i = 0, arrays = 0; mail.memory && i < mail.memory->fields(); ++i) {
        if (mail_is_array(mail.code.descriptor->state_kinds[i])) {
            if (mail.arrays)
                ATTO_SCHEDULE_RECORD("Z %lld %zu %lld", (long long)actor.id, i, (long long)mail.arrays->digest(arrays++, true));
            continue;
        }
        const bool text = mail_is_text(mail)(i);
        ATTO_SCHEDULE_RECORD("Z %lld %zu %lld", (long long)actor.id, i,
                             (long long)mail_digest(text, mail.memory->committed_number(i), text ? mail.memory->committed_text(i) : std::string_view{}));
    }
#endif
    ATTO_SCHEDULE_RECORD("L 1 %lld", (long long)actor.id);
    mail.arrays.reset();
    mail.memory.reset();
    mail.trial.reset();
    const std::string why = failed && mail.cause && !mail.cause->message.empty() ? ": " + mail.cause->message : "";
    mail.cause.reset();
    std::unique_lock<std::mutex> guard(context.mailbox_mutex);
    // Its client has the error, and decides what becomes of the program.
    const bool told = actor.initialized && mail_converses(actor);
    const bool ran = mail.life.spawned(), cancelled = mail.life.shut() && !failed;
    mail.life.over(failed);
    ATTO_BOUNDARY_LIFE(mail, over(mail.name, failed));
    const auto lost = failed ? mail.inbox.size() : 0;
    if (!failed && context.retiring && !mail.lane && !mail.hidden) // the file of a saved actor still has its mail
        context.mail_unhandled += mail.inbox.size();
    mail_stop_children_locked(context, mail);
    if (ran) // a slot that was never spawned did nothing
        mail_event(context, &actor, mail.code.image.get(), cancelled ? MailEventKind::cancel : MailEventKind::stop);
    mail.stopping = true;
    mail.route = mail.code = {};
    mail.moving = false;
    mail.kept = 0;
    mail.unread = 0;
    for (auto &message : mail.inbox)
        wipe(message.payload);
    // The entry of an ended actor stays, for those who still have its id. An
    // empty queue would keep a block of memory in it.
    mail.inbox = std::deque<MailMessage>();
    mail.held = decltype(mail.held)();
    mail.failures = std::deque<uint64_t>();
    mail.waiting_bytes = mail.reserved = 0;
    for (auto &value : actor.init_values)
        wipe(value);
    actor.init_values = decltype(actor.init_values)();
    if (!actor.init_completed) {
        actor.init_completed = true;
        actor.init_error = Failure{failed ? EIO : ECANCELED, "actor " + mail.name + (failed ? " failed to start" + why : " stopped before it was ready")};
        if (failed)
            actor.end_error = actor.init_error;
    } else if (failed)
        actor.end_error = Failure{EIO, "actor " + mail.name + " failed" + why};
    actor.termination_failed = failed;
    if (failed) {
        context.mail_failed |= !told;
        mark_worker_panic_locked(actor, 0);
    } else if (cancelled && actor.under_workers)
        actor.terminal_kind = ORES_NATIVE_CONTROL_CANCELLED;
    mail_notify_locked(context, mail);
    mail_settle_locked(context, std::exchange(mail.outstanding, 0) + std::exchange(mail.start_counted, false));
    mail_pass_down_locked(context);
    guard.unlock();
    mail_report_lost(context, actor, lost);
}
void mail_started(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    mail_commit(context, actor);
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    mail.life.started();
    actor.init_completed = actor.initialized = true;
    ATTO_BOUNDARY_LIFE(mail, started(mail.name));
    mail_boundary_route_locked(mail);
    ATTO_SCHEDULE_RECORD("L 0 %lld", (long long)actor.id);
    mail_notify_locked(context, mail);
    mail.start_counted = false;
    mail_settle_locked(context, 1);
}
// Takes the last committed state out of a heap, which is gone afterwards.
template <class IsText> bool mail_take(std::unique_ptr<atto::runtime::ActorMemory> &memory, std::unique_ptr<MailArrays> &arrays,
                                       IsText is_text, MailState &state) {
    size_t bytes = 0;
    state.arrays = arrays != nullptr;
    const bool kept = memory->take(is_text, state.cells) && (!arrays || arrays->take(*memory, state.elements, bytes));
    arrays.reset(); // they are in the heap
    memory.reset();
    if (kept)
        state.cells.charge.keep(state.cells.bytes() + bytes);
    return kept;
}
// Gives an actor without a heap a new one with this state. False without room.
bool mail_open(MailActor &mail, MailState &state) {
    mail.memory = atto::runtime::ActorMemory::create(state.cells);
    if (mail.memory && state.arrays)
        mail.arrays = MailArrays::open(state.elements, *mail.memory, state.cells.charge);
    if (state.arrays && !mail.arrays)
        mail.memory.reset(); // no state without its elements
    return mail.memory != nullptr;
}
// Gives the actor a new heap with the last committed state. The old one is
// released before the new one exists, so that they never count twice. False
// when there is no room.
bool mail_renew(MailActor &mail) {
    MailState state;
    return mail_take(mail.memory, mail.arrays, mail_is_text(mail), state) && mail_open(mail, state);
}
void mail_try(MailActor &mail);
// The next incarnation takes the place of the failed one. If the program has begun to
// end meanwhile there is none, and the lane ends the actor.
void mail_again_locked(MailActor &mail) {
    if (mail.life.restarted(mail.stopping))
        ATTO_BOUNDARY_LIFE(mail, restarted(mail.name, mail.stopping));
}
// A start hook, a receive or tear_down has failed.
void mail_fails(OresSourceRootContextV1 &context, MailActor &mail) {
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    mail.life.failed();
    ATTO_BOUNDARY_LIFE(mail, failed(mail.name));
}
void mail_fall_back(OresSourceRootContextV1 &context, LocalActor &actor);
// The failed message and every suspended receive that is left of this
// incarnation are abandoned; `failed` of them have no frame any more. Messages
// that never started wait for the next incarnation, which takes over the last
// committed state and then runs its start hook again. An actor that implements
// a protocol ends instead: whoever started it has the error as the result of its
// step, and there is no handle for another one.
void mail_restart(OresSourceRootContextV1 &context, LocalActor &actor, size_t failed) {
    auto &mail = *actor.mail;
    if (mail.lane)
        return mail_lane_failed(context, actor, "the receive failed");
    const bool converses = mail_converses(actor);
    const bool again = !converses && mail.failures.size() <= mail_restarts;
    const auto abandoned = failed + (again || mail.trial ? mail_abandon_all(context, mail) : 0);
    // Without memory for another incarnation the actor ends as well, unless it
    // can go back to what it was before an upgrade.
    const bool renewed = again && mail_renew(mail);
    if (!renewed && !mail.trial) {
        if (!converses)
            mail_report(context, actor, "ended after a failure");
        mail_end(context, actor, true);
        return;
    }
    if (renewed)
        mail_report(context, actor, "restarted after a failure");
    mail_try(mail);
    mail.restarted = true;
    mail_recovered(context, mail);
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
    ++mail.events.incarnation;
#endif
    mail_event(context, &actor, mail.code.image.get(), MailEventKind::restart);
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        mail_again_locked(mail);
        if (!std::exchange(mail.start_counted, true))
            ++context.mail_outstanding;
        mail.outstanding -= abandoned;
        mail_settle_locked(context, abandoned);
    }
    if (!renewed)
        mail_fall_back(context, actor);
}
// A start hook failed. That is final, unless an upgrade is on trial.
void mail_start_failed(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    if (!mail.trial) {
        mail_end(context, actor, true);
        return;
    }
    mail_discard(context, actor);
    (void)mail_abandon_all(context, mail);
    mail_recovered(context, mail);
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        mail_again_locked(mail);
    }
    mail_fall_back(context, actor);
}
void mail_count_failure(MailActor &mail) {
    const auto now = now_ns();
    while (!mail.failures.empty() && now - mail.failures.front() > mail_restart_window_ns)
        mail.failures.pop_front();
    mail.failures.push_back(now);
}
// A receive panicked, or its wait could not be kept: no cleanup runs in the actor.
void mail_failed(OresSourceRootContextV1 &context, LocalActor &actor) {
    mail_discard(context, actor);
    mail_count_failure(*actor.mail);
    mail_restart(context, actor, 1);
}
// Undoes a turn of an actor that does not restart.
void mail_rollback(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    mail_discard(context, actor);
    mail.memory->rollback(mail_is_text(mail));
    if (mail.arrays)
        mail.arrays->rollback();
}
#include "AttoSourceActorMigrationV1.inc"
void mail_arm(OresSourceRootContextV1 &context, LocalActor &actor, OresSourceTaskContextV1 &task) {
    require(task.generation != UINT64_MAX);
    OresNativeWakeTicket ticket{};
    const auto generation = ++task.generation;
    auto *const scheduler = own_scheduler(context, actor.ref);
    require(ores_native_actor_scheduler_reserve_wake(scheduler, actor.ref, actor.ref,
                static_cast<uint64_t>(task.id) + 2, generation, 1, generation, &ticket));
    require(ores_native_actor_scheduler_transfer_wake(scheduler, ticket));
    ++actor.mail->tickets;
    task.ticket = ticket;
    arm_readiness(context, task.pending, ticket);
}
void mail_run(OresSourceRootContextV1 &context, LocalActor &actor, int64_t id, bool resume, MailMessage *message);
#include "AttoSourceActorTasksV1.inc"
#include "AttoSourceActorCompareV1.inc"
void mail_run(OresSourceRootContextV1 &context, LocalActor &actor, int64_t id, bool resume, MailMessage *message) {
    auto &mail = *actor.mail;
    auto &frame = mail.frames.at(id);
    auto &task = *frame.task;
    const auto role = frame.role;
    if (mail.holder == id)
        mail.holder = 0;
    else if (resume && role == MailRole::receive)
        ATTO_BOUNDARY(mail, resume(mail.name));
    require(!active && !active_actor && !active_task);
    if (resume)
        mail_wait_event(context, actor, frame, false);
    active_task = &task;
    int64_t status = ORES_SOURCE_ROOT_FAILED, value = 0;
    bool parked = false;
    {
        ores::source_bytes::Scope byte_scope(task.bytes);
        task_attach(task, !task.started);
        task.started = true;
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL >= 2
        if (mail.arrays && role != MailRole::migrate)
            atto_schedule_on_access(MailArrays::see, mail.arrays.get());
#endif
        try {
            if (resume)
                status = task.resume(&task, task.pending.pc, &value);
            else {
                task.guest_prepared = !task.prepare_v2 || task.prepare_v2(&task, &task.access) == ORES_SOURCE_OP_OK;
                if (task.guest_prepared && (role == MailRole::task || mail_captures(mail, task, role, *message, actor.init_values)))
                    status = task.init(&task, &value);
            }
        } catch (const std::exception &) {
            status = ORES_SOURCE_ROOT_FAILED;
        }
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL >= 2
        atto_schedule_on_access(nullptr, nullptr);
#endif
        parked = status == ORES_SOURCE_ROOT_SUSPENDED && task.pending.kind != PendingKind::none && !task.pending.completed &&
            ores_string_region_own_spans() && mail_fits(mail); // no room left in the actor heap: the turn fails
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
        if (role != MailRole::migrate)
            mail_trace_arrays(mail, id);
#endif
        if (parked) {
            ATTO_SCHEDULE_RECORD("K %lld %d %lld", (long long)id, static_cast<int>(task.pending.kind),
                                 schedule_object(task.pending));
            task_detach(task);
        } else {
            if (task.pending.kind != PendingKind::none || (status == ORES_SOURCE_ROOT_COMPLETED && !task.scope_stack.empty()) ||
                !mail_fits(mail))
                status = ORES_SOURCE_ROOT_FAILED;
            if (role != MailRole::task && (status == ORES_SOURCE_ROOT_THROWN || status == ORES_SOURCE_ROOT_RAISED))
                task.guest_error = guest_failure(value); // while its regions are attached
            if (role == MailRole::task)
                mail_keep_result(task, status, value);
            else
                ATTO_SCHEDULE_RECORD("E %lld %d", (long long)id, status == ORES_SOURCE_ROOT_COMPLETED ? 1 : task.cancelled ? 2 : 0);
            mail_drop_frame(context, task, status != ORES_SOURCE_ROOT_COMPLETED);
        }
    }
    active_task = nullptr;
    if (role == MailRole::migrate) {
        // A block has nothing to wait for; one that does is not from this compiler.
        if (parked)
            mail_abandon_frame(context, mail, id);
        else
            mail_forget_frame(mail, id);
        mail_moved(context, actor, !parked && status == ORES_SOURCE_ROOT_COMPLETED);
        return;
    }
    if (mail.hidden) {
        mail.reply = std::move(mail.frames.at(id).reply);
        if (parked) // the compiler said that it waits for nothing
            mail_abandon_frame(context, mail, id);
        else
            mail_forget_frame(mail, id);
        mail.completed = !parked && status == ORES_SOURCE_ROOT_COMPLETED;
        return;
    }
    if (parked) {
        // Implicit output is not a suspension the source wrote: it keeps the
        // turn, so no other message interleaves and nothing is committed.
        if (task.pending.kind == PendingKind::write)
            mail.holder = id;
        else {
            mail_sample_drop(context, mail); // other receives can change the state meanwhile
            mail_commit(context, actor);
            if (role == MailRole::receive)
                ATTO_BOUNDARY(mail, suspend(mail.name));
        }
        mail_wait_event(context, actor, frame, true);
        if (!mail_parked(context, mail, id))
            mail_arm(context, actor, task);
        return;
    }
    mail_returned(context, actor, id, status);
}
void mail_finish(OresSourceRootContextV1 &context, LocalActor &actor, int64_t id, int64_t status) {
    auto &mail = *actor.mail;
    auto &frame = mail.frames.at(id);
    const auto role = frame.role;
    if (role == MailRole::task) {
        mail_task_finish(context, actor, id, status);
        return;
    }
    auto cause = std::move(frame.task->guest_error);
    if (const auto *const child = mail_unheard(mail, id); child && (status == ORES_SOURCE_ROOT_COMPLETED || child->panicked)) {
        status = child->panicked ? ORES_SOURCE_ROOT_FAILED : ORES_SOURCE_ROOT_THROWN;
        cause = child->panicked ? child->guest_error : child->error;
    }
    const auto ran = std::move(frame.image); // keeps the image loaded until its result is counted
    auto sample = mail.sample && mail.sample->frame == id ? std::move(mail.sample) : nullptr;
    const auto fault = frame.task->fault;
    const bool cancelled = frame.task->cancelled; // with its actor, which ends after its last frame, or to let it change its code
    const bool recovers = !cancelled && status != ORES_SOURCE_ROOT_COMPLETED && status != ORES_SOURCE_ROOT_FAILED && mail.frames.size() > 1;
    frame.answer.why = cancelled ? "actor stopped" : "actor receive failed or omitted reply";
    auto answer = recovers ? MailAnswer() : std::move(frame.answer);
    auto reply = std::move(frame.reply);
    if (!recovers)
        mail_forget_frame(mail, id);
    if (cancelled) {
        mail_sample_drop(context, std::move(sample));
        if (role == MailRole::receive)
            ATTO_BOUNDARY(mail, ended(mail.name));
        if (role == MailRole::receive && (!mail.unwinding || mail.after != MailAfter::nothing)) { // only the receive ends
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            --mail.outstanding;
            mail_settle_locked(context, 1);
        }
        return;
    }
    if (status != ORES_SOURCE_ROOT_COMPLETED) {
        mail.cause = std::move(cause);
        mail_fails(context, mail);
        mail_failure_event(context, actor, *ran.get(), fault);
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            ++mail_evidence_locked(*ran.get(), mail.type).failed;
            mail.faults += ran.get() == mail.route.image.get();
        }
        if (role != MailRole::receive)
            mail_report(context, actor, role == MailRole::start ? "failed to start" : "failed in tear_down");
        if (recovers) {
            mail_sample_drop(context, std::move(sample));
            mail_recover(context, actor, id);
        } else if (role == MailRole::receive) {
            mail_failed(context, actor);
            if (sample)
                mail_compare(context, actor, std::move(sample), true);
        } else if (role == MailRole::start)
            mail_start_failed(context, actor);
        else
            mail_end(context, actor, true);
        return;
    }
    if (role == MailRole::start)
        mail_started(context, actor);
    else if (role == MailRole::tear_down) {
        mail_publish(context, actor);
        mail_end(context, actor, false);
    } else {
        if (sample) {
            sample->sent = mail_copies(actor.outbox);
            sample->reply = reply;
        }
        mail_commit(context, actor);
        std::unique_ptr<MailTrial> over; // gone after the lock
        {
            std::lock_guard<std::mutex> guard(context.mailbox_mutex);
            ATTO_BOUNDARY(mail, ended(mail.name));
            over = mail_proven_locked(context, mail);
            ++mail_evidence_locked(*ran.get(), mail.type).completed;
            --mail.outstanding;
            mail_settle_locked(context, 1);
            if (reply)
                if (const auto request = answer.take())
                    mail_answered_locked(context, request, std::move(reply), "");
        }
        if (sample)
            mail_compare(context, actor, std::move(sample), false);
    }
}
void mail_begin(OresSourceRootContextV1 &context, LocalActor &actor, MailRole role, MailMessage message = {}) {
    auto &mail = *actor.mail;
    const auto &descriptor = *mail.code.descriptor;
    const bool migrate = role == MailRole::migrate;
    const auto &callbacks = migrate ? *mail.move->plan.hook : role == MailRole::start ? descriptor.start
        : role == MailRole::receive ? descriptor.receive : descriptor.tear_down;
    const MailLease image = migrate ? MailLease(*mail.move->plan.owner) : mail.code.image;
    auto task = std::make_unique<OresSourceTaskContextV1>();
    task->owner = &context;
    task->home = &actor;
    task->image = image.get();
    task->id = context.new_handle();
    task->prepare_v2 = callbacks.prepare;
    task->init = callbacks.init;
    task->resume = callbacks.resume;
    task->retire = callbacks.retire;
    const auto id = task->id;
    mail.frames.emplace(id, MailFrame{image, std::move(task), role});
    if (role == MailRole::receive) {
        ++mail.receives;
        mail.frames.at(id).answer = std::move(message.answer);
        if (mail.sample)
            mail.sample->frame = id;
        mail_event(context, &actor, image.get(), MailEventKind::receive, 0, message.sequence);
#if defined(ATTO_SOURCE_ACTOR_EVENTS) && ATTO_SOURCE_ACTOR_EVENTS
        mail.frames.at(id).task->wait.mail = message.sequence + 1;
#endif
    } else
        mail.exclusive = id;
    if (role == MailRole::tear_down) {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        mail.down = MailDown::runs;
    }
    ATTO_SCHEDULE_RECORD("B %lld %lld %d %llu %llu", (long long)id, (long long)actor.id, static_cast<int>(role),
                         (unsigned long long)message.sequence, (unsigned long long)message.ordinal);
    mail_run(context, actor, id, false, &message);
    wipe(message.payload);
}
void mail_resume(OresSourceRootContextV1 &context, LocalActor &actor, int64_t id, OresNativeWakeOutcome outcome) {
    auto &mail = *actor.mail;
    const auto found = mail.frames.find(id);
    if (found == mail.frames.end())
        return;
    auto &task = *found->second.task;
    if (const auto scope = task.cancelled && !cleaning(context, task) ? 0 : stop_due(context, &task)) {
        // What its own tasks answer is ready when they have put it back on the lane.
        const bool own = task.pending.kind == PendingKind::task_join || task.pending.kind == PendingKind::task_scope;
        if (own ? !task.pending.completed : !ready_before_stop(context, &task, outcome)) {
            const auto pc = task.pending.pc;
            {
                std::lock_guard<std::mutex> guard(context.mailbox_mutex);
                abandon_task_pending_locked(context, task);
            }
            task.pending.pc = pc;
            stop_body(context, &task, scope);
        }
        mail_run(context, actor, id, true, nullptr);
        return;
    }
    if (task.cancelled && found->second.role != MailRole::task && !cleaning(context, task)) {
        mail_interrupt(context, actor, id); // its actor is ending
        return;
    }
    if (found->second.role == MailRole::task) {
        if ((!cleaning(context, task) && (task.cancelled || outcome == ORES_NATIVE_WAKE_CANCELLED)) ||
            (outcome != ORES_NATIVE_WAKE_READY && !mark_readiness_failure(context, task.pending))) {
            mail_interrupt(context, actor, id);
            return;
        }
        if (!task.started) {
            mail_run(context, actor, id, false, nullptr);
            return;
        }
    }
    if (outcome != ORES_NATIVE_WAKE_READY &&
        (outcome == ORES_NATIVE_WAKE_CANCELLED || !mark_readiness_failure(context, task.pending))) {
        const auto role = found->second.role;
        const bool ending = task.unwinding.active || task.cancelled;
        if (!ending)
            mail_failure_event(context, actor, *found->second.image.get(), task.fault);
        if (ending) {
            mail_cut_short(mail, id);
            mail_release_frame(context, task);
            mail_returned(context, actor, id, ORES_SOURCE_ROOT_FAILED);
            return;
        }
        mail_abandon_frame(context, mail, id, true);
        mail_fails(context, mail);
        if (role == MailRole::receive)
            mail_failed(context, actor);
        else if (role == MailRole::start)
            mail_start_failed(context, actor);
        else
            mail_end(context, actor, true);
    } else if (complete_pending(context, task.pending))
        mail_run(context, actor, id, true, nullptr);
    else
        mail_arm(context, actor, task);
}
// Takes up the routed code between turns, when the state is committed and no hook
// is running. Receives and tasks of two versions never exist at the same time
// (atto-spec chapter 27, rule 13), so other code waits until no frame is left.
// True when more than the code changes: the state has to migrate, to be kept, or
// to go back to what it was.
bool mail_adopt_locked(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    if (mail.adopted == mail.generation || mail.exclusive || mail.holder || mail_waits_for_mail_locked(mail))
        return false;
    if (mail.moving && !mail.frames.empty())
        return false;
    if (mail.moving) {
        const bool same = same_state(*mail.code.image.get(), *mail.route.image.get(), mail.type);
        const bool back = mail.trial && mail.route.image.get() == mail.trial->from.image.get();
        if (mail.restoring || (back && !same && !mail.changes))
            return true;
        if (!same)
            return mail.life.runs();
        if (!mail.trial && (mail.life.runs() || mail.restarted) && mail_wants_trial(context))
            return true;
        mail_try(mail);
        mail.accepted = mail.accepted || (back && !mail.changes); // nothing is left to go back to
        ATTO_BOUNDARY(mail, switched(mail.name, true));
    }
    mail.code = mail.route;
    mail.adopted = mail.generation;
    mail.moving = mail.cancelling = false;
    if (mail.unread)
        mail_lose_old_locked(context, actor);
    return false;
}
// An actor that was told to end, from here to mail_unwind: its suspended frames
// run their cleanup first, newest first, so a task before the receive that
// started it. Each has its own stack, so one that waits does not hold up the
// others. A task that a cleanup starts is not cancelled.
void mail_cut(MailActor &mail) {
    if (std::exchange(mail.unwinding, true) || mail.down == MailDown::runs)
        return; // tear_down goes on to its end
    for (auto &[id, frame] : mail.frames) {
        (void)id;
        const bool cleans = frame.task->unwinding.cleans();
        if (frame.role != MailRole::task || (cleans && !frame.closing))
            frame.task->cancelled = true; // taken up when that cleanup is over
        if (frame.closing || cleans)
            continue; // it waits for its tasks, or cleans up already
        frame.cut = frame.task->cancelled = true;
        frame.waits = false;
    }
}
// A receive or hook threw or raised. Its turn is undone, and it waits for its
// tasks if it has any. They and the other receives run their cleanup, as in an
// actor that ends, and what that commits is there for the next incarnation.
// Messages that have not started stay in the mailbox.
void mail_recover(OresSourceRootContextV1 &context, LocalActor &actor, int64_t id) {
    auto &mail = *actor.mail;
    auto &frame = mail.frames.at(id);
    const bool receive = frame.role == MailRole::receive, waits = frame.children;
    mail_rollback(context, actor);
    if (receive)
        mail_count_failure(mail);
    mail.after = receive ? MailAfter::restart : frame.role == MailRole::start ? MailAfter::fail_start : MailAfter::fail;
    if (waits) {
        frame.closing = frame.task->cancelled = true;
        frame.status = ORES_SOURCE_ROOT_FAILED;
    } else
        mail_forget_frame(mail, id);
    mail_arm_limit(context, actor);
    mail.unwinding = false;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (mail.down == MailDown::runs)
        mail.down = MailDown::over;
    mail_cut(mail);
    if (!receive)
        return;
    mail.start_counted = true; // the program does not end before the restart
    ++context.mail_outstanding;
    if (!waits) {
        --mail.outstanding;
        mail_settle_locked(context, 1);
    }
}
bool mail_cleanup_over(const OresSourceRootContextV1 &context, const MailActor &mail) {
    return mail.cleanup_over || context.cleanup_over.load(std::memory_order_acquire);
}
// True when the lane has something to do for it now.
bool mail_can_unwind(const OresSourceRootContextV1 &context, const MailActor &mail) {
    if (!mail.unwinding || mail_cleanup_over(context, mail))
        return true;
    if (mail.frames.empty())
        return mail.down != MailDown::waits;
    if (mail.holder)
        return mail.frames.at(mail.holder).cut;
    return !mail.held.empty() || std::any_of(mail.frames.begin(), mail.frames.end(), [](const auto &item) { return item.second.cut; });
}
// Its start hook is over. A receive may have failed since, but not tear_down.
bool mail_past_start(const MailActor &mail) {
    return mail.life.runs() || mail.after == MailAfter::restart;
}
void mail_unwind(OresSourceRootContextV1 &context, LocalActor &actor, bool forced) {
    auto &mail = *actor.mail;
    mail_cut(mail);
    while (!mail.life.ended() && !mail_cleanup_over(context, mail)) {
        // A turn that waits for its output has not committed yet: it goes first.
        int64_t id = mail.holder && mail.frames.at(mail.holder).cut ? mail.holder : 0;
        for (auto frame = mail.frames.rbegin(); !id && !mail.holder && frame != mail.frames.rend(); ++frame)
            if (frame->second.cut)
                id = frame->first;
        if (!id)
            break;
        auto &frame = mail.frames.at(id);
        frame.cut = false;
        mail.held.erase(std::remove_if(mail.held.begin(), mail.held.end(), [&](const auto &item) { return item.first == id; }),
                        mail.held.end());
        mail_cancel_wake(context, *frame.task);
        frame.task->ticket = {};
        mail_interrupt(context, actor, id);
    }
    if (!mail.holder && !mail.held.empty() && !mail_cleanup_over(context, mail)) {
        const auto [id, outcome] = mail.held.front();
        mail.held.pop_front();
        mail_resume(context, actor, id, outcome);
    }
    if (mail.life.ended()) // that was the end of its tear_down
        return;
    const bool over = mail_cleanup_over(context, mail);
    if (!mail.frames.empty() && !over)
        return;
    if (!forced && mail.after == MailAfter::restart) {
        mail_restart(context, actor, 0);
        return;
    }
    if (!forced && mail.after == MailAfter::fail_start) {
        mail_start_failed(context, actor);
        return;
    }
    if (!over && !mail.lane && mail_past_start(mail) && mail.code.descriptor->tear_down.init) {
        std::unique_lock<std::mutex> lock(context.mailbox_mutex);
        if (mail.down == MailDown::due) {
            lock.unlock();
            mail_begin(context, actor, MailRole::tear_down);
            return;
        }
        if (mail.down == MailDown::no) {
            mail.down = MailDown::waits;
            mail_pass_down_locked(context);
        }
        if (mail.down == MailDown::waits || mail.down == MailDown::due)
            return;
    }
    mail_end(context, actor, mail.after == MailAfter::fail || mail.after == MailAfter::fail_start);
}
// Ends every lane callback: keep going while there is runnable work, and
// retire the physical actor once no wake can still name it.
void mail_next(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    std::lock_guard<std::mutex> guard(context.mailbox_mutex);
    if (mail.life.ended()) {
        if (mail.tickets || actor.stopped)
            return;
        actor.stopped = actor.retired = true;
        if (auto *const parent = std::exchange(mail.parent, nullptr))
            parent->mail->children.erase(actor.id);
        if (actor.isolated)
            --context.isolated_actors; // whoever waits for its end may start another
        require(ores_native_actor_scheduler_stop_sealed(actor_scheduler(context, actor), actor.ref));
        // One that a worker scope owns keeps its slot for the receipt of its end.
        if (!actor.isolated && !actor.under_workers)
            context.ended_slots.push_back(actor.ref);
        mail_notify_locked(context, mail);
        if (!context.mail_outstanding)
            publish_waiter(context, context.drain_waiter);
        context.finished.notify_all();
        return;
    }
    const bool forced = mail.life.shut();
    if (!mail.life.spawned() && !forced)
        return;
    const bool unwinds = forced || mail.after != MailAfter::nothing;
    if (mail.lane && !forced && (mail.lane->failed || mail_lane_rests_locked(mail))) {
        if (mail_lane_rests_locked(mail)) {
            mail.life.rest();
            mail.lane->rested.notify_all();
        }
        return;
    }
    const bool move = !unwinds && mail_adopt_locked(context, actor);
    const auto maximum = mail.code.descriptor->serial & ORES_SOURCE_MAIL_ACTOR_SERIAL ? 1 : mail_live_receives;
    const bool idle = !mail.exclusive && !mail.holder;
    if (unwinds ? mail_can_unwind(context, mail) : move || mail.accepted || (!mail.holder && !mail.held.empty()) || (idle && mail.life.starts()) ||
        mail_gives_way_locked(mail) || (idle && mail_takes_mail(mail) && !mail.inbox.empty() && mail.receives < maximum) ||
        (idle && mail.stopping && !mail.outstanding))
        mail_kick_locked(context, actor);
}
void mail_turn(OresSourceRootContextV1 &context, LocalActor &actor) {
    auto &mail = *actor.mail;
    MailMessage message;
    bool forced = false, unwinds = false, move = false, give_way = false, receive = false, finish = false, convert = false, cancelled = false;
    size_t dropped = 0;
    std::unique_ptr<MailTrial> over; // gone after the lock
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        mail.kicked = false;
        if (std::exchange(mail.accepted, false)) {
            over = std::move(mail.trial);
            mail.kept = 0;
        }
        forced = mail.life.shut();
        if (mail.life.ended() || (!mail.life.spawned() && !forced))
            return;
        unwinds = forced || mail.after != MailAfter::nothing;
        if (mail.lane && !forced) {
            if (mail.lane->failed)
                return;
            cancelled = std::exchange(mail.lane->cancelled, false);
            convert = !unwinds && std::exchange(mail.lane->convert, false);
        }
        if (!unwinds && !cancelled && mail_adopt_locked(context, actor)) {
            move = true;
            mail.move = std::make_unique<MailMove>();
            mail.move->to = mail.route;
            mail.move->generation = mail.generation;
            mail.move->late = mail.unread != 0;
        }
        give_way = !unwinds && !cancelled && !move && mail_gives_way_locked(mail);
        if (give_way) {
            ATTO_BOUNDARY(mail, late(mail.name, true));
            dropped = mail_drop_unread_locked(context, mail, mail.route.message_type(mail.type), mail.code.message_type(mail.type));
            mail_boundary_route_locked(mail);
        }
        const bool idle = !unwinds && !cancelled && !move && !give_way && !convert && mail.life.runs() && !mail.exclusive && !mail.holder && mail.held.empty();
        if (idle && mail_takes_mail(mail) && !mail.inbox.empty() && mail.receives < (mail.code.descriptor->serial & ORES_SOURCE_MAIL_ACTOR_SERIAL ? 1 : mail_live_receives)) {
            message = std::move(mail.inbox.front());
            mail.inbox.pop_front();
            mail.waiting_bytes -= message.bytes;
            if (mail.unread && !mail_readable(message, mail.route.message_type(mail.type)))
                --mail.unread;
            mail_translate(message, mail.code.message_type(mail.type));
            ATTO_BOUNDARY(mail, mail(mail.name, mail.code.descriptor->serial & ORES_SOURCE_MAIL_ACTOR_SERIAL ? 1 : mail_live_receives));
            mail_boundary_route_locked(mail);
            receive = true;
        } else
            finish = idle && mail.stopping && !mail.outstanding;
    }
    if (cancelled) // also while it cleans up after a throw
        mail_lane_failed(context, actor, mail_taken_back);
    else if (unwinds)
        mail_unwind(context, actor, forced);
    else if (move)
        mail_move(context, actor);
    else if (convert)
        mail_begin(context, actor, MailRole::migrate);
    else if (give_way)
        mail_give_way(context, actor, dropped);
    else if (receive) {
        mail_sample_take(context, actor, message);
        mail_begin(context, actor, MailRole::receive, std::move(message));
    }
    else if (finish && mail.code.descriptor->tear_down.init)
        mail_begin(context, actor, MailRole::tear_down);
    else if (finish)
        mail_end(context, actor, false);
    else if (!mail.holder && !mail.held.empty()) {
        const auto [id, outcome] = mail.held.front();
        mail.held.pop_front();
        mail_resume(context, actor, id, outcome);
    } else if (mail.life.starts() && !mail.exclusive)
        mail_begin(context, actor, MailRole::start);
    mail_next(context, actor);
}
void mail_wake(OresSourceRootContextV1 &context, LocalActor &actor, OresNativeWakeTicket ticket, OresNativeWakeOutcome outcome) {
    auto &mail = *actor.mail;
    require(mail.tickets);
    --mail.tickets;
    if (ticket.continuation_slot == mail_limit_slot) {
        if (mail.limit.slot_generation == ticket.slot_generation && mail.limits == ticket.continuation_generation) {
            mail.limit = {};
            mail.cleanup_over = true; // its lane drops the frames
        }
        mail_next(context, actor);
        return;
    }
    const auto id = static_cast<int64_t>(ticket.continuation_slot - 2);
    const auto found = mail.frames.find(id);
    bool unwinds = mail.after != MailAfter::nothing;
    {
        std::lock_guard<std::mutex> guard(context.mailbox_mutex);
        unwinds |= mail.life.shut();
    }
    if (unwinds)
        mail_cut(mail);
    // A cancelled frame gave up the wait it was in. Only what it waits for since
    // then resumes it.
    if (found != mail.frames.end() &&
        (!unwinds || (!found->second.cut && found->second.task->ticket.slot_generation == ticket.slot_generation &&
                     found->second.task->generation == ticket.continuation_generation))) {
        auto &task = *found->second.task;
        require(task.ticket.slot_generation == ticket.slot_generation && task.generation == ticket.continuation_generation);
        task.ticket = {};
        if (mail.holder && mail.holder != id)
            mail.held.emplace_back(id, outcome);
        else
            mail_resume(context, actor, id, outcome);
    }
    mail_next(context, actor);
}
#if defined(ORES_SOURCE_HAS_MAIL_ACTORS) && ORES_SOURCE_HAS_MAIL_ACTORS
// Checks a guest's descriptor table and numbers its actor names.
constexpr uint64_t mail_modes = ORES_SOURCE_MAIL_ACTOR_SERIAL | ORES_SOURCE_MAIL_ACTOR_ISOLATED | ATTO_SOURCE_MAIL_ACTOR_HOSTED |
                                ATTO_SOURCE_MAIL_ACTOR_CONVERSES;
bool mail_admit_table(OresSourceRootContextV1 &context, MailImage &image, const OresSourceMailActorDescriptorV1 *table,
                      uint64_t count) {
    if (!table || !count || count > 4096)
        return false;
    const auto valid = [](const OresSourceMailCallbacksV1 &callbacks) {
        return callbacks.prepare && callbacks.init && callbacks.resume && callbacks.retire;
    };
    std::map<std::string, size_t> seen;
    for (uint64_t i = 0; i < count; ++i) {
        const auto &descriptor = table[i];
        if (descriptor.abi_version != ORES_SOURCE_MAIL_ACTOR_ABI_V1 || descriptor.struct_size != sizeof descriptor ||
            !descriptor.name_utf8 || !descriptor.name_bytes || descriptor.name_bytes > 1024 ||
            !valid_text({descriptor.name_utf8, descriptor.name_bytes}) || !descriptor.messages ||
            !descriptor.message_count || descriptor.message_count > 64 || descriptor.init_count > 16 ||
            descriptor.state_count > 64 || descriptor.serial > mail_modes || !valid(descriptor.start) || !valid(descriptor.receive) ||
            (descriptor.tear_down.init && !valid(descriptor.tear_down)))
            return false;
        for (uint64_t j = 0; j < descriptor.message_count; ++j)
            if (!ores::source_transfer::valid_layout(descriptor.messages[j]))
                return false;
        for (uint64_t j = 0; j < descriptor.init_count; ++j)
            if (!ores::source_transfer::valid_layout(descriptor.init_shapes[j]))
                return false;
        for (uint64_t j = 0; j < descriptor.state_count; ++j)
            if (descriptor.state_kinds[j] < ORES_SOURCE_MAIL_STATE_INT || descriptor.state_kinds[j] > ORES_SOURCE_MAIL_STATE_TEXT_ARRAY)
                return false;
        // Two modules may each have an actor of this name; they stay apart.
        std::string name(descriptor.name_utf8, descriptor.name_bytes);
        if (const auto copy = seen[name]++)
            name += "\n" + std::to_string(copy);
        image.descriptors.push_back(&descriptor);
        const auto type = context.mail_types.emplace(std::move(name), context.mail_types.size()).first->second;
        image.types.push_back(type);
        if (image.by_type.size() <= type)
            image.by_type.resize(type + 1);
        image.by_type[type] = &descriptor;
    }
    return true;
}
#endif
bool load_mail_descriptors(OresSourceRootContextV1 &context) {
#if defined(ORES_SOURCE_HAS_MAIL_ACTORS) && ORES_SOURCE_HAS_MAIL_ACTORS
    auto program = std::make_shared<MailImage>();
    program->id = 1;
#if defined(ATTO_SOURCE_ACTOR_UPGRADE) && ATTO_SOURCE_ACTOR_UPGRADE
    program->contracts = atto_source_mail_contract_table_v1;
    program->schemas = atto_source_mail_schema_table_v1;
    program->arguments = static_cast<const AttoSourceMailArgumentsV1 *>(dlsym(RTLD_DEFAULT, "atto_source_mail_arguments_v1"));
    program->code = static_cast<const AttoSourceMailCodeV1 *>(dlsym(RTLD_DEFAULT, "atto_source_mail_code_v1"));
    program->outside = static_cast<const AttoSourceMailOutsideV1 *>(dlsym(RTLD_DEFAULT, "atto_source_mail_outside_v1"));
#endif
    if (!mail_admit_table(context, *program, oreslang_source_mail_actor_table_v1, oreslang_source_mail_actor_count_v1))
        return false;
    if (program->contracts && !mail_read_types(context, *program))
        return false;
#if defined(ATTO_SCHEDULE_CONTROL) && ATTO_SCHEDULE_CONTROL
    for (size_t i = 0; atto_schedule_active() && i < program->types.size(); ++i) {
        const auto &descriptor = *program->descriptors[i];
        const auto &contract = atto_source_mail_contract_table_v1[i];
        const auto text = [](const char *data, uint64_t bytes) { return std::string(data, bytes); };
        atto_schedule_record("N %zu %s", program->types[i], text(descriptor.name_utf8, descriptor.name_bytes).c_str());
        atto_schedule_record("n %zu state %s", program->types[i], text(contract.state, contract.state_bytes).c_str());
        atto_schedule_record("n %zu messages %s", program->types[i], text(contract.messages, contract.message_bytes).c_str());
        atto_schedule_record("n %zu mailbox %zu", program->types[i], mail_capacity);
        const auto &schema = atto_source_mail_schema_table_v1[i];
        std::string cells;
        for (uint64_t at = 0; at < schema.field_count; ++at)
            cells += ' ' + std::to_string(schema.fields[at].cells);
        atto_schedule_record("n %zu cells%s", program->types[i], cells.c_str());
    }
#endif
    context.mail_program = program.get();
    context.mail_images.push_back(std::move(program));
    context.mail_slots.assign(max_actor_slots + 1, nullptr);
#else
    (void)context;
#endif
    return true;
}
MailActor *current_mail() {
    return active_task && active_task->home && task_on_lane(*active_task) ? active_task->home->mail.get() : nullptr;
}
// A saved actor cannot start what would outlive its turn.
bool mail_saved_turn() { return active_task && active_task->home && active_task->home->mail && active_task->home->mail->lane; }
