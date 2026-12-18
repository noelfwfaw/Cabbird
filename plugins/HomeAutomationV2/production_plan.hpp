#pragma once

#include "cook_optimizer.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace cabbird::plugins::production {
using Count = std::int64_t;

// Fallback crop yield per seed when per-seed drop metadata is unavailable.
constexpr int kEstimatedYield = 4;
constexpr int kHutStackCap = 999;
constexpr int kSmallBoboCake = 1051;

struct Seed {
    std::string name;
    int bag{}, hut{}, planted{};
    int growSec{};
    int minYield{kEstimatedYield};
    Count stock() const { return Count(bag) + hut; }
    int yield() const { return minYield > 0 ? minYield : kEstimatedYield; }
};
struct Ingredient {
    int item{};
    std::string name;
    int per{}, stock{}, queued{};
    int seed{}; // No seed for a fixed or unsupported ingredient.
    int raw{}, input{1}, output{1}; // Crops consumed and items produced per mill job.
    int rawItem{}; // Raw crop item ID for mill jobs.
    int group{}, quality{}; // Zero for ingredients excluded from the dish grade.
};
struct Grade {
    int quality{}, owned{}, queued{};
    std::vector<Ingredient> ingredients;
    int product{}, sell{}, yield{1};
    bool estimated{};
};
struct RecipeSnapshot {
    int id{};
    std::string name;
    std::vector<Grade> grades; // Highest first.
};
struct RecipeGoal {
    int recipe{}, target{};
    bool operator==(const RecipeGoal&) const = default;
};
struct HutStack {
    int item{};
    std::uint32_t rawItemId{};
    int count{};
    std::uint64_t guid{};
    std::string name;
};
struct Snapshot {
    std::string hutError, recipeError;
    int growing{}, dry{}, ripe{}, empty{}, unmapped{};
    int hutRewardCount{}, hutExp{};
    bool hutKnown{}, queuesKnown{true};
    bool cropSettingsKnown{}, autoHarvestSeedToPlant{}, chooseMoreStarsSeedToPlant{};
    double cropTimeScale{1.0};
    bool cropTimeScaleKnown{};
    std::map<int, Seed> seeds;
    std::vector<HutStack> hutStacks;
    std::vector<RecipeSnapshot> recipes;
    std::map<int, std::set<int>> cookSites;
    std::vector<std::pair<int, std::string>> unlockedRecipes;
    int Fields() const { return growing + ripe + empty; }
};

struct CookBatch {
    int base{};
    double fraction{}, value{};
    Count units{};
    std::vector<Ingredient> ingredients;
};
struct RecipePlan {
    int id{};
    std::string name;
    int target{};
    Count owned{}, queued{}, shortage{};
    std::map<int, Count> possible, cook, future;
    std::vector<CookBatch> batches;
    bool missingPrice{};
};
struct MaterialDemand {
    int quality{}, item{};
    std::string name;
    Count need{}, stock{}, queued{}, missing{};
    int seed{}, rawItem{};
    Count raw{}, millJobs{};
};
struct Plan {
    int rotation{};
    std::vector<RecipePlan> recipes;
    std::vector<MaterialDemand> demands;
    std::map<int, Count> grind;
    std::map<int, int> sow;
    std::vector<int> order;
    std::map<int, int> targetPlots;
    std::vector<int> targetOrder;
    bool hasSchedule{}, cookLimited{};
};


struct CropDemand {
    Count crops{}, raw{};
    double supply{}, perDish{};
    bool continuous{};
};

// Plant each seed grade independently. Only cooking needs a complete set of ingredients.
inline std::map<int, CropDemand> CropDemands(const Snapshot& data, const std::vector<RecipeGoal>& goals) {
    struct MaterialNeed {
        Count units{}, perDish{};
        const Ingredient* item{};
    };
    std::map<std::pair<int, int>, MaterialNeed> materials;
    std::map<int, CropDemand> crops;
    for (const auto& recipe : data.recipes) {
        const auto goal = std::find_if(goals.begin(), goals.end(), [&](const auto& g) { return g.recipe == recipe.id; });
        if (goal == goals.end()) continue;
        Count left = goal->target;
        for (const auto& grade : recipe.grades) left -= Count(grade.owned) + grade.queued;
        if (goal->target > 0 && left <= 0) continue;
        for (const auto& grade : recipe.grades) {
            for (const auto& item : grade.ingredients) {
                if (item.per <= 0 || item.seed <= 0 || !data.seeds.contains(item.seed)) continue;
                auto& need = materials[{item.seed, item.item}];
                need.item = &item;
                need.perDish += item.per;
                if (goal->target == 0) crops[item.seed].continuous = true;
                else need.units += left * item.per;
            }
        }
    }
    // Count each material's stock once, then convert its remaining orders back to raw crops.
    for (const auto& [key, need] : materials) {
        const auto& item = *need.item;
        auto& crop = crops[item.seed];
        const int input = std::max(1, item.input), output = std::max(1, item.output);
        const Count have = Count(item.stock) + item.queued;
        const Count missing = std::max<Count>(0, need.units - have);
        crop.crops += ((missing + output - 1) / output) * input;
        crop.raw = std::max<Count>(crop.raw, item.raw);
        crop.supply += static_cast<double>(have) * input / output;
        crop.perDish += static_cast<double>(need.perDish) * input / output;
    }
    return crops;
}

