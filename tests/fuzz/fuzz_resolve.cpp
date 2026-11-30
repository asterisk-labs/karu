#include "karu/karu.h"

#include <cstddef>
#include <cstdint>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::string uri(reinterpret_cast<const char*>(data), size);
    karu_locator* locator = nullptr;
    if (karu_resolve(uri.c_str(), &locator) == KARU_OK) {
        static_cast<void>(karu_locator_uri(locator));
        static_cast<void>(karu_locator_is_remote(locator));
        static_cast<void>(karu_locator_window_offset(locator));
        static_cast<void>(karu_locator_window_length(locator));
        karu_locator_free(locator);
    }
    return 0;
}
