#pragma once

// Workshop automation through the game's own home requests (each request was tried in game):
// - Hatching: PetManager.ReqHatchPetEgg(stake, egg) queues an egg on a hatch stake (WmbtHatch). A stake
//   holds GetMaxproduceQueueNum entries; an entry carries its egg in specialGuid, and a hatched entry is
//   collected with ReqProductFinishByPGuidList(stake, {entry}).
// - Cooking: ReqCook(pot, recipe, units, items, per-unit counts); fixed materials go into the same lists.
//   GetDefaultGradeMaterials(recipe, quality) is the game's own set of same-quality materials.
// - Goods: the goods page of the workbench and the studio. Outputs of the goods item type are goods; boards,
//   ingots and flours on that page are raw materials and are left out. ReqNormalProductStart orders them.
// Cooking and goods orders go out one at a time and count as taken once a material drops or a queue grows.
#include "cabbird/plugin_support/home_names.hpp"
#include "mill_native.hpp"
#include "task_schedule.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace cabbird::plugins::workshop {
using native::Object;
using native::Runtime;
using mill::Bag;
using mill::Building;
using mill::Call;
using mill::Have;
using mill::Int;
using mill::ItemName;
using mill::Pairs;
using mill::Products;
using mill::QueueItems;
using mill::Row;
using mill::ServerNow;
using mill::Store;
using mill::Text;
using Clock = std::chrono::steady_clock;

// Game configuration supplied by the package Profile.
struct Layout {
    std::int32_t cookGroup{}, cookShopGroup{}, workbenchGroup{}, studioGroup{}, goodsTab{}, goodsItemType{};
};

struct Material {
    int item{}, per{};
    std::string name;
    int have{};
};
struct EggKind {
    int id{}, free{};  // free: eggs not queued, not hatching and not locked
    std::string name;
};
struct Stake {
    std::uint32_t guid{};
    int queued{}, max{}, ready{};
};
struct CookGroup {
    int group{};
    std::map<int, int> items;  // quality -> item
};
struct CookRecipe {
    int id{}, price{};  // price: today's sell price change, percent
    bool locked{};
    std::string name;
    std::vector<CookGroup> groups;  // materials whose quality decides the dish
};
struct Good {
    int id{}, out{}, price{};  // price: today's change in percent
    bool locked{};
    std::string name;
    std::vector<Material> materials;
};
struct Site {
    std::uint32_t guid{};
    int queued{}, max{}, left{}, done{};
};
// One cooking or goods order. key: the job it belongs to; items/per: materials and amount per unit.
struct Order {
    int key{}, recipe{}, product{};
    std::vector<int> items, per;
};
enum class Outcome { Sent, Wait, Full, Idle, NoSite };
struct OrderResult {
    Outcome outcome{};
    int confirmedKey{}, confirmedUnits{}, refusedKey{}, collected{};
    home_schedule::Wake wake;
};