// Only ingredients in calculateNeedMaterial contribute to the weighted grade.
// Keep the exact material order returned by GetDefaultGradeMaterials for ReqCook.
inline void AllocateCooking(const Snapshot& data, Plan& plan, bool continuous, std::vector<Count>& remaining,
                            std::map<int, Count>& available,
                            std::map<std::pair<int, int>, MaterialDemand>& demands) {
    struct Candidate {
        std::size_t recipe{};
        int base{};
        double fraction{}, value{};
        std::vector<const Ingredient*> items;
    };
    std::vector<Candidate> options;
    for (std::size_t i = 0; i < data.recipes.size(); ++i) {
        const auto& recipe = data.recipes[i];
        auto& rp = plan.recipes[i];
        if ((rp.target == 0) != continuous || (!continuous && !remaining[i])) continue;
        const Grade* first = nullptr;
        std::map<int, double> prices;
        for (const auto& grade : recipe.grades) {
            if (grade.ingredients.empty()) continue;
            if (!first) first = &grade;
            if (grade.sell > 0) prices[grade.quality] = double(grade.sell) * grade.yield;
            else rp.missingPrice = true;
        }
        if (!first || rp.missingPrice) continue;

        std::vector<std::vector<const Ingredient*>> slots;
        for (const auto& item : first->ingredients) {
            auto& choices = slots.emplace_back();
            if (!item.group) {
                if (item.item > 0 && item.per > 0 && available.contains(item.item) && available.at(item.item) >= item.per)
                    choices.push_back(&item);
            } else {
                for (const auto& grade : recipe.grades) {
                    for (const auto& alt : grade.ingredients) {
                        if (alt.group != item.group || alt.per != item.per || alt.per <= 0 ||
                            alt.item <= 0 || !available.contains(alt.item) || available.at(alt.item) < alt.per)
                            continue;
                        if (std::none_of(choices.begin(), choices.end(), [&](auto* p) { return p->item == alt.item; }))
                            choices.push_back(&alt);
                    }
                }
            }
            if (choices.empty()) break;
        }
        if (slots.back().empty()) continue;
        std::vector<const Ingredient*> picked;
        const auto enumerate = [&](auto&& self, Count stars, Count weight) -> void {
            if (picked.size() < slots.size()) {
                for (const auto* item : slots[picked.size()]) {
                    picked.push_back(item);
                    self(self, stars + Count(item->per) * item->quality, weight + (item->group ? item->per : 0));
                    picked.pop_back();
                }
                return;
            }
            const int base = weight ? static_cast<int>(stars / weight) : first->quality;
            const double fraction = weight ? static_cast<double>(stars % weight) / static_cast<double>(weight) : 0;
            if (!prices.contains(base) || (fraction && !prices.contains(base + 1))) return;
            // Client FoodGradeResult.Fraction is an estimate, not a confirmed upgrade.
            double value = prices.at(base);
            if (fraction) value += (prices.at(base + 1) - value) * fraction;
            options.push_back({i, base, fraction, value, picked});
        };
        enumerate(enumerate, 0, 0);
    }
    if (options.empty()) return;
    std::stable_sort(options.begin(), options.end(), [](const auto& a, const auto& b) {
        if (a.value != b.value) return a.value > b.value;
        return a.fraction < b.fraction;
    });

    std::map<int, std::size_t> rows;
    std::vector<Count> capacity;
    std::vector<cooking::Choice> choices;
    for (const auto& option : options) {
        auto& col = choices.emplace_back();
        col.value = option.value;
        const auto require = [&](int key, Count have, int per) {
            const auto [it, added] = rows.emplace(key, capacity.size());
            if (added) capacity.push_back(have);
            for (auto& [row, units] : col.needs) {
                if (row != it->second) continue;
                units += per;
                return;
            }
            col.needs.emplace_back(it->second, per);
        };
        if (!continuous) require(-plan.recipes[option.recipe].id, remaining[option.recipe], 1);
        for (const auto* item : option.items) require(item->item, available.at(item->item), item->per);
    }
    const auto solution = cooking::Allocate(choices, capacity);
    plan.cookLimited |= solution.limited;
    for (std::size_t j = 0; j < options.size(); ++j) {
        const Count units = solution.units[j];
        if (!units) continue;
        const auto& pick = options[j];
        auto& rp = plan.recipes[pick.recipe];
        if (!continuous) remaining[pick.recipe] -= units;
        rp.cook[pick.base] += units;
        CookBatch batch{pick.base, pick.fraction, pick.value, units, {}};
        for (const auto* item : pick.items) {
            if (auto ait = available.find(item->item); ait != available.end()) ait->second -= units * item->per;
            const int q = item->group ? item->quality : pick.base;
            if (auto dit = demands.find({q, item->item}); dit != demands.end()) dit->second.need += units * item->per;
            batch.ingredients.push_back(*item);
        }
        rp.batches.push_back(std::move(batch));
    }
}

