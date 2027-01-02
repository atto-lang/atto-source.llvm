#include "NativeSourceTransferV2.hpp"
#include "NativeRecordRegion.h"
#include "NativeStringRegionInternal.h"
#include "SourceActorStringIngress.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace ores::source_transfer {
namespace {
constexpr size_t max_layout_nodes = 1024;
constexpr size_t max_layout_depth = 32;
constexpr size_t max_values = 131072;
constexpr size_t max_bytes = 32 * 1024 * 1024;
constexpr size_t max_array_items = 65536;
constexpr size_t max_functions = 512;
constexpr int64_t error_has_fields = INT64_C(1) << 61;
struct Budget {
    size_t values = max_values, bytes = max_bytes;
    std::set<int64_t> moved_bytes;
    const CapabilityAccess *capabilities = nullptr;
    bool consume(size_t text_bytes) {
        if (!values || text_bytes > bytes)
            return false;
        --values;
        bytes -= text_bytes;
        return true;
    }
};
// Only these may contain a value of their own type: each one was made before the next.
bool may_repeat(const OresSourceValueNodeV2 &node) {
    return node.kind == ORES_SOURCE_VALUE_FUNCTION || node.kind == ORES_SOURCE_VALUE_ERROR;
}
bool validate(const OresSourceValueLayoutV2 &layout, uint64_t index, size_t depth,
              std::array<uint8_t, max_layout_nodes> &states) {
    if (index >= layout.node_count || depth > max_layout_depth)
        return false;
    const auto &node = layout.nodes[index];
    if (states[index])
        return states[index] == 2 || may_repeat(node);
    if (node.reserved || node.child_begin > layout.edge_count || node.child_count > layout.edge_count - node.child_begin)
        return false;
    switch (node.kind) {
    case ORES_SOURCE_VALUE_INT:
    case ORES_SOURCE_VALUE_BOOL:
    case ORES_SOURCE_VALUE_STRING:
    case ORES_SOURCE_VALUE_BYTES:
    case ORES_SOURCE_VALUE_VOID:
    case ORES_SOURCE_VALUE_FUTURE:
        if (node.schema || node.child_count || node.writable_fields)
            return false;
        break;
    case ORES_SOURCE_VALUE_RECORD:
        if (node.schema <= 0 || node.child_count > 16 || node.writable_fields >> node.child_count)
            return false;
        break;
    case ORES_SOURCE_VALUE_OPTION:
    case ORES_SOURCE_VALUE_RESULT:
        if (node.schema <= 0 || node.writable_fields || node.child_count != (node.kind == ORES_SOURCE_VALUE_OPTION ? 1u : 2u))
            return false;
        break;
    case ORES_SOURCE_VALUE_ARRAY:
    case ORES_SOURCE_VALUE_CHANNEL:
        if (node.schema || node.writable_fields || node.child_count != 1)
            return false;
        break;
    case ORES_SOURCE_VALUE_ERROR:
    case ORES_SOURCE_VALUE_FUNCTION:
        if ((node.schema > 0) != (node.kind == ORES_SOURCE_VALUE_ERROR) || node.writable_fields ||
            node.child_count > max_functions)
            return false;
        for (uint64_t i = 0; i < node.child_count; ++i) {
            const auto child = layout.edges[node.child_begin + i];
            if (child >= layout.node_count || layout.nodes[child].kind != ORES_SOURCE_VALUE_RECORD)
                return false;
            if (node.schema && layout.nodes[child].schema != node.schema)
                return false;
        }
        break;
    default:
        return false;
    }
    states[index] = 1;
    for (uint64_t i = 0; i < node.child_count; ++i) {
        const auto child = layout.edges[node.child_begin + i];
        if (!(may_repeat(node) && states[child] == 1) && !validate(layout, child, depth + 1, states))
            return false;
    }
    states[index] = 2;
    return true;
}
bool valid_scalar(uint32_t kind, int64_t value) {
    return (kind != ORES_SOURCE_VALUE_BOOL || value == 0 || value == 1) &&
           (kind != ORES_SOURCE_VALUE_VOID || value == 0);
}
bool freeze_string(int64_t raw, FrozenValue &out, Budget &budget) {
    const char *data = nullptr;
    size_t bytes = 0;
    if (!ores_string_region_view(raw, &data, &bytes) || bytes > budget.bytes ||
        !ores_source_actor_string_valid_utf8(data, bytes))
        return false;
    budget.bytes -= bytes;
    out.text.assign(data, bytes);
    return true;
}
bool freeze_value(const OresSourceValueLayoutV2 &layout, uint64_t index,
                  const OresSourceValueAccessV2 *access, int64_t raw, FrozenValue &out,
                  Budget &budget, size_t depth) {
    if (depth > max_layout_depth || !budget.consume(0))
        return false;
    const auto &node = layout.nodes[index];
    switch (node.kind) {
    case ORES_SOURCE_VALUE_INT:
    case ORES_SOURCE_VALUE_BOOL:
    case ORES_SOURCE_VALUE_VOID:
        out.scalar = raw;
        return valid_scalar(node.kind, raw);
    case ORES_SOURCE_VALUE_STRING:
        return freeze_string(raw, out, budget);
    case ORES_SOURCE_VALUE_BYTES: {
        auto *owner = source_bytes::current();
        if (!owner)
            return false;
        const auto bytes = owner->view(raw);
        if (!bytes || bytes->bytes.size() > budget.bytes || !budget.moved_bytes.insert(raw).second)
            return false;
        budget.bytes -= bytes->bytes.size();
        out.bytes = bytes;
        out.source_bytes_handle = raw;
        return true;
    }
    case ORES_SOURCE_VALUE_CHANNEL: {
        auto child = layout;
        child.root = layout.edges[node.child_begin];
        if (!budget.capabilities || !budget.capabilities->channel ||
            !budget.capabilities->channel(budget.capabilities->context, raw, child, false))
            return false;
        out.scalar = raw;
        out.channel = true;
        return true;
    }
    case ORES_SOURCE_VALUE_FUTURE:
        if (!budget.capabilities || !budget.capabilities->future ||
            !budget.capabilities->future(budget.capabilities->context, raw, false))
            return false;
        out.scalar = raw;
        return true;
    case ORES_SOURCE_VALUE_RECORD: {
        if (ores_record_check_shape(raw, node.schema, node.child_count))
            return false;
        out.children.resize(node.child_count);
        for (uint64_t i = 0; i < node.child_count; ++i) {
            const auto field = ores_record_get(raw, node.schema, i);
            if (!freeze_value(layout, layout.edges[node.child_begin + i], access, field, out.children[i], budget, depth + 1))
                return false;
        }
        return true;
    }
    case ORES_SOURCE_VALUE_ERROR: {
        // Most errors have no fields of their own. Otherwise `scalar` is the number of the class.
        if (ores_record_schema(raw) != node.schema)
            return false;
        const auto code = ores_record_get(raw, node.schema, 0);
        if (!(code & error_has_fields)) {
            if (ores_record_check_shape(raw, node.schema, 2))
                return false;
            out.children.resize(1);
            out.scalar = code;
            return freeze_string(ores_record_get(raw, node.schema, 1), out.children[0], budget);
        }
        const auto owner = static_cast<uint64_t>(code & ~error_has_fields) >> 32;
        if (!owner || owner > node.child_count)
            return false;
        out.scalar = static_cast<int64_t>(owner);
        out.children.resize(2);
        return freeze_value(layout, layout.edges[node.child_begin + owner - 1], access, raw, out.children[1], budget,
                            depth + 1);
    }
    case ORES_SOURCE_VALUE_FUNCTION: {
        const auto schema = ores_record_schema(raw);
        for (uint64_t i = 0; i < node.child_count; ++i) {
            const auto child = layout.edges[node.child_begin + i];
            if (layout.nodes[child].schema != schema)
                continue;
            out.scalar = static_cast<int64_t>(i);
            out.children.resize(1);
            return freeze_value(layout, child, access, raw, out.children[0], budget, depth + 1);
        }
        return false;
    }
    case ORES_SOURCE_VALUE_OPTION:
    case ORES_SOURCE_VALUE_RESULT: {
        if (ores_record_check_shape(raw, node.schema, 2))
            return false;
        const auto tag = ores_record_get(raw, node.schema, 0);
        const auto payload = ores_record_get(raw, node.schema, 1);
        if (tag != 0 && tag != 1)
            return false;
        out.scalar = tag;
        if (node.kind == ORES_SOURCE_VALUE_OPTION && !tag)
            return payload == 0;
        out.children.resize(1);
        const auto child = node.kind == ORES_SOURCE_VALUE_OPTION ? 0 : 1 - tag;
        return freeze_value(layout, layout.edges[node.child_begin + child], access, payload, out.children[0], budget, depth + 1);
    }
    case ORES_SOURCE_VALUE_ARRAY: {
        int64_t count = 0;
        if (!access || !access->size || !access->get || !access->size(access->context, raw, &count) ||
            count < 0 || static_cast<uint64_t>(count) > max_array_items || static_cast<uint64_t>(count) > budget.values)
            return false;
        out.children.resize(static_cast<size_t>(count));
        const auto child = layout.edges[node.child_begin];
        for (int64_t i = 0; i < count; ++i) {
            int64_t value = 0;
            if (!access->get(access->context, raw, i, &value) ||
                !freeze_value(layout, child, access, value, out.children[static_cast<size_t>(i)], budget, depth + 1))
                return false;
        }
        return true;
    }
    default:
        return false;
    }
}
bool thaw_value(const OresSourceValueLayoutV2 &layout, uint64_t index,
                const OresSourceValueAccessV2 *access, const FrozenValue &value, int64_t &out,
                Budget &budget, size_t depth) {
    if (depth > max_layout_depth || !budget.consume(value.text.size()))
        return false;
    const auto &node = layout.nodes[index];
    switch (node.kind) {
    case ORES_SOURCE_VALUE_INT:
    case ORES_SOURCE_VALUE_BOOL:
    case ORES_SOURCE_VALUE_VOID:
        out = value.scalar;
        return valid_scalar(node.kind, out) && value.children.empty();
    case ORES_SOURCE_VALUE_STRING:
        out = ores_string_region_owned_copy(value.text.data(), value.text.size());
        return out != 0 && value.children.empty();
    case ORES_SOURCE_VALUE_BYTES: {
        auto *owner = source_bytes::current();
        if (!owner || !value.bytes || !value.children.empty() || value.bytes->bytes.size() > budget.bytes)
            return false;
        budget.bytes -= value.bytes->bytes.size();
        return owner->insert(value.bytes, out);
    }
    case ORES_SOURCE_VALUE_CHANNEL: {
        auto child = layout;
        child.root = layout.edges[node.child_begin];
        if (!budget.capabilities || !budget.capabilities->channel || !value.children.empty() ||
            !budget.capabilities->channel(budget.capabilities->context, value.scalar, child, true))
            return false;
        out = value.scalar;
        return true;
    }
    case ORES_SOURCE_VALUE_FUTURE:
        if (!budget.capabilities || !budget.capabilities->future || !value.children.empty() ||
            !budget.capabilities->future(budget.capabilities->context, value.scalar, true))
            return false;
        out = value.scalar;
        return true;
    case ORES_SOURCE_VALUE_RECORD: {
        if (value.children.size() != node.child_count)
            return false;
        std::array<int64_t, 16> fields{};
        for (uint64_t i = 0; i < node.child_count; ++i)
            if (!thaw_value(layout, layout.edges[node.child_begin + i], access, value.children[i], fields[i], budget, depth + 1))
                return false;
        out = ores_record_new_mutable(node.schema, node.child_count, fields.data(), node.writable_fields);
        return out > 0;
    }
    case ORES_SOURCE_VALUE_ERROR: {
        if (value.children.size() == 2)
            return value.scalar > 0 && static_cast<uint64_t>(value.scalar) <= node.child_count &&
                   thaw_value(layout, layout.edges[node.child_begin + static_cast<uint64_t>(value.scalar) - 1], access,
                              value.children[1], out, budget, depth + 1);
        int64_t fields[2] = {value.scalar, 0};
        if (value.children.size() != 1)
            return false;
        const auto &message = value.children[0].text;
        fields[1] = ores_string_region_owned_copy(message.data(), message.size());
        if (!fields[1])
            return false;
        out = ores_record_new_mutable(node.schema, 2, fields, 0);
        return out > 0;
    }
    case ORES_SOURCE_VALUE_FUNCTION:
        if (value.children.size() != 1 || value.scalar < 0 || static_cast<uint64_t>(value.scalar) >= node.child_count)
            return false;
        return thaw_value(layout, layout.edges[node.child_begin + static_cast<uint64_t>(value.scalar)], access,
                          value.children[0], out, budget, depth + 1);
    case ORES_SOURCE_VALUE_OPTION:
    case ORES_SOURCE_VALUE_RESULT: {
        const auto tag = value.scalar;
        if (tag != 0 && tag != 1)
            return false;
        int64_t fields[] = {tag, 0};
        if (node.kind == ORES_SOURCE_VALUE_OPTION && !tag) {
            if (!value.children.empty())
                return false;
        } else {
            if (value.children.size() != 1)
                return false;
            const auto child = node.kind == ORES_SOURCE_VALUE_OPTION ? 0 : 1 - tag;
            if (!thaw_value(layout, layout.edges[node.child_begin + child], access, value.children[0], fields[1], budget, depth + 1))
                return false;
        }
        out = ores_record_new(node.schema, 2, fields);
        return out > 0;
    }
    case ORES_SOURCE_VALUE_ARRAY: {
        if (!access || !access->new_array || !access->add || value.children.size() > max_array_items ||
            !access->new_array(access->context, &out))
            return false;
        const auto child = layout.edges[node.child_begin];
        for (const auto &element : value.children) {
            int64_t item = 0;
            if (!thaw_value(layout, child, access, element, item, budget, depth + 1) || !access->add(access->context, out, item))
                return false;
        }
        return true;
    }
    default:
        return false;
    }
}
} // namespace
bool valid_layout(const OresSourceValueLayoutV2 &layout) {
    if (!layout.nodes || !layout.node_count || layout.node_count > max_layout_nodes ||
        layout.edge_count > 16 * max_layout_nodes || (layout.edge_count && !layout.edges))
        return false;
    std::array<uint8_t, max_layout_nodes> states{};
    return validate(layout, layout.root, 1, states);
}
namespace {
bool same_node(const OresSourceValueLayoutV2 &left, uint64_t li, const OresSourceValueLayoutV2 &right, uint64_t ri,
               std::set<std::pair<uint64_t, uint64_t>> &seen) {
    if (!seen.emplace(li, ri).second)
        return true;
    const auto &a = left.nodes[li];
    const auto &b = right.nodes[ri];
    if (a.kind != b.kind || a.schema != b.schema || a.child_count != b.child_count ||
        a.writable_fields != b.writable_fields)
        return false;
    for (uint64_t i = 0; i < a.child_count; ++i)
        if (!same_node(left, left.edges[a.child_begin + i], right, right.edges[b.child_begin + i], seen))
            return false;
    return true;
}
bool collect_byte_owners(const FrozenValue &value, std::set<int64_t> &handles) {
    if (value.source_bytes_handle && !handles.insert(value.source_bytes_handle).second)
        return false;
    for (const auto &child : value.children)
        if (!collect_byte_owners(child, handles))
            return false;
    return true;
}
void clear_byte_owners(FrozenValue &value) {
    value.source_bytes_handle = 0;
    for (auto &child : value.children)
        clear_byte_owners(child);
}
} // namespace
bool same_layout(const OresSourceValueLayoutV2 &left, const OresSourceValueLayoutV2 &right) {
    if (!valid_layout(left) || !valid_layout(right))
        return false;
    std::set<std::pair<uint64_t, uint64_t>> seen;
    return same_node(left, left.root, right, right.root, seen);
}
bool consume_moved_bytes(FrozenValue &value) {
    std::set<int64_t> handles;
    if (!collect_byte_owners(value, handles))
        return false;
    if (!handles.empty()) {
        auto *owner = source_bytes::current();
        if (!owner || !owner->consume(handles))
            return false;
        clear_byte_owners(value);
    }
    return true;
}
bool freeze_owned(const OresSourceValueLayoutV2 &layout, const OresSourceValueAccessV2 *access, int64_t value,
                  FrozenValue &out, const CapabilityAccess *capabilities) {
    FrozenValue staged;
    if (!freeze(layout, access, value, staged, capabilities) || !consume_moved_bytes(staged))
        return false;
    out = std::move(staged);
    return true;
}
bool freeze(const OresSourceValueLayoutV2 &layout, const OresSourceValueAccessV2 *access, int64_t value,
            FrozenValue &out, const CapabilityAccess *capabilities) {
    if (!valid_layout(layout))
        return false;
    FrozenValue result;
    Budget budget;
    budget.capabilities = capabilities;
    if (!freeze_value(layout, layout.root, access, value, result, budget, 1))
        return false;
    out = std::move(result);
    return true;
}
bool thaw(const OresSourceValueLayoutV2 &layout, const OresSourceValueAccessV2 *access, const FrozenValue &value,
          int64_t &out, const CapabilityAccess *capabilities) {
    if (!valid_layout(layout))
        return false;
    int64_t result = 0;
    Budget budget;
    budget.capabilities = capabilities;
    if (!thaw_value(layout, layout.root, access, value, result, budget, 1))
        return false;
    out = result;
    return true;
}
} // namespace ores::source_transfer
