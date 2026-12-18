#pragma once

// Native home requests and snapshots from CarolBcsi/Kibo world.cpp
// BindHomeMetadata, Farm, Ranch, Collect and Snapshot, AGPL-3.0-only
#include "cabbird/plugin_support/native_runtime.hpp"
#include "action_pacing.hpp"
#include "reward_mute.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace cabbird::plugins::home {
using native::Object;
using native::Runtime;

struct Settings {
    bool water{}, harvest{}, replant{}, ranch{}, collect{};
    bool Active() const { return water || harvest || replant || ranch || collect; }
};
struct Reading {
    struct Production {
        std::string name;
        std::uint64_t amount{}, total{}, finish{};
        bool claimable{};
    };
    bool valid{}, failed{};
    bool claimed{};  // something whose reward window may open was requested in this tick
    std::string notice;  // a warning for the log, given once
    std::array<std::uint64_t, 4> crops{};
    std::uint64_t nextCrop{}, ranchDrops{}, eggs{};
    std::vector<Production> production;
};

constexpr auto World = "Lens.Gameplay.Modules.Azur.AzurWorld";
constexpr auto HomeStore = "Lens.Gameplay.UI.Home.HomeStore";
constexpr auto Build = "Lens.Gameplay.UI.Home.HomeBuildData";
constexpr auto Crop = "Lens.Gameplay.UI.Home.HomeBuildCropData";
constexpr auto Ranch = "Lens.Gameplay.UI.Home.HomeRanchData";

// Only native deadlines and the account identity survive a Game callback
struct State {
    std::uint32_t owner{};
    std::map<std::uint32_t, std::uint64_t> water, harvest, plant, ranch, collected;
    std::map<std::tuple<std::uint32_t, std::uint32_t, bool>, std::uint64_t> drops;
    std::uint64_t buildings{}, collect{}, inventory{};
    bool loudCollect{};  // the quiet collection failed on this client: the game's own "collect all" is used
    home_pacing::WaveTimer harvestWave, ranchWave;

    void Clear() { *this = {}; }
};