inline Plan Preview(const Snapshot& data, int trees, const std::vector<RecipeGoal>& goals,
                    const std::vector<int>& prioritySeeds, bool prioritize) {
    Plan plan;
    plan.rotation = std::max(0, data.Fields() - trees);
    int slots = plan.rotation;
    const auto assign = [&](int id, int count) {
        if (count <= 0) return;
        if (!plan.sow.contains(id)) plan.order.push_back(id);
        plan.sow[id] += count;
        slots -= count;
    };

    if (prioritize) {
        for (int seedId : prioritySeeds) {
            if (slots <= 0) break;
            const auto it = data.seeds.find(seedId);
            if (it == data.seeds.end()) continue;
            const auto assigned = plan.sow.contains(seedId) ? plan.sow.at(seedId) : 0;
            const auto avail = std::max<Count>(0, it->second.stock() - assigned);
            assign(seedId, static_cast<int>(std::min<Count>(slots, avail)));
        }
    }

    std::map<std::pair<int, std::string>, int> synthKeys;
    int nextSynthKey = -1;
    const auto itemKey = [&](int quality, const Ingredient& item) {
        if (item.item > 0) return item.item;
        const auto k = std::make_pair(quality, item.name);
        if (const auto it = synthKeys.find(k); it != synthKeys.end()) return it->second;
        return synthKeys[k] = nextSynthKey--;
    };

    std::map<int, Count> availDirect, availQueue, origDirect, origQueue;
    std::map<int, Count> usedCrop, committedSeed;
    std::map<std::pair<int, int>, MaterialDemand> demandMap;
    std::map<int, Count> weight;

    for (const auto& recipe : data.recipes) {
        for (const auto& grade : recipe.grades) {
            for (const auto& item : grade.ingredients) {
                const int key = itemKey(grade.quality, item);
                if (!origDirect.contains(key)) {
                    availDirect[key] = item.stock;
                    origDirect[key] = item.stock;
                    availQueue[key] = item.queued;
                    origQueue[key] = item.queued;
                }
                if (item.seed > 0 && data.seeds.contains(item.seed)) {
                    // Milling and cooking draw from the same bag item, including its quality.
                    if (item.rawItem > 0) availDirect.try_emplace(item.rawItem, item.raw);
                    if (!committedSeed.contains(item.seed))
                        committedSeed[item.seed] = plan.sow.contains(item.seed) ? plan.sow.at(item.seed) : 0;
                }
                weight[key] += std::max(1, item.per);
                const int demandGrade = item.group ? item.quality : grade.quality;
                auto& d = demandMap[{demandGrade, key}];
                if (d.name.empty()) {
                    d.quality = demandGrade;
                    d.item = key;
                    d.name = item.name;
                    d.stock = origDirect[key];
                    d.queued = origQueue[key];
                    d.seed = (item.seed > 0 && data.seeds.contains(item.seed)) ? item.seed : 0;
                    d.rawItem = item.rawItem;
                    d.raw = item.raw;
                }
            }
        }
    }

    const auto availCrop = [&](int seedId, Count extraSeeds) -> Count {
        const auto it = data.seeds.find(seedId);
        if (it == data.seeds.end()) return 0;
        const Count used = usedCrop.contains(seedId) ? usedCrop.at(seedId) : 0;
        const Count gross = (Count(it->second.planted) + extraSeeds) * it->second.yield();
        return std::max<Count>(0, gross - used);
    };

    const auto gradePossible = [&](int quality, const Grade& grade) -> Count {
        if (grade.ingredients.empty()) return 0;
        std::map<int, Count> req;
        for (const auto& item : grade.ingredients) {
            if (item.per <= 0) return 0;
            req[itemKey(quality, item)] += item.per;
        }
        Count res = std::numeric_limits<Count>::max();
        for (const auto& [key, per] : req)
            res = std::min(res, availDirect[key] / per);
        return res == std::numeric_limits<Count>::max() ? 0 : res;
    };

    const auto gradeCapacity = [&](int quality, const Grade& grade, int rotation) -> Count {
        if (grade.ingredients.empty()) return 0;
        struct GroupReq {
            Count per{};
            int seed{}, rawItem{};
            int input{1}, output{1};
        };
        std::map<int, GroupReq> req;
        for (const auto& item : grade.ingredients) {
            if (item.per <= 0) return 0;
            const int key = itemKey(quality, item);
            auto& r = req[key];
            r.per += item.per;
            if (item.seed > 0 && data.seeds.contains(item.seed)) {
                r.seed = item.seed;
                r.rawItem = item.rawItem;
                r.input = std::max(1, item.input);
                r.output = std::max(1, item.output);
            }
        }
        Count res = std::numeric_limits<Count>::max();
        std::map<int, Count> crops;
        bool shared = false;
        for (const auto& [key, r] : req) {
            Count sup = availDirect[key] + availQueue[key];
            if (r.seed > 0) {
                const auto& seed = data.seeds.at(r.seed);
                const Count committed = committedSeed.contains(r.seed) ? committedSeed.at(r.seed) : 0;
                const Count extra = rotation > 0 ? std::max<Count>(0, seed.stock() - committed) : 0;
                const Count bag = availDirect[r.rawItem > 0 ? r.rawItem : key];
                const Count supply = bag + availCrop(r.seed, extra);
                if (!crops.emplace(r.seed, supply).second) shared = true;
                sup = (r.rawItem > 0 ? sup : availQueue[key]) + supply / r.input * r.output;
            }
            res = std::min(res, sup / r.per);
        }
        if (!shared) return res;
        // A single dish may require both a raw crop and its milled product.
        Count low = 0;
        while (low < res) {
            const Count n = low + (res - low + 1) / 2;
            auto left = crops;
            bool fits = true;
            for (const auto& [key, r] : req) {
                if (!r.seed) continue;
                const Count ready = availQueue[key] + (r.rawItem > 0 ? availDirect[key] : 0);
                const Count need = std::max<Count>(0, n * r.per - ready);
                left[r.seed] -= (need + r.output - 1) / r.output * r.input;
                if (left[r.seed] < 0) { fits = false; break; }
            }
            if (fits) low = n;
            else res = n - 1;
        }
        return low;
    };

    const auto commitGrade = [&](int quality, const Grade& grade, Count cookPortions, Count futurePortions) {
        if (cookPortions <= 0 && futurePortions <= 0) return;
        for (const auto& item : grade.ingredients)
            availDirect[itemKey(quality, item)] -= cookPortions * item.per;
        for (const auto& item : grade.ingredients) {
            const int key = itemKey(quality, item);
            Count futNeed = futurePortions * item.per;
            if (futNeed > 0) {
                const Count takeDirect = std::min(availDirect[key], futNeed);
                availDirect[key] -= takeDirect;
                futNeed -= takeDirect;
                const Count takeQueue = std::min(availQueue[key], futNeed);
                availQueue[key] -= takeQueue;
                futNeed -= takeQueue;
                if (futNeed > 0 && item.seed > 0 && data.seeds.contains(item.seed)) {
                    const int out = std::max(1, item.output);
                    const int in = std::max(1, item.input);
                    const Count jobs = (futNeed + out - 1) / out;
                    const Count millNow = item.rawItem > 0 ? std::min(availDirect[item.rawItem] / in, jobs) : 0;
                    usedCrop[item.seed] += (jobs - millNow) * in;
                    if (millNow > 0) {
                        plan.grind[item.seed] += millNow;
                        demandMap[{item.group ? item.quality : quality, key}].millJobs += millNow;
                        availDirect[item.rawItem] -= millNow * in;
                    }
                }
            }
            demandMap[{item.group ? item.quality : quality, key}].need += (cookPortions + futurePortions) * item.per;
        }
    };

    const auto allocateGradeSlots = [&](const Grade& grade, Count portions) {
        if (slots <= 0 || portions <= 0) return;
        for (; slots > 0;) {
            int choice{};
            Count maxDeficit = 0;
            for (const auto& item : grade.ingredients) {
                if (item.seed <= 0 || !data.seeds.contains(item.seed)) continue;
                const auto& seed = data.seeds.at(item.seed);
                const int assigned = plan.sow.contains(item.seed) ? plan.sow.at(item.seed) : 0;
                if (assigned >= seed.stock()) continue;
                const Count gross = (Count(seed.planted) + assigned) * seed.yield();
                const Count used = usedCrop.contains(item.seed) ? usedCrop.at(item.seed) : 0;
                const Count deficit = used - gross;
                if (deficit > maxDeficit) {
                    maxDeficit = deficit;
                    choice = item.seed;
                }
            }
            if (!choice) break;
            assign(choice, 1);
            committedSeed[choice] = std::max<Count>(committedSeed[choice], plan.sow[choice]);
        }
    };

    const auto findGoalTarget = [&](int recipeId) {
        for (const auto& g : goals)
            if (g.recipe == recipeId) return std::max(0, g.target);
        return 0;
    };

    plan.recipes.resize(data.recipes.size());
    std::vector<Count> remaining(data.recipes.size(), 0);
    for (std::size_t i = 0; i < data.recipes.size(); ++i) {
        const auto& r = data.recipes[i];
        auto& rp = plan.recipes[i];
        rp.id = r.id;
        rp.name = r.name;
        rp.target = findGoalTarget(r.id);
        for (const auto& g : r.grades) {
            rp.owned += g.owned;
            rp.queued += g.queued;
        }
        rp.shortage = rp.target > 0 ? std::max<Count>(0, rp.target - rp.owned - rp.queued) : 0;
        remaining[i] = rp.shortage;
    }

    const auto findGrade = [](const RecipeSnapshot& r, int q) -> const Grade* {
        for (const auto& g : r.grades)
            if (g.quality == q) return &g;
        return nullptr;
    };

    for (std::size_t i = 0; i < data.recipes.size(); ++i)
        for (const auto& grade : data.recipes[i].grades)
            plan.recipes[i].possible[grade.quality] = gradePossible(grade.quality, grade);

    AllocateCooking(data, plan, false, remaining, availDirect, demandMap);
    for (int q = 5; q >= 1; --q) {
        // Reserve outstanding finite goals, including milling, before continuous cooking.
        for (std::size_t i = 0; i < data.recipes.size(); ++i) {
            auto& rp = plan.recipes[i];
            if (rp.target <= 0) continue;
            const auto* grade = findGrade(data.recipes[i], q);
            if (!grade) continue;
            const Count possible = gradePossible(q, *grade);
            rp.cook.try_emplace(q, 0);
            if (remaining[i] <= 0 || grade->ingredients.empty()) {
                rp.future[q] = 0;
                continue;
            }
            const Count capacity = gradeCapacity(q, *grade, plan.rotation);
            const Count portions = std::min(remaining[i], capacity);
            const Count cook = std::min(portions, possible);
            const Count future = portions - cook;
            rp.cook[q] += cook;
            if (cook) rp.batches.push_back({q, 0, 0, cook, grade->ingredients});
            rp.future[q] = future;
            remaining[i] -= portions;
            commitGrade(q, *grade, cook, future);
            allocateGradeSlots(*grade, portions);
        }
    }

    AllocateCooking(data, plan, true, remaining, availDirect, demandMap);
    for (int q = 5; q >= 1; --q) {
        // Keep fair sharing for unpriced recipes and future production.
        std::vector<std::size_t> contIndices;
        for (std::size_t i = 0; i < data.recipes.size(); ++i) {
            if (plan.recipes[i].target != 0) continue;
            const auto* grade = findGrade(data.recipes[i], q);
            if (!grade) continue;
            plan.recipes[i].cook.try_emplace(q, 0);
            plan.recipes[i].future[q] = 0;
            if (!grade->ingredients.empty()) contIndices.push_back(i);
        }
        if (contIndices.empty()) continue;

        // 2a. Fairly allocate immediate cook portions
        for (;;) {
            std::vector<std::size_t> active;
            Count minCan = std::numeric_limits<Count>::max();
            for (std::size_t idx : contIndices) {
                const auto* grade = findGrade(data.recipes[idx], q);
                if (!plan.recipes[idx].missingPrice) continue;
                const Count can = gradePossible(q, *grade);
                if (can > 0) {
                    active.push_back(idx);
                    minCan = std::min(minCan, can);
                }
            }
            if (active.empty()) break;
            const Count step = std::max<Count>(1, minCan / static_cast<Count>(active.size()));
            bool progressed = false;
            for (std::size_t idx : active) {
                const auto* grade = findGrade(data.recipes[idx], q);
                const Count take = std::min(step, gradePossible(q, *grade));
                if (take <= 0) continue;
                plan.recipes[idx].cook[q] += take;
                commitGrade(q, *grade, take, 0);
                progressed = true;
            }
            if (!progressed) break;
        }

        for (std::size_t idx : contIndices) {
            auto& rp = plan.recipes[idx];
            if (rp.missingPrice && rp.cook[q])
                rp.batches.push_back({q, 0, 0, rp.cook[q], findGrade(data.recipes[idx], q)->ingredients});
        }

        // 2b. Fairly allocate future portions
        for (;;) {
            std::vector<std::size_t> active;
            Count minCap = std::numeric_limits<Count>::max();
            for (std::size_t idx : contIndices) {
                const auto* grade = findGrade(data.recipes[idx], q);
                const Count cap = gradeCapacity(q, *grade, plan.rotation);
                if (cap > 0) {
                    active.push_back(idx);
                    minCap = std::min(minCap, cap);
                }
            }
            if (active.empty()) break;
            const Count step = std::max<Count>(1, minCap / static_cast<Count>(active.size()));
            bool progressed = false;
            for (std::size_t idx : active) {
                const auto* grade = findGrade(data.recipes[idx], q);
                const Count take = std::min(step, gradeCapacity(q, *grade, plan.rotation));
                if (take <= 0) continue;
                plan.recipes[idx].future[q] += take;
                commitGrade(q, *grade, 0, take);
                progressed = true;
            }
            if (!progressed) break;
        }

        // Allocate slots for continuous grades that consumed seeds
        for (;;) {
            int choice{};
            Count maxDeficit = 0;
            for (std::size_t idx : contIndices) {
                const auto* grade = findGrade(data.recipes[idx], q);
                for (const auto& item : grade->ingredients) {
                    if (item.seed <= 0 || !data.seeds.contains(item.seed)) continue;
                    const auto& seed = data.seeds.at(item.seed);
                    const int assigned = plan.sow.contains(item.seed) ? plan.sow.at(item.seed) : 0;
                    if (assigned >= seed.stock()) continue;
                    const Count gross = (Count(seed.planted) + assigned) * seed.yield();
                    const Count used = usedCrop.contains(item.seed) ? usedCrop.at(item.seed) : 0;
                    const Count deficit = used - gross;
                    if (deficit > maxDeficit) {
                        maxDeficit = deficit;
                        choice = item.seed;
                    }
                }
            }
            if (!choice || slots <= 0) break;
            assign(choice, 1);
            committedSeed[choice] = std::max<Count>(committedSeed[choice], plan.sow[choice]);
        }
    }

    // Phase D: Spare plots build balanced reserves across all selected ingredients.
    while (slots > 0) {
        int choice{};
        double lowestRatio = std::numeric_limits<double>::max();
        for (const auto& recipe : data.recipes) {
            for (const auto& grade : recipe.grades) {
                for (const auto& item : grade.ingredients) {
                    if (item.seed <= 0 || !data.seeds.contains(item.seed)) continue;
                    const auto& seed = data.seeds.at(item.seed);
                    const int assigned = plan.sow.contains(item.seed) ? plan.sow.at(item.seed) : 0;
                    if (assigned >= seed.stock()) continue;
                    const int key = itemKey(grade.quality, item);
                    const Count raw = item.rawItem > 0 ? availDirect[item.rawItem] : 0;
                    const Count sup = availDirect[key] + availQueue[key] +
                                      (raw + availCrop(item.seed, assigned)) / std::max(1, item.input) * std::max(1, item.output);
                    const double w = static_cast<double>(std::max<Count>(1, weight[key]));
                    const double ratio = static_cast<double>(sup) / w;
                    if (ratio < lowestRatio) {
                        lowestRatio = ratio;
                        choice = item.seed;
                    }
                }
            }
        }
        if (!choice) break;
        assign(choice, 1);
    }

    for (auto& [k, d] : demandMap) {
        d.missing = std::max<Count>(0, d.need - d.stock - d.queued);
        plan.demands.push_back(std::move(d));
    }
    std::sort(plan.demands.begin(), plan.demands.end(), [](const MaterialDemand& a, const MaterialDemand& b) {
        if (a.quality != b.quality) return a.quality > b.quality;
        if (a.missing != b.missing) return a.missing > b.missing;
        if (a.need != b.need) return a.need > b.need;
        return a.name < b.name;
    });

    // Growth-time-aware steady-state + JIT + LPT online scheduling when growSec data is present.
    const bool hasGrowTimes = std::any_of(data.seeds.begin(), data.seeds.end(),
                                          [](const auto& kv) { return kv.second.growSec > 0; });
    if (hasGrowTimes && plan.rotation > 0) {
        plan.sow.clear();
        plan.order.clear();
        plan.targetPlots.clear();
        plan.targetOrder.clear();

        int remPlots = plan.rotation;
        if (prioritize) {
            for (int seedId : prioritySeeds) {
                if (remPlots <= 0 || plan.targetOrder.size() >= 11) break;
                if (!data.seeds.contains(seedId) || plan.targetPlots.contains(seedId)) continue;
                const auto& s = data.seeds.at(seedId);
                if (s.planted <= 0 && s.stock() <= 0) continue;
                const int wantPlots = static_cast<int>(std::min<Count>(remPlots, Count(s.planted) + s.stock()));
                const int sowAmt = static_cast<int>(std::min<Count>(plan.rotation, s.stock()));
                if (wantPlots > 0) {
                    plan.targetPlots[seedId] = wantPlots;
                    plan.targetOrder.push_back(seedId);
                    remPlots -= wantPlots;
                }
                if (sowAmt > 0) {
                    plan.sow[seedId] = sowAmt;
                    plan.order.push_back(seedId);
                }
            }
        }

        if (remPlots > 0 && plan.targetOrder.size() < 11) {
            const auto demand = CropDemands(data, goals);
            int horizonSec = 60;
            for (const auto& [id, crop] : demand)
                horizonSec = std::max(horizonSec, data.seeds.at(id).growSec);

            std::map<int, int> recPlots;
            while (remPlots > 0) {
                int choice{};
                double lowestRatio = std::numeric_limits<double>::max();
                for (const auto& [id, crop] : demand) {
                    if (plan.targetPlots.contains(id)) continue;
                    const auto& seed = data.seeds.at(id);
                    const int assigned = recPlots.contains(id) ? recPlots.at(id) : 0;
                    if (!assigned && plan.targetOrder.size() + recPlots.size() >= 11) continue;
                    if (assigned >= seed.planted + seed.stock()) continue;
                    if (!crop.continuous && crop.raw + Count(assigned) * seed.yield() >= crop.crops) continue;
                    const double cycles = seed.growSec > 0 ? static_cast<double>(horizonSec) / seed.growSec : 1.0;
                    const double ratio = (crop.supply + crop.raw + assigned * cycles * seed.yield()) / crop.perDish;
                    if (ratio < lowestRatio) {
                        lowestRatio = ratio;
                        choice = id;
                    }
                }
                if (!choice) break;
                ++recPlots[choice];
                --remPlots;
            }

            std::vector<int> chosen;
            chosen.reserve(recPlots.size());
            for (const auto& [seedId, cnt] : recPlots)
                if (cnt > 0) chosen.push_back(seedId);
            std::sort(chosen.begin(), chosen.end(), [&](int a, int b) {
                const int ga = data.seeds.at(a).growSec;
                const int gb = data.seeds.at(b).growSec;
                if (ga != gb) return ga > gb;
                if (recPlots.at(a) != recPlots.at(b)) return recPlots.at(a) > recPlots.at(b);
                return a < b;
            });
            for (int seedId : chosen) {
                const int tp = recPlots.at(seedId);
                plan.targetPlots[seedId] = tp;
                plan.targetOrder.push_back(seedId);
                const auto& seed = data.seeds.at(seedId);
                const int need = std::max(0, tp - seed.planted);
                const int sowAmt = static_cast<int>(std::min<Count>({Count(need), seed.stock(), Count(kHutStackCap)}));
                if (sowAmt > 0) {
                    plan.sow[seedId] = sowAmt;
                    plan.order.push_back(seedId);
                }
            }
        }
        plan.hasSchedule = !plan.targetOrder.empty();
    }

    return plan;
}

