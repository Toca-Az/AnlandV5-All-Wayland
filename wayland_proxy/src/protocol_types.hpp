#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace wl_proxy {

enum class ArgType : uint8_t {
    Int,
    Uint,
    Fixed,
    String,
    Object,
    NewId,
    Array,
    Fd,
};

struct ArgDesc {
    ArgType type;
    const char* interface;  // non-null for typed object/new_id; nullptr for untyped new_id
};

struct MessageDesc {
    const char* name;
    const ArgDesc* args;
    uint32_t arg_count;
    bool is_destructor;
};

struct InterfaceDesc {
    const char* name;
    uint32_t version;
    const MessageDesc* requests;
    uint32_t request_count;
    const MessageDesc* events;
    uint32_t event_count;
};

inline const InterfaceDesc* find_interface(
    std::string_view name,
    const InterfaceDesc* table,
    size_t count) noexcept {
    const auto* begin = table;
    const auto* end = table + count;
    const auto* it = std::lower_bound(
        begin, end, name,
        [](const InterfaceDesc& lhs, std::string_view rhs) {
            return std::string_view(lhs.name) < rhs;
        });
    if (it != end && std::string_view(it->name) == name) {
        return it;
    }
    return nullptr;
}

}  // namespace wl_proxy