inline Object* Static(Runtime& r, const char* owner, const char* method, const char* result) {
    return r.Invoke(r.Method(owner, method, result, {}, true));
}
inline Object* Call(Runtime& r, Object* object, const char* method, const char* result,
                    std::initializer_list<std::string_view> parameters = {},
                    std::initializer_list<void*> args = {}) {
    native::Require(object != nullptr, std::string(method) + " receiver is unavailable");
    return r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(object), method, result, parameters), object, args);
}
inline bool Predicate(Runtime& r, Object* object, const char* method) {
    return r.Value<bool>(Call(r, object, method, "System.Boolean"));
}
template<class K> bool Due(const std::map<K, std::uint64_t>& timers, const K& key, std::uint64_t now) {
    const auto it = timers.find(key);
    return it == timers.end() || now >= it->second;
}
inline std::uint32_t Owner(Runtime& r) {
    auto* player = Static(r, World, "get_playerMgr", "Azur.Gameplay.PlayerModule.PlayerManager");
    return player ? r.Value<std::uint32_t>(Call(r, player, "get_myPlayerId", "System.UInt32")) : 0;
}
inline std::uint32_t SeedConfig(Runtime& r, std::int32_t item) {
    if (item <= 0) return 0;
    auto* config = r.Invoke(r.Method("Azur.Gameplay.Table.TDHomeSeedsTable", "GetConfigByItemId",
        "Azur.Gameplay.Table.TDHomeSeeds", {"System.Int32"}, true), nullptr, {&item});
    const auto id = r.Value<std::int32_t>(Call(r, config, "get_id", "System.Int32"));
    return id > 0 ? static_cast<std::uint32_t>(id) : 0;
}
inline std::uint32_t InventorySeed(Runtime& r) {
    auto* bag = Static(r, World, "get_BagMgr", "Azur.Gameplay.PlayerModule.BagManager");
    native::Require(bag != nullptr, "Inventory is not active");
    auto* dictionary = Call(r, bag, "getAllItem",
        "System.Collections.Generic.Dictionary<System.Int32,Azur.Gameplay.PlayerModule.BagManager.BagItemData>");
    const auto* seed = r.Method("Azur.Gameplay.Table.TDHomeSeedsTable", "IsSeed", "System.Boolean", {"System.Int32"}, true);
    std::int32_t best{}, amount{};
    for (auto* key : r.Keys(dictionary, 4096)) {
        auto id = r.Value<std::int32_t>(key);
        if (id <= 0 || !r.Value<bool>(r.Invoke(seed, nullptr, {&id}))) continue;
        const auto count = r.Value<std::int32_t>(Call(r, bag, "getItemNumByItemId", "System.Int32", {"System.Int32"}, {&id}));
        if (count > amount) { best = id; amount = count; }
    }
    return static_cast<std::uint32_t>(best);
}
inline Object* Manager(Runtime& r) {
    return Static(r, World, "get_HomeMgr", "Lens.Gameplay.Home.HomeManager");
}
inline void PlantInventory(Runtime& r, std::uint32_t item) {
    native::Require(item != 0, "No inventory seed is available for planting");
    Call(r, Manager(r), "FastPlantForGm", "System.Void", {"System.UInt32"}, {&item});
}
inline std::uint32_t SelectedSeed(Runtime& r, Object* store, State& state,
                                  std::uint64_t now, bool& planted) {
    if (auto* manager = Manager(r)) {
        auto* interact = Call(r, manager, "get_InteractModule", "Lens.Gameplay.Home.HomeModule_Interact");
        if (interact) {
            const auto selected = r.Value<std::uint32_t>(Call(r, interact, "get_selectSeedItemId", "System.UInt32"));
            if (selected) return SeedConfig(r, static_cast<std::int32_t>(selected));
        }
    }
    if (now >= state.inventory) {
        state.inventory = now + 2500;
        const auto seed = InventorySeed(r);
        if (seed) {
            if (Manager(r)) { PlantInventory(r, seed); planted = true; return 0; }
            return SeedConfig(r, static_cast<std::int32_t>(seed));
        }
    }
    auto kind = r.Enum("Protocal.Cs.HomeShortcutBarType", "HsbtCrop");
    auto* belt = Call(r, store, "GetBeltItems", "System.Int32[]", {"Protocal.Cs.HomeShortcutBarType"}, {&kind});
    const auto items = r.Items(belt, 64);
    for (auto* value : items) {
        const auto item = r.Value<std::int32_t>(value);
        if (item > 0) return SeedConfig(r, item);
    }
    return 0;
}
inline std::string BuildingName(Runtime& r, Object* build, std::uint32_t id) {
    try {
        auto* config = Call(r, build, "GetBuildConfig", "Azur.Gameplay.Table.TDHomeBuilding");
        auto* name = Call(r, config, "get_name", "Lens.Gameplay.Modules.BigWorld.Config.LangString");
        const auto value = r.View().ReadString(Call(r, name, "get_value", "System.String"));
        if (value && !value->empty()) return *value;
    } catch (const std::exception&) {}
    return std::to_string(id);
}

// Collection buildings, with the game's own switch for the reward window turned off.
template<class Claim>
bool CollectQuietly(Runtime& r, Object* module, State& state, std::uint64_t now, bool force, const Claim& claim) {
    unsigned sent{};
    bool quiet = false;
    for (auto* key : r.Keys(Call(r, module, "GetAllCollection",
             "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeCollectBuildData>"), 256)) {
        if (sent >= 8) break;
        auto guid = r.Value<std::uint32_t>(key);
        if (!force && !Due(state.collected, guid, now)) continue;
        if (!r.Value<bool>(Call(r, module, "IsCanCollectCommonItemReward", "System.Boolean", {"System.UInt32"}, {&guid}))) continue;
        // Near the limit of a currency the game asks first, in a window of its own. That one stays with the player.
        if (r.Value<std::int32_t>(Call(r, module, "CheckCollectCurrencyExceedState",
                "Lens.Gameplay.UI.Home.ECurrencyExceedState", {"System.UInt32"}, {&guid}),
                "Lens.Gameplay.UI.Home.ECurrencyExceedState") != 0) continue;
        state.collected[guid] = now + 60000;
        claim();
        Call(r, module, "ReqCollectTarget", "System.Void",
            {"System.UInt32", "Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Boolean"}, {&guid, nullptr, &quiet});
        ++sent;
    }
    return sent != 0;
}

