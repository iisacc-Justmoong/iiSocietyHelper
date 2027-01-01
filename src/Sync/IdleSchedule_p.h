#pragma once
#include <cstdint>

namespace iiSocietyHelper::Sync::detail {
// A timer is still needed for remote-only changes and missed native events.
// The event, command and error paths always retain the active cadence.
constexpr int desktopPollDelay(int previousMs, bool unchanged, bool pending, bool watched) noexcept {
    if (!unchanged || pending || !watched) return 1000;
    return previousMs < 2000 ? 2000 : 4000;
}

constexpr bool watchDiscoveryDue(bool dirty, std::int64_t ageMs) noexcept {
    return dirty || ageMs < 0 || ageMs >= 30000;
}
}
