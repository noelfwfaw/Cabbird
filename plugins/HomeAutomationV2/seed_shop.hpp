#pragma once

// Home NPC shop seed auto-buy (adapted from AutoShop for home-coin seeds).
// Only buys seeds needed by active production goals or priority planting, and
// remembers goods skipped today (sold out / limit reached / unaffordable / refused)
// so they are not retried until the next day or an explicit reset.
#include "cabbird/plugin_support/xlua_values.hpp"
#include "mill_native.hpp"
#include "production_plan.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace cabbird::plugins::seed_shop {
using Object = native::Object;
using Clock = std::chrono::steady_clock;

constexpr std::int32_t kHomeCoin = 103;
constexpr std::int32_t kCurrencyCost = 10;
constexpr std::int32_t kNpcShopType = 2;
constexpr auto kReplyTimeout = std::chrono::seconds(6);
constexpr std::size_t kMaxTableRows = 100000;
constexpr int kDefaultKeepHome = 10000;
constexpr int kMaxKeepHome = 2000000000;

struct SeedGoods {
    std::int32_t shop{};
    std::int32_t goods{};
    int seed{};
    std::int32_t price{};
    std::int32_t limit{};
    std::string name;
};

inline std::set<int> CollectNeededSeeds(const production::Snapshot& data,
                                        const std::vector<production::RecipeGoal>& goals,
                                        const std::vector<int>& activePrioritySeeds) {
    std::set<int> out;
    for (int id : activePrioritySeeds) {
        if (data.seeds.contains(id)) out.insert(id);
    }
    const auto findGoal = [&](int recipeId) -> int {
        for (const auto& g : goals)
            if (g.recipe == recipeId) return std::max(0, g.target);
        return 0;
    };
    for (const auto& r : data.recipes) {
        const int target = findGoal(r.id);
        production::Count owned{}, queued{};
        for (const auto& g : r.grades) {
            owned += g.owned;
            queued += g.queued;
        }
        if (target > 0 && owned + queued >= target) continue;
        for (const auto& g : r.grades) {
            for (const auto& item : g.ingredients) {
                if (item.seed > 0 && data.seeds.contains(item.seed)) out.insert(item.seed);
            }
        }
    }
    return out;
}

class SkipTracker final {
public:
    static int TodayKey() noexcept {
        const auto now = std::time(nullptr);
        std::tm local{};
        if (localtime_s(&local, &now) != 0) return 0;
        return (local.tm_year + 1900) * 10000 + (local.tm_mon + 1) * 100 + local.tm_mday;
    }

    void EnsureDay(int today) {
        if (day_ != today) {
            day_ = today;
            skipped_.clear();
        }
    }
    void Mark(std::int32_t goodsId, int today) {
        EnsureDay(today);
        if (goodsId > 0) skipped_.insert(goodsId);
    }
    bool IsSkipped(std::int32_t goodsId, int today) const noexcept {
        return day_ == today && skipped_.contains(goodsId);
    }
    void Reset(int today) {
        day_ = today;
        skipped_.clear();
    }
    std::size_t Count(int today) const noexcept {
        return day_ == today ? skipped_.size() : 0;
    }

private:
    int day_{};
    std::set<std::int32_t> skipped_;
};