inline std::vector<int> Numbers(const std::string& text, char separator) {
    std::vector<int> result;
    std::size_t start{};
    while (start <= text.size()) {
        const auto end = std::min(text.find(separator, start), text.size());
        try { result.push_back(std::stoi(text.substr(start, end - start))); } catch (...) {}
        start = end + 1;
    }
    return result;
}
// TDProducts.material and rewardId are "type#item#count" entries joined by '|'.
inline std::vector<std::pair<int, int>> Entries(Runtime& r, int product, const char* getter) {
    std::vector<std::pair<int, int>> result;
    auto* row = Row(r, "TDProducts", product);
    const auto text = row ? Text(r, Call(r, row, getter, "System.String")) : std::string{};
    std::size_t start{};
    while (start < text.size()) {
        const auto end = std::min(text.find('|', start), text.size());
        const auto fields = Numbers(text.substr(start, end - start), '#');
        if (fields.size() >= 3) result.emplace_back(fields[1], fields[2]);
        start = end + 1;
    }
    return result;
}
inline std::vector<Building> Buildings(Runtime& r, std::initializer_list<std::int32_t> groups) {
    std::vector<Building> result;
    auto* builds = Call(r, Store(r), "GetBuildDatas",
        "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>");
    for (auto* build : r.Items(builds, 4096)) {
        if (!build) continue;
        const auto id = static_cast<std::int32_t>(r.Read<std::uint32_t>(build, "buildId", "System.UInt32"));
        const auto group = Int(r, Row(r, "TDHomeBuildingProduction", id), "get_groupId");
        if (std::find(groups.begin(), groups.end(), group) == groups.end()) continue;
        result.push_back({build, r.Read<std::uint32_t>(build, "guid", "System.UInt32"), id});
    }
    std::sort(result.begin(), result.end(), [](const Building& a, const Building& b) { return a.guid < b.guid; });
    return result;
}
inline int MaxQueue(Runtime& r, Object* module, std::int32_t building) {
    return r.Value<std::int32_t>(Call(r, module, "GetMaxproduceQueueNum", "System.Int32", {"System.Int32"}, {&building}));
}
inline Object* UIntArray(Runtime& r, const std::vector<int>& values) {
    auto* array = r.Array(r.Class("System.UInt32"), values.size());
    for (std::size_t i{}; i < values.size(); ++i) r.ArraySet(array, i, r.Box(static_cast<std::uint32_t>(values[i])));
    return array;
}
inline std::vector<Object*> PageList(Runtime& r, Object* module, std::int32_t building, std::int32_t tab) {
    return r.Items(Call(r, module, "GetProductDataListForPageProduct",
        "System.Collections.Generic.List<Lens.Gameplay.UI.Home.ProductConfigData>",
        {"System.Int32", "System.Int32"}, {&building, &tab}), 1024);
}

// ------------------------------------------------------------------------------------------------
// Hatching

class Hatchery {
public:
    void Reset() {
        pending_.reset();
        refused_.clear();
        observedQueued_.clear();
        cancelled_.clear();
        collecting_.clear();
        baselinePending_ = false;
    }
    void Begin() {
        Reset();
        baselinePending_ = true;
    }

    std::vector<Stake> Stakes(Runtime& r) {
        std::vector<Stake> result;
        auto* module = Products(r, Store(r));
        const auto now = ServerNow(r);
        for (const auto& stake : Find(r)) {
            Stake row{stake.guid, 0, MaxQueue(r, module, stake.id), 0};
            for (auto* entry : QueueItems(r, stake.data)) {
                ++row.queued;
                if (Ready(r, entry, now)) ++row.ready;
            }
            result.push_back(row);
        }
        return result;
    }

    std::vector<EggKind> Kinds(Runtime& r) {
        std::map<int, int> free;
        for (const auto& egg : Eggs(r))
            if (egg.free) ++free[egg.kind];
        std::vector<EggKind> result;
        for (const auto& [kind, count] : free) result.push_back({kind, count, EggName(r, kind)});
        return result;
    }