inline Reading Tick(Runtime& r, State& state, Settings settings, std::uint64_t now,
                    bool farm, bool force, bool inventory, bool inspect, bool mute) {
    if (r.Value<bool>(Static(r, "Azur.Gameplay.Flows.GameFlow", "get_inLoading", "System.Boolean"))) return {};
    const auto owner = Owner(r);
    if (!owner) return {};
    auto* store = Static(r, HomeStore, "GetStore", HomeStore);
    if (!store) return {};
    if (state.owner != owner) { state.Clear(); state.owner = owner; }
    const bool autoRanch = settings.ranch;
    // Stagger only the first automatic ranch wave. A manual collect bypasses it below.
    if (autoRanch && !force && !state.ranchWave.Scheduled()) {
        state.ranchWave.Defer(now, home_pacing::kAutoRanchInitialDelayMs);
    }
    if (farm) settings.water = settings.harvest = settings.replant = true;
    if (force) settings.ranch = true;
    auto* buildsObject = Call(r, store, "GetBuildDatas", "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>");
    const auto builds = r.Items(buildsObject, 4096);
    Reading result;
    result.valid = true;
    // Before the request: the window stays closed even if this tick fails after sending it.
    const auto claiming = [&] { result.claimed = true; if (mute) MuteWindow::Claim(); };
    const bool harvestWaveOpen = settings.harvest && state.harvestWave.Due(now, farm);
    std::uint32_t seed{};
    bool seedLoaded{}, inventoryPlanted{};
    if (inventory) {
        PlantInventory(r, InventorySeed(r));
        seedLoaded = inventoryPlanted = true;
    }
    unsigned harvestSent{}, careSent{};
    const unsigned careLimit = farm ? home_pacing::kAutoHarvestWave : 2u;
    bool harvestOverflow{};
    for (auto* build : builds) {
        if (!build) continue;
        auto* crop = r.Ref(build, "crop", Crop);
        if (!crop) continue;
        const auto current = r.Value<std::int32_t>(Call(r, crop, "GetStateInt", "System.Int32"));
        native::Require(current >= 0 && current <= 4, "Crop state is unavailable");
        const bool thirsty = current >= 1 && current <= 3 && Predicate(r, crop, "GetIsNeedWater");
        if (!current) ++result.crops[3];
        else if (current == 4) ++result.crops[2];
        else {
            ++result.crops[0];
            if (thirsty) ++result.crops[1];
            const auto finish = r.Read<std::uint32_t>(crop, "finishTime", "System.UInt32");
            if (finish && (!result.nextCrop || finish < result.nextCrop)) result.nextCrop = finish;
        }
        const auto id = r.Read<std::uint32_t>(build, "guid", "System.UInt32");
        bool quiet = false;
        if (settings.harvest && harvestWaveOpen && current == 4 && Due(state.harvest, id, now)) {
            if (harvestSent >= home_pacing::kAutoHarvestWave) { harvestOverflow = true; continue; }
            state.harvest[id] = now + 5000;
            claiming();
            Call(r, crop, "Req_Harvest", "System.Void", {"Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Boolean"}, {nullptr, &quiet}); ++harvestSent;
        } else if (settings.water && thirsty && Due(state.water, id, now)) {
            if (careSent >= careLimit) continue;
            state.water[id] = now + 5000;
            Call(r, crop, "Req_Water", "System.Void", {"System.Boolean"}, {&quiet}); ++careSent;
        } else if (settings.replant && current == 0 && Due(state.plant, id, now)) {
            if (careSent >= careLimit) continue;
            if (!seedLoaded) { seed = SelectedSeed(r, store, state, now, inventoryPlanted); seedLoaded = true; }
            if (inventoryPlanted) continue;
            if (!seed) for (auto* candidate : builds) {
                if (!candidate) continue;
                auto* other = r.Ref(candidate, "crop", Crop);
                if (!other) continue;
                seed = r.Read<std::uint32_t>(other, "seedId", "System.UInt32");
                if (!seed) seed = r.Read<std::uint32_t>(other, "oldSeedId", "System.UInt32");
                if (seed) break;
            }
            if (seed) {
                state.plant[id] = now + 6000;
                Call(r, crop, "Req_Plant", "System.Void", {"System.UInt32", "System.Boolean", "System.Collections.Generic.List<System.UInt32>"}, {&seed, &quiet, nullptr}); ++careSent;
            }
        }
    }
    // Only a fully drained wave earns the minute of quiet. A capped scan retries shortly so its
    // tail cannot starve behind the harvest cap. Care work has its own quota and never holds it up.
    if (harvestWaveOpen) state.harvestWave.Finish(now, home_pacing::kAutoHarvestPeriodMs, harvestOverflow);
    if (settings.ranch || inspect) {
        const auto ranches = r.Items(Call(r, store, "get_HomeRanchDataDic", "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeRanchData>"), 4096);
        unsigned ranchSent{};
        const bool ranchWaveOpen = settings.ranch && (force || state.ranchWave.Due(now));
        bool ranchOverflow{};
        for (auto* ranch : ranches) {
            if (!ranch) continue;
            auto id = r.Read<std::uint32_t>(ranch, "blockId", "System.UInt32");
            if (ranchWaveOpen && Due(state.ranch, id, now) && Predicate(r, ranch, "CanReward")) {
                if (ranchSent >= home_pacing::kAutoRanchWave) ranchOverflow = true;
                else {
                    state.ranch[id] = now + 6000;
                    claiming();
                    Call(r, store, "ReqRanchStoredRewards", "System.Void", {"System.UInt32", "Azur.Gameplay.Core.Net.OnNetMsgCallback"}, {&id, nullptr}); ++ranchSent;
                }
            }
            for (bool egg : {false, true}) {
                auto* dict = r.Ref(ranch, egg ? "eggs" : "drops", egg
                    ? "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.PetEggData>"
                    : "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeRanchDropReward>");
                if (!dict) continue;
                const auto drops = r.Items(dict, 4096);
                (egg ? result.eggs : result.ranchDrops) += drops.size();
                for (auto* drop : drops) {
                    if (!ranchWaveOpen || !drop) continue;
                    auto guid = r.Read<std::uint32_t>(drop, "guid", "System.UInt32");
                    const auto key = std::make_tuple(id, guid, egg);
                    if (!Due(state.drops, key, now)) continue;
                    if (ranchSent >= home_pacing::kAutoRanchWave) { ranchOverflow = true; continue; }
                    state.drops[key] = now + 5000;
                    claiming();
                    Call(r, store, "Req_PickRanchDrop", "System.Void", {"System.UInt32", "System.UInt32", "System.Boolean", "System.Action"}, {&id, &guid, &egg, nullptr}); ++ranchSent;
                }
            }
        }
        if (ranchWaveOpen) state.ranchWave.Finish(now, home_pacing::kAutoRanchPeriodMs, ranchOverflow);
    }
    if (settings.collect || force) {
        if ((force || now >= state.buildings) && Predicate(r, store, "QueryCanReceiveAnyRewardInHomeCenter")) {
            state.buildings = now + 8000;
            claiming();
            Call(r, store, "ReqReceiveAllBuildingDataInHomeCenter", "System.Void", {"System.Action"}, {nullptr});
            // Let the reply arrive first, so the same building is not asked for twice.
            if (mute && !force) state.collect = std::max(state.collect, now + 3000);
        }
        auto* module = Call(r, store, "get_HomeCollectModule", "Lens.Gameplay.UI.Home.HomeStoreModule_HomeCollect");
        if (module && (force || now >= state.collect) && Predicate(r, module, "OnHadCanReceiveReward")) {
            state.collect = now + 8000;
            if (mute && !state.loudCollect) {
                try {
                    CollectQuietly(r, module, state, now, force, claiming);
                } catch (const std::exception& error) {
                    // A client without these methods still collects, with the reward windows muted as usual.
                    state.loudCollect = true;
                    result.notice = std::string("quiet collection is unavailable, collecting all at once: ") + error.what();
                }
            }
            if (!mute || state.loudCollect) {
                claiming();
                Call(r, module, "ReqCollectAll", "System.Void");
            }
        }
    }
    if (inspect) for (auto* build : builds) {
        if (!build) continue;
        const auto claim = Predicate(r, build, "CanReward");
        const auto products = r.Items(r.Ref(build, "products", "System.Collections.Generic.List<Lens.Gameplay.UI.Home.HomeBuildProductData>"), 256);
        if (products.empty() && !claim) continue;
        const auto name = BuildingName(r, build, r.Read<std::uint32_t>(build, "guid", "System.UInt32"));
        const auto before = result.production.size();
        for (auto* product : products) {
            if (!product) continue;
            const auto id = r.Read<std::uint32_t>(product, "productId", "System.UInt32");
            const auto total = r.Read<std::uint32_t>(product, "totalCount", "System.UInt32");
            if (!id && !total && !claim) continue;
            const auto amount = r.Read<std::uint32_t>(product, "finishCount", "System.UInt32");
            auto finish = r.Read<std::uint32_t>(product, "totalFinishTime", "System.UInt32");
            if (!finish) finish = r.Read<std::uint32_t>(product, "finishTime", "System.UInt32");
            result.production.push_back({name, amount, total, finish, claim || (total && amount >= total)});
        }
        if (claim && result.production.size() == before) result.production.push_back({name, 0, 0, 0, true});
    }
    std::stable_sort(result.production.begin(), result.production.end(), [](const auto& a, const auto& b) {
        return a.claimable != b.claimable ? a.claimable > b.claimable : a.finish < b.finish;
    });
    return result;
}
} // namespace cabbird::plugins::home