namespace detail {
class Tables final {
public:
    explicit Tables(native::Runtime& runtime) : r(runtime) {}
    std::vector<std::int32_t> Keys(std::string_view table) {
        bool create = false;
        auto* instance = r.Invoke(r.Method(table, "GetInstance", "@ref", {"System.Boolean"}, true), nullptr, {&create});
        native::Require(instance != nullptr, "Shop configuration table is not loaded");
        auto* keys = r.Invoke(r.Method(Class(instance), "GetKeysEnumerator", "@value"), instance);
        native::Require(keys != nullptr, "Shop table key enumerator is unavailable");
        const auto* next = r.Method(Class(keys), "MoveNext", "System.Boolean");
        const auto* current = r.Method(Class(keys), "get_Current", "System.Int32");
        std::vector<std::int32_t> ids;
        while (ids.size() < kMaxTableRows && r.Value<bool>(r.Invoke(next, keys)))
            ids.push_back(r.Value<std::int32_t>(r.Invoke(current, keys)));
        return ids;
    }
    Object* Row(std::string_view table, std::int32_t id) {
        const auto* get = r.Method(table, "GetData", "@value", {"System.Int32", "System.Boolean"}, true);
        bool create = false;
        return r.Invoke(get, nullptr, {&id, &create});
    }
    std::int32_t Int(Object* row, std::string_view getter) {
        return r.Value<std::int32_t>(r.Invoke(Getter(row, getter, "System.Int32"), row));
    }
    bool Bool(Object* row, std::string_view getter) {
        return r.Value<bool>(r.Invoke(Getter(row, getter, "System.Boolean"), row));
    }
    std::vector<std::int32_t> Ints(Object* row, std::string_view getter) {
        return r.Ints(r.Invoke(Getter(row, getter, "@ref"), row));
    }
    std::vector<std::vector<std::int32_t>> Pairs(Object* row, std::string_view getter) {
        std::vector<std::vector<std::int32_t>> result;
        for (auto* inner : r.Items(r.Invoke(Getter(row, getter, "@ref"), row))) result.push_back(r.Ints(inner));
        return result;
    }
    std::string Lang(Object* row, std::string_view getter) {
        auto* lang = r.Invoke(Getter(row, getter, "@ref"), row);
        if (!lang) return {};
        auto* value = r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(lang), "get_value", "System.String"), lang);
        return value ? r.View().ReadString(value).value_or(std::string{}) : std::string{};
    }

private:
    native::ClassInfo* Class(Object* object) { return r.Api().v1.il2cpp_object_get_class(object); }
    const native::MethodInfo* Getter(Object* row, std::string_view name, std::string_view result) {
        native::Require(row != nullptr, "Configuration row is missing");
        return r.Method(r.Api().v1.il2cpp_object_get_class(row), name, result);
    }
    native::Runtime& r;
};

inline int ExtractSeedIdFromText(std::string_view sv, const production::Snapshot& data) {
    std::size_t i = 0;
    while (i < sv.size()) {
        while (i < sv.size() && (sv[i] < '0' || sv[i] > '9')) ++i;
        if (i >= sv.size()) break;
        std::uint64_t num = 0;
        while (i < sv.size() && sv[i] >= '0' && sv[i] <= '9') {
            if (num <= INT32_MAX) num = num * 10 + static_cast<unsigned>(sv[i] - '0');
            ++i;
        }
        if (num > 0 && num <= INT32_MAX && data.seeds.contains(static_cast<int>(num)))
            return static_cast<int>(num);
    }
    return 0;
}

inline int ExtractSeedId(native::Runtime& r, Object* val, const production::Snapshot& data, int depth = 0) {
    if (!val) return 0;
    const auto tname = r.TypeName(val);
    if (tname == "System.String") {
        const auto s = r.View().ReadString(val).value_or(std::string{});
        return ExtractSeedIdFromText(s, data);
    }
    if (tname == "System.Int32") {
        const int n = r.Value<std::int32_t>(val);
        return (n > 0 && data.seeds.contains(n)) ? n : 0;
    }
    if (tname == "System.UInt32") {
        const auto n = r.Value<std::uint32_t>(val);
        return (n > 0 && n <= INT32_MAX && data.seeds.contains(static_cast<int>(n))) ? static_cast<int>(n) : 0;
    }
    if (depth < 2) {
        try {
            for (auto* elem : r.Items(val, 16)) {
                const int found = ExtractSeedId(r, elem, data, depth + 1);
                if (found) return found;
            }
        } catch (...) {}
    }
    return 0;
}

inline int MatchSeedByName(const std::string& goodsName, const std::map<std::string, int>& byName) {
    if (goodsName.empty()) return 0;
    if (const auto it = byName.find(goodsName); it != byName.end()) return it->second;
    int bestId = 0;
    std::size_t bestLen = 0;
    for (const auto& [name, id] : byName) {
        if (name.size() > bestLen && goodsName.find(name) != std::string::npos) {
            bestLen = name.size();
            bestId = id;
        }
    }
    return bestId;
}

