#pragma once

#include "home_native.hpp"
#include "production_plan.hpp"
#include "workshop_native.hpp"
#include <cmath>

namespace cabbird::plugins::production {
using native::Object;
using native::Runtime;
using native::Require;

struct Layout {
    int recipe{}, hut{}, priority{};
    mill::Layout mill;
};

inline int Number(Runtime& r, Object* value) {
    if (r.TypeName(value) == "System.UInt32") {
        const auto n = r.Value<std::uint32_t>(value);
        Require(n <= INT32_MAX, "Hut value out of range");
        return static_cast<int>(n);
    }
    return r.Value<std::int32_t>(value);
}

// Only instance fields, never invoke arbitrary property getters on the hut.
inline std::map<std::string, Object*> Fields(Runtime& r, Object* object, bool seedOnly) {
    auto flags = r.Enum("System.Reflection.BindingFlags", "Public") |
        r.Enum("System.Reflection.BindingFlags", "NonPublic") | r.Enum("System.Reflection.BindingFlags", "Instance");
    auto* type = r.SystemType(r.Api().v1.il2cpp_object_get_class(object));
    auto* fields = r.Invoke(r.Method("System.Type", "GetFields", "System.Reflection.FieldInfo[]",
                                    {"System.Reflection.BindingFlags"}), type, {&flags});
    std::map<std::string, Object*> found;
    for (auto* field : r.Items(fields, 128)) {
        auto name = mill::Text(r, mill::Call(r, field, "get_Name", "System.String"));
        if (name.starts_with('<') && name.ends_with(">k__BackingField")) name = name.substr(1, name.find('>') - 1);
        std::erase(name, '_');
        for (auto& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (seedOnly && name.find("seed") == std::string::npos) continue;
        auto* value = r.Invoke(r.Method("System.Reflection.FieldInfo", "GetValue", "System.Object",
                                       {"System.Object"}), field, {object});
        if (value) found.emplace(std::move(name), value);
    }
    return found;
}

inline int FieldNumber(Runtime& r, const std::map<std::string, Object*>& row,
                       std::initializer_list<const char*> names) {
    for (auto key : names)
        if (const auto it = row.find(key); it != row.end()) return Number(r, it->second);
    std::string fields;
    for (const auto& [name, value] : row) fields += " " + name + "=" + r.TypeName(value);
    throw std::runtime_error("Cannot identify seed ID or quantity in hut entry:" + fields);
}

using SeedIds = std::map<std::uint32_t, int>; // TDHomeSeeds id -> inventory item id
inline int ItemId(const Snapshot& data, const SeedIds& ids, std::uint32_t key) {
    if (key <= INT32_MAX && data.seeds.contains(static_cast<int>(key))) return static_cast<int>(key);
    const auto found = ids.find(key);
    return found != ids.end() ? found->second : 0;
}

inline void ApplyHut(Snapshot& data, const SeedIds& ids, const std::vector<std::pair<int, int>>& rows) {
    Require(rows.size() <= 11, "Too many seed stacks in hut");
    std::map<int, int> stock;
    std::vector<HutStack> stacks;
    std::uint64_t nextGuid = 1;
    for (const auto& [key, count] : rows) {
        if (!key && !count) continue;
        const int item = ItemId(data, ids, key);
        Require(item && count >= 0 && stock.emplace(item, count).second, "Invalid or unmapped hut seed");
        stacks.push_back({item, static_cast<std::uint32_t>(key), count, nextGuid++, data.seeds.at(item).name});
    }
    for (auto& [id, seed] : data.seeds) seed.hut = stock.contains(id) ? stock.at(id) : 0;
    data.hutStacks = std::move(stacks);
    data.hutKnown = true;
}

inline void ReadHut(Runtime& r, Object* building, const SeedIds& ids, Snapshot& data) {
    Require(building != nullptr, "Planting hut missing");
    auto* hut = r.Ref(building, "auto", "Lens.Gameplay.UI.Home.HomeBuildAutoData");
    Require(hut != nullptr, "Planting hut data unavailable");
    auto* list = r.Ref(hut, "seeds", "System.Collections.Generic.List<Lens.Gameplay.UI.CommonItem>");
    Require(list != nullptr, "Planting hut seeds list unavailable");
    std::map<int, int> stock;
    std::vector<HutStack> stacks;
    for (auto* entry : r.Items(list, 11)) {
        if (!entry) continue;
        const auto rawId = r.Read<std::uint32_t>(entry, "itemId", "System.UInt32");
        const auto rawNum = r.Read<std::uint32_t>(entry, "itemNum", "System.UInt32");
        const auto guid = r.Read<std::uint64_t>(entry, "guid", "System.UInt64");
        if (!rawNum) continue;
        Require(rawNum <= INT32_MAX, "Hut seed count out of range");
        const int count = static_cast<int>(rawNum);
        const int item = ItemId(data, ids, rawId);
        Require(item != 0, "Unmapped seed in planting hut");
        stock[item] += count;
        stacks.push_back({item, rawId, count, guid, data.seeds.at(item).name});
    }
    for (auto& [id, seed] : data.seeds) seed.hut = stock.contains(id) ? stock.at(id) : 0;
    data.hutStacks = std::move(stacks);
    data.hutKnown = true;
    try {
        auto* rewards = r.Ref(hut, "rewards", "System.Collections.Generic.List<Lens.Gameplay.UI.CommonItem>");
        if (rewards) {
            for (auto* item : r.Items(rewards, 256)) {
                if (item) data.hutRewardCount += static_cast<int>(r.Read<std::uint32_t>(item, "itemNum", "System.UInt32"));
            }
        }
        data.hutExp = r.Read<std::int32_t>(hut, "HomeExp", "System.Int32");
    } catch (...) {}
}

inline Object* FindHutAuto(Runtime& r, const Layout& layout) {
    Require(!r.Value<bool>(home::Static(r, "Azur.Gameplay.Flows.GameFlow", "get_inLoading", "System.Boolean"))
            && home::Owner(r), "Home not loaded");
    auto* store = mill::Store(r);
    const auto builds = r.Items(mill::Call(r, store, "GetBuildDatas",
        "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>"), 4096);
    for (auto* build : builds) {
        if (!build) continue;
        if (r.Read<std::uint32_t>(build, "buildId", "System.UInt32") == static_cast<std::uint32_t>(layout.hut)) {
            auto* hut = r.Ref(build, "auto", "Lens.Gameplay.UI.Home.HomeBuildAutoData");
            Require(hut != nullptr, "Planting hut data unavailable");
            return hut;
        }
    }
    throw std::runtime_error("Planting hut missing");
}

inline void OperateHutSeed(Runtime& r, const Layout& layout, const HutOp& op) {
    auto* hut = FindHutAuto(r, layout);
    if (op.kind == HutOpKind::Swap) {
        Require(op.guid > 0 && op.guid2 > 0 && op.guid != op.guid2 &&
                op.guid <= UINT32_MAX && op.guid2 <= UINT32_MAX, "Invalid planting hut swap guids");
        std::uint32_t g1 = static_cast<std::uint32_t>(op.guid);
        std::uint32_t g2 = static_cast<std::uint32_t>(op.guid2);
        mill::Call(r, hut, "Req_ExchangeSeed", "System.Void", {"System.UInt32", "System.UInt32"}, {&g1, &g2});
        return;
    }
    Require((op.kind == HutOpKind::Withdraw || op.kind == HutOpKind::Deposit) && op.count > 0,
            "Invalid planting hut operation");
    auto opVal = r.Enum("Protocal.Cs.HomeOperateAutoWorkType",
                        op.kind == HutOpKind::Deposit ? "HoawtAdd" : "HoawtDel");
    std::uint32_t itemId = op.rawItemId ? op.rawItemId : static_cast<std::uint32_t>(op.seed);
    std::uint32_t itemNum = static_cast<std::uint32_t>(op.count);
    std::uint64_t guid = op.guid;
    mill::Call(r, hut, "Req_OperateSeed", "System.Void",
        {"Protocal.Cs.HomeOperateAutoWorkType", "System.UInt32", "System.UInt32", "System.UInt64",
         "Azur.Gameplay.Core.Net.OnNetMsgCallback"},
        {&opVal, &itemId, &itemNum, &guid, nullptr});
}

inline bool IsMissingSeedTip(std::string_view text) {
    // Literal CN game message used for matching, not plugin UI text.
    return text == "\u65e0\u5339\u914d\u79cd\u5b50";
}

inline bool IsSelectMaterialMismatchTip(std::string_view text) {
    // Literal CN game message used for matching, not plugin UI text.
    return text == "\u5bb6\u56ed\u81ea\u9009\u751f\u4ea7\u6750\u6599\u4e0e\u914d\u7f6e\u6570\u91cf\u4e0d\u5339\u914d";
}

inline bool IsProductionQueueFullTip(std::string_view text) {
    // Literal CN game message used for matching, not plugin UI text.
    return text == "\u751f\u4ea7\u961f\u5217\u5df2\u6ee1";
}

enum class DismissedTip { None, MissingSeed, SelectMaterialMismatch, ProductionQueueFull };

inline std::string ReadUiPageName(Runtime& r, Object* page) {
    if (!page) return {};
    auto* cls = r.Api().v1.il2cpp_object_get_class(page);
    for (const auto* getter : {"get_pageName", "get_name"}) {
        try {
            if (const auto* m = r.TryMethod(cls, getter, "System.String")) {
                const auto s = mill::Text(r, r.Invoke(m, page));
                if (!s.empty()) return s;
            }
        } catch (...) {}
    }
    for (const auto* fieldName : {"pageName", "name"}) {
        try {
            if (auto* f = r.TryField(cls, fieldName, "System.String")) {
                const auto s = mill::Text(r, r.Read<Object*>(page, f));
                if (!s.empty()) return s;
            }
        } catch (...) {}
    }
    return {};
}

inline bool CloseHomeLevelUp(Runtime& r, std::string* diag = nullptr) {
    constexpr auto ui = "Azur.Gameplay.UI.UIManager";
    constexpr auto pageType = "Lens.Gameplay.UI.PageHomeLevelUp";

    bool flagShowing = false;
    try {
        auto* store = r.Invoke(r.Method(mill::HomeStore, "GetStore", mill::HomeStore, {}, true));
        if (store) {
            auto* level = mill::Call(r, store, "get_LevelModule", "Lens.Gameplay.UI.Home.HomeStoreModule_CultivationLevel");
            if (level) flagShowing = r.Read<bool>(level, "_isHomeLevelUpPageShowing", "System.Boolean");
        }
    } catch (...) {}

    auto* uiCls = r.Class(ui);
    std::vector<std::int32_t> groups;
    try {
        if (auto* groupField = r.TryField(uiCls, "m_groupMode", "@ref", true)) {
            if (Object* dict = r.Static<Object*>(groupField)) {
                for (auto* key : r.Keys(dict, 32)) {
                    if (key) groups.push_back(r.Value<std::int32_t>(key));
                }
            }
        }
    } catch (...) {}
    if (groups.empty()) groups = {0, 1, 2, 3};

    std::vector<Object*> pages;
    if (const auto* getAll = r.TryMethod(uiCls, "GetAllPages",
            "System.Collections.Generic.List<Azur.Gameplay.UI.Page>", {"Azur.Gameplay.EUIGroup"}, true)) {
        for (std::int32_t group : groups) {
            try {
                for (auto* page : r.Items(r.Invoke(getAll, nullptr, {&group}), 64)) {
                    if (page) pages.push_back(page);
                }
            } catch (...) {}
        }
    } else {
        for (const auto* getter : {"GetShowedTopPage", "GetTopPage"}) {
            const auto* m = r.TryMethod(uiCls, getter, "Azur.Gameplay.UI.Page", {"Azur.Gameplay.EUIGroup"}, true);
            if (!m) continue;
            for (std::int32_t group : groups) {
                try {
                    if (auto* page = r.Invoke(m, nullptr, {&group})) pages.push_back(page);
                } catch (...) {}
            }
        }
    }

    bool found = false;
    bool notShowed = false;
    std::string lastPageName;
    for (auto* page : pages) {
        if (r.TypeName(page) != pageType) continue;
        found = true;
        const auto pageName = ReadUiPageName(r, page);
        if (!pageName.empty()) {
            lastPageName = pageName;
            auto* nameObj = r.String(pageName);
            if (!r.Value<bool>(r.Invoke(r.Method(ui, "IsPageShowed", "System.Boolean", {"System.String"}, true),
                                         nullptr, {nameObj}))) {
                notShowed = true;
                continue;
            }
            bool immediate = false;
            r.Invoke(r.Method(ui, "Close", "System.Void",
                              {"System.String", "Azur.Gameplay.UI.UIOptions", "System.Action", "System.Boolean"}, true),
                     nullptr, {nameObj, nullptr, nullptr, &immediate});
            return true;
        }
        auto* pageCls = r.Api().v1.il2cpp_object_get_class(page);
        if (const auto* closeSelf = r.TryMethod(pageCls, "CloseSelf", "System.Void")) {
            r.Invoke(closeSelf, page);
            return true;
        }
    }

    if ((flagShowing || found) && diag) {
        *diag = "flag=" + std::to_string(flagShowing ? 1 : 0) +
                " groups=" + std::to_string(groups.size()) +
                " pages=" + std::to_string(pages.size()) +
                " found=" + std::to_string(found ? 1 : 0) +
                " name=" + (lastPageName.empty() ? "-" : lastPageName) +
                " hidden=" + std::to_string(notShowed ? 1 : 0);
    }
    return false;
}

inline DismissedTip CloseNetCommonTip(Runtime& r) {
    constexpr auto ui = "Azur.Gameplay.UI.UIManager";
    auto* name = r.String("pageNetCommonTip");
    if (!r.Value<bool>(r.Invoke(r.Method(ui, "IsPageShowed", "System.Boolean", {"System.String"}, true), nullptr, {name})))
        return DismissedTip::None;
    auto* page = r.Invoke(r.Method(ui, "GetPage", "Azur.Gameplay.UI.Page", {"System.String"}, true), nullptr, {name});
    if (r.TypeName(page) != "Lens.Gameplay.UI.PageNetCommonTip" ||
        !r.Value<bool>(mill::Call(r, page, "get_isOnTop", "System.Boolean"))) return DismissedTip::None;
    auto* root = mill::Call(r, page, "get_gameObject", "UnityEngine.GameObject");
    bool inactive = false;
    for (auto type : {"TMPro.TMP_Text", "UnityEngine.UI.Text"}) {
        auto* labels = mill::Call(r, root, "GetComponentsInChildren", "UnityEngine.Component[]",
                                  {"System.Type", "System.Boolean"}, {r.SystemType(type), &inactive});
        for (auto* label : r.Items(labels, 64)) {
            if (!label || !r.Value<bool>(mill::Call(r, label, "get_isActiveAndEnabled", "System.Boolean"))) continue;
            const auto text = mill::Text(r, mill::Call(r, label, "get_text", "System.String"));
            const DismissedTip match = IsMissingSeedTip(text) ? DismissedTip::MissingSeed
                : (IsSelectMaterialMismatchTip(text) ? DismissedTip::SelectMaterialMismatch
                : (IsProductionQueueFullTip(text) ? DismissedTip::ProductionQueueFull : DismissedTip::None));
            if (match == DismissedTip::None) continue;
            bool immediate = false;
            r.Invoke(r.Method(ui, "Close", "System.Void",
                              {"System.String", "Azur.Gameplay.UI.UIOptions", "System.Action", "System.Boolean"}, true),
                     nullptr, {name, nullptr, nullptr, &immediate});
            return match;
        }
    }
    return DismissedTip::None;
}

inline bool CloseMissingSeedTip(Runtime& r) {
    return CloseNetCommonTip(r) == DismissedTip::MissingSeed;
}

inline const HutStack* HutStackByGuid(const Snapshot& data, std::uint64_t guid) {
    for (const auto& stack : data.hutStacks)
        if (stack.guid == guid && stack.count > 0) return &stack;
    return nullptr;
}

inline bool HutOpCurrent(const Snapshot& data, const HutOp& op) {
    if (!data.hutKnown || !data.seeds.contains(op.seed)) return false;
    const auto* stack = HutStackByGuid(data, op.guid);
    if (op.kind == HutOpKind::Swap) {
        const auto* target = HutStackByGuid(data, op.guid2);
        return stack && target && stack->item != op.seed && target->item == op.seed;
    }
    if (op.count <= 0) return false;
    if (op.kind == HutOpKind::Deposit && !op.guid)
        return !data.seeds.at(op.seed).hut && data.hutStacks.size() < 11 && data.seeds.at(op.seed).bag >= op.count;
    if (!stack || stack->item != op.seed || stack->rawItemId != op.rawItemId) return false;
    if (op.kind == HutOpKind::Withdraw) return stack->count == op.count;
    return op.kind == HutOpKind::Deposit && data.seeds.at(op.seed).bag >= op.count &&
           op.count <= kHutStackCap - stack->count;
}

inline bool HutSwapApplied(const Snapshot& data, int front, int promoted) {
    // Servers may move the GUID or retain it in the slot. Both seeds must still be present.
    bool promotedSeen = false;
    for (const auto& stack : data.hutStacks) {
        if (stack.count <= 0) continue;
        if (stack.item == front) return promotedSeen;
        if (stack.item == promoted) promotedSeen = true;
    }
    return false;
}

class HutController {
public:
    using Clock = std::chrono::steady_clock;
    enum class ConfirmState { Idle, Waiting, Confirmed, TimedOut };
    struct ConfirmResult {
        ConfirmState state{ConfirmState::Idle};
        HutOp op;
    };

    bool Pending() const noexcept { return pending_.has_value(); }
    HutOp PendingOp() const { return pending_ ? pending_->op : HutOp{}; }
    bool InCooldown() const noexcept { return Clock::now() < cooldownUntil_; }
    void Reset() noexcept { pending_.reset(); cooldownUntil_ = {}; }
    void Reject() noexcept {
        pending_.reset();
        cooldownUntil_ = Clock::now() + std::chrono::seconds(10);
    }

    void Send(Runtime& r, const Layout& layout, const Snapshot& data, const HutOp& op) {
        Require(!pending_, "Planting hut operation already pending");
        Require(HutOpCurrent(data, op), "Planting hut stack changed; refresh before retrying");
        int beforeHut{}, beforeBag{};
        if (op.kind != HutOpKind::Swap) {
            const auto& seed = data.seeds.at(op.seed);
            beforeHut = seed.hut;
            beforeBag = seed.bag;
        }
        const int front = op.kind == HutOpKind::Swap ? HutStackByGuid(data, op.guid)->item : 0;
        OperateHutSeed(r, layout, op);
        pending_ = PendingOpState{op, beforeHut, beforeBag, front, Clock::now()};
    }

    ConfirmResult CheckConfirm(const Snapshot& data, float confirmWait) {
        if (!pending_) return {};
        const auto& p = *pending_;
        bool confirmed = false;
        if (data.hutKnown) {
            if (p.op.kind == HutOpKind::Swap) {
                confirmed = HutSwapApplied(data, p.front, p.op.seed);
            } else if (data.seeds.contains(p.op.seed)) {
                const auto& seed = data.seeds.at(p.op.seed);
                if (p.op.kind == HutOpKind::Withdraw) {
                    confirmed = !HutStackByGuid(data, p.op.guid) && seed.bag > p.beforeBag;
                } else if (p.op.kind == HutOpKind::Deposit) {
                    confirmed = seed.hut > p.beforeHut || seed.bag < p.beforeBag;
                }
            }
        }
        if (confirmed) {
            HutOp done = p.op;
            pending_.reset();
            return {ConfirmState::Confirmed, std::move(done)};
        }
        if (std::chrono::duration<double>(Clock::now() - p.sent).count() >= confirmWait) {
            HutOp timedOut = p.op;
            Reject();
            return {ConfirmState::TimedOut, std::move(timedOut)};
        }
        return {ConfirmState::Waiting, p.op};
    }

private:
    struct PendingOpState {
        HutOp op;
        int beforeHut{};
        int beforeBag{};
        int front{};
        Clock::time_point sent{};
    };
    std::optional<PendingOpState> pending_;
    Clock::time_point cooldownUntil_{};
};

inline void ReadRecipes(Runtime& r, const Layout& layout, const workshop::Layout& cooking,
                        const std::vector<Object*>& builds, const std::vector<int>& selectedRecipes,
                        Snapshot& data) {
    const auto recipes = workshop::CookRecipes(r, cooking, data.cookSites, 0);
    std::set<int> cookBuildingIds;
    for (const auto& [id, bIds] : data.cookSites) cookBuildingIds.insert(bIds.begin(), bIds.end());
    std::set<int> selectedSet(selectedRecipes.begin(), selectedRecipes.end());

    for (const auto& entry : recipes)
        if (!entry.locked) data.unlockedRecipes.emplace_back(entry.id, entry.name);

    auto* bag = mill::Bag(r);
    const auto mills = mill::State{}.Recipes(r, layout.mill);
    std::map<int, Count> queue;
    for (auto* build : builds) {
        if (!build) continue;
        const auto building = static_cast<int>(r.Read<std::uint32_t>(build, "buildId", "System.UInt32"));
        if (!cookBuildingIds.contains(building) &&
            mill::Int(r, mill::Row(r, "TDHomeBuildingProduction", building), "get_groupId") != layout.mill.millGroup) continue;
        for (auto* entry : mill::QueueItems(r, build)) {
            const int product = static_cast<int>(r.Read<std::uint32_t>(entry, "productId", "System.UInt32"));
            const Count left = r.Read<std::uint32_t>(entry, "totalCount", "System.UInt32");
            const Count done = r.Read<std::uint32_t>(entry, "finishCount", "System.UInt32");
            if (product <= 0 || selectedSet.contains(product)) data.queuesKnown = false;
            else queue[product] += left + done;
        }
    }

    const auto& seeds = home_names::Shared().Seeds();
    workshop::ExchangePrices prices(r, mill::Store(r));
    std::set<int> seenSelected;
    std::string recipeErrors;
    for (int recipeId : selectedRecipes) {
        if (!seenSelected.insert(recipeId).second) continue;
        const auto recipe = std::find_if(recipes.begin(), recipes.end(), [&](const auto& entry) {
            return entry.id == recipeId && !entry.locked;
        });
        if (recipe == recipes.end()) continue;
        try {
            RecipeSnapshot snap{recipe->id, recipe->name, {}};
            for (int q = 5; q >= 1; --q) {
                int product = workshop::CookProduct(r, recipe->id, q);
                if (!product) continue;
                const auto reward = workshop::Entries(r, product, "get_rewardId");
                if (reward.empty() || reward.front().second <= 0) continue;
                Grade grade{q, mill::Have(r, bag, reward.front().first), static_cast<int>(queue[product] * reward.front().second), {}};
                if (recipe->id == kSmallBoboCake && q != 1) {
                    // Count existing stock and orders without planning ingredients for higher grades.
                    snap.grades.push_back(std::move(grade));
                    continue;
                }
                grade.product = product;
                grade.sell = prices.Unit(r, product, reward.front().first, recipe->price, &grade.estimated);
                grade.yield = reward.front().second;
                std::map<int, int> qualities;
                bool gradeOk = true;
                for (const auto& group : recipe->groups) {
                    if (group.items.contains(q)) qualities[group.group] = q;
                    else if (group.items.size() == 1) qualities[group.group] = group.items.begin()->first;
                    else { gradeOk = false; break; }
                }
                if (!gradeOk) continue;
                const auto materials = workshop::CookMaterials(r, *recipe, q, qualities);
                if (materials.empty()) continue;
                for (const auto& material : materials) {
                    if (material.per <= 0 || material.have < 0) { gradeOk = false; break; }
                    for (const auto& group : recipe->groups) {
                        if (group.items.size() <= 1) continue;
                        const bool hasAtQ = group.items.contains(q) && group.items.at(q) == material.item;
                        const bool hasOther = std::any_of(group.items.begin(), group.items.end(), [&](const auto& pair) {
                            return pair.first != q && pair.second == material.item;
                        });
                        if (hasOther && !hasAtQ) { gradeOk = false; break; }
                    }
                    if (!gradeOk) break;
                    Ingredient item{material.item, material.name, material.per, material.have};
                    for (const auto& group : recipe->groups) {
                        const int quality = qualities.at(group.group);
                        if (group.items.at(quality) != material.item) continue;
                        item.group = group.group;
                        item.quality = quality;
                        break;
                    }
                    if (seeds.contains(material.item)) item.seed = seeds.at(material.item);
                    for (const auto& millRecipe : mills) {
                        for (const auto& crop : millRecipe.crops) {
                            if (crop.out != material.item) continue;
                            const auto output = workshop::Entries(r, crop.product, "get_rewardId");
                            if (output.empty() || output.front().second <= 0 || millRecipe.per <= 0) continue;
                            item.queued = static_cast<int>(queue[crop.product] * output.front().second);
                            if (!millRecipe.locked && seeds.contains(crop.crop)) {
                                item.seed = seeds.at(crop.crop);
                                item.rawItem = crop.crop;
                                item.raw = crop.have;
                                item.input = millRecipe.per;
                                item.output = output.front().second;
                            }
                        }
                    }
                    if (item.seed && !data.seeds.contains(item.seed)) item.seed = 0;
                    grade.ingredients.push_back(std::move(item));
                }
                if (gradeOk && !grade.ingredients.empty()) {
                    const auto matched = std::count_if(grade.ingredients.begin(), grade.ingredients.end(),
                                                       [](const auto& item) { return item.group != 0; });
                    if (static_cast<std::size_t>(matched) != recipe->groups.size()) grade.sell = 0;
                    snap.grades.push_back(std::move(grade));
                }
            }
            if (!snap.grades.empty()) data.recipes.push_back(std::move(snap));
            else recipeErrors += (recipeErrors.empty() ? "" : "; ") + recipe->name + ": no same-grade recipe";
        } catch (const std::exception& e) {
            recipeErrors += (recipeErrors.empty() ? "" : "; ") + recipe->name + ": " + e.what();
        }
    }
    if (!recipeErrors.empty()) data.recipeError = recipeErrors;
    else if (!selectedRecipes.empty() && data.recipes.empty())
        data.recipeError = "Selected recipes locked or unavailable";
}

inline int SeedGrowSeconds(Runtime& r, Object* cfg) {
    if (!cfg) return 0;
    int total = 0;
    try {
        auto* growParam = mill::Call(r, cfg, "get_growParam",
            "System.Collections.Generic.List<System.Collections.Generic.List<System.Int32>>");
        for (auto* stage : r.Items(growParam, 16)) {
            if (!stage) continue;
            const auto pair = r.Items(stage, 4);
            if (pair.size() >= 2 && pair[1]) total += std::max(0, Number(r, pair[1]));
        }
    } catch (...) {}
    int pre = 0;
    try {
        pre = std::max(0, mill::Int(r, cfg, "OnGetGrow2Time"));
    } catch (...) {
        try {
            auto* preParam = mill::Call(r, cfg, "get_preHarvestParam",
                "System.Collections.Generic.List<System.Int32>");
            const auto pair = r.Items(preParam, 4);
            if (pair.size() >= 2 && pair[1]) pre = std::max(0, Number(r, pair[1]));
        } catch (...) {}
    }
    return total + pre;
}

inline int SeedMinYield(Runtime& r, Object* cfg) {
    if (!cfg) return kEstimatedYield;
    try {
        const int cropId = mill::Int(r, cfg, "get_cropID");
        auto* dropIds = mill::Call(r, cfg, "get_homeDropId",
            "System.Collections.Generic.List<System.Int32>");
        int matchedMin = 0;
        int fallbackMin = 0;
        for (const int dropId : r.Ints(dropIds, 32)) {
            auto* drop = mill::Row(r, "TDHomeDrop", dropId);
            if (!drop) continue;
            if (mill::Int(r, drop, "get_isSurprise") != 0) continue;
            const int minVal = mill::Int(r, drop, "get_minValue");
            if (minVal <= 0) continue;
            fallbackMin = fallbackMin > 0 ? std::min(fallbackMin, minVal) : minVal;
            if (cropId > 0) {
                const auto items = r.Ints(mill::Call(r, drop, "get_itemId",
                    "System.Collections.Generic.List<System.Int32>"), 32);
                if (std::find(items.begin(), items.end(), cropId) != items.end())
                    matchedMin = matchedMin > 0 ? std::min(matchedMin, minVal) : minVal;
            }
        }
        if (matchedMin > 0) return matchedMin;
        if (fallbackMin > 0) return fallbackMin;
    } catch (...) {}
    return kEstimatedYield;
}

inline Snapshot Read(Runtime& r, const Layout& layout, const workshop::Layout& cooking,
                     const std::vector<int>& selectedRecipes) {
    Require(!r.Value<bool>(home::Static(r, "Azur.Gameplay.Flows.GameFlow", "get_inLoading", "System.Boolean"))
            && home::Owner(r), "Home not loaded");
    auto* store = mill::Store(r);
    const auto builds = r.Items(mill::Call(r, store, "GetBuildDatas",
        "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>"), 4096);
    Require(!builds.empty(), "Home buildings unavailable");
    Snapshot data;
    auto* bag = mill::Bag(r);
    SeedIds ids;
    const auto* isSeed = r.Method("Azur.Gameplay.Table.TDHomeSeedsTable", "IsSeed", "System.Boolean", {"System.Int32"}, true);
    const auto* getCfg = r.Method("Azur.Gameplay.Table.TDHomeSeedsTable", "GetConfigByItemId",
        "Azur.Gameplay.Table.TDHomeSeeds", {"System.Int32"}, true);
    for (auto item : home_names::Shared().SeedItems()) {
        std::int32_t itemArg = item;
        if (!r.Value<bool>(r.Invoke(isSeed, nullptr, {&itemArg}))) continue;
        auto* cfg = r.Invoke(getCfg, nullptr, {&itemArg});
        if (!cfg) continue;
        const auto idVal = r.Value<std::int32_t>(mill::Call(r, cfg, "get_id", "System.Int32"));
        if (idVal <= 0) continue;
        const auto config = static_cast<std::uint32_t>(idVal);
        const int baseGrowSec = SeedGrowSeconds(r, cfg);
        const int minYield = SeedMinYield(r, cfg);
        ids.emplace(config, item);
        data.seeds.emplace(item, Seed{mill::ItemName(r, item), mill::Have(r, bag, item), 0, 0, baseGrowSec, minYield});
    }
    Object* hut{};
    for (auto* build : builds) {
        if (!build) continue;
        if (r.Read<std::uint32_t>(build, "buildId", "System.UInt32") == static_cast<std::uint32_t>(layout.hut))
            hut = build;
        auto* crop = r.Ref(build, "crop", home::Crop);
        if (!crop) continue;
        const auto state = mill::Int(r, crop, "GetStateInt");
        Require(state >= 0 && state <= 4, "Unknown crop state");
        if (!state) { ++data.empty; continue; }
        if (state == 4) ++data.ripe;
        else {
            ++data.growing;
            if (home::Predicate(r, crop, "GetIsNeedWater")) ++data.dry;
        }
        const auto item = ItemId(data, ids, r.Read<std::uint32_t>(crop, "seedId", "System.UInt32"));
        if (item) {
            ++data.seeds.at(item).planted;
            if (!data.cropTimeScaleKnown && data.seeds.at(item).growSec > 0) {
                try {
                    const auto liveGrow = r.Read<std::uint32_t>(crop, "growTime", "System.UInt32");
                    const auto livePre = r.Read<std::uint32_t>(crop, "preTime", "System.UInt32");
                    const auto liveTotal = static_cast<std::uint64_t>(liveGrow) + livePre;
                    if (liveTotal > 0) {
                        const double ratio = static_cast<double>(liveTotal) / data.seeds.at(item).growSec;
                        if (ratio >= 0.1 && ratio <= 2.0) {
                            data.cropTimeScale = ratio;
                            data.cropTimeScaleKnown = true;
                        }
                    }
                } catch (...) {}
            }
        } else ++data.unmapped;
    }
    if (data.cropTimeScaleKnown) {
        for (auto& [seedId, seed] : data.seeds) {
            if (seed.growSec > 0)
                seed.growSec = std::max(60, static_cast<int>(std::lround(seed.growSec * data.cropTimeScale)));
        }
    }
    try { ReadHut(r, hut, ids, data); }
    catch (const std::exception& e) { data.hutError = e.what(); }
    try {
        auto* cropMod = mill::Call(r, store, "get_cropModule", "Lens.Gameplay.UI.Home.HomeStoreModule_Crop");
        if (cropMod) {
            auto eAuto = r.Enum("Lens.Gameplay.UI.Home.HomeStoreModule_Crop.EHomeCorpSetting", "AUTO_HARVEST_SEED_TO_PLANT");
            auto eStar = r.Enum("Lens.Gameplay.UI.Home.HomeStoreModule_Crop.EHomeCorpSetting", "CHOOSE_MORE_STARS_SEED_TO_PLANT");
            data.autoHarvestSeedToPlant = r.Value<bool>(mill::Call(r, cropMod, "GetIsHomeCropSettingOn", "System.Boolean",
                {"Lens.Gameplay.UI.Home.HomeStoreModule_Crop.EHomeCorpSetting"}, {&eAuto}));
            data.chooseMoreStarsSeedToPlant = r.Value<bool>(mill::Call(r, cropMod, "GetIsHomeCropSettingOn", "System.Boolean",
                {"Lens.Gameplay.UI.Home.HomeStoreModule_Crop.EHomeCorpSetting"}, {&eStar}));
            data.cropSettingsKnown = true;
        }
    } catch (...) {}
    try { ReadRecipes(r, layout, cooking, builds, selectedRecipes, data); }
    catch (const std::exception& e) { data.recipes.clear(); data.recipeError = e.what(); }
    return data;
}
} // namespace cabbird::plugins::production