    struct TickResult {
        int sent{}, collected{}, cancelled{};
        int skipped{};      // wanted eggs whose catch card the bag lacks
        int missingCard{};  // one such card, 0 for none
        std::string cardError;  // why catch cards could not be read; eggs then go out without the card check
        home_schedule::Wake wake;
    };
    // kinds: egg kinds to hatch, in priority order.
    TickResult Tick(Runtime& r, const std::vector<int>& kinds, bool collect, double confirmWait) {
        auto* module = Products(r, Store(r));
        const auto now = ServerNow(r);
        const auto stakes = Find(r);
        int collected{};
        if (collect) {
            for (const auto& stake : stakes)
                for (auto* entry : QueueItems(r, stake.data)) {
                    if (!Ready(r, entry, now)) continue;
                    const auto guid = r.Read<std::uint32_t>(entry, "guid", "System.UInt32");
                    const auto key = (static_cast<std::uint64_t>(stake.guid) << 32) | guid;
                    if (const auto it = collecting_.find(key); it != collecting_.end() && Seconds(it->second) < confirmWait) continue;
                    collecting_[key] = Clock::now();
                    auto building = stake.guid;
                    r.Invoke(r.Method(mill::ProductModule, "ReqProductFinishByPGuidList", "System.Void",
                        {"System.UInt32", "System.UInt32[]", "System.Action<System.Int32,Protocal.Cs.SCProductFinish>"}),
                        module, {&building, UIntArray(r, {static_cast<int>(guid)}), nullptr});
                    ++collected;
                }
        }
        TickResult result{0, collected};
        if (kinds.empty() || stakes.empty()) {
            if (!collected) result.wake = home_schedule::Idle();
            return result;
        }
        // Hatching uses the egg's catch card. With none left the game refuses the egg with a message, and
        // every following egg would show it again, so eggs whose card is used up are skipped. The bag is
        // read again every check, so they go out once the player adds cards.
        std::vector<Egg> eggs;
        try {
            eggs = Eggs(r, &result.cardError);
        } catch (...) {
            // Collect requests already went out: report them, and the next check reads the eggs again.
            if (!collected) throw;
            return result;
        }
        if (baselinePending_) {
            for (const auto& egg : eggs)
                if (egg.stake != 0) observedQueued_.insert(egg.guid);
            baselinePending_ = false;
        } else {
            for (const auto& egg : eggs) {
                if (egg.stake != 0) observedQueued_.insert(egg.guid);
                else if (observedQueued_.erase(egg.guid) != 0) {
                    cancelled_.insert(egg.guid);
                    ++result.cancelled;
                }
            }
        }
        Object* bag{};
        try {
            bag = Bag(r);
        } catch (...) {
            if (!collected) throw;
            return result;
        }
        std::map<int, int> cards;
        // TDPetEgg has no card count, and the hatch page shows 1 card per egg, so one in the bag is enough.
        // A card id that is not 0 always counts as needed; an unknown id has no stock and the egg is skipped.
        const auto stocked = [&](int card) {
            if (card == 0) return true;
            const auto [it, added] = cards.try_emplace(card);
            if (added) it->second = Have(r, bag, card);
            return it->second > 0;
        };
        const auto wanted = [&](const Egg& egg) {
            return egg.free && !refused_.contains(egg.guid) && !cancelled_.contains(egg.guid) &&
                std::find(kinds.begin(), kinds.end(), egg.kind) != kinds.end();
        };
        for (const auto& egg : eggs) {
            if (!wanted(egg) || stocked(egg.card)) continue;
            ++result.skipped;
            if (!result.missingCard) result.missingCard = egg.card;
        }
        // Confirm the pending request only when this exact egg GUID appears on its target stake.
        // If it is still absent after confirmWait, treat the request as refused.
        if (pending_) {
            const bool queued = std::any_of(eggs.begin(), eggs.end(), [&](const Egg& e) {
                return e.guid == pending_->egg && e.stake == pending_->stake;
            });
            if (queued) pending_.reset();
            else if (Seconds(pending_->sent) < confirmWait) return result;
            else {
                refused_.insert(pending_->egg);
                pending_.reset();
            }
        }
        const Egg* chosen{};
        for (const auto kind : kinds) {
            for (const auto& egg : eggs)
                if (egg.kind == kind && wanted(egg) && stocked(egg.card)) {
                    chosen = &egg;
                    break;
                }
            if (chosen) break;
        }
        if (!chosen) {
            result.wake = NextWake(r, stakes, now, collect, collected > 0, confirmWait);
            return result;
        }
        for (const auto& stake : stakes) {
            // Eggs already given to the stake hold a place even before its queue shows them.
            const auto queued = static_cast<int>(QueueItems(r, stake.data).size());
            const auto held = static_cast<int>(std::count_if(eggs.begin(), eggs.end(),
                [&](const Egg& e) { return e.stake == stake.guid; }));
            if (std::max(queued, held) >= MaxQueue(r, module, stake.id)) continue;
            auto* manager = r.Invoke(r.Method("Lens.Gameplay.Modules.Azur.AzurWorld", "get_petMgr",
                "Azur.Gameplay.PlayerModule.PetManager", {}, true));
            native::Require(manager != nullptr, "Kibo manager is not active");
            auto building = stake.guid;
            auto guid = chosen->guid;
            r.Invoke(r.Method("Azur.Gameplay.PlayerModule.PetManager", "ReqHatchPetEgg", "System.Void",
                {"System.UInt32", "System.UInt32", "Azur.Gameplay.Core.Net.OnNetMsgCallback"}), manager, {&building, &guid, nullptr});
            pending_ = Pending{guid, stake.guid, Clock::now()};
            ++result.sent;
            break;
        }
        if (result.sent == 0) result.wake = NextWake(r, stakes, now, collect, collected > 0, confirmWait);
        return result;
    }
    [[nodiscard]] bool Refused() const noexcept { return !refused_.empty(); }

private:
    struct Egg {
        std::uint32_t guid{};
        int kind{};
        bool free{};
        std::uint32_t stake{};  // the hatch stake holding it, 0 for none
        int card{};             // the catch card item it hatches with: its own, else the default, 0 for none
    };
    struct Pending {
        std::uint32_t egg{}, stake{};
        Clock::time_point sent;
    };
    static double Seconds(Clock::time_point since) { return std::chrono::duration<double>(Clock::now() - since).count(); }
    // A ready entry waits for its finish request's reply first. While that reply is outstanding the
    // configured interval is the retry cadence. A running entry wakes the tick at its finish time,
    // and a finish request already cooling down wakes it when the request may be repeated.
    home_schedule::Wake NextWake(Runtime& r, const std::vector<Building>& stakes, double now, bool collect,
                                 bool requestInFlight, double confirmWait) {
        if (requestInFlight) return home_schedule::Immediate();
        home_schedule::Timers timers;
        const auto localNow = Clock::now();
        for (const auto& stake : stakes) {
            for (auto* entry : QueueItems(r, stake.data)) {
                if (!entry) continue;
                const auto finish = static_cast<double>(r.Read<std::uint32_t>(entry, "finishTime", "System.UInt32"));
                if (finish > now) {
                    timers.After(finish - now);
                    continue;
                }
                if (finish <= 0) continue;
                if (!collect) continue;
                const auto guid = r.Read<std::uint32_t>(entry, "guid", "System.UInt32");
                const auto key = (static_cast<std::uint64_t>(stake.guid) << 32) | guid;
                const auto it = collecting_.find(key);
                if (it == collecting_.end()) return home_schedule::Immediate();
                const double remaining = confirmWait - std::chrono::duration<double>(localNow - it->second).count();
                if (remaining > 0.0) timers.After(remaining);
                else return home_schedule::Immediate();
            }
        }
        return timers.Any() ? home_schedule::Timed(timers.Best()) : home_schedule::Idle();
    }
    static std::vector<Building> Find(Runtime& r) {
        const auto hatch = r.Enum("Protocal.Cs.WorldMapBuildType", "WmbtHatch");
        std::vector<Building> result;
        auto* builds = Call(r, Store(r), "GetBuildDatas",
            "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>");
        for (auto* build : r.Items(builds, 4096)) {
            if (!build || r.Value<std::int32_t>(Call(r, build, "GetBuildType", "Protocal.Cs.WorldMapBuildType")) != hatch) continue;
            result.push_back({build, r.Read<std::uint32_t>(build, "guid", "System.UInt32"),
                              static_cast<std::int32_t>(r.Read<std::uint32_t>(build, "buildId", "System.UInt32"))});
        }
        std::sort(result.begin(), result.end(), [](const Building& a, const Building& b) { return a.guid < b.guid; });
        return result;
    }
    // A running entry has its finish time; entries behind it have none yet.
    static bool Ready(Runtime& r, Object* entry, double now) {
        const auto finish = r.Read<std::uint32_t>(entry, "finishTime", "System.UInt32");
        return finish > 0 && finish <= now;
    }
    // cardError: read each egg's catch card, for hatching only; null leaves cards 0. The egg list is also read
    // every check for the kinds on the page, which runs ahead of cooking and goods, so a client without the
    // card members must not stop it: the reason goes to cardError and every card stays 0 (no card check).
    static std::vector<Egg> Eggs(Runtime& r, std::string* cardError = nullptr) {
        auto* players = r.Invoke(r.Method("Lens.Gameplay.Modules.Azur.AzurWorld", "get_playerMgr",
            "Azur.Gameplay.PlayerModule.PlayerManager", {}, true));
        native::Require(players != nullptr, "Player manager is not active");
        auto* data = Call(r, players, "get_myPlayerData", "Azur.Gameplay.PlayerModule.MyPlayerData");
        native::Require(data != nullptr, "Player data is not active");
        auto* store = Call(r, data, "get_petData", "Lens.Gameplay.UI.PetStore");
        native::Require(store != nullptr, "Kibo store is not active");
        const auto normal = r.Enum("Protocal.Cs.PetEggHatchState", "PehsNormal");
        bool cards = cardError != nullptr;
        const auto readCard = [&](auto&& read) -> std::uint32_t {
            if (!cards) return 0;
            try {
                return read();
            } catch (const std::exception& error) {
                *cardError = error.what();
                cards = false;
                return 0;
            }
        };
        const auto fallback = readCard([&] { return r.Value<std::uint32_t>(Call(r, store, "GetDefaultCatchCardId", "System.UInt32")); });
        std::vector<Egg> result;
        for (auto* egg : r.Items(Call(r, store, "GetAllEgg",
                 "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.PetEggData>"), 100000)) {
            if (!egg) continue;
            const auto stake = r.Read<std::uint32_t>(egg, "hatchBuildGuid", "System.UInt32");
            const auto card = readCard([&] { return r.Read<std::uint32_t>(egg, "cardId", "System.UInt32"); });
            result.push_back({r.Read<std::uint32_t>(egg, "guid", "System.UInt32"),
                              static_cast<int>(r.Read<std::uint32_t>(egg, "configId", "System.UInt32")),
                              r.Read<std::int32_t>(egg, "hatchState", "@enum32") == normal &&
                                  !r.Read<bool>(egg, "lockState", "System.Boolean") && stake == 0,
                              stake, static_cast<int>(card ? card : fallback)});
        }
        if (cardError && !cards)
            for (auto& egg : result) egg.card = 0;
        return result;
    }
    static std::string EggName(Runtime& r, int id) {
        if (const auto* name = home_names::Shared().Find(home_names::Egg, id)) return *name;
        auto* row = Row(r, "TDPetEgg", id);
        auto* name = row ? Call(r, row, "get_name", "Lens.Gameplay.Modules.BigWorld.Config.LangString") : nullptr;
        return name ? Text(r, Call(r, name, "get_value", "System.String")) : std::string{};
    }