class LuaShopStore final {
public:
    explicit LuaShopStore(xlua::Values& values) : v(values) {
        auto* stores = v.Get(v.GetGlobal("L_StoreManager"), "_stores");
        shop_ = v.Get(stores, "L_ShopStore");
        player_ = v.Get(stores, "L_PlayerStore");
        native::Require(v.IsTable(shop_) && v.IsTable(player_), "Game shop or player store is unavailable");
    }
    bool Cached(std::int32_t shop) {
        return v.Get(v.Path(shop_, {"data", "shopList"}), v.Box<std::int32_t>(shop)) != nullptr;
    }
    void List(std::int32_t shop) { v.CallMethod(shop_, "req_listShopItems", {v.Box<std::int32_t>(shop)}); }
    double Stock(std::int32_t shop, std::int32_t goods) {
        return First(v.CallMethod(shop_, "getStock", {v.Box<std::int32_t>(shop), v.Box<std::int32_t>(goods)}));
    }
    double Balance(std::int32_t currency) {
        return First(v.CallMethod(player_, "getCurrencyNum", {v.Box<std::int32_t>(currency)}));
    }
    void Purchase(std::int32_t shop, std::int32_t goods, std::int32_t times) {
        auto* line = v.NewTable();
        v.Set(line, "goods_id", v.Box<std::int32_t>(goods));
        v.Set(line, "slot_id", v.Box<std::int32_t>(goods));
        v.Set(line, "times", v.Box<std::int32_t>(times));
        auto* items = v.NewTable();
        v.Set(items, v.Box<std::int32_t>(1), line);
        auto* param = v.NewTable();
        v.Set(param, "shop_id", v.Box<std::int32_t>(shop));
        v.Set(param, "items", items);
        v.Set(param, "sign", v.Box<std::int32_t>(0));
        v.CallMethod(shop_, "req_purchaseShopItem", {param});
    }

private:
    double First(const std::vector<Object*>& values) {
        const double value = values.empty() || !values.front() ? 0.0 : v.Number(values.front());
        native::Require(std::isfinite(value), "Game returned a non-finite number");
        return value;
    }
    xlua::Values& v;
    Object* shop_{};
    Object* player_{};
};
} // namespace detail