struct OfflinePlan {
    int rotation{}, hours{}, rounds{};
    Count totalPlotSec{}, usedPlotSec{}, coveredSec{}, budget{}, totalAssigned{};
    std::map<int, int> sow;
    std::vector<int> order;

    Plan AsPlan() const {
        Plan out;
        out.rotation = rotation;
        out.sow = sow;
        out.order = order;
        return out;
    }
};

inline OfflinePlan PlanOffline(const Snapshot& data, int trees, const std::vector<RecipeGoal>& goals,
                               const std::vector<int>& prioritySeeds, int hours, int cycleMin = 15) {
    OfflinePlan out;
    const int fields = data.Fields();
    out.rotation = std::max(0, fields - std::clamp(trees, 0, fields));
    out.hours = std::clamp(hours, 1, 48);
    const int fallbackSec = std::clamp(cycleMin, 1, 240) * 60;
    out.rounds = std::max(1, (out.hours * 3600 + fallbackSec - 1) / fallbackSec);
    out.budget = Count(out.rotation) * out.rounds;
    out.totalPlotSec = Count(out.rotation) * out.hours * 3600;
    if (out.totalPlotSec <= 0) return out;

    const auto seedSec = [&](int seedId) -> Count {
        const auto it = data.seeds.find(seedId);
        return (it != data.seeds.end() && it->second.growSec > 0) ? it->second.growSec : fallbackSec;
    };

    Count remainingPlotSec = out.totalPlotSec;
    const auto assign = [&](int seedId, Count count) -> Count {
        const auto it = data.seeds.find(seedId);
        if (it == data.seeds.end() || remainingPlotSec <= 0) return 0;
        const Count cur = out.sow.contains(seedId) ? out.sow.at(seedId) : 0;
        if (cur == 0 && out.order.size() >= 11) return 0;
        const Count sec = seedSec(seedId);
        const Count maxByTime = (remainingPlotSec + sec - 1) / sec;
        const Count cap = std::min<Count>(kHutStackCap, it->second.stock());
        const Count take = std::min({count, maxByTime, std::max<Count>(0, cap - cur)});
        if (take <= 0) return 0;
        if (cur == 0) out.order.push_back(seedId);
        out.sow[seedId] = static_cast<int>(cur + take);
        out.totalAssigned += take;
        out.usedPlotSec += take * sec;
        remainingPlotSec = std::max<Count>(0, remainingPlotSec - take * sec);
        return take;
    };

    // 1. Priority seeds first, up to plot-seconds budget, stack cap (999), and 11 hut slots.
    for (int seedId : prioritySeeds) {
        if (remainingPlotSec <= 0 || out.order.size() >= 11) break;
        if (out.sow.contains(seedId)) continue;
        assign(seedId, kHutStackCap);
    }
    if (remainingPlotSec <= 0) {
        out.coveredSec = out.usedPlotSec / out.rotation;
        return out;
    }

    const auto demand = CropDemands(data, goals);
    while (remainingPlotSec > 0) {
        int choice{};
        double lowestRatio = std::numeric_limits<double>::max();
        for (const auto& [id, crop] : demand) {
            const auto& seed = data.seeds.at(id);
            const int assigned = out.sow.contains(id) ? out.sow.at(id) : 0;
            if (!assigned && out.order.size() >= 11) continue;
            if (assigned >= std::min<Count>(kHutStackCap, seed.stock())) continue;
            const Count available = crop.raw + (Count(seed.planted) + assigned) * seed.yield();
            if (!crop.continuous && available >= crop.crops) continue;
            const double ratio = (crop.supply + available) / crop.perDish;
            if (ratio < lowestRatio) {
                lowestRatio = ratio;
                choice = id;
            }
        }
        if (!choice) break;
        if (assign(choice, 1) <= 0) break;
    }

    // Sort non-priority seeds by LPT (slowest growth duration first), keeping priority seeds in front.
    const auto isPriority = [&](int id) {
        return std::find(prioritySeeds.begin(), prioritySeeds.end(), id) != prioritySeeds.end();
    };
    std::vector<int> sortedOrder;
    sortedOrder.reserve(out.order.size());
    for (int id : out.order)
        if (isPriority(id)) sortedOrder.push_back(id);
    std::vector<int> recipeOrder;
    for (int id : out.order)
        if (!isPriority(id)) recipeOrder.push_back(id);
    std::sort(recipeOrder.begin(), recipeOrder.end(), [&](int a, int b) {
        const int ga = data.seeds.contains(a) ? data.seeds.at(a).growSec : 0;
        const int gb = data.seeds.contains(b) ? data.seeds.at(b).growSec : 0;
        if (ga != gb) return ga > gb;
        const int sa = out.sow.contains(a) ? out.sow.at(a) : 0;
        const int sb = out.sow.contains(b) ? out.sow.at(b) : 0;
        if (sa != sb) return sa > sb;
        return a < b;
    });
    sortedOrder.insert(sortedOrder.end(), recipeOrder.begin(), recipeOrder.end());
    out.order = std::move(sortedOrder);

    out.coveredSec = out.usedPlotSec / out.rotation;
    return out;
}

