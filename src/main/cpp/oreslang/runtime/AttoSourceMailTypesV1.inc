// What a queued message means to another version of its actor, included by
// NativeSourceMailActorsV1.inc.
//
// A message keeps the type it was sent as. Two versions of an enum message
// share the variants whose name and payload are the same, wherever they stand;
// any other message type is the same as a whole or not at all.
//
// An enum value is its variant's position, or a record of that position and
// one cell for each payload value. The contract text decides the cells, as in
// nominal_enum.rs: each value takes the first cell of its kind that its variant
// does not use yet. The result is checked against the image's own layout.
struct MailType {
    struct Variant {
        std::string text; // name and payload, as in the contract
        std::vector<size_t> cells;
    };
    std::string name;
    std::vector<Variant> variants; // empty unless the message is an enum
    std::vector<bool> text_cells;  // for each cell, whether it is a String
};
#if defined(ORES_SOURCE_HAS_MAIL_ACTORS) && ORES_SOURCE_HAS_MAIL_ACTORS
class MailTypeReader {
    std::string_view rest_;
    bool eat(std::string_view word) {
        const bool found = rest_.substr(0, word.size()) == word;
        if (found)
            rest_.remove_prefix(word.size());
        return found;
    }
    bool word(char end, std::string &out) {
        const auto at = rest_.find_first_of("{}:;,<>[]");
        if (at == std::string_view::npos || rest_[at] != end)
            return false;
        out = rest_.substr(0, at);
        rest_.remove_prefix(at + 1);
        return true;
    }
    // Appends the kinds of the cells that a payload value is made of.
    bool value(std::vector<bool> &kinds, int depth) {
        if (eat("int") || eat("bool"))
            kinds.push_back(false);
        else if (eat("String"))
            kinds.push_back(true);
        else {
            MailType nested;
            if (!enumeration(nested, depth + 1))
                return false;
            kinds.insert(kinds.end(), nested.text_cells.begin(), nested.text_cells.end());
        }
        return true;
    }
    bool enumeration(MailType &out, int depth) {
        if (depth > 32 || !eat("enum ") || !word('{', out.name))
            return false;
        out.text_cells = {false};
        do {
            const auto start = rest_;
            MailType::Variant variant;
            std::string name;
            std::vector<bool> used(1, true);
            if (!word('{', name))
                return false;
            while (!eat("}")) {
                std::vector<bool> kinds;
                if (!word(':', name) || !value(kinds, depth) || !eat(";"))
                    return false;
                for (const bool text : kinds) {
                    size_t cell = 0;
                    used.resize(out.text_cells.size());
                    while (cell < used.size() && (used[cell] || out.text_cells[cell] != text))
                        ++cell;
                    if (cell == used.size()) {
                        out.text_cells.push_back(text);
                        used.push_back(false);
                    }
                    used[cell] = true;
                    variant.cells.push_back(cell);
                }
            }
            variant.text = start.substr(0, start.size() - rest_.size());
            out.variants.push_back(std::move(variant));
        } while (eat(","));
        return eat("}");
    }

  public:
    static MailType read(std::string_view text) {
        MailTypeReader reader;
        reader.rest_ = text;
        MailType type;
        return reader.enumeration(type, 0) && reader.rest_.empty() ? type : MailType{};
    }
};
bool mail_type_fits(const MailType &type, const OresSourceMailActorDescriptorV1 &descriptor) {
    if (type.variants.empty())
        return true;
    const auto &layout = descriptor.messages[0];
    const auto &root = layout.nodes[layout.root];
    if (descriptor.message_count != 1)
        return false;
    if (type.text_cells.size() == 1)
        return root.kind == ORES_SOURCE_VALUE_INT;
    if (root.kind != ORES_SOURCE_VALUE_RECORD || root.child_count != type.text_cells.size())
        return false;
    for (size_t i = 0; i < type.text_cells.size(); ++i)
        if (layout.nodes[layout.edges[root.child_begin + i]].kind !=
            static_cast<uint32_t>(type.text_cells[i] ? ORES_SOURCE_VALUE_STRING : ORES_SOURCE_VALUE_INT))
            return false;
    return true;
}
#endif
constexpr size_t no_variant = SIZE_MAX;
// The position that this message's variant has in `to`, or no_variant when `to`
// has no such message. Types are interned, so equal types are one object.
size_t mail_variant(const MailMessage &message, const MailType *to) {
    const auto *from = message.type;
    if (from == to)
        return 0;
    if (!from || !to || from->variants.empty() || to->variants.empty() || from->name != to->name)
        return no_variant;
    const auto &payload = message.payload;
    const auto position = static_cast<uint64_t>(from->text_cells.size() == 1 ? payload.scalar : payload.children.at(0).scalar);
    if (position >= from->variants.size())
        return no_variant;
    const auto found = std::find_if(to->variants.begin(), to->variants.end(),
                                    [&](const auto &variant) { return variant.text == from->variants[position].text; });
    return found == to->variants.end() ? no_variant : static_cast<size_t>(found - to->variants.begin());
}
bool mail_readable(const MailMessage &message, const MailType *to) {
    return mail_variant(message, to) != no_variant;
}
// Rewrites a readable message as a value of `to`.
void mail_translate(MailMessage &message, const MailType *to) {
    if (message.type == to)
        return;
    const auto position = mail_variant(message, to);
    require(position != no_variant);
    ores::source_transfer::FrozenValue payload;
    if (to->text_cells.size() == 1)
        payload.scalar = static_cast<int64_t>(position);
    else {
        payload.children.resize(to->text_cells.size());
        payload.children[0].scalar = static_cast<int64_t>(position);
        const auto &target = to->variants[position];
        const auto old = message.type->text_cells.size() == 1 ? 0 : static_cast<size_t>(message.payload.children[0].scalar);
        const auto &source = message.type->variants[old];
        require(target.cells.size() == source.cells.size());
        for (size_t i = 0; i < target.cells.size(); ++i)
            payload.children[target.cells[i]] = std::move(message.payload.children[source.cells[i]]);
    }
    wipe(message.payload);
    message.payload = std::move(payload);
    message.type = to;
}
