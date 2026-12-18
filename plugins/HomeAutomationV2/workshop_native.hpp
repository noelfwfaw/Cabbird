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
#include "mill_native.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <tuple>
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
    std::int32_t elementFurnaceGroup{};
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
    int yield{1}, owned{}, demand{}, sell{};
    std::int64_t queued{};
    int craftable{-1};  // full-BOM craftable sets in smart mode, -1 otherwise
    int rarity{0};      // item rarity / quality tier (higher = rarer)
    int Shortfall() const {
        return static_cast<int>(std::max<std::int64_t>(0, demand - owned - queued));
    }
};
struct CraftRecipe {
    int id{}, out{}, yield{1};
    std::string name;
    std::vector<std::pair<int, int>> materials;  // (item, per)
    int selectId{};
};
struct GoodsChain {
    std::vector<CraftRecipe> recipes;      // unlocked, placed intermediate recipes reachable from goods
    std::map<int, int> stock;              // item -> bag stock after board-demand deduction
    std::map<int, std::int64_t> queued;    // item -> in-flight + ready output units across craft buildings
};
struct Site {
    std::uint32_t guid{};
    int queued{}, max{}, left{}, done{};
    std::string name;
};
struct ActiveOutput {
    int kind{};     // 0 = cook, 1 = goods
    int quality{};  // 1..5 for cook, 0 if unknown / goods
    std::string name;
    std::string site;
    int left{};
    int done{};
};
// One cooking or goods order. key: the job it belongs to; items/per: materials and amount per unit.
struct Order {
    int key{}, recipe{}, product{};
    std::vector<int> items, per;
    int selectId{};
};
inline constexpr int kMaxGoodsPlanUnits = 100000;
inline constexpr int kMaxBomDepth = 8;

namespace detail {
struct BomGraph {
    std::map<int, std::vector<const CraftRecipe*>> byOut;
    std::map<int, const CraftRecipe*> byId;

    explicit BomGraph(const GoodsChain& chain) {
        for (const auto& rec : chain.recipes) {
            if (rec.id <= 0 || rec.out <= 0 || rec.yield <= 0 || rec.materials.empty()) continue;
            bool valid = true;
            for (const auto& [mi, mp] : rec.materials) {
                if (mi <= 0 || mp <= 0) { valid = false; break; }
            }
            if (!valid || !byId.emplace(rec.id, &rec).second) continue;
            byOut[rec.out].push_back(&rec);
        }
        for (auto& [out, vec] : byOut)
            std::sort(vec.begin(), vec.end(), [](const CraftRecipe* a, const CraftRecipe* b) { return a->id < b->id; });
    }

    bool HasAltPath(int item, std::set<int>& visiting, int depth = 0) const {
        const auto it = byOut.find(item);
        if (it == byOut.end() || depth >= kMaxBomDepth || visiting.contains(item)) return false;
        if (it->second.size() > 1) return true;
        visiting.insert(item);
        const bool alt = [&] {
            for (const auto& [mi, mp] : it->second.front()->materials) {
                (void)mp;
                if (HasAltPath(mi, visiting, depth + 1)) return true;
            }
            return false;
        }();
        visiting.erase(item);
        return alt;
    }

    void AccumulateLeafBom(int item, double qty, std::map<int, double>& leaves, std::set<int>& visiting, int depth) const {
        if (qty <= 0.0) return;
        const auto it = byOut.find(item);
        if (it == byOut.end() || depth >= kMaxBomDepth || visiting.contains(item)) {
            leaves[item] += qty;
            return;
        }
        visiting.insert(item);
        const auto* rec = it->second.front();
        const double factor = qty / static_cast<double>(rec->yield);
        for (const auto& [mi, mp] : rec->materials)
            AccumulateLeafBom(mi, factor * static_cast<double>(mp), leaves, visiting, depth + 1);
        visiting.erase(item);
    }

    std::map<int, double> LeafBom(const Good& good) const {
        std::map<int, double> leaves;
        std::set<int> visiting;
        if (good.out > 0) visiting.insert(good.out);
        for (const auto& mat : good.materials)
            AccumulateLeafBom(mat.item, static_cast<double>(mat.per), leaves, visiting, 1);
        return leaves;
    }

    bool TryReserveRecipe(const CraftRecipe* rec, std::int64_t crafts, std::map<int, int>& simStock,
                          std::map<int, std::int64_t>& simQueued, std::map<int, std::int64_t>& plannedCrafts,
                          std::map<int, int>& recipeDepth, std::set<int>& visiting, int depth) const {
        if (crafts <= 0) return true;
        if (crafts > kMaxGoodsPlanUnits) return false;
        auto mats = rec->materials;
        std::sort(mats.begin(), mats.end(), [&](const auto& a, const auto& b) {
            std::set<int> v1 = visiting, v2 = visiting;
            const bool altA = HasAltPath(a.first, v1);
            const bool altB = HasAltPath(b.first, v2);
            if (altA != altB) return !altA;
            return a.first < b.first;
        });
        for (const auto& [mi, mp] : mats) {
            if (mp <= 0) return false;
            if (crafts > static_cast<std::int64_t>(INT64_MAX / mp)) return false;
            if (!TryReserveItem(mi, crafts * static_cast<std::int64_t>(mp), simStock, simQueued,
                                plannedCrafts, recipeDepth, visiting, depth + 1))
                return false;
        }
        plannedCrafts[rec->id] += crafts;
        auto& storedDepth = recipeDepth[rec->id];
        storedDepth = std::max(storedDepth, depth);
        return true;
    }

    bool TryReserveItem(int item, std::int64_t qty, std::map<int, int>& simStock,
                        std::map<int, std::int64_t>& simQueued, std::map<int, std::int64_t>& plannedCrafts,
                        std::map<int, int>& recipeDepth, std::set<int>& visiting, int depth) const {
        if (qty <= 0) return true;
        if (auto sit = simStock.find(item); sit != simStock.end() && sit->second > 0) {
            const int take = static_cast<int>(std::min<std::int64_t>(sit->second, qty));
            sit->second -= take;
            qty -= take;
        }
        if (qty <= 0) return true;
        if (auto qit = simQueued.find(item); qit != simQueued.end() && qit->second > 0) {
            const std::int64_t take = std::min(qit->second, qty);
            qit->second -= take;
            qty -= take;
        }
        if (qty <= 0) return true;
        const auto bit = byOut.find(item);
        if (depth >= kMaxBomDepth || visiting.contains(item) || bit == byOut.end()) return false;
        visiting.insert(item);
        bool ok = false;
        if (bit->second.size() == 1) {
            const auto* rec = bit->second.front();
            const std::int64_t crafts = (qty + rec->yield - 1) / rec->yield;
            if (TryReserveRecipe(rec, crafts, simStock, simQueued, plannedCrafts, recipeDepth, visiting, depth)) {
                const std::int64_t excess = crafts * static_cast<std::int64_t>(rec->yield) - qty;
                if (excess > 0) simQueued[item] += excess;
                ok = true;
            }
        } else {
            for (const auto* rec : bit->second) {
                if (qty <= 0) break;
                const std::int64_t needCrafts = (qty + rec->yield - 1) / rec->yield;
                if (needCrafts <= kMaxGoodsPlanUnits) {
                    auto sCopy = simStock;
                    auto qCopy = simQueued;
                    auto pCopy = plannedCrafts;
                    auto dCopy = recipeDepth;
                    auto vCopy = visiting;
                    if (TryReserveRecipe(rec, needCrafts, sCopy, qCopy, pCopy, dCopy, vCopy, depth)) {
                        simStock = std::move(sCopy);
                        simQueued = std::move(qCopy);
                        plannedCrafts = std::move(pCopy);
                        recipeDepth = std::move(dCopy);
                        const std::int64_t excess = needCrafts * static_cast<std::int64_t>(rec->yield) - qty;
                        if (excess > 0) simQueued[item] += excess;
                        qty = 0;
                        break;
                    }
                }
                const std::int64_t hiCap = std::min<std::int64_t>(needCrafts - 1, kMaxGoodsPlanUnits);
                std::int64_t lo = 0, hi = hiCap;
                while (lo < hi) {
                    const std::int64_t mid = lo + (hi - lo + 1) / 2;
                    auto sCopy = simStock;
                    auto qCopy = simQueued;
                    auto pCopy = plannedCrafts;
                    auto dCopy = recipeDepth;
                    auto vCopy = visiting;
                    if (TryReserveRecipe(rec, mid, sCopy, qCopy, pCopy, dCopy, vCopy, depth)) lo = mid;
                    else hi = mid - 1;
                }
                if (lo > 0) {
                    TryReserveRecipe(rec, lo, simStock, simQueued, plannedCrafts, recipeDepth, visiting, depth);
                    qty -= lo * static_cast<std::int64_t>(rec->yield);
                }
            }
            ok = qty <= 0;
        }
        visiting.erase(item);
        return ok;
    }