    std::optional<Pending> pending_;
    std::set<std::uint32_t> refused_;
    std::set<std::uint32_t> observedQueued_, cancelled_;
    bool baselinePending_{};
    std::map<std::uint64_t, Clock::time_point> collecting_;
};

// ------------------------------------------------------------------------------------------------
// Cooking and goods: buildings that take one order at a time

class Producer {
public:
    void Reset() { pending_.reset(); refused_.clear(); collecting_.clear(); }
    [[nodiscard]] bool Refused() const noexcept { return !refused_.empty(); }
    [[nodiscard]] bool RefusedKey(int key) const { return refused_.contains(key); }

    std::vector<Site> Sites(Runtime& r, const std::vector<Building>& buildings) {
        std::vector<Site> result;
        auto* module = Products(r, Store(r));
        const auto now = ServerNow(r);
        for (const auto& building : buildings) {
            const auto queue = mill::Progress(r, building.data, now);
            result.push_back({building.guid, queue.count, MaxQueue(r, module, building.id), queue.left, queue.done});
        }
        return result;
    }

    // orders: candidates in priority order, each with the most units wanted now (0 = skip).
    // allowed(building id, recipe): whether a building can make a recipe. cook: ReqCook, else ReqNormalProductStart.
    template<class Allowed>
    OrderResult Tick(Runtime& r, const std::vector<Building>& buildings, const std::vector<std::pair<Order, int>>& orders,
                     Allowed&& allowed, bool cook, bool collect, double confirmWait) {
        OrderResult result;
        if (buildings.empty()) { result.outcome = Outcome::NoSite; return result; }
        auto* module = Products(r, Store(r));
        auto* bag = Bag(r);
        const auto now = ServerNow(r);
        if (collect) result.collected = Collect(r, module, buildings, now, confirmWait);
        // A confirmed or refused order returns first: the caller takes it off the targets before the next order.
        if (pending_) {
            int queued = -1;
            for (const auto& building : buildings)
                if (building.guid == pending_->building) queued = static_cast<int>(QueueItems(r, building.data).size());
            if (Have(r, bag, pending_->item) < pending_->before || queued > pending_->queued) {
                result.confirmedKey = pending_->key;
                result.confirmedUnits = pending_->units;
                pending_.reset();
                result.outcome = Outcome::Wait;
                return result;
            } else if (std::chrono::duration<double>(Clock::now() - pending_->sent).count() < confirmWait) {
                result.outcome = Outcome::Wait;
                return result;
            } else {
                result.refusedKey = pending_->key;
                refused_.insert(pending_->key);
                pending_.reset();
                result.outcome = Outcome::Wait;
                return result;
            }
        }
        std::vector<int> queued;
        bool room{};
        for (const auto& building : buildings) {
            queued.push_back(static_cast<int>(QueueItems(r, building.data).size()));
            room = room || queued.back() < MaxQueue(r, module, building.id);
        }
        // Full: every queue is taken, orders wait. Idle: a queue is free but no order can go now.
        if (!room) {
            result.outcome = Outcome::Full;
            result.wake = NextWake(r, buildings, now, collect, result.collected > 0, confirmWait);
            return result;
        }
        for (const auto& [order, wanted] : orders) {
            if (wanted <= 0 || refused_.contains(order.key) || order.items.empty()) continue;
            int units = wanted;
            for (std::size_t i{}; i < order.items.size(); ++i)
                units = std::min(units, order.per[i] > 0 ? Have(r, bag, order.items[i]) / order.per[i] : 0);
            std::int32_t product = order.product;
            const auto limit = r.Value<std::int32_t>(Call(r, module, "GetMaxCanProductNum", "System.Int32", {"System.Int32"}, {&product}));
            units = std::min(units, limit > 0 ? limit : Int(r, Row(r, "TDProducts", product), "get_numberLimit"));
            if (units <= 0) continue;
            for (std::size_t i{}; i < buildings.size(); ++i) {
                const auto& building = buildings[i];
                if (queued[i] >= MaxQueue(r, module, building.id) || !allowed(building.id, order.recipe)) continue;
                const auto before = Have(r, bag, order.items.front());
                Send(r, module, cook, building.guid, order, units);
                pending_ = Pending{order.key, units, order.items.front(), before, building.guid, queued[i], Clock::now()};
                result.outcome = Outcome::Sent;
                return result;
            }
        }
        result.outcome = Outcome::Idle;
        result.wake = NextWake(r, buildings, now, collect, result.collected > 0, confirmWait);
        return result;
    }

private:
    struct Pending {
        int key{}, units{}, item{}, before{};
        std::uint32_t building{};
        int queued{};
        Clock::time_point sent;
    };
    // A full queue or an unfinished target has no reason to be read again until its expected finish.
    // Collection is whole-queue only, so that event is the queue's total finish estimate.
    // A finish request already sent is acknowledged on the interval; a cooling-down request wakes
    // at its retry time. With no timed work, only an outside change can make progress.
    home_schedule::Wake NextWake(Runtime& r, const std::vector<Building>& buildings, double now, bool collect,
                                 bool requestInFlight, double confirmWait) {
        if (requestInFlight) return home_schedule::Immediate();
        home_schedule::Timers timers;
        const auto localNow = Clock::now();
        for (const auto& building : buildings) {
            const auto queue = mill::Progress(r, building.data, now);
            if (queue.left > 0) {
                if (queue.seconds > 0.0) timers.After(queue.seconds);
                else return home_schedule::Immediate();
                continue;
            }
            if (!collect || queue.done <= 0) continue;
            const auto it = collecting_.find(building.guid);
            if (it == collecting_.end()) return home_schedule::Immediate();
            const double remaining = confirmWait - std::chrono::duration<double>(localNow - it->second).count();
            if (remaining > 0.0) timers.After(remaining);
            else return home_schedule::Immediate();
        }
        return timers.Any() ? home_schedule::Timed(timers.Best()) : home_schedule::Idle();
    }
    static void Send(Runtime& r, Object* module, bool cook, std::uint32_t building, const Order& order, int units) {
        auto guid = building;
        auto recipe = static_cast<std::uint32_t>(order.recipe);
        auto count = static_cast<std::uint32_t>(units);
        if (cook) {
            r.Invoke(r.Method(mill::ProductModule, "ReqCook", "System.Void",
                {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32[]", "System.UInt32[]", "System.Action<System.Int32>"}),
                module, {&guid, &recipe, &count, UIntArray(r, order.items), UIntArray(r, order.per), nullptr});
        } else {
            r.Invoke(r.Method(mill::ProductModule, "ReqNormalProductStart", "System.Void",
                {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32[]", "System.Action<System.Int32>"}),
                module, {&guid, &recipe, &count, UIntArray(r, {}), nullptr});
        }
    }
    // A building is collected once its whole queue is done, never halfway. A request is not repeated for the
    // same building within the confirm wait, so a full bag or a slow reply does not resend it every tick.
    int Collect(Runtime& r, Object* module, const std::vector<Building>& buildings, double now, double confirmWait) {
        int collected{};
        for (const auto& building : buildings) {
            const auto queue = mill::Progress(r, building.data, now);
            if (queue.left != 0 || queue.done <= 0 || !r.Value<bool>(Call(r, building.data, "CanReward", "System.Boolean"))) continue;
            if (const auto it = collecting_.find(building.guid);
                it != collecting_.end() && std::chrono::duration<double>(Clock::now() - it->second).count() < confirmWait) continue;
            collecting_[building.guid] = Clock::now();
            auto guid = building.guid;
            r.Invoke(r.Method(mill::ProductModule, "ReqProductFinish", "System.Void",
                {"System.UInt32", "System.Action<System.Int32,Protocal.Cs.SCProductFinish>"}), module, {&guid, nullptr});
            ++collected;
        }
        return collected;
    }
    std::optional<Pending> pending_;
    std::set<int> refused_;
    std::map<std::uint32_t, Clock::time_point> collecting_;
};

// ------------------------------------------------------------------------------------------------
// Recipe and goods lists

inline std::vector<Building> CookBuildings(Runtime& r, const Layout& layout) {
    return Buildings(r, {layout.cookGroup, layout.cookShopGroup});
}
inline std::vector<Building> GoodsBuildings(Runtime& r, const Layout& layout) {
    return Buildings(r, {layout.workbenchGroup, layout.studioGroup});
}

// Recipes of every cooking building. sites: recipe -> building ids that list it.
inline std::vector<CookRecipe> CookRecipes(Runtime& r, const Layout& layout, std::map<int, std::set<int>>& sites) {
    std::vector<CookRecipe> result;
    sites.clear();
    auto* module = Products(r, Store(r));
    std::set<int> seen;
    for (const auto& pot : CookBuildings(r, layout))
    for (auto* config : PageList(r, module, pot.id, -1)) {
        if (!config || !r.Read<bool>(config, "IsFood", "System.Boolean")) continue;
        CookRecipe recipe;
        recipe.id = r.Read<std::int32_t>(config, "Id", "System.Int32");
        sites[recipe.id].insert(pot.id);
        if (!seen.insert(recipe.id).second) continue;
        recipe.locked = r.Read<bool>(config, "IsLock", "System.Boolean");
        recipe.price = r.Read<std::int32_t>(config, "PriceChangePercent", "System.Int32");
        const auto* name = home_names::Shared().Find(home_names::Recipe, recipe.id);
        recipe.name = name ? *name : Text(r, r.Read<Object*>(config, "ItemName", "System.String"));
        auto* row = Row(r, "TDProductsMultiQuality", recipe.id);
        if (!row) continue;
        for (const auto& need : Pairs(r, row, "get_calculateNeedMaterial")) {
            if (need.empty()) continue;
            CookGroup group{need[0], {}};
            auto* table = Row(r, "TDFoodMaterialGroup", need[0]);
            auto* items = table ? Call(r, table, "get_includeItems",
                "System.Collections.Generic.Dictionary<System.Int32,System.Int32>") : nullptr;
            for (auto* key : r.Keys(items, 256)) {
                auto item = r.Value<std::int32_t>(key);
                group.items[r.Value<std::int32_t>(Call(r, items, "get_Item", "System.Int32", {"System.Int32"}, {&item}))] = item;
            }
            recipe.groups.push_back(std::move(group));
        }
        result.push_back(std::move(recipe));
    }
    return result;
}

// The dish a recipe makes at one quality (TDProductsMultiQuality.productId is "quality#product").
inline int CookProduct(Runtime& r, int recipe, int quality) {
    auto* row = Row(r, "TDProductsMultiQuality", recipe);
    if (!row) return 0;
    for (const auto& output : Pairs(r, row, "get_productId"))
        if (output.size() >= 2 && output[0] == quality) return output[1];
    return 0;
}

// The game's same-quality materials for a recipe, with the items of overridden groups swapped for the
// item of the chosen quality. overrides: group -> quality.
inline std::vector<Material> CookMaterials(Runtime& r, const CookRecipe& recipe, int quality, const std::map<int, int>& overrides) {
    std::vector<Material> result;
    auto* module = Products(r, Store(r));
    auto* bag = Bag(r);
    std::int32_t id = recipe.id, grade = quality;
    for (auto* entry : r.Items(Call(r, module, "GetDefaultGradeMaterials",
             "System.Collections.Generic.List<Lens.Gameplay.UI.Home.ProductMaterialData>",
             {"System.Int32", "System.Int32"}, {&id, &grade}), 64)) {
        if (!entry) continue;
        int item = r.Read<std::int32_t>(entry, "ItemId", "System.Int32");
        const int per = r.Read<std::int32_t>(entry, "ItemNum", "System.Int32");
        for (const auto& group : recipe.groups) {
            const auto chosen = overrides.find(group.group);
            if (chosen == overrides.end()) continue;
            const bool member = std::any_of(group.items.begin(), group.items.end(), [&](const auto& pair) { return pair.second == item; });
            if (!member) continue;
            if (const auto swap = group.items.find(chosen->second); swap != group.items.end()) item = swap->second;
            break;
        }
        result.push_back({item, per, ItemName(r, item), Have(r, bag, item)});
    }
    return result;
}

// Goods on the goods page of every workbench and studio. sites: recipe -> building ids that list it.
inline std::vector<Good> Goods(Runtime& r, const Layout& layout, std::map<int, std::set<int>>& sites) {
    std::vector<Good> result;
    sites.clear();
    auto* module = Products(r, Store(r));
    auto* bag = Bag(r);
    std::set<int> seen;
    for (const auto& building : GoodsBuildings(r, layout)) {
        for (auto* config : PageList(r, module, building.id, layout.goodsTab)) {
            if (!config) continue;
            const auto id = r.Read<std::int32_t>(config, "Id", "System.Int32");
            sites[id].insert(building.id);
            if (!seen.insert(id).second) continue;
            const auto reward = Entries(r, id, "get_rewardId");
            if (reward.empty() || Int(r, Row(r, "TDCommonItem", reward.front().first), "get_type") != layout.goodsItemType) continue;
            const auto* name = home_names::Shared().Find(home_names::Item, reward.front().first);
            Good good{id, reward.front().first, r.Read<std::int32_t>(config, "PriceChangePercent", "System.Int32"),
                      r.Read<bool>(config, "IsLock", "System.Boolean"),
                      name ? *name : Text(r, r.Read<Object*>(config, "ItemName", "System.String")), {}};
            for (const auto& [item, count] : Entries(r, id, "get_material"))
                good.materials.push_back({item, count, ItemName(r, item), Have(r, bag, item)});
            result.push_back(std::move(good));
        }
    }
    return result;
}
} // namespace cabbird::plugins::workshop
