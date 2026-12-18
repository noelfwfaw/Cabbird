#pragma once

// Pure selection rules for accessories and soul essences. No SDK or game access lives here, so
// the same functions judge the panel's list and recheck each live item right before a request.
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace equiphelper {

enum class Kind : int { Accessory = 0, Soul = 1 };

// One owned item as the game describes it. Accessory rarity, slot and set come from the
// accessory table by config id; soul essence rarity and the decompose reward come from the
// soul essence table, because the cached soul item never fills its own rarity.
struct Item {
    std::int32_t guid{};
    int config{};
    int rarity{};       // accessory 0..4 (4 gold), soul essence 2..4 (4 SSR)
    int slot{};         // accessory type 1..5
    int set{};          // accessory set id, 0 without a set
    int quality{};      // accessory 1..5 (5 legend)
    int score{};        // accessory sync score
    int star{};         // accessory grade, soul essence star (1 is the starting star)
    int level{};        // accessory enhance level from 0, soul essence level from 1
    int exp{};          // soul essence experience; above 0 once it was fed, even before level 2
    bool equipped{};
    bool locked{};
    bool known{};       // the table row of the config id was found
    bool decomposable{true}; // soul essence: the table names a decompose reward
};

// Empty lists mean "any". Accessory rules use every field; soul essence rules use rarities
// and configs only.
struct Rule {
    std::vector<int> rarities, slots, sets, qualities, configs;
    int scoreMin{0};
    int scoreMax{999};
    bool operator==(const Rule&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Rule, rarities, slots, sets, qualities, configs, scoreMin, scoreMax)

// Accessory smelt protections the player may lift. Equipped, locked and unknown items are
// always protected; soul essences always keep the game's own decompose conditions.
struct Guards {
    int enhanced{1};
    int starred{1};
    int gold{1};
    int legend{1};
    bool operator==(const Guards&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Guards, enhanced, starred, gold, legend)

enum class Block : int {
    None = 0,
    Unknown,
    Equipped,
    Locked,
    KeepRule,
    Enhanced,
    Starred,
    Gold,
    Legend,
    NoReward,
};

inline bool Contains(const std::vector<int>& values, int value) {
    return values.empty() || std::find(values.begin(), values.end(), value) != values.end();
}

inline bool Matches(const Item& item, const Rule& rule, Kind kind) {
    if (!item.known || !Contains(rule.rarities, item.rarity) || !Contains(rule.configs, item.config)) return false;
    if (kind == Kind::Soul) return true;
    return Contains(rule.slots, item.slot) && Contains(rule.sets, item.set) && Contains(rule.qualities, item.quality) &&
        item.score >= rule.scoreMin && item.score <= rule.scoreMax;
}

// Why an item must not be smelted or decomposed; None means it may be. An item the lock rule
// matches is kept even when the smelt rule matches it too.
inline Block SmeltBlock(const Item& item, Kind kind, const Rule& keep, const Guards& guards) {
    if (!item.known) return Block::Unknown;
    if (item.equipped) return Block::Equipped;
    if (item.locked) return Block::Locked;
    if (Matches(item, keep, kind)) return Block::KeepRule;
    if (kind == Kind::Soul) {
        // The game's own decompose page lists only these: level 1, first star, below SSR. Fed
        // experience is protected too. Rank is not checked there either: a breakthrough needs the
        // soul at its level cap, so the level check covers it.
        if (item.level > 1 || item.exp > 0) return Block::Enhanced;
        if (item.star > 1) return Block::Starred;
        if (item.rarity >= 4) return Block::Gold;
        if (!item.decomposable) return Block::NoReward;
        return Block::None;
    }
    if (guards.enhanced && item.level > 0) return Block::Enhanced;
    if (guards.starred && item.star > 0) return Block::Starred;
    if (guards.gold && item.rarity >= 4) return Block::Gold;
    if (guards.legend && item.quality >= 5) return Block::Legend;
    return Block::None;
}

} // namespace equiphelper
