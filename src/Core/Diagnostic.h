#pragma once
#include <iiSDKCore/IO/StreamOutput.h>

namespace iiSocietyHelper::detail {
// Keep the host's Qt categories and installed handler. Qt may synchronously
// write its formatted message to the launcher's stderr even for successful
// observation. Loss of that pipe never changes the event's result or retries
// the message. Include callback construction in the exception boundary.
template<class Format>
[[nodiscard]] bool deliverDiagnostic(std::FILE *destination, const Format &format) noexcept {
    try { return ii::io::guard_stream_output(destination, format).has_value(); }
    catch (...) { return false; }
}
} // namespace iiSocietyHelper::detail
