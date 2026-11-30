#include "backends/aws_profile.hpp"
#include "backends/credentials.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

using namespace karu::backends;

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    static_cast<void>(aws_json_credentials(text));
    static_cast<void>(json_integer(text, "expires_in"));
    static_cast<void>(json_string_members(text));
    if (const auto error = json_object(text, "error"))
        static_cast<void>(json_string_members(*error));
    static_cast<void>(xml_value(text, "SessionToken"));
    static_cast<void>(failed_response(HttpResponse{400, std::string(text)}));
    static_cast<void>(iso8601_epoch(text));
    return 0;
}