enum class HutAction { None, Wait, KeepPriority, Separate };

enum class HutOpKind { None, Wait, Withdraw, Deposit, Swap };

struct HutOp {
    HutOpKind kind{HutOpKind::None};
    int seed{};
    std::uint32_t rawItemId{};
    int count{};
    std::uint64_t guid{};
    std::string name;
    std::uint64_t guid2{};
};

inline HutOp NextHutStep(const Snapshot& data, const Plan& plan, const std::vector<int>& prioritySeeds,
                           bool topUpExisting = false) {
    if (!data.hutKnown) return {};
    constexpr int kHutHysteresis = 2;
    constexpr int kIdleRank = 1000;

    std::vector<int> plannedQueue;
    std::map<int, int> rank;
    for (std::size_t i = 0; i < plan.order.size() && plannedQueue.size() < 11; ++i) {
        const int id = plan.order[i];
        if (!data.seeds.contains(id) || !plan.sow.contains(id)) continue;
        rank[id] = static_cast<int>(plannedQueue.size());
        plannedQueue.push_back(id);
    }

    std::set<int> hysteresisSeeds;
    if (plan.hasSchedule && !topUpExisting) {
        for (const auto& [seedId, tp] : plan.targetPlots) {
            if (tp > 0 && data.seeds.contains(seedId)) hysteresisSeeds.insert(seedId);
        }
        const std::size_t recipeCount = std::min(data.recipes.size(), plan.recipes.size());
        for (std::size_t i = 0; i < recipeCount; ++i) {
            const auto& rp = plan.recipes[i];
            if (rp.target > 0 && rp.shortage <= 0) continue;
            for (const auto& grade : data.recipes[i].grades) {
                for (const auto& item : grade.ingredients) {
                    if (item.seed > 0 && data.seeds.contains(item.seed)) hysteresisSeeds.insert(item.seed);
                }
            }
        }
    }

    if (plannedQueue.empty() && !plan.hasSchedule) return {};

    const auto isPriority = [&](int id) {
        return std::find(prioritySeeds.begin(), prioritySeeds.end(), id) != prioritySeeds.end();
    };
    const auto allowed = [&](int id) -> int {
        const int target = plan.sow.contains(id) ? plan.sow.at(id) : 0;
        if (rank.contains(id) && isPriority(id)) {
            return std::max(target, data.seeds.contains(id) ? data.seeds.at(id).hut : 0);
        }
        if (plan.hasSchedule && !topUpExisting && (rank.contains(id) || hysteresisSeeds.contains(id))) {
            return target + kHutHysteresis;
        }
        return rank.contains(id) ? target : 0;
    };

    // 1. Withdraw unplanned or over-limit stacks.
    for (const auto& stack : data.hutStacks) {
        if (stack.count <= 0) continue;
        const bool keepable = rank.contains(stack.item) || hysteresisSeeds.contains(stack.item);
        const int hutQty = data.seeds.contains(stack.item) ? data.seeds.at(stack.item).hut : stack.count;
        if (!keepable || hutQty > allowed(stack.item))
            return {HutOpKind::Withdraw, stack.item, stack.rawItemId, stack.count, stack.guid, stack.name, 0};
    }

    if (plannedQueue.empty()) {
        if (!data.hutStacks.empty()) {
            const auto& front = data.hutStacks.front();
            return {HutOpKind::Wait, front.item, front.rawItemId, front.count, 0, front.name, 0};
        }
        return {};
    }

    // The hut consumes stacks while a swap is in flight. Online, only move explicit priorities.
    // New deposits still follow the crop plan, and offline staging keeps its fixed order.
    const auto stackRank = [&](int id) -> int {
        if (!topUpExisting && !isPriority(id)) return kIdleRank;
        return rank.contains(id) ? rank.at(id) : kIdleRank;
    };
    for (std::size_t i = 0; i < data.hutStacks.size(); ++i) {
        if (data.hutStacks[i].count <= 0) continue;
        const int idI = data.hutStacks[i].item;
        if (!rank.contains(idI) && !hysteresisSeeds.contains(idI)) continue;
        const int rankI = stackRank(idI);
        int bestRank = rankI;
        std::size_t bestJ = i;
        for (std::size_t j = i + 1; j < data.hutStacks.size(); ++j) {
            if (data.hutStacks[j].count <= 0) continue;
            const int idJ = data.hutStacks[j].item;
            if (!rank.contains(idJ) && !hysteresisSeeds.contains(idJ)) continue;
            const int rankJ = stackRank(idJ);
            if (rankJ < bestRank) {
                bestRank = rankJ;
                bestJ = j;
            }
        }
        if (bestJ != i && data.hutStacks[i].guid != 0 && data.hutStacks[bestJ].guid != 0 &&
            data.hutStacks[i].guid != data.hutStacks[bestJ].guid) {
            return {HutOpKind::Swap, data.hutStacks[bestJ].item, 0, 0, data.hutStacks[i].guid,
                    data.hutStacks[bestJ].name, data.hutStacks[bestJ].guid};
        }
    }

    // 3. Deposit missing (or under-target when topping up or continuous priority) planned stacks in priority order.
    for (int seedId : plannedQueue) {
        const auto& seed = data.seeds.at(seedId);
        const bool pri = isPriority(seedId);
        const int target = (!topUpExisting && pri)
                               ? kHutStackCap
                               : std::min(plan.sow.at(seedId), kHutStackCap);
        if (seed.hut > 0) {
            if ((!topUpExisting && !pri) || seed.hut >= target) continue;
            const int amount = static_cast<int>(std::min<Count>(target - seed.hut, seed.bag));
            if (amount > 0) {
                std::uint64_t targetGuid = 0;
                std::uint32_t rawId = static_cast<std::uint32_t>(seedId);
                for (const auto& st : data.hutStacks) {
                    if (st.item != seedId || st.guid == 0) continue;
                    if (!targetGuid || st.count < kHutStackCap) {
                        targetGuid = st.guid;
                        if (st.rawItemId) rawId = st.rawItemId;
                        if (st.count < kHutStackCap) break;
                    }
                }
                return {HutOpKind::Deposit, seedId, rawId, amount, targetGuid, seed.name, 0};
            }
        } else {
            if (data.hutStacks.size() >= 11) continue;
            const int amount = static_cast<int>(std::min<Count>(target, seed.bag));
            if (amount > 0)
                return {HutOpKind::Deposit, seedId, static_cast<std::uint32_t>(seedId), amount, 0, seed.name, 0};
        }
    }

    // 4. Planned queue is already in place; wait for consumption.
    if (!data.hutStacks.empty()) {
        const auto& front = data.hutStacks.front();
        return {HutOpKind::Wait, front.item, front.rawItemId, front.count, 0, front.name, 0};
    }
    return {};
}

inline HutAction ClassifyHut(const Snapshot& data, const Plan& plan, const std::vector<int>& prioritySeeds) {
    const auto op = NextHutStep(data, plan, prioritySeeds);
    if (op.kind == HutOpKind::None) return HutAction::None;
    if (op.kind == HutOpKind::Wait) return HutAction::Wait;
    if (!plan.order.empty()) {
        const int first = plan.order.front();
        const bool isPriority = std::find(prioritySeeds.begin(), prioritySeeds.end(), first) != prioritySeeds.end();
        if (isPriority && data.seeds.contains(first) && data.seeds.at(first).hut > 0)
            return HutAction::KeepPriority;
    }
    return HutAction::Separate;
}
} // namespace cabbird::plugins::production