inline std::vector<SeedGoods> LoadHomeSeedCatalog(native::Runtime& r, const production::Snapshot& data,
                                                std::string* diagOut = nullptr) {
    std::map<std::string, int> byName;
    for (const auto& [id, seed] : data.seeds) {
        if (!seed.name.empty()) byName.emplace(seed.name, id);
    }

    // Collect zero-arg get_* getters on TDGoods once so we can discover whichever property holds the item id.
    std::vector<std::pair<std::string, Object*>> getters;
    const native::MethodInfo* invokeMethod{};
    try {
        auto* goodsType = r.SystemType(r.Class("Azur.Gameplay.Table.TDGoods"));
        if (goodsType) {
            auto flags = r.Enum("System.Reflection.BindingFlags", "Public") |
                         r.Enum("System.Reflection.BindingFlags", "Instance") |
                         r.Enum("System.Reflection.BindingFlags", "DeclaredOnly");
            auto* methods = r.Invoke(r.Method("System.Type", "GetMethods", "System.Reflection.MethodInfo[]",
                                              {"System.Reflection.BindingFlags"}), goodsType, {&flags});
            invokeMethod = r.Method("System.Reflection.MethodBase", "Invoke", "System.Object",
                                    {"System.Object", "System.Object[]"});
            for (auto* m : r.Items(methods, 256)) {
                if (!m) continue;
                const auto name = mill::Text(r, mill::Call(r, m, "get_Name", "System.String"));
                if (!name.starts_with("get_")) continue;
                if (name == "get_id" || name == "get_costId" || name == "get_goodsNum" ||
                    name == "get_isDelete" || name == "get_goodsName" || name == "get_desc" ||
                    name == "get_icon" || name == "get_sort")
                    continue;
                auto* params = mill::Call(r, m, "GetParameters", "System.Reflection.ParameterInfo[]");
                if (!r.Items(params, 8).empty()) continue;
                getters.emplace_back(name, m);
            }
        }
    } catch (...) {}

    Object* winningGetter{};
    std::string winningGetterName;
    detail::Tables t(r);
    std::vector<SeedGoods> out;
    std::set<std::int32_t> seenShops, seenGoods;
    int homeGoodsCount = 0;
    std::string matchedSamples, unmatchedSamples;
    int matchedSampleCount = 0, unmatchedSampleCount = 0;

    for (const auto groupId : t.Keys("Azur.Gameplay.Table.TDShopGroupTable")) {
        auto* group = t.Row("Azur.Gameplay.Table.TDShopGroupTable", groupId);
        if (!group || t.Bool(group, "get_isMall") || t.Int(group, "get_shopType") != kNpcShopType) continue;
        for (const auto shopId : t.Ints(group, "get_shopList")) {
            if (!seenShops.insert(shopId).second) continue;
            auto* shop = t.Row("Azur.Gameplay.Table.TDShopTable", shopId);
            if (!shop) continue;
            for (const auto goodsId : t.Ints(shop, "get_goodsList")) {
                if (!seenGoods.insert(goodsId).second) continue;
                auto* goods = t.Row("Azur.Gameplay.Table.TDGoodsTable", goodsId);
                if (!goods || t.Bool(goods, "get_isDelete")) continue;
                const auto cost = t.Pairs(goods, "get_costId");
                if (cost.size() != 1 || cost[0].size() != 3 || cost[0][0] != kCurrencyCost ||
                    cost[0][1] != kHomeCoin || cost[0][2] < 0)
                    continue;
                const auto limit = t.Int(goods, "get_goodsNum");
                if (limit <= 0) continue;
                ++homeGoodsCount;
                const auto gName = t.Lang(goods, "get_goodsName");

                int seedId = 0;
                if (winningGetter && invokeMethod) {
                    try {
                        auto* val = r.Invoke(invokeMethod, winningGetter, {goods, nullptr});
                        seedId = detail::ExtractSeedId(r, val, data);
                    } catch (...) {}
                }
                if (!seedId && invokeMethod) {
                    for (const auto& [gProp, method] : getters) {
                        try {
                            auto* val = r.Invoke(invokeMethod, method, {goods, nullptr});
                            seedId = detail::ExtractSeedId(r, val, data);
                            if (seedId) {
                                winningGetter = method;
                                winningGetterName = gProp;
                                break;
                            }
                        } catch (...) {}
                    }
                }
                if (!seedId) seedId = detail::MatchSeedByName(gName, byName);

                if (seedId) {
                    out.push_back({shopId, goodsId, seedId, cost[0][2], limit, gName});
                    if (matchedSampleCount < 5) {
                        if (!matchedSamples.empty()) matchedSamples += ", ";
                        matchedSamples += std::to_string(goodsId) + "->" + std::to_string(seedId);
                        ++matchedSampleCount;
                    }
                } else if (unmatchedSampleCount < 5) {
                    if (!unmatchedSamples.empty()) unmatchedSamples += ", ";
                    unmatchedSamples += std::to_string(goodsId) + "(" + gName + ")";
                    ++unmatchedSampleCount;
                }
            }
        }
    }
    if (diagOut) {
        *diagOut = "homeGoods=" + std::to_string(homeGoodsCount) +
                   " matchedSeeds=" + std::to_string(out.size()) +
                   " getter=" + (winningGetterName.empty() ? "name" : winningGetterName) +
                   (!matchedSamples.empty() ? " matched=[" + matchedSamples + "]"
                                            : " unmatched=[" + unmatchedSamples + "]");
    }
    return out;
}

class Controller final {
public:
    enum class StepKind { Idle, Waiting, Listed, Sent, Purchased, Skipped };
    struct StepResult {
        StepKind kind{StepKind::Idle};
        std::string name;
        int count{};
        std::string reason;
    };

    bool Pending() const noexcept { return wait_ != Wait::None; }
    void ResetPending() noexcept {
        wait_ = Wait::None;
        active_ = {};
        balanceAfter_.reset();
    }
    void ResetSkipped() {
        skips_.Reset(SkipTracker::TodayKey());
        balanceCap_.reset();
        if (catalog_.empty()) catalogLoaded_ = false;
    }
    std::size_t SkippedCount() const noexcept { return skips_.Count(SkipTracker::TodayKey()); }
    std::optional<double> Balance() const noexcept { return lastBalance_; }
    std::uint64_t PurchasedTotal() const noexcept { return purchasedTotal_; }

