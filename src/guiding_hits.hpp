#pragma once
#include "meter.hpp"
#include <cmath>

namespace meter {
// Build 421810 displays the integer part of the sum of these two hit-result
// fields. Status buildup and part damage have separate fields.
inline std::uint32_t guidingHitValue(float first, float second) {
    const float damage = first + second;
    return std::isfinite(damage) && damage >= 1 && damage <= 100000
        ? static_cast<std::uint32_t>(damage) : 0;
}

struct GuidingPartyRow {
    std::uintptr_t address = 0;
    std::array<char, 32> name{};
    bool operator==(const GuidingPartyRow& rhs) const {
        return address == rhs.address && name == rhs.name;
    }
};

struct GuidingRemote {
    GuidingPartyRow row;
    std::uint64_t actorKey = 0;
    unsigned slot = 0;
    int weapon = UnknownWeapon;
    std::uint32_t damage = 0;
};

class GuidingRemoteHits {
public:
    // One local hunter plus the meter's remaining per-visit history slots.
    std::array<GuidingRemote, 15> hunters{};

    void record(unsigned slot, GuidingPartyRow row, std::uint64_t actorKey,
                std::uint32_t value, int weapon) {
        if (slot >= 4 || !row.address || !row.name[0] || !actorKey ||
            actorKey == UINT64_MAX || !value) return;
        for (auto& hunter : hunters) {
            if (hunter.actorKey && (hunter.actorKey != actorKey || hunter.row.name != row.name)) continue;
            hunter.row = row;
            hunter.actorKey = actorKey;
            hunter.slot = slot;
            if (validWeapon(weapon)) hunter.weapon = weapon;
            hunter.damage += (std::min)(value, UINT32_MAX - hunter.damage);
            return;
        }
    }
};
}
