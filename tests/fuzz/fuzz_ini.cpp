#include "backends/credentials.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static_cast<void>(
        karu::backends::parse_ini(std::string_view(reinterpret_cast<const char*>(data), size)));
    return 0;
}