    bool TryReserveGood(const Good& good, int sets, std::map<int, int>& simStock,
                        std::map<int, std::int64_t>& simQueued, std::map<int, std::int64_t>& plannedCrafts,
                        std::map<int, int>& recipeDepth) const {
        if (sets <= 0) return true;
        if (good.materials.empty() || good.yield <= 0) return false;
        std::set<int> visiting;
        if (good.out > 0) visiting.insert(good.out);
        auto mats = good.materials;
        std::sort(mats.begin(), mats.end(), [&](const Material& a, const Material& b) {
            std::set<int> v1 = visiting, v2 = visiting;
            const bool altA = HasAltPath(a.item, v1);
            const bool altB = HasAltPath(b.item, v2);
            if (altA != altB) return !altA;
            return a.item < b.item;
        });
        for (const auto& mat : mats) {
            if (mat.per <= 0) return false;
            if (!TryReserveItem(mat.item, static_cast<std::int64_t>(sets) * mat.per, simStock, simQueued,
                                plannedCrafts, recipeDepth, visiting, 1))
                return false;
        }
        return true;
    }

    int MaxCraftableSets(const Good& good, const std::map<int, int>& stock,
                         const std::map<int, std::int64_t>& queued, int upperBound) const {
        if (good.materials.empty() || good.yield <= 0) return 0;
        const auto feasible = [&](int sets) {
            auto sCopy = stock;
            auto qCopy = queued;
            std::map<int, std::int64_t> pCopy;
            std::map<int, int> dCopy;
            return TryReserveGood(good, sets, sCopy, qCopy, pCopy, dCopy);
        };
        if (upperBound > 0) {
            if (feasible(upperBound)) return upperBound;
            int lo = 0, hi = upperBound - 1;
            while (lo < hi) {
                const int mid = lo + (hi - lo + 1) / 2;
                if (feasible(mid)) lo = mid;
                else hi = mid - 1;
            }
            return lo;
        }
        if (!feasible(1)) return 0;
        int lo = 1, hi = 2;
        while (hi < kMaxGoodsPlanUnits && feasible(hi)) {
            lo = hi;
            hi = std::min(kMaxGoodsPlanUnits, hi * 2);
        }
        if (hi == kMaxGoodsPlanUnits && feasible(hi)) return kMaxGoodsPlanUnits;
        int left = lo, right = hi - 1;
        while (left < right) {
            const int mid = left + (right - left + 1) / 2;
            if (feasible(mid)) left = mid;
            else right = mid - 1;
        }
        return left;
    }

    void ReserveBlockedItem(int item, std::int64_t qty, std::map<int, int>& simStock,
                            std::map<int, std::int64_t>& simQueued, std::set<int>& visiting, int depth) const {
        if (qty <= 0) return;
        if (auto sit = simStock.find(item); sit != simStock.end() && sit->second > 0) {
            const int take = static_cast<int>(std::min<std::int64_t>(sit->second, qty));
            sit->second -= take;
            qty -= take;
        }
        if (qty <= 0) return;
        if (auto qit = simQueued.find(item); qit != simQueued.end() && qit->second > 0) {
            const std::int64_t take = std::min(qit->second, qty);
            qit->second -= take;
            qty -= take;
        }
        if (qty <= 0) return;
        const auto bit = byOut.find(item);
        if (depth >= kMaxBomDepth || visiting.contains(item) || bit == byOut.end()) return;
        visiting.insert(item);
        const auto* rec = bit->second.front();
        const std::int64_t crafts = (qty + rec->yield - 1) / rec->yield;
        if (crafts <= kMaxGoodsPlanUnits) {
            for (const auto& [mi, mp] : rec->materials) {
                if (mp <= 0 || crafts > static_cast<std::int64_t>(INT64_MAX / mp)) continue;
                ReserveBlockedItem(mi, crafts * static_cast<std::int64_t>(mp), simStock, simQueued, visiting, depth + 1);
            }
        }
        visiting.erase(item);
    }

    void ReserveBlockedGood(const Good& good, int remSets, std::map<int, int>& simStock,
                            std::map<int, std::int64_t>& simQueued) const {
        if (remSets <= 0) return;
        std::set<int> visiting;
        if (good.out > 0) visiting.insert(good.out);
        for (const auto& mat : good.materials) {
            if (mat.per <= 0) continue;
            ReserveBlockedItem(mat.item, static_cast<std::int64_t>(remSets) * mat.per, simStock, simQueued, visiting, 1);
        }
    }

    static std::pair<std::map<int, int>, std::map<int, std::int64_t>>
    InitialStock(const std::vector<Good>& goods, const GoodsChain& chain) {
        auto stock = chain.stock;
        for (const auto& g : goods) {
            if (g.locked) continue;
            for (const auto& m : g.materials)
                stock.try_emplace(m.item, m.have);
        }
        return {std::move(stock), chain.queued};
    }
};
} // namespace detail

inline void FillGoodsCraftable(std::vector<Good>& goods, const GoodsChain& chain) {
    const detail::BomGraph graph(chain);
    const auto [stock, queued] = detail::BomGraph::InitialStock(goods, chain);
    for (auto& g : goods) {
        g.craftable = (g.locked || g.materials.empty() || g.yield <= 0)
            ? 0 : graph.MaxCraftableSets(g, stock, queued, 0);
    }
}

inline std::vector<Good> FilterGoods(const std::vector<Good>& goods, const std::vector<int>& selected) {
    const std::set<int> allow(selected.begin(), selected.end());
    std::vector<Good> result;
    result.reserve(goods.size());
    for (const auto& g : goods)
        if (allow.contains(g.id)) result.push_back(g);
    return result;
}

