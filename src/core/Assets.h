#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace cg
{
    struct Asset
    {
        const uint8_t *data = nullptr;
        size_t size = 0;
        explicit operator bool() const { return data != nullptr; }
        std::string_view view() const { return {reinterpret_cast<const char *>(data), size}; }
    };

    Asset asset(std::string_view path);
    std::vector<std::string_view> assetNames();
}
