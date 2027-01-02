#pragma once
#include <cstdint>

namespace iiSocietyHelper::detail {
// A periodic publication already includes a full peer scan. On Windows and macOS a
// single atomic replace can produce several directory notifications during
// and immediately after that same scan. Never suppress a heartbeat itself.
constexpr bool presenceScanDue(int heartbeatMs, std::int64_t sinceScanMs, bool inFlight) noexcept {
    return heartbeatMs > 1000 || (!inFlight && sinceScanMs >= heartbeatMs / 2);
}
}