// Plan from one snapshot. Trace intermediates down to leaf materials, reserve board materials at the leaf
// level even when blocked by another missing material, and emit bottom-up ready orders.
inline std::vector<std::pair<Order, int>> PlanGoods(const std::vector<Good>& goods, const GoodsChain& chain, int batch,
                                                   const std::map<int, int>* freeBenchCap = nullptr) {
    batch = std::max(1, batch);
    const detail::BomGraph graph(chain);
    auto [stock, queued] = detail::BomGraph::InitialStock(goods, chain);

    std::map<int, std::map<int, double>> goodLeaves;
    std::map<int, int> leafUsers;
    for (const auto& g : goods) {
        if (g.locked || g.materials.empty() || g.yield <= 0) continue;
        auto leaves = graph.LeafBom(g);
        for (const auto& [leaf, qty] : leaves)
            if (qty > 0.0) ++leafUsers[leaf];
        goodLeaves.emplace(g.id, std::move(leaves));
    }

    struct Choice {
        const Good* good;
        int required;
        double value;
    };
    std::vector<Choice> choices;
    for (const auto& g : goods) {
        if (g.locked || g.materials.empty() || g.yield <= 0) continue;
        double shared = 0.0;
        const auto lit = goodLeaves.find(g.id);
        if (lit != goodLeaves.end()) {
            for (const auto& [leaf, qty] : lit->second)
                if (leafUsers[leaf] > 1) shared += qty;
        }
        const int missing = g.Shortfall();
        const int required = missing ? 1 + (missing - 1) / g.yield : 0;
        const double unitPrice = g.sell > 0 ? static_cast<double>(g.sell) : static_cast<double>(std::max(1, 100 + g.price));
        const double value = unitPrice * g.yield / std::max(1.0, shared);
        choices.push_back({&g, required, value});
    }
    std::sort(choices.begin(), choices.end(), [](const Choice& a, const Choice& b) {
        if (a.good->rarity != b.good->rarity) return a.good->rarity > b.good->rarity;
        if ((a.required > 0) != (b.required > 0)) return a.required > 0;
        if ((a.good->price > 0) != (b.good->price > 0)) return a.good->price > 0;
        if (std::abs(a.value - b.value) > 1e-9) return a.value > b.value;
        return a.good->id < b.good->id;
    });

    std::vector<std::pair<Order, int>> result;
    std::map<int, std::size_t> orderIndex;
    const auto emitOrder = [&](Order order, int count) {
        if (count <= 0) return;
        if (const auto it = orderIndex.find(order.recipe); it != orderIndex.end()) {
            result[it->second].second = std::min(batch, result[it->second].second + count);
            return;
        }
        orderIndex[order.recipe] = result.size();
        result.emplace_back(std::move(order), std::min(batch, count));
    };
    const auto emitFullChain = [&](const Good& good, int craftable) {
        if (craftable <= 0) return;
        const int emitSets = std::min(craftable, batch);
        auto emitStock = stock;
        auto emitQueued = queued;
        std::map<int, std::int64_t> plannedCrafts;
        std::map<int, int> recipeDepth;
        if (graph.TryReserveGood(good, emitSets, emitStock, emitQueued, plannedCrafts, recipeDepth)) {
            int readyGood = emitSets;
            Order goodOrder{good.id, good.id, good.id, {}, {}};
            for (const auto& m : good.materials) {
                const int have = stock.contains(m.item) ? stock.at(m.item) : 0;
                readyGood = std::min(readyGood, m.per > 0 ? have / m.per : 0);
                goodOrder.items.push_back(m.item);
                goodOrder.per.push_back(m.per);
            }
            if (readyGood > 0) emitOrder(std::move(goodOrder), readyGood);

            struct StepOrder {
                const CraftRecipe* rec;
                int ready;
                int depth;
                double progress;
            };
            std::vector<StepOrder> steps;
            for (const auto& [recId, crafts] : plannedCrafts) {
                if (crafts <= 0) continue;
                const auto rit = graph.byId.find(recId);
                if (rit == graph.byId.end()) continue;
                const auto* rec = rit->second;
                int ready = static_cast<int>(std::min<std::int64_t>(crafts, batch));
                for (const auto& [mi, mp] : rec->materials) {
                    const int have = stock.contains(mi) ? stock.at(mi) : 0;
                    ready = std::min(ready, mp > 0 ? have / mp : 0);
                }
                if (ready <= 0) continue;
                const double haveOut = static_cast<double>(
                    (stock.contains(rec->out) ? stock.at(rec->out) : 0) +
                    (queued.contains(rec->out) ? queued.at(rec->out) : 0));
                const double needOut = haveOut + static_cast<double>(crafts) * rec->yield;
                const double progress = haveOut / std::max(1.0, needOut);
                steps.push_back({rec, ready, recipeDepth[recId], progress});
            }
            std::sort(steps.begin(), steps.end(), [](const StepOrder& a, const StepOrder& b) {
                if (a.depth != b.depth) return a.depth > b.depth;
                if (std::abs(a.progress - b.progress) > 1e-9) return a.progress < b.progress;
                return a.rec->id < b.rec->id;
            });
            for (const auto& step : steps) {
                Order intOrder{step.rec->id, step.rec->id, step.rec->id, {}, {}, step.rec->selectId};
                for (const auto& [mi, mp] : step.rec->materials) {
                    intOrder.items.push_back(mi);
                    intOrder.per.push_back(mp);
                }
                emitOrder(std::move(intOrder), step.ready);
            }
        }
        std::map<int, std::int64_t> dummyCrafts;
        std::map<int, int> dummyDepth;
        graph.TryReserveGood(good, craftable, stock, queued, dummyCrafts, dummyDepth);
    };

    // Claim the whole recipe tree in descending rarity, even if another input is missing.
    std::map<int, int> owner;
    std::map<int, std::vector<const Good*>, std::greater<int>> tiers;
    for (const auto& [good, required, value] : choices) {
        (void)value;
        std::vector<int> inputs;
        for (const auto& m : good->materials) inputs.push_back(m.item);
        std::set<int> visited;
        bool allowed = true;
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const int item = inputs[i];
            if (!visited.insert(item).second) continue;
            if (owner.emplace(item, good->rarity).first->second > good->rarity) allowed = false;
            const auto recipes = graph.byOut.find(item);
            if (recipes == graph.byOut.end()) continue;
            for (const auto* recipe : recipes->second)
                for (const auto& input : recipe->materials) inputs.push_back(input.first);
        }
        // Only normal production obeys tier ownership. Reserve board deficits before processing any tier.
        if (!required) {
            if (allowed) tiers[good->rarity].push_back(good);
            continue;
        }
        const int craftable = graph.MaxCraftableSets(*good, stock, queued, required);
        emitFullChain(*good, craftable);
        if (required > craftable)
            graph.ReserveBlockedGood(*good, required - craftable, stock, queued);
    }

    // Allocate the whole production chain before a lower tier can spend shared inputs.
    for (const auto& [rarity, tier] : tiers) {
        std::vector<std::pair<const Good*, int>> available;
        std::vector<const Good*> full;
        for (const auto* good : tier) {
            if (good->price > 0 || !freeBenchCap) {
                emitFullChain(*good, graph.MaxCraftableSets(*good, stock, queued, 0));
                continue;
            }
            const auto it = freeBenchCap->find(good->id);
            if (it != freeBenchCap->end() && it->second > 0)
                available.emplace_back(good, it->second);
            else
                full.push_back(good);
        }

        // Within one tier, fill idle benches from the bag before preparing intermediates.
        for (auto& [good, cap] : available) {
            int ready = cap;
            for (const auto& m : good->materials)
                ready = std::min(ready, m.per > 0 ? stock[m.item] / m.per : 0);
            emitFullChain(*good, ready);
            cap -= ready;
        }
        for (const auto& [good, cap] : available)
            if (cap > 0) emitFullChain(*good, graph.MaxCraftableSets(*good, stock, queued, cap));
        for (const auto* good : full)
            emitFullChain(*good, graph.MaxCraftableSets(*good, stock, queued, 0));

        // Scarce inputs may arrive one at a time. Prepare at most one incomplete set per intermediate.
        if (rarity <= 0) continue;
        std::set<int> prepared;
        for (const auto* good : tier) {
            for (const auto& m : good->materials) {
                if (m.per <= 1 || !graph.byOut.contains(m.item) || !prepared.insert(m.item).second) continue;
                const auto held = stock[m.item] + queued[m.item];
                if (held >= m.per) continue;
                Good part{good->id, good->out, 0, false, {}, {{m.item, 1, {}, 0}}};
                const int units = graph.MaxCraftableSets(part, stock, queued, m.per);
                if (units <= held) continue;
                part.materials.front().per = units;
                emitFullChain(part, 1);
            }
        }
    }
    return result;
}

inline std::vector<std::pair<Order, int>> PlanGoods(const std::vector<Good>& goods, int batch) {
    return PlanGoods(goods, GoodsChain{}, batch, nullptr);
}

// Water-filling load balancer: given eligible buildings with free slots and their current
// remaining units `loads`, returns how many units to assign to the lightest building.
inline int SmartBatchUnits(int totalWanted, int slotLimit, const std::vector<int>& loads) {
    if (totalWanted <= 0 || slotLimit <= 0 || loads.empty()) return 0;
    const int cap = std::min(totalWanted, slotLimit);
    if (loads.size() == 1) return cap;
    std::vector<int> sorted = loads;
    std::sort(sorted.begin(), sorted.end());
    // Avoid splintering a small remainder across already-busy buildings.
    if (sorted.front() > 0 && totalWanted <= 10) return cap;
    std::int64_t prefixSum = 0;
    std::int64_t target = sorted.front();
    for (std::size_t i = 0; i < sorted.size(); ++i) {
        prefixSum += sorted[i];
        const std::int64_t nextCount = static_cast<std::int64_t>(i + 1);
        const std::int64_t candidate = (prefixSum + totalWanted + nextCount - 1) / nextCount;
        target = candidate;
        if (i + 1 < sorted.size() && candidate <= sorted[i + 1]) break;
    }
    const std::int64_t need = std::max<std::int64_t>(1, target - sorted.front());
    return static_cast<int>(std::min<std::int64_t>(cap, need));
}

struct BuildingMeta {
    int tier{};        // 0 = dedicated processing, 1 = workbench, 2 = studio
    int capability{};  // unlocked non-food recipe count on this building.id (smaller = more specialized)
};
struct SiteCandidate {
    std::size_t index{};
    int tier{};
    int capability{};
    int queued{};
    int maxQueue{};
    int load{};
};
struct SitePick {
    bool found{};
    std::size_t index{};
    int units{};
};