    StepResult Step(native::Runtime& r, const production::Snapshot& data,
                    const std::set<int>& neededSeeds, int keepHome, std::string* catalogDiag = nullptr) {
        const int today = SkipTracker::TodayKey();
        skips_.EnsureDay(today);
        if (!catalogLoaded_ && !data.seeds.empty()) {
            catalog_ = LoadHomeSeedCatalog(r, data, catalogDiag);
            catalogLoaded_ = true;
        }
        if (catalog_.empty()) return {};

        const auto findNext = [&]() -> const SeedGoods* {
            for (const auto& g : catalog_) {
                if (neededSeeds.contains(g.seed) && !skips_.IsSkipped(g.goods, today)) return &g;
            }
            return nullptr;
        };

        if (wait_ == Wait::None && !findNext()) return {};

        xlua::Values values(r);
        detail::LuaShopStore store(values);
        const auto now = Clock::now();
        lastBalance_ = store.Balance(kHomeCoin);

        if (wait_ == Wait::Purchase) {
            const double after = store.Stock(active_.shop, active_.goods);
            if (after < stockBefore_) {
                const int bought = std::max(1, static_cast<int>(std::llround(stockBefore_ - after)));
                purchasedTotal_ += static_cast<std::uint64_t>(bought);
                if (balanceAfter_)
                    balanceCap_ = balanceCap_ ? std::min(*balanceCap_, *balanceAfter_) : *balanceAfter_;
                if (after < 1.0) skips_.Mark(active_.goods, today);
                const std::string itemName = active_.name;
                wait_ = Wait::None;
                active_ = {};
                balanceAfter_.reset();
                return {StepKind::Purchased, itemName, bought, {}};
            }
            if (now < deadline_) return {StepKind::Waiting};
            if (balanceAfter_)
                balanceCap_ = balanceCap_ ? std::min(*balanceCap_, *balanceAfter_) : *balanceAfter_;
            skips_.Mark(active_.goods, today);
            const std::string itemName = active_.name;
            wait_ = Wait::None;
            active_ = {};
            balanceAfter_.reset();
            return {StepKind::Skipped, itemName, 0, "timeout"};
        }

        if (wait_ == Wait::List) {
            if (!store.Cached(active_.shop)) {
                if (now < deadline_) return {StepKind::Waiting};
                for (const auto& g : catalog_) {
                    if (g.shop == active_.shop && neededSeeds.contains(g.seed)) skips_.Mark(g.goods, today);
                }
                const std::string itemName = active_.name;
                wait_ = Wait::None;
                active_ = {};
                return {StepKind::Skipped, itemName, 0, "shop_timeout"};
            }
            wait_ = Wait::None;
            // Fall through immediately to evaluate cached stock.
        }

        const auto* next = findNext();
        if (!next) return {};

        if (!store.Cached(next->shop)) {
            active_ = *next;
            store.List(next->shop);
            wait_ = Wait::List;
            deadline_ = now + kReplyTimeout;
            return {StepKind::Listed, next->name};
        }

        const double stock = std::min(store.Stock(next->shop, next->goods), static_cast<double>(next->limit));
        if (stock < 1.0) {
            skips_.Mark(next->goods, today);
            return {StepKind::Skipped, next->name, 0, "sold_out"};
        }

        balanceAfter_.reset();
        auto times = static_cast<std::int32_t>(stock);
        if (next->price > 0) {
            double balance = *lastBalance_;
            if (balanceCap_) balance = std::min(balance, *balanceCap_);
            times = static_cast<std::int32_t>(
                std::min(stock, std::floor(std::max(0.0, balance - static_cast<double>(keepHome)) / next->price)));
            if (times < 1) {
                skips_.Mark(next->goods, today);
                return {StepKind::Skipped, next->name, 0, "low_balance"};
            }
            balanceAfter_ = balance - static_cast<double>(times) * next->price;
        }

        active_ = *next;
        stockBefore_ = store.Stock(next->shop, next->goods);
        lastTimes_ = times;
        store.Purchase(next->shop, next->goods, times);
        wait_ = Wait::Purchase;
        deadline_ = now + kReplyTimeout;
        return {StepKind::Sent, next->name, times};
    }

private:
    enum class Wait { None, List, Purchase };
    bool catalogLoaded_{};
    std::vector<SeedGoods> catalog_;
    SkipTracker skips_;
    Wait wait_{Wait::None};
    SeedGoods active_;
    double stockBefore_{};
    int lastTimes_{};
    std::optional<double> balanceAfter_, balanceCap_, lastBalance_;
    Clock::time_point deadline_{};
    std::uint64_t purchasedTotal_{};
};
} // namespace cabbird::plugins::seed_shop