// Capability-tiered scheduler: keeps specialized buildings (e.g. Normal Smelter, Workbench) busy before
// borrowing spare slots from higher-tier buildings (e.g. High Smelter, Studio), and always reserves
// half of higher-tier buildings' slots for exclusive recipes.
inline SitePick PickSmartSite(const std::vector<SiteCandidate>& allAllowed, int bagUnits, int slotLimit, bool autoBatch) {
    if (allAllowed.empty() || bagUnits <= 0 || slotLimit <= 0) return {};
    int minTier = allAllowed.front().tier;
    for (const auto& c : allAllowed) minTier = std::min(minTier, c.tier);
    int minCap = INT32_MAX;
    for (const auto& c : allAllowed)
        if (c.tier == minTier) minCap = std::min(minCap, c.capability);

    std::vector<SiteCandidate> primaryFree, borrowFree, borrowIdle;
    bool primaryHasIdle = false;
    for (const auto& c : allAllowed) {
        const bool isPrimary = (c.tier == minTier && c.capability == minCap);
        const bool isHigher = (c.tier == minTier && c.capability > minCap) || (minTier == 1 && c.tier == 2);
        if (isPrimary) {
            if (c.queued < c.maxQueue) {
                primaryFree.push_back(c);
                if (c.load == 0) primaryHasIdle = true;
            }
        } else if (isHigher) {
            const int reserve = (c.maxQueue + 1) / 2;
            const int lendCap = c.maxQueue - reserve;
            if (c.queued < lendCap) {
                borrowFree.push_back(c);
                if (c.load == 0) borrowIdle.push_back(c);
            }
        }
    }

    std::vector<SiteCandidate> pool;
    if (!primaryFree.empty() && primaryHasIdle) pool = std::move(primaryFree);
    else if (!primaryFree.empty() && !borrowIdle.empty()) pool = std::move(borrowIdle);
    else if (!primaryFree.empty()) pool = std::move(primaryFree);
    else if (!borrowFree.empty()) pool = std::move(borrowFree);
    else return {};

    auto best = pool.front();
    std::vector<int> poolLoads;
    poolLoads.reserve(pool.size());
    for (const auto& c : pool) {
        poolLoads.push_back(c.load);
        if (std::tie(c.load, c.queued, c.capability, c.index) <
            std::tie(best.load, best.queued, best.capability, best.index)) {
            best = c;
        }
    }
    const int units = autoBatch ? SmartBatchUnits(bagUnits, slotLimit, poolLoads) : std::min(bagUnits, slotLimit);
    return {units > 0, best.index, units};
}

enum class Outcome { Sent, Wait, Full, Idle, NoSite };
struct OrderResult {
    Outcome outcome{};
    int confirmedKey{}, confirmedUnits{}, refusedKey{}, collected{}, sentKey{}, sentUnits{};
    std::string confirmedSite;
    std::size_t sentIndex{};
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
inline std::vector<std::array<int, 3>> TypedItemCounts(const std::string& text) {
    std::vector<std::array<int, 3>> result;
    std::size_t start{};
    while (start < text.size()) {
        const auto end = std::min(text.find('|', start), text.size());
        const auto fields = Numbers(text.substr(start, end - start), '#');
        if (fields.size() >= 3) result.push_back({fields[0], fields[1], fields[2]});
        start = end + 1;
    }
    return result;
}
inline std::vector<std::array<int, 3>> TypedEntries(Runtime& r, int product, const char* getter) {
    auto* row = Row(r, "TDProducts", product);
    return TypedItemCounts(row ? Text(r, Call(r, row, getter, "System.String")) : std::string{});
}
inline std::vector<std::pair<int, int>> ItemCounts(const std::string& text) {
    std::vector<std::pair<int, int>> result;
    for (const auto& entry : TypedItemCounts(text)) result.emplace_back(entry[1], entry[2]);
    return result;
}
inline std::vector<std::pair<int, int>> Entries(Runtime& r, int product, const char* getter) {
    auto* row = Row(r, "TDProducts", product);
    return ItemCounts(row ? Text(r, Call(r, row, getter, "System.String")) : std::string{});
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
inline std::string BuildingName(Runtime& r, const Building& building) {
    try {
        if (building.data) {
            if (auto* cfg = Call(r, building.data, "GetBuildConfig", "Azur.Gameplay.Table.TDHomeBuilding")) {
                if (auto* name = Call(r, cfg, "get_name", "Lens.Gameplay.Modules.BigWorld.Config.LangString")) {
                    const auto text = Text(r, Call(r, name, "get_value", "System.String"));
                    if (!text.empty()) return text;
                }
            }
            if (auto* groupCfg = Call(r, building.data, "GetGroupConfig", "Azur.Gameplay.Table.TDHomeBuildingGroup")) {
                if (auto* name = Call(r, groupCfg, "get_name", "Lens.Gameplay.Modules.BigWorld.Config.LangString")) {
                    const auto text = Text(r, Call(r, name, "get_value", "System.String"));
                    if (!text.empty()) return text;
                }
            }
        }
    } catch (...) {}
    return {};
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
    void Reset() { pending_.reset(); refused_.clear(); collecting_.clear(); }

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
        int sent{}, collected{};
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
        // No stake: the home is not loaded yet, so the bag is not read for cards either.
        TickResult result{0, collected};
        if (kinds.empty() || stakes.empty()) {
            if (!collected) result.wake = home_schedule::Idle();
            return result;
        }
        // Hatching uses the egg's catch card. With none left the game refuses the egg with a message, and
        // every following egg would show it again, so eggs whose card is used up are skipped. The bag is
        // read again every check, so they go out once the player adds cards.
        std::vector<Egg> eggs;
        Object* bag{};
        try {
            eggs = Eggs(r, &result.cardError);
            bag = Bag(r);
        } catch (...) {
            // Collect requests already went out: report them, and the next check reads the eggs again.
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
            return egg.free && !refused_.contains(egg.guid) && std::find(kinds.begin(), kinds.end(), egg.kind) != kinds.end();
        };
        for (const auto& egg : eggs) {
            if (!wanted(egg) || stocked(egg.card)) continue;
            ++result.skipped;
            if (!result.missingCard) result.missingCard = egg.card;
        }
        // One egg at a time, sent once the last one shows on its stake (in the egg list or the stake queue;
        // the egg list syncs first). An egg still not on the stake after confirmWait was refused.
        if (pending_) {
            const auto stake = std::find_if(stakes.begin(), stakes.end(), [&](const Building& b) { return b.guid == pending_->stake; });
            const bool queued = (stake != stakes.end() && static_cast<int>(QueueItems(r, stake->data).size()) > pending_->queued) ||
                std::any_of(eggs.begin(), eggs.end(), [&](const Egg& e) { return e.guid == pending_->egg && e.stake == pending_->stake; });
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
            pending_ = Pending{guid, stake.guid, queued, Clock::now()};
            ++result.sent;
            break;
        }
        if (!result.sent) result.wake = NextWake(r, stakes, now, collect, collected > 0, confirmWait);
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
        int queued{};  // the stake's queue length when the egg was sent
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
    std::map<std::uint64_t, Clock::time_point> collecting_;
};

// ------------------------------------------------------------------------------------------------
// Cooking and goods: buildings that take one order at a time

class Producer {
public:
    bool HasPending() const noexcept { return pending_.has_value(); }
    std::uint32_t PendingBuilding() const noexcept { return pending_ ? pending_->building : 0; }
    void ClearPending() noexcept { pending_.reset(); }
    void Reset() { pending_.reset(); refused_.clear(); smartCooldown_.clear(); collecting_.clear(); }
    int RejectPending() {
        if (!pending_) return 0;
        const int key = pending_->key;
        refused_.insert(key);
        smartCooldown_.erase(key);
        pending_.reset();
        return key;
    }
    [[nodiscard]] bool Refused() const noexcept { return !refused_.empty(); }
    [[nodiscard]] bool RefusedKey(int key) const { return refused_.contains(key); }

    std::vector<Site> Sites(Runtime& r, const std::vector<Building>& buildings) {
        std::vector<Site> result;
        auto* module = Products(r, Store(r));
        const auto now = ServerNow(r);
        for (const auto& building : buildings) {
            const auto queue = mill::Progress(r, building.data, now);
            result.push_back({building.guid, queue.count, MaxQueue(r, module, building.id), queue.left, queue.done,
                              BuildingName(r, building)});
        }
        return result;
    }

    // orders: candidates in priority order, each with the most units wanted now (0 = skip).
    // allowed(building id, recipe): whether a building can make a recipe. cook: ReqCook, else ReqNormalProductStart.
    template<class Allowed>
    OrderResult Tick(Runtime& r, const std::vector<Building>& buildings, const std::vector<std::pair<Order, int>>& orders,
                     Allowed&& allowed, bool cook, bool collect, double confirmWait, bool smart = false,
                     bool autoBatch = false, const std::map<int, BuildingMeta>* meta = nullptr,
                     std::uint32_t reservedBuilding = 0) {
        OrderResult result;
        if (buildings.empty()) { result.outcome = Outcome::NoSite; return result; }
        auto* module = Products(r, Store(r));
        auto* bag = Bag(r);
        const auto now = ServerNow(r);
        if (collect && !(smart && pending_)) result.collected = Collect(r, module, buildings, now, confirmWait);
        // A confirmed or refused order returns first: the caller takes it off the targets before the next order.
        if (pending_) {
            const bool accepted = mill::OrderAccepted(
                r, buildings, pending_->building, smart ? pending_->product : 0,
                pending_->queued, pending_->totalUnits, pending_->queueCount, pending_->units);
            bool stockDropped = false;
            if (smart) {
                for (const auto& mat : pending_->materials) {
                    if (Have(r, bag, mat.item) <= mat.before - std::max(1, mat.per)) {
                        stockDropped = true;
                        break;
                    }
                }
            } else {
                stockDropped = Have(r, bag, pending_->item) < pending_->before;
            }
            if (accepted || stockDropped) {
                result.confirmedKey = pending_->key;
                result.confirmedUnits = pending_->units;
                result.confirmedSite = pending_->siteName;
                pending_.reset();
                result.outcome = Outcome::Wait;
                return result;
            } else if (std::chrono::duration<double>(Clock::now() - pending_->sent).count() < confirmWait) {
                result.outcome = Outcome::Wait;
                return result;
            } else {
                result.refusedKey = pending_->key;
                if (smart) smartCooldown_[pending_->key] = Clock::now() + std::chrono::seconds(60);
                else refused_.insert(pending_->key);
                pending_.reset();
                result.outcome = Outcome::Wait;
                return result;
            }
        }
        if (smart && result.collected) { result.outcome = Outcome::Wait; return result; }
        std::vector<int> queued, maxQueue, loads;
        queued.reserve(buildings.size());
        maxQueue.reserve(buildings.size());
        loads.reserve(buildings.size());
        bool room{};
        for (const auto& building : buildings) {
            const int reserved = (reservedBuilding != 0 && building.guid == reservedBuilding) ? 1 : 0;
            const int mx = MaxQueue(r, module, building.id);
            const int q = mill::QueueAvailable(r, module, building.guid)
                ? static_cast<int>(QueueItems(r, building.data).size()) + reserved
                : mx;
            queued.push_back(q);
            maxQueue.push_back(mx);
            loads.push_back(smart ? mill::Progress(r, building.data, now).left : 0);
            room = room || q < mx;
        }
        // Full: every queue is taken, orders wait. Idle: a queue is free but no order can go now.
        if (!room) {
            result.outcome = Outcome::Full;
            result.wake = mill::NextWake(r, buildings, now, collect, result.collected > 0, confirmWait, collecting_);
            return result;
        }
        const auto steadyNow = Clock::now();
        for (std::size_t index = 0; index < orders.size(); ++index) {
            const auto& [order, wanted] = orders[index];
            if (wanted <= 0 || refused_.contains(order.key) || order.items.empty()) continue;
            if (smart && smartCooldown_.contains(order.key) && steadyNow < smartCooldown_.at(order.key)) continue;
            int bagUnits = wanted;
            for (std::size_t i{}; i < order.items.size(); ++i)
                bagUnits = std::min(bagUnits, order.per[i] > 0 ? Have(r, bag, order.items[i]) / order.per[i] : 0);
            std::int32_t product = order.product;
            const auto limit = r.Value<std::int32_t>(Call(r, module, "GetMaxCanProductNum", "System.Int32", {"System.Int32"}, {&product}));
            const int slotLimit = limit > 0 ? limit : Int(r, Row(r, "TDProducts", product), "get_numberLimit");
            if (bagUnits <= 0 || slotLimit <= 0) continue;

            std::size_t bestIdx = buildings.size();
            int units = std::min(bagUnits, slotLimit);
            if (smart && meta != nullptr) {
                std::vector<SiteCandidate> allAllowed;
                for (std::size_t i{}; i < buildings.size(); ++i) {
                    if (!allowed(buildings[i].id, order.recipe)) continue;
                    const auto mit = meta->find(buildings[i].id);
                    const BuildingMeta m = mit != meta->end() ? mit->second : BuildingMeta{0, 1};
                    allAllowed.push_back({i, m.tier, m.capability, queued[i], maxQueue[i], loads[i]});
                }
                const auto pick = PickSmartSite(allAllowed, bagUnits, slotLimit, autoBatch);
                if (!pick.found) continue;
                bestIdx = pick.index;
                units = pick.units;
            } else if (smart) {
                std::vector<int> eligibleLoads;
                for (std::size_t i{}; i < buildings.size(); ++i) {
                    if (queued[i] >= maxQueue[i] || !allowed(buildings[i].id, order.recipe)) continue;
                    eligibleLoads.push_back(loads[i]);
                    if (bestIdx == buildings.size() ||
                        std::tie(loads[i], queued[i], i) < std::tie(loads[bestIdx], queued[bestIdx], bestIdx)) {
                        bestIdx = i;
                    }
                }
                if (bestIdx == buildings.size()) continue;
                if (autoBatch) units = SmartBatchUnits(bagUnits, slotLimit, eligibleLoads);
            } else {
                for (std::size_t i{}; i < buildings.size(); ++i) {
                    if (queued[i] < maxQueue[i] && allowed(buildings[i].id, order.recipe)) {
                        bestIdx = i;
                        break;
                    }
                }
                if (bestIdx == buildings.size()) continue;
            }
            if (units <= 0) continue;
            const auto& building = buildings[bestIdx];
            const auto before = Have(r, bag, order.items.front());
            const auto totalUnits = mill::TotalQueuedUnits(r, building.data);
            const auto prior = smart ? mill::QueuedUnits(r, building.data, product) : queued[bestIdx];
            std::vector<MaterialCheck> materials;
            materials.reserve(order.items.size());
            for (std::size_t k{}; k < order.items.size(); ++k)
                materials.push_back({order.items[k], k < order.per.size() ? order.per[k] : 1, Have(r, bag, order.items[k])});
            const auto siteName = smart ? BuildingName(r, building) : std::string{};
            Send(r, module, cook, building.guid, order, units);
            pending_ = Pending{order.key, units, order.items.front(), before, building.guid, prior, totalUnits,
                               static_cast<std::int64_t>(queued[bestIdx]), product, siteName, std::move(materials), Clock::now()};
            result.sentIndex = index;
            result.sentKey = order.key;
            result.sentUnits = units;
            result.outcome = Outcome::Sent;
            return result;
        }
        result.outcome = Outcome::Idle;
        result.wake = mill::NextWake(r, buildings, now, collect, result.collected > 0, confirmWait, collecting_);
        return result;
    }

private:
    struct MaterialCheck {
        int item{}, per{}, before{};
    };
    struct Pending {
        int key{}, units{}, item{}, before{};
        std::uint32_t building{};
        std::int64_t queued{}, totalUnits{}, queueCount{};
        int product{};
        std::string siteName;
        std::vector<MaterialCheck> materials;
        Clock::time_point sent;
    };
    static void Send(Runtime& r, Object* module, bool cook, std::uint32_t building, const Order& order, int units) {
        auto guid = building;
        auto recipe = static_cast<std::uint32_t>(order.recipe);
        auto count = static_cast<std::uint32_t>(units);
        if (cook) {
            r.Invoke(r.Method(mill::ProductModule, "ReqCook", "System.Void",
                {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32[]", "System.UInt32[]", "System.Action<System.Int32>"}),
                module, {&guid, &recipe, &count, UIntArray(r, order.items), UIntArray(r, order.per), nullptr});
        } else {
            std::vector<int> selected;
            if (order.selectId > 0) selected.push_back(order.selectId);
            r.Invoke(r.Method(mill::ProductModule, "ReqNormalProductStart", "System.Void",
                {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32[]", "System.Action<System.Int32>"}),
                module, {&guid, &recipe, &count, UIntArray(r, selected), nullptr});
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
    std::map<int, Clock::time_point> smartCooldown_;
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
inline std::vector<CookRecipe> CookRecipes(Runtime& r, const Layout& layout, std::map<int, std::set<int>>& sites,
                                           int onlyRecipe = 0) {
    std::vector<CookRecipe> result;
    sites.clear();
    auto* module = Products(r, Store(r));
    std::set<int> seen;
    for (const auto& pot : CookBuildings(r, layout))
    for (auto* config : PageList(r, module, pot.id, -1)) {
        if (!config || !r.Read<bool>(config, "IsFood", "System.Boolean")) continue;
        CookRecipe recipe;
        recipe.id = r.Read<std::int32_t>(config, "Id", "System.Int32");
        if (onlyRecipe && recipe.id != onlyRecipe) continue;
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
            auto* itemRow = reward.empty() ? nullptr : Row(r, "TDCommonItem", reward.front().first);
            if (!itemRow || Int(r, itemRow, "get_type") != layout.goodsItemType) continue;
            const auto* name = home_names::Shared().Find(home_names::Item, reward.front().first);
            Good good{id, reward.front().first, r.Read<std::int32_t>(config, "PriceChangePercent", "System.Int32"),
                      r.Read<bool>(config, "IsLock", "System.Boolean"),
                      name ? *name : Text(r, r.Read<Object*>(config, "ItemName", "System.String")), {}};
            good.yield = reward.front().second;
            int rarity = 0;
            try {
                if (const auto* getRarity = r.TryMethod(r.Api().v1.il2cpp_object_get_class(itemRow), "get_rarity", "System.Int32"))
                    rarity = r.Value<std::int32_t>(r.Invoke(getRarity, itemRow));
            } catch (...) {}
            if (rarity <= 0) {
                try {
                    if (auto* qualityField = r.TryField(r.Api().v1.il2cpp_object_get_class(config), "Quality", "System.Int32"))
                        rarity = r.Read<std::int32_t>(config, qualityField);
                } catch (...) {}
            }
            good.rarity = std::max(0, rarity);
            std::map<int, int> inputs;
            for (const auto& [item, count] : Entries(r, id, "get_material")) {
                native::Require(item > 0 && count > 0 && count <= INT32_MAX - inputs[item], "Invalid goods material");
                inputs[item] += count;
            }
            for (const auto& [item, count] : inputs)
                good.materials.push_back({item, count, ItemName(r, item), Have(r, bag, item)});
            result.push_back(std::move(good));
        }
    }
    return result;
}

inline std::vector<Building> ProductionBuildings(Runtime& r, const Layout& layout) {
    std::vector<Building> result;
    auto* module = Products(r, Store(r));
    const auto hatch = r.Enum("Protocal.Cs.WorldMapBuildType", "WmbtHatch");
    auto* builds = Call(r, Store(r), "GetBuildDatas",
        "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>");
    for (auto* build : r.Items(builds, 4096)) {
        if (!build) continue;
        if (r.Value<std::int32_t>(Call(r, build, "GetBuildType", "Protocal.Cs.WorldMapBuildType")) == hatch) continue;
        const auto id = static_cast<std::int32_t>(r.Read<std::uint32_t>(build, "buildId", "System.UInt32"));
        auto* row = Row(r, "TDHomeBuildingProduction", id);
        if (!row) continue;
        const auto group = Int(r, row, "get_groupId");
        if (group == layout.cookGroup || group == layout.cookShopGroup) continue;
        if (MaxQueue(r, module, id) <= 0) continue;
        result.push_back({build, r.Read<std::uint32_t>(build, "guid", "System.UInt32"), id});
    }
    const auto tierOf = [&](int id) {
        const auto group = Int(r, Row(r, "TDHomeBuildingProduction", id), "get_groupId");
        if (group == layout.studioGroup) return 2;
        if (group == layout.workbenchGroup) return 1;
        return 0;
    };
    std::sort(result.begin(), result.end(), [&](const Building& a, const Building& b) {
        const int ta = tierOf(a.id);
        const int tb = tierOf(b.id);
        if (ta != tb) return ta < tb;  // dedicated processing (0) < workbench (1) < studio (2)
        return a.guid < b.guid;
    });
    return result;
}

// Detect TDProducts recipes that require player-selected optional/variable materials (e.g. mixed ore smelting),
// which cannot be ordered via ReqNormalProductStart with an empty select-material array.
inline bool HasSelectMaterial(Runtime& r, int productId) {
    auto* row = Row(r, "TDProducts", productId);
    if (!row) return false;
    const auto& api = r.Api();
    auto* cls = api.v1.il2cpp_object_get_class(row);
    void* iter = nullptr;
    while (const auto* method = api.v1.il2cpp_class_get_methods(cls, &iter)) {
        if (api.il2cpp_method_get_class(method) != cls) continue;
        std::uint32_t impl{};
        if (api.v1.il2cpp_method_get_flags(method, &impl) & 0x10U) continue;
        if (api.v1.il2cpp_method_get_param_count(method) != 0) continue;
        const char* rawName = api.v1.il2cpp_method_get_name(method);
        if (!rawName) continue;
        std::string_view mname(rawName);
        if (!mname.starts_with("get_") || mname.ends_with("VStr")) continue;
        std::string lower(mname);
        for (char& c : lower) {
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        }
        if (lower.find("select") == std::string::npos &&
            lower.find("choose") == std::string::npos &&
            lower.find("option") == std::string::npos &&
            lower.find("custom") == std::string::npos)
            continue;
        try {
            const auto retName = r.TypeName(api.v1.il2cpp_method_get_return_type(method));
            Object* val = r.Invoke(method, row);
            if (retName == "System.String") {
                if (!Text(r, val).empty()) return true;
            } else if (retName == "System.Int32") {
                if (val && r.Value<std::int32_t>(val) > 0) return true;
            } else if (retName == "System.Boolean") {
                if (val && r.Value<bool>(val)) return true;
            } else if (retName.starts_with("System.Collections.") || retName.ends_with("[]")) {
                if (val && !r.Items(val, 64).empty()) return true;
            }
        } catch (...) {}
    }
    return false;
}

inline std::string DescribeProductGetters(Runtime& r, int productId) {
    auto* row = Row(r, "TDProducts", productId);
    if (!row) return "row=null";
    const auto& api = r.Api();
    auto* cls = api.v1.il2cpp_object_get_class(row);
    void* iter = nullptr;
    std::string summary;
    while (const auto* method = api.v1.il2cpp_class_get_methods(cls, &iter)) {
        if (api.il2cpp_method_get_class(method) != cls) continue;
        std::uint32_t impl{};
        if (api.v1.il2cpp_method_get_flags(method, &impl) & 0x10U) continue;
        if (api.v1.il2cpp_method_get_param_count(method) != 0) continue;
        const char* rawName = api.v1.il2cpp_method_get_name(method);
        if (!rawName) continue;
        std::string_view mname(rawName);
        if (!mname.starts_with("get_") || mname.ends_with("VStr")) continue;
        std::string entry;
        try {
            const auto retName = r.TypeName(api.v1.il2cpp_method_get_return_type(method));
            Object* val = r.Invoke(method, row);
            if (retName == "System.String") {
                const auto s = Text(r, val);
                if (!s.empty()) entry = std::string(mname.substr(4)) + "=\"" + s + "\"";
            } else if (retName == "System.Int32") {
                const int n = val ? r.Value<std::int32_t>(val) : 0;
                if (n != 0) entry = std::string(mname.substr(4)) + "=" + std::to_string(n);
            } else if (retName == "System.Boolean") {
                if (val && r.Value<bool>(val)) entry = std::string(mname.substr(4)) + "=true";
            } else if (retName.starts_with("System.Collections.") || retName.ends_with("[]")) {
                const auto items = val ? r.Items(val, 64) : std::vector<Object*>{};
                if (!items.empty()) entry = std::string(mname.substr(4)) + "[" + std::to_string(items.size()) + "]";
            }
        } catch (...) {}
        if (!entry.empty()) {
            if (!summary.empty()) summary += ", ";
            summary += entry;
        }
    }
    return summary.empty() ? "none" : summary;
}

// Discover unlocked intermediate craft recipes across placed production buildings reachable from unlocked goods.
// Returns the subset of placed buildings (dedicated sites + workbenches/studios) used by goods or their chain.
inline std::vector<Building> ReadGoodsChain(Runtime& r, const Layout& layout, const std::vector<Good>& goods,
                                            const std::map<int, std::set<int>>& goodsSites,
                                            GoodsChain& chain, std::map<int, std::set<int>>& craftSites,
                                            std::map<int, BuildingMeta>* buildingMeta = nullptr,
                                            const std::set<int>* excludedRecipes = nullptr,
                                            int charcoalSelectId = 0) {
    chain = {};
    craftSites = goodsSites;
    if (buildingMeta) buildingMeta->clear();
    int commonRewardType = 0;
    for (const auto& g : goods) {
        if (g.locked) continue;
        const auto reward = TypedEntries(r, g.id, "get_rewardId");
        if (!reward.empty() && reward.front()[0] > 0) {
            commonRewardType = reward.front()[0];
            break;
        }
    }
    const auto tierOf = [&](int id) {
        const auto group = Int(r, Row(r, "TDHomeBuildingProduction", id), "get_groupId");
        if (group == layout.studioGroup) return 2;
        if (group == layout.workbenchGroup) return 1;
        return 0;
    };
    auto* module = Products(r, Store(r));
    const auto allBuildings = ProductionBuildings(r, layout);
    std::set<int> checkedBuildingIds;
    std::map<int, std::set<int>> allSites;
    std::map<int, std::vector<CraftRecipe>> allByOut;
    std::set<int> seenRecipes;
    for (const auto& b : allBuildings) {
        if (!checkedBuildingIds.insert(b.id).second) continue;
        int unlockedCount = 0;
        for (auto* config : PageList(r, module, b.id, -1)) {
            if (!config || r.Read<bool>(config, "IsFood", "System.Boolean") ||
                r.Read<bool>(config, "IsLock", "System.Boolean"))
                continue;
            ++unlockedCount;
            const int id = r.Read<std::int32_t>(config, "Id", "System.Int32");
            allSites[id].insert(b.id);
            if (!seenRecipes.insert(id).second) continue;
            const auto reward = TypedEntries(r, id, "get_rewardId");
            if (reward.size() != 1) continue;
            const int rewardType = reward.front()[0];
            const int out = reward.front()[1];
            const int yield = reward.front()[2];
            if (out <= 0 || yield <= 0) continue;
            if (commonRewardType > 0 && rewardType != commonRewardType) continue;
            if (!Row(r, "TDCommonItem", out)) continue;
            if (excludedRecipes && excludedRecipes->contains(id)) continue;
            const bool charcoal = id == 301002 && out == 350006;
            if (charcoal ? charcoalSelectId <= 0 : HasSelectMaterial(r, id)) continue;
            std::map<int, int> inputs;
            bool matsOk = true;
            for (const auto& [item, count] : Entries(r, id, "get_material")) {
                if (item <= 0 || count <= 0 || count > INT32_MAX - inputs[item]) { matsOk = false; break; }
                inputs[item] += count;
            }
            if (charcoal && inputs.empty()) inputs.emplace(300000, 1);
            else if (charcoal) continue;
            if (!matsOk || inputs.empty()) continue;
            const auto* name = home_names::Shared().Find(home_names::Item, out);
            std::string label = name ? *name : Text(r, r.Read<Object*>(config, "ItemName", "System.String"));
            if (label.empty()) label = ItemName(r, out);
            CraftRecipe rec{id, out, yield, std::move(label), {}, charcoal ? charcoalSelectId : 0};
            for (const auto& [mi, mp] : inputs) rec.materials.emplace_back(mi, mp);
            allByOut[out].push_back(std::move(rec));
        }
        if (buildingMeta) (*buildingMeta)[b.id] = {tierOf(b.id), std::max(1, unlockedCount)};
    }

    std::queue<int> frontier;
    std::set<int> visitedItems;
    for (const auto& g : goods) {
        if (g.locked) continue;
        for (const auto& m : g.materials) {
            if (m.item > 0 && visitedItems.insert(m.item).second) frontier.push(m.item);
        }
    }
    std::set<int> usedRecipeIds;
    std::set<int> usedBuildingIds;
    while (!frontier.empty()) {
        const int item = frontier.front();
        frontier.pop();
        const auto it = allByOut.find(item);
        if (it == allByOut.end()) continue;
        for (const auto& rec : it->second) {
            if (!usedRecipeIds.insert(rec.id).second) continue;
            chain.recipes.push_back(rec);
            const auto sit = allSites.find(rec.id);
            if (sit != allSites.end()) {
                craftSites[rec.id].insert(sit->second.begin(), sit->second.end());
                usedBuildingIds.insert(sit->second.begin(), sit->second.end());
            }
            for (const auto& [mi, mp] : rec.materials) {
                (void)mp;
                if (mi > 0 && visitedItems.insert(mi).second) frontier.push(mi);
            }
        }
    }
    std::sort(chain.recipes.begin(), chain.recipes.end(), [](const CraftRecipe& a, const CraftRecipe& b) {
        return a.id < b.id;
    });

    const auto isBench = [&](int id) {
        const auto group = Int(r, Row(r, "TDHomeBuildingProduction", id), "get_groupId");
        return group == layout.workbenchGroup || group == layout.studioGroup;
    };
    std::vector<Building> usedBuildings;
    for (const auto& b : allBuildings) {
        if (isBench(b.id) || usedBuildingIds.contains(b.id)) usedBuildings.push_back(b);
    }
    return usedBuildings;
}

inline std::vector<Building> ChainBuildings(Runtime& r, const Layout& layout,
                                            const std::map<int, std::set<int>>& craftSites) {
    std::set<int> activeIds;
    for (const auto& [recId, ids] : craftSites) {
        (void)recId;
        activeIds.insert(ids.begin(), ids.end());
    }
    const auto isBench = [&](int id) {
        const auto group = Int(r, Row(r, "TDHomeBuildingProduction", id), "get_groupId");
        return group == layout.workbenchGroup || group == layout.studioGroup;
    };
    std::vector<Building> result;
    for (const auto& b : ProductionBuildings(r, layout)) {
        if (isBench(b.id) || activeIds.contains(b.id)) result.push_back(b);
    }
    return result;
}

inline std::map<int, int> ComputeFreeBenchCapacity(Runtime& r, const std::vector<Building>& buildings,
                                                   const std::vector<Good>& goods,
                                                   const std::map<int, std::set<int>>& craftSites,
                                                   const std::map<int, BuildingMeta>& meta) {
    std::map<int, int> result;
    if (buildings.empty() || goods.empty()) return result;
    auto* module = Products(r, Store(r));
    std::vector<int> queued, maxQueue;
    queued.reserve(buildings.size());
    maxQueue.reserve(buildings.size());
    for (const auto& b : buildings) {
        queued.push_back(static_cast<int>(QueueItems(r, b.data).size()));
        maxQueue.push_back(MaxQueue(r, module, b.id));
    }
    for (const auto& g : goods) {
        if (g.locked) continue;
        const auto sit = craftSites.find(g.id);
        if (sit == craftSites.end() || sit->second.empty()) {
            result[g.id] = 0;
            continue;
        }
        std::vector<std::pair<std::size_t, BuildingMeta>> allowedList;
        int minTier = INT32_MAX;
        for (std::size_t i = 0; i < buildings.size(); ++i) {
            if (!sit->second.contains(buildings[i].id)) continue;
            const auto mit = meta.find(buildings[i].id);
            const BuildingMeta m = mit != meta.end() ? mit->second : BuildingMeta{0, 1};
            minTier = std::min(minTier, m.tier);
            allowedList.emplace_back(i, m);
        }
        if (allowedList.empty()) {
            result[g.id] = 0;
            continue;
        }
        int minCap = INT32_MAX;
        for (const auto& [idx, m] : allowedList) {
            (void)idx;
            if (m.tier == minTier) minCap = std::min(minCap, m.capability);
        }
        int freeSlots = 0;
        for (const auto& [idx, m] : allowedList) {
            const bool isPrimary = (m.tier == minTier && m.capability == minCap);
            const bool isHigher = (m.tier == minTier && m.capability > minCap) || (minTier == 1 && m.tier == 2);
            if (isPrimary) {
                freeSlots += std::max(0, maxQueue[idx] - queued[idx]);
            } else if (isHigher) {
                const int reserve = (maxQueue[idx] + 1) / 2;
                const int lendCap = maxQueue[idx] - reserve;
                freeSlots += std::max(0, lendCap - queued[idx]);
            }
        }
        std::int32_t product = g.id;
        const auto limit = r.Value<std::int32_t>(Call(r, module, "GetMaxCanProductNum", "System.Int32", {"System.Int32"}, {&product}));
        int slotLimit = limit > 0 ? limit : Int(r, Row(r, "TDProducts", product), "get_numberLimit");
        if (slotLimit <= 0) slotLimit = 99;
        result[g.id] = static_cast<int>(std::min<std::int64_t>(kMaxGoodsPlanUnits, static_cast<std::int64_t>(freeSlots) * slotLimit));
    }
    return result;
}

struct ExchangePrices {
    Object* exchange{};
    const native::MethodInfo* price{};
    std::map<int, int> basePriceByItem;
    bool loadedBase{};

    explicit ExchangePrices(Runtime& r, Object* store) {
        try {
            exchange = Call(r, store, "get_ExchangeModule", "Lens.Gameplay.UI.Home.HomeStoreModule_Exchange");
            auto* info = exchange ? Call(r, exchange, "get_ExchangeInfoData", "Lens.Gameplay.UI.Home.HomeExchangeInfoData") : nullptr;
            if (info && r.Read<bool>(info, "IsValid", "System.Boolean")) {
                const auto* candidate = r.Method(r.Api().v1.il2cpp_object_get_class(exchange), "GetPriceAndStateByProductId",
                    "System.Int32", {"System.Int32", "Lens.Gameplay.UI.Home.HomeStoreModule_Exchange.EExchangePriceState&"});
                auto* stateType = candidate ? r.Api().il2cpp_class_from_type(r.Api().v1.il2cpp_method_get_param(candidate, 1)) : nullptr;
                if (stateType && r.Matches(r.Api().v1.il2cpp_class_get_type(stateType), "@enum32")) price = candidate;
            }
        } catch (...) {}
    }

    int Unit(Runtime& r, int product, int item, int change, bool* estimated = nullptr) {
        if (price) {
            try {
                std::int32_t state{};
                const int value = r.Value<int>(r.Invoke(price, exchange, {&product, &state}));
                if (value > 0) return value;
            } catch (...) {}
            if (!estimated) return 0;
        }
        if (estimated) *estimated = true;
        if (exchange && !loadedBase) {
            loadedBase = true;
            try {
                if (auto* dicField = r.TryField(r.Api().v1.il2cpp_object_get_class(exchange), "type2ItemIdTplDIc",
                        "System.Collections.Generic.Dictionary<System.Int32,System.Collections.Generic.Dictionary<System.Int32,Azur.Gameplay.Table.TDHomeExchangeItem>>")) {
                    if (auto* outer = r.Read<Object*>(exchange, dicField)) {
                        for (auto* inner : r.Items(outer, 64)) {
                            if (!inner) continue;
                            for (auto* tpl : r.Items(inner, 4096)) {
                                if (!tpl) continue;
                                const int itemId = Int(r, tpl, "get_itemId");
                                const int basePrice = Int(r, tpl, "get_price");
                                if (itemId > 0 && basePrice > 0) basePriceByItem[itemId] = basePrice;
                            }
                        }
                    }
                }
            } catch (...) {}
        }
        const auto it = basePriceByItem.find(item);
        if (it == basePriceByItem.end()) return 0;
        return static_cast<int>((static_cast<std::int64_t>(it->second) * std::max(0, 100 + change) + 50) / 100);
    }
};

inline void ReadMarket(Runtime& r, const std::vector<Building>& craftBuildings, std::vector<Good>& goods,
                       GoodsChain& chain, bool running, Clock::time_point& nextBoardRequest) {
    auto* store = Store(r);
    auto* module = Call(r, store, "get_OrderModule", "Lens.Gameplay.UI.Home.HomeStoreModule_Order");
    auto* board = Call(r, module, "get_OrderBoardData", "Lens.Gameplay.UI.Home.HomeExchangeOrderBoardData");
    if (!board || !r.Read<bool>(board, "IsValid", "System.Boolean") ||
        r.Value<bool>(Call(r, board, "get_NeedReqData", "System.Boolean"))) {
        if (running && Clock::now() >= nextBoardRequest &&
            !r.Value<bool>(Call(r, module, "ShouldSkipReqExchangeOrderBoard", "System.Boolean"))) {
            nextBoardRequest = Clock::now() + std::chrono::seconds(30);
            Call(r, module, "ReqExchangeOrderBoard", "System.Void", {"System.Action"}, {nullptr});
        }
        throw std::runtime_error("Order board needs a refresh");
    }
    auto* list = r.Ref(board, "orderList", "System.Collections.Generic.List<Lens.Gameplay.UI.Home.HomeExchangeOrderData>");
    native::Require(list != nullptr, "Order list unavailable");
    std::map<int, int> demand;
    for (auto* order : r.Items(list, 256)) {
        if (!r.Read<int>(order, "orderId", "System.Int32")) continue;
        auto* config = r.FieldBox(order, "config", "Azur.Gameplay.Table.TDHomeExchangeOrder");
        const auto text = Text(r, Call(r, config, "get_orderNeedMaterials", "System.String"));
        const auto needs = ItemCounts(text);
        native::Require(needs.size() == static_cast<std::size_t>(1 + std::count(text.begin(), text.end(), '|')),
                        "Invalid order materials");
        for (const auto& [item, count] : needs) {
            native::Require(item > 0 && count > 0 && count <= INT32_MAX - demand[item], "Invalid order quantity");
            demand[item] += count;
        }
    }
    ExchangePrices prices(r, store);
    auto* bag = Bag(r);
    std::map<int, std::int64_t> queue;
    for (const auto& b : craftBuildings) {
        for (auto* entry : QueueItems(r, b.data)) {
            const int id = static_cast<int>(r.Read<std::uint32_t>(entry, "productId", "System.UInt32"));
            queue[id] += r.Read<std::uint32_t>(entry, "totalCount", "System.UInt32");
            queue[id] += r.Read<std::uint32_t>(entry, "finishCount", "System.UInt32");
        }
    }
    chain.queued.clear();
    chain.stock.clear();
    std::set<int> referencedItems;
    for (const auto& rec : chain.recipes) {
        chain.queued[rec.out] += queue[rec.id] * rec.yield;
        referencedItems.insert(rec.out);
        for (const auto& [mi, mp] : rec.materials) {
            (void)mp;
            referencedItems.insert(mi);
        }
    }
    for (const auto& g : goods)
        for (const auto& m : g.materials) referencedItems.insert(m.item);
    for (const int item : referencedItems)
        chain.stock[item] = std::max(0, Have(r, bag, item) - demand[item]);

    for (auto& g : goods) {
        g.owned = Have(r, bag, g.out);
        g.queued = queue[g.id] * g.yield;
        g.demand = demand[g.out];
        g.sell = 0;
        for (auto& material : g.materials)
            material.have = chain.stock[material.item];
        if (g.locked) continue;
        g.sell = prices.Unit(r, g.id, g.out, g.price);
    }
    FillGoodsCraftable(goods, chain);
}

inline void ReadMarket(Runtime& r, const std::vector<Building>& benches, std::vector<Good>& goods,
                       bool running, Clock::time_point& nextBoardRequest) {
    GoodsChain empty;
    ReadMarket(r, benches, goods, empty, running, nextBoardRequest);
}

// Live queued / ready final outputs across cooking pots and goods benches (excludes intermediates).
inline std::vector<ActiveOutput> ReadActiveOutputs(Runtime& r, const std::vector<Building>& pots,
                                                   const std::vector<CookRecipe>& recipes,
                                                   const std::vector<Building>& benches,
                                                   const std::vector<Good>& goods) {
    std::vector<ActiveOutput> result;
    std::map<int, std::pair<std::string, int>> cookByProduct;
    for (const auto& rec : recipes) {
        const std::string label = rec.name.empty() ? std::to_string(rec.id) : rec.name;
        cookByProduct[rec.id] = {label, 0};
        for (int q = 1; q <= 5; ++q) {
            if (const int prod = CookProduct(r, rec.id, q); prod > 0)
                cookByProduct[prod] = {label, q};
        }
    }
    for (const auto& pot : pots) {
        const std::string site = BuildingName(r, pot);
        for (auto* entry : QueueItems(r, pot.data)) {
            const int productId = static_cast<int>(r.Read<std::uint32_t>(entry, "productId", "System.UInt32"));
            const int left = static_cast<int>(r.Read<std::uint32_t>(entry, "totalCount", "System.UInt32"));
            const int done = static_cast<int>(r.Read<std::uint32_t>(entry, "finishCount", "System.UInt32"));
            if (left + done <= 0) continue;
            const auto it = cookByProduct.find(productId);
            const std::string label = it != cookByProduct.end() ? it->second.first : ItemName(r, productId);
            const int quality = it != cookByProduct.end() ? it->second.second : 0;
            result.push_back({0, quality, label.empty() ? std::to_string(productId) : label, site, left, done});
        }
    }
    std::map<int, const Good*> goodById;
    for (const auto& g : goods) goodById[g.id] = &g;
    for (const auto& bench : benches) {
        const std::string site = BuildingName(r, bench);
        for (auto* entry : QueueItems(r, bench.data)) {
            const int productId = static_cast<int>(r.Read<std::uint32_t>(entry, "productId", "System.UInt32"));
            const int left = static_cast<int>(r.Read<std::uint32_t>(entry, "totalCount", "System.UInt32"));
            const int done = static_cast<int>(r.Read<std::uint32_t>(entry, "finishCount", "System.UInt32"));
            if (left + done <= 0) continue;
            const auto it = goodById.find(productId);
            if (it == goodById.end()) continue;  // skip intermediate items on studio/workbench
            const auto* g = it->second;
            const int yield = std::max(1, g->yield);
            const std::string label = !g->name.empty() ? g->name : ItemName(r, g->out);
            result.push_back({1, 0, label.empty() ? std::to_string(g->out) : label, site, left * yield, done * yield});
        }
    }
    return result;
}
} // namespace cabbird::plugins::workshop
