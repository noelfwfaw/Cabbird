#pragma once

// Workshop tab: hatches eggs of the chosen kinds, cooks dishes and crafts goods for the trading post.
// - Hatching keeps every hatch stake queue full with eggs of the chosen kinds (locked eggs are kept) and
//   collects finished hatches until stopped.
// - Cooking orders a number of dishes per recipe. Materials keep one quality (the game's own default set
//   for the chosen quality) unless the recipe has its own quality per material group.
// - Goods: a number per good, or each good whose price rises today; raw materials are not goods.
// The game work lives in workshop_native.hpp.
// Runs still going when the game closes are saved with what they have left and picked up in the next session.
// Bind in Load, Draw in Render, Update and Cleanup in Game, Stop in Lifecycle.
#include "workshop_native.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/il2cpp.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cabbird::plugins::workshop {
using namespace std::chrono_literals;
using sdk::Localizer;
using sdk::StringView;

struct GroupQuality {
    int group{}, quality{};
    bool operator==(const GroupQuality&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(GroupQuality, group, quality)
struct CookJob {
    int recipe{}, quality{1}, units{};
    int custom{0};                       // use the per-group qualities below
    std::vector<GroupQuality> groups;
    bool operator==(const CookJob&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(CookJob, recipe, quality, units, custom, groups)
struct GoodsJob {
    int recipe{}, units{};
    bool operator==(const GoodsJob&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(GoodsJob, recipe, units)

// Kept apart from the settings so a saved run never changes what the player set.
struct Resume {
    int enabled{1};
    int hatch{0}, cook{0}, goods{0};
    std::vector<GoodsJob> cookLeft, goodsLeft;  // recipe and units each run still had to order
    std::vector<int> rising;                     // rising mode: the rising goods the goods left belong to
    bool operator==(const Resume&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Resume, enabled, hatch, cook, goods, cookLeft, goodsLeft, rising)

struct Settings {
    std::vector<int> eggKinds;  // in priority order
    int hatchCollect{1};
    std::vector<CookJob> cook;
    int cookCollect{1};
    int goodsMode{0};  // 0 manual targets, 1 every good whose price rises today
    std::vector<GoodsJob> goods;
    int risingUnits{10};
    int goodsCollect{1};
    float interval{2.f};     // seconds between two checks
    float confirmWait{5.f};  // seconds a request may take before it counts as refused
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, eggKinds, hatchCollect, cook, cookCollect, goodsMode, goods,
                                                risingUnits, goodsCollect, interval, confirmWait)

class Panel final {
    static constexpr std::size_t kLogLines = 80;
    static constexpr std::size_t kMaximumEntries = 256;
    static constexpr std::int64_t kMaximumId = 99999999, kMaximumUnits = 100000;
    static constexpr int kQualities = 5;
    struct Range2 { float low, high; };
    static constexpr Range2 kInterval{1.f, 30.f}, kConfirmWait{2.f, 30.f};

    enum class Kind { StartHatch, StopHatch, StartCook, StopCook, StartGoods, StopGoods, Refresh, ScanCook, Options };
    struct Command {
        Kind kind{};
        Settings settings;
        int detail{};  // Refresh: the cooking recipe whose materials are shown
        bool resumed{};  // Start: picked up from the last session
    };
    struct Home { bool seen{}, waiting{}; };  // a run's sites: worked with once; gone now, waiting for the home to load
    struct Shared {
        bool hatching{}, cooking{}, crafting{};
        std::vector<Stake> stakes;
        std::vector<EggKind> kinds;
        std::vector<CookRecipe> recipes;
        std::vector<Site> pots;
        std::map<int, int> cookPossible;  // recipe -> units the stock allows with the job's materials
        std::map<int, std::array<int, kQualities>> cookScan;  // recipe -> units per quality, -1 = no such quality
        int detail{};
        std::vector<Material> detailMaterials;
        std::vector<Good> goods;
        std::vector<Site> benches;
        std::map<int, int> cookLeft, goodsLeft;
        std::uint64_t hatched{}, cooked{}, crafted{}, collected{};
        int cardSkipped{};  // wanted eggs skipped for lack of catch cards at the last check
        std::string error;
        std::deque<std::string> log;
        std::uint64_t version{};
    };

public:
    CabbirdStatusV1 Bind(const CabbirdHostApiV1* host, const Localizer& text, const CabbirdCoreServiceV1* core) {
        text_ = &text;
        core_ = core;
        const auto status = config_.Bind(host, "home-automation-workshop", Schema());
        if (!Succeeded(status)) return status;
        try {
            if (const auto json = config_.Read()) {
                auto loaded = json->get<Settings>();
                if (Valid(loaded)) settings_ = std::move(loaded);
            }
        } catch (...) {
            Log("invalid saved workshop settings; using defaults");
        }
        const auto resume = resume_.Bind(host, "home-automation-workshop-resume", ResumeSchema());
        if (!Succeeded(resume)) return resume;
        try {
            if (const auto json = resume_.Read()) Restore(json->get<Resume>());
        } catch (...) {
            Log("invalid saved workshop runs; not picking them up");
        }
        const auto profile = sdk::LoadProfile(sdk::Host(host), "compatibility.profile.json",
            {"ap", "GameAssembly.dll", "il2cpp", "cabbird.home.v2"});
        if (profile) {
            try {
                const auto& value = profile.value();
                const auto read = [&](const char* key) { return static_cast<std::int32_t>(value.Value(key, INT32_MAX)); };
                layout_ = {read("cookGroupId"), read("cookShopGroupId"), read("workbenchGroupId"), read("studioGroupId"),
                           read("goodsTabId"), read("goodsItemType")};
            } catch (const std::exception& error) { layoutError_ = error.what(); }
        } else layoutError_ = profile.error();
        return sdk::Ok();
    }

    // Game domain.
    void Update(const CabbirdIl2CppServiceV2* il2cpp) {
        {
            std::scoped_lock guard(lock_);
            work_.insert(work_.end(), inbox_.begin(), inbox_.end());
            inbox_.clear();
        }
        // A layout error keeps the last session's runs for a build that can read the home.
        const bool resume = !resumed_.empty() && layoutError_.empty();
        if (work_.empty() && !resume && !(Running() && Clock::now() >= nextTick_)) return;
        static_cast<void>(il2cpp->with_runtime_v2(il2cpp->user, Work, this));
        std::scoped_lock guard(lock_);
        status_ = local_;
    }
    void Cleanup() {
        hatching_ = cooking_ = crafting_ = false;
        work_.clear();
        hatchery_.Reset();
        cook_.Reset();
        goods_.Reset();
        local_.hatching = local_.cooking = local_.crafting = false;
        local_.cardSkipped = 0;
        ++local_.version;
        std::scoped_lock guard(lock_);
        inbox_.clear();
        status_ = local_;
    }

    // Render domain.
    void Draw(const CabbirdUiServiceV1* ui) {
        if (!ui->begin_tab_bar || !ui->end_tab_bar || !ui->begin_tab_item || !ui->end_tab_item || !ui->begin_table ||
            !ui->table_next_row || !ui->table_next_column || !ui->end_table || !ui->begin_child || !ui->end_child ||
            !ui->button || !ui->button_enabled || !ui->checkbox || !ui->input_uint32 || !ui->same_line ||
            !ui->separator || !ui->set_next_item_width || !ui->slider_float || !ui->text || !ui->text_wrapped)
            return;
        ui_ = ui;
        Exchange();
        const auto before = settings_;
        DrawContent();
        if (settings_ == before) return;
        if (!Valid(settings_)) {
            settings_ = before;
            return;
        }
        if (!config_.Queue(Json(settings_))) Log("workshop settings could not be queued for saving");
        // A running task picks up collect toggles, interval and confirm wait now, even if the tab closes next.
        Send(Kind::Options);
        Exchange();
    }

    // Lifecycle domain.
    bool Stop() {
        const bool settings = config_.Stop();
        return resume_.Stop() && settings;
    }

private:
    static Json IntegerSchema(std::int64_t low, std::int64_t high) {
        return {{"type", "integer"}, {"minimum", low}, {"maximum", high}};
    }
    static Json ListSchema(const Json& items) { return {{"type", "array"}, {"maxItems", kMaximumEntries}, {"items", items}}; }
    static Json Schema() {
        const auto id = IntegerSchema(1, kMaximumId);
        const auto group = ObjectSchema({{"group", id}, {"quality", IntegerSchema(1, kQualities)}});
        const auto cook = ObjectSchema({{"recipe", id}, {"quality", IntegerSchema(1, kQualities)},
            {"units", IntegerSchema(0, kMaximumUnits)}, {"custom", ToggleSchema()}, {"groups", ListSchema(group)}});
        const auto goods = ObjectSchema({{"recipe", id}, {"units", IntegerSchema(0, kMaximumUnits)}});
        return ObjectSchema({{"eggKinds", ListSchema(id)}, {"hatchCollect", ToggleSchema()},
                             {"cook", ListSchema(cook)}, {"cookCollect", ToggleSchema()},
                             {"goodsMode", IntegerSchema(0, 1)}, {"goods", ListSchema(goods)},
                             {"risingUnits", IntegerSchema(1, kMaximumUnits)}, {"goodsCollect", ToggleSchema()},
                             {"interval", NumberSchema(kInterval.low, kInterval.high)},
                             {"confirmWait", NumberSchema(kConfirmWait.low, kConfirmWait.high)}});
    }
    static Json ResumeSchema() {
        const auto left = ObjectSchema({{"recipe", IntegerSchema(1, kMaximumId)}, {"units", IntegerSchema(1, kMaximumUnits)}});
        return ObjectSchema({{"enabled", ToggleSchema()}, {"hatch", ToggleSchema()}, {"cook", ToggleSchema()},
                             {"goods", ToggleSchema()}, {"cookLeft", ListSchema(left)}, {"goodsLeft", ListSchema(left)},
                             {"rising", ListSchema(IntegerSchema(1, kMaximumId))}});
    }
    // Load: turns the saved runs into starts with the targets they had left.
    void Restore(const Resume& saved) {
        resumeSaved_ = saved;
        resumeEnabled_.store(saved.enabled != 0);
        if (!saved.enabled) return;
        const auto left = [](const std::vector<GoodsJob>& jobs, int recipe) {
            const auto it = std::find_if(jobs.begin(), jobs.end(), [&](const GoodsJob& e) { return e.recipe == recipe; });
            return it == jobs.end() ? 0 : it->units;
        };
        auto run = settings_;
        for (auto& job : run.cook) job.units = left(saved.cookLeft, job.recipe);
        if (run.goodsMode == 0)
            for (auto& job : run.goods) job.units = left(saved.goodsLeft, job.recipe);
        if (!Valid(run)) return;
        const auto any = [](const auto& jobs) {
            return std::any_of(jobs.begin(), jobs.end(), [](const auto& e) { return e.units > 0; });
        };
        // With nothing left to order, a run that collects still has products to pick up.
        if (saved.hatch && !run.eggKinds.empty()) resumed_.push_back({Kind::StartHatch, run, 0, true});
        if (saved.cook && (any(run.cook) || run.cookCollect)) resumed_.push_back({Kind::StartCook, run, 0, true});
        if (saved.goods && (run.goodsMode == 1 || any(run.goods) || run.goodsCollect))
            resumed_.push_back({Kind::StartGoods, run, 0, true});
        if (saved.goods && run.goodsMode == 1) {
            std::map<int, int> goodsLeft;
            for (const auto& job : saved.goodsLeft) goodsLeft[job.recipe] = job.units;
            risingResume_.emplace(std::set<int>(saved.rising.begin(), saved.rising.end()), std::move(goodsLeft));
        }
    }
    // What the runs still going when the game closes need; written from Game whenever it changes.
    void SaveResume() {
        if (!resumed_.empty()) return;  // the last session's runs are not picked up yet: keep them
        const bool enabled = resumeEnabled_.load();
        Resume state{enabled ? 1 : 0, enabled && hatching_, enabled && cooking_, enabled && crafting_, {}, {}, {}};
        const auto list = [](const std::map<int, int>& left, std::vector<GoodsJob>& out) {
            for (const auto& [recipe, units] : left)
                if (units > 0 && out.size() < kMaximumEntries)
                    out.push_back({recipe, static_cast<int>(std::min<std::int64_t>(units, kMaximumUnits))});
        };
        if (state.cook) list(local_.cookLeft, state.cookLeft);
        if (state.goods) list(local_.goodsLeft, state.goodsLeft);
        if (state.goods && goodsRun_.goodsMode == 1) state.rising.assign(rising_.begin(), rising_.end());
        if (state == resumeSaved_) return;
        if (resume_.Queue(Json(state))) resumeSaved_ = std::move(state);
        else Log("workshop runs could not be queued for saving");
    }
    // A site this run already worked with is gone only while the home loads again (a new login).
    bool WaitForHome(Home& home) {
        if (!home.seen || !resumeEnabled_.load()) return false;
        if (!home.waiting) Note(T("workshop.log.wait_home", "Waiting for the home to load"));
        home.waiting = true;
        return true;
    }
    static bool Valid(const Settings& s) {
        const auto id = [](int value) { return value >= 1 && value <= kMaximumId; };
        const auto quality = [](int value) { return value >= 1 && value <= kQualities; };
        const auto units = [](int value) { return value >= 0 && value <= kMaximumUnits; };
        return s.eggKinds.size() <= kMaximumEntries && std::all_of(s.eggKinds.begin(), s.eggKinds.end(), id) &&
               s.cook.size() <= kMaximumEntries &&
               std::all_of(s.cook.begin(), s.cook.end(), [&](const CookJob& job) {
                   return id(job.recipe) && quality(job.quality) && units(job.units) && Toggle(job.custom) &&
                          job.groups.size() <= kMaximumEntries &&
                          std::all_of(job.groups.begin(), job.groups.end(),
                                      [&](const GroupQuality& g) { return id(g.group) && quality(g.quality); });
               }) &&
               s.goods.size() <= kMaximumEntries &&
               std::all_of(s.goods.begin(), s.goods.end(), [&](const GoodsJob& job) { return id(job.recipe) && units(job.units); }) &&
               (s.goodsMode == 0 || s.goodsMode == 1) && s.risingUnits >= 1 && s.risingUnits <= kMaximumUnits &&
               Toggle(s.hatchCollect) && Toggle(s.cookCollect) && Toggle(s.goodsCollect) &&
               Range(s.interval, kInterval.low, kInterval.high) && Range(s.confirmWait, kConfirmWait.low, kConfirmWait.high);
    }

    std::string T(std::string_view key, std::string_view english) const { return text_->Text(key, english); }
    std::string F(std::string_view key, std::string_view english, std::initializer_list<std::string_view> arguments) const {
        return text_->Format(key, english, std::span<const std::string_view>(arguments.begin(), arguments.size()));
    }
    void Log(std::string_view message, CabbirdCoreLogLevelV1 level = CABBIRD_CORE_LOG_LEVEL_V1_WARNING) const noexcept {
        if (!core_ || !core_->log) return;
        try {
            const auto line = "HomeAutomation: " + std::string(message);
            core_->log(core_->user, level, StringView(line));
        } catch (...) {}
    }
    static std::string Label(int id, const std::string& name) { return name.empty() ? std::to_string(id) : name; }
    // Distinct egg kinds can share a localized name. Only qualify rows that would look identical.
    static void DistinguishEggNames(std::vector<EggKind>& kinds) {
        std::map<std::string, int> counts;
        for (const auto& kind : kinds) ++counts[kind.name];
        for (auto& kind : kinds)
            if (!kind.name.empty() && counts.at(kind.name) > 1)
                kind.name += " (" + std::to_string(kind.id) + ")";
    }
    static const CookJob* FindCook(const Settings& s, int recipe) {
        const auto it = std::find_if(s.cook.begin(), s.cook.end(), [&](const CookJob& job) { return job.recipe == recipe; });
        return it == s.cook.end() ? nullptr : &*it;
    }
    // null when the list is full: the setting would no longer pass the schema.
    static CookJob* EditCook(Settings& s, int recipe) {
        auto it = std::find_if(s.cook.begin(), s.cook.end(), [&](const CookJob& job) { return job.recipe == recipe; });
        if (it != s.cook.end()) return &*it;
        if (s.cook.size() >= kMaximumEntries) return nullptr;
        s.cook.push_back({recipe, 1, 0, 0, {}});
        return &s.cook.back();
    }
    static std::map<int, int> Overrides(const CookJob& job) {
        std::map<int, int> result;
        if (job.custom)
            for (const auto& group : job.groups) result[group.group] = group.quality;
        return result;
    }
    bool Running() const { return hatching_ || cooking_ || crafting_; }

    // ------------------------------------------------------------------------------------------
    // Game domain

    void Note(std::string line) {
        const auto now = std::time(nullptr);
        std::tm local{};
        char stamp[16]{};
        if (localtime_s(&local, &now) == 0 && std::strftime(stamp, sizeof(stamp), "%H:%M:%S  ", &local) > 0)
            line.insert(0, stamp);
        local_.log.push_back(std::move(line));
        while (local_.log.size() > kLogLines) local_.log.pop_front();
    }
    std::string RecipeName(int recipe) const {
        for (const auto& entry : local_.recipes) if (entry.id == recipe) return Label(recipe, entry.name);
        return std::to_string(recipe);
    }
    std::string GoodName(int recipe) const {
        for (const auto& entry : local_.goods) if (entry.id == recipe) return Label(recipe, entry.name);
        return std::to_string(recipe);
    }
    void Refresh(Runtime& r, int detail, const Settings& settings) {
        local_.stakes = hatchery_.Stakes(r);
        local_.kinds = hatchery_.Kinds(r);
        DistinguishEggNames(local_.kinds);
        local_.recipes = CookRecipes(r, layout_, cookSites_);
        local_.pots = cook_.Sites(r, CookBuildings(r, layout_));
        local_.goods = Goods(r, layout_, goodsSites_);
        local_.benches = goods_.Sites(r, GoodsBuildings(r, layout_));
        local_.cookPossible.clear();
        local_.detail = detail;
        local_.detailMaterials.clear();
        for (const auto& recipe : local_.recipes) {
            const auto* job = FindCook(settings, recipe.id);
            if (recipe.id != detail && (!job || job->units <= 0)) continue;
            const auto materials = CookMaterials(r, recipe, job ? job->quality : 1, job ? Overrides(*job) : std::map<int, int>{});
            int possible = materials.empty() ? 0 : INT32_MAX;
            for (const auto& material : materials) possible = std::min(possible, material.per > 0 ? material.have / material.per : 0);
            local_.cookPossible[recipe.id] = possible;
            if (recipe.id == detail) local_.detailMaterials = materials;
        }
    }

    struct Messages {
        const char *noSiteKey, *noSite, *sentKey, *sent, *refusedKey, *refused, *doneKey, *done, *shortKey, *shortage;
    };
    static constexpr Messages kCookMessages{
        "workshop.log.cook_no_site", "Cooking stopped: no cooking pot in the home",
        "workshop.log.cooked", "Cooking {0} x{1}", "workshop.log.cook_refused", "{0} was not taken, skipped this run",
        "workshop.log.cook_done", "Cooking finished: every target is done",
        "workshop.log.cook_short", "Cooking stopped: not enough materials for the remaining targets"};
    static constexpr Messages kGoodsMessages{
        "workshop.log.goods_no_site", "Goods stopped: no workbench or studio in the home",
        "workshop.log.crafted", "Crafting {0} x{1}", "workshop.log.goods_refused", "{0} was not taken, skipped this run",
        "workshop.log.goods_done", "Goods finished: every target is done",
        "workshop.log.goods_short", "Goods stopped: not enough materials for the remaining targets"};

    // Units of every unlocked recipe the stock allows at each quality with same-quality materials.
    void ScanCook(Runtime& r) {
        local_.cookScan.clear();
        for (const auto& recipe : local_.recipes) {
            if (recipe.locked) continue;
            auto& row = local_.cookScan[recipe.id];
            for (int quality = 1; quality <= kQualities; ++quality) {
                row[quality - 1] = -1;
                if (!CookProduct(r, recipe.id, quality)) continue;
                const auto materials = CookMaterials(r, recipe, quality, {});
                int possible = materials.empty() ? 0 : INT32_MAX;
                for (const auto& material : materials) possible = std::min(possible, material.per > 0 ? material.have / material.per : 0);
                row[quality - 1] = possible;
            }
        }
    }

    std::optional<home_schedule::Wake> TickHatch(Runtime& r) {
        const auto [sent, collected, cancelled, skipped, missingCard, cardError, wake] =
            hatchery_.Tick(r, hatchRun_.eggKinds, settingsSeen_.hatchCollect != 0, settingsSeen_.confirmWait);
        if (!cardError.empty() && !hatchCardWarned_) {
            hatchCardWarned_ = true;
            Log("catch cards unreadable, hatching without the card check: " + cardError);
        }
        local_.hatched += static_cast<std::uint64_t>(sent);
        local_.collected += static_cast<std::uint64_t>(collected);
        if (sent > 0) Note(F("workshop.log.hatch_sent", "Queued {0} eggs", {std::to_string(sent)}));
        if (collected > 0) Note(F("workshop.log.hatch_collected", "Collected {0} hatches", {std::to_string(collected)}));
        if (cancelled > 0)
            Note(F("workshop.log.hatch_cancelled", "Detected {0} manually canceled eggs. They will not be queued again this run",
                {std::to_string(cancelled)}));
        // Eggs without cards are skipped and the run goes on collecting; they go out once cards are added.
        // Counted only with the home loaded, and logged once each time skipping starts, not every check.
        if (!local_.stakes.empty()) {
            if (skipped > 0 && local_.cardSkipped == 0) {
                Note(F("workshop.hatch.card_skipped", "{0} eggs skipped for lack of catch cards. Change the default capture card",
                    {std::to_string(skipped)}));
                Log("skipping " + std::to_string(skipped) + " eggs: no catch card " + std::to_string(missingCard) + " left",
                    CABBIRD_CORE_LOG_LEVEL_V1_INFO);
            }
            local_.cardSkipped = skipped;
            hatchHome_ = {true, false};
        } else if (!WaitForHome(hatchHome_)) {
            hatching_ = false;
            Note(T("workshop.log.no_stake", "Hatching stopped: no hatch stake in the home"));
        }
        if (!hatching_ || hatchHome_.waiting) return std::nullopt;
        return wake;
    }

    std::optional<home_schedule::Wake> TickCook(Runtime& r) {
        std::vector<std::pair<Order, int>> orders;
        for (const auto& job : cookRun_.cook) {
            const auto left = local_.cookLeft.find(job.recipe);
            if (left == local_.cookLeft.end()) continue;
            const auto recipe = std::find_if(local_.recipes.begin(), local_.recipes.end(), [&](const CookRecipe& e) { return e.id == job.recipe; });
            if (recipe == local_.recipes.end() || recipe->locked) continue;
            const auto product = CookProduct(r, job.recipe, job.quality);
            if (!product) continue;
            Order order{job.recipe, job.recipe, product, {}, {}};
            for (const auto& material : CookMaterials(r, *recipe, job.quality, Overrides(job))) {
                order.items.push_back(material.item);
                order.per.push_back(material.per);
            }
            orders.emplace_back(std::move(order), left->second);
        }
        const auto result = cook_.Tick(r, CookBuildings(r, layout_), orders,
            [&](int building, int recipe) { return cookSites_[recipe].contains(building); }, true, settingsSeen_.cookCollect != 0,
            settingsSeen_.confirmWait);
        Account(result, local_.cookLeft, local_.cooked, cooking_, cookHome_, false, local_.pots, settingsSeen_.cookCollect != 0,
            [&](int key) { return RecipeName(key); }, kCookMessages);
        if (!cooking_ || cookHome_.waiting) return std::nullopt;
        return result.wake;
    }

    std::optional<home_schedule::Wake> TickGoods(Runtime& r) {
        if (goodsRun_.goodsMode == 1) {
            std::set<int> rising;
            for (const auto& good : local_.goods) if (good.price > 0 && !good.locked) rising.insert(good.id);
            // An empty list is a home not loaded yet, not a day without rising goods.
            if (!local_.goods.empty() && rising != rising_) {
                rising_ = rising;
                local_.goodsLeft.clear();
                goods_.Reset();
                for (const auto id : rising) local_.goodsLeft[id] = goodsRun_.risingUnits;
                std::string names;
                for (const auto id : rising) names += (names.empty() ? "" : ", ") + GoodName(id);
                Note(F("workshop.log.rising", "Rising today: {0}", {names.empty() ? "-" : names}));
            }
        }
        std::vector<std::pair<Order, int>> orders;
        for (const auto& [recipe, left] : local_.goodsLeft) {
            const auto good = std::find_if(local_.goods.begin(), local_.goods.end(), [&](const Good& e) { return e.id == recipe; });
            if (good == local_.goods.end() || good->locked) continue;
            Order order{recipe, recipe, recipe, {}, {}};
            for (const auto& material : good->materials) {
                order.items.push_back(material.item);
                order.per.push_back(material.per);
            }
            orders.emplace_back(std::move(order), left);
        }
        const auto result = goods_.Tick(r, GoodsBuildings(r, layout_), orders,
            [&](int building, int recipe) { return goodsSites_[recipe].contains(building); }, false, settingsSeen_.goodsCollect != 0,
            settingsSeen_.confirmWait);
        // The rising mode keeps running for the next day's goods.
        Account(result, local_.goodsLeft, local_.crafted, crafting_, goodsHome_, goodsRun_.goodsMode == 1, local_.benches,
            settingsSeen_.goodsCollect != 0, [&](int key) { return GoodName(key); }, kGoodsMessages);
        if (!crafting_ || goodsHome_.waiting) return std::nullopt;
        return result.wake;
    }

    // Applies one order tick to a cooking or goods run and stops it when it is done or stuck (endless: never).
    template<class Name>
    void Account(const OrderResult& result, std::map<int, int>& left, std::uint64_t& ordered, bool& running, Home& home, bool endless,
                 const std::vector<Site>& sites, bool collect, Name&& name, const Messages& m) {
        local_.collected += static_cast<std::uint64_t>(std::max(0, result.collected));
        if (result.outcome == Outcome::NoSite) {
            if (WaitForHome(home)) return;
            running = false;
            Note(T(m.noSiteKey, m.noSite));
            return;
        }
        home = {true, false};
        if (const int key = result.confirmedKey; key > 0) {
            ordered += static_cast<std::uint64_t>(std::max(0, result.confirmedUnits));
            if (auto it = left.find(key); it != left.end() && (it->second -= result.confirmedUnits) <= 0) left.erase(it);
            Note(F(m.sentKey, m.sent, {name(key), std::to_string(result.confirmedUnits)}));
        }
        if (const int key = result.refusedKey; key > 0) Note(F(m.refusedKey, m.refused, {name(key)}));
        // Full with no target left: the queues may only hold finished products nobody collects.
        if (result.outcome != Outcome::Idle && !(result.outcome == Outcome::Full && left.empty())) return;
        int busy = 0;
        for (const auto& site : sites) busy += site.left + (collect ? site.done : 0);
        if (busy > 0 || endless) return;
        running = false;
        Note(left.empty() ? T(m.doneKey, m.done) : T(m.shortKey, m.shortage));
    }

    void Execute(Runtime& r, const Command& command) {
        switch (command.kind) {
        case Kind::StartHatch:
            hatchRun_ = settingsSeen_ = command.settings;
            hatchery_.Begin();
            local_.cardSkipped = 0;
            hatchCardWarned_ = false;
            nextTick_ = {};
            hatching_ = true;
            hatchHome_ = {command.resumed, false};
            Note(command.resumed ? T("workshop.log.hatch_resumed", "Hatching picked up from the last session")
                                 : T("workshop.log.hatch_start", "Hatching started"));
            break;
        case Kind::StopHatch:
            if (hatching_) Note(T("workshop.log.hatch_stop", "Hatching stopped"));
            hatching_ = false;
            local_.cardSkipped = 0;
            break;
        case Kind::StartCook:
            cookRun_ = settingsSeen_ = command.settings;
            cook_.Reset();
            nextTick_ = {};
            local_.cookLeft.clear();
            for (const auto& job : cookRun_.cook) if (job.units > 0) local_.cookLeft[job.recipe] = job.units;
            cooking_ = true;
            cookHome_ = {command.resumed, false};
            Note(command.resumed ? T("workshop.log.cook_resumed", "Cooking picked up from the last session")
                                 : T("workshop.log.cook_start", "Cooking started"));
            break;
        case Kind::StopCook:
            if (cooking_) Note(T("workshop.log.cook_stop", "Cooking stopped"));
            cooking_ = false;
            break;
        case Kind::StartGoods:
            goodsRun_ = settingsSeen_ = command.settings;
            goods_.Reset();
            nextTick_ = {};
            rising_.clear();
            local_.goodsLeft.clear();
            if (goodsRun_.goodsMode == 0)
                for (const auto& job : goodsRun_.goods) if (job.units > 0) local_.goodsLeft[job.recipe] = job.units;
            if (command.resumed && risingResume_) {
                // While today's rising goods are the same, only what was left of them is ordered.
                rising_ = std::move(risingResume_->first);
                local_.goodsLeft = std::move(risingResume_->second);
            }
            risingResume_.reset();
            crafting_ = true;
            goodsHome_ = {command.resumed, false};
            if (command.resumed) Note(T("workshop.log.goods_resumed", "Goods picked up from the last session"));
            else Note(goodsRun_.goodsMode == 0 ? T("workshop.log.goods_start", "Goods started: manual targets")
                                          : T("workshop.log.goods_rising", "Goods started: today's rising goods"));
            break;
        case Kind::StopGoods:
            if (crafting_) Note(T("workshop.log.goods_stop", "Goods stopped"));
            crafting_ = false;
            break;
        case Kind::ScanCook:
            ScanCook(r);
            break;
        case Kind::Refresh:
            settingsSeen_ = command.settings;
            Refresh(r, command.detail, command.settings);
            break;
        case Kind::Options:
            settingsSeen_ = command.settings;
            // A shorter interval applies from now instead of after the tick already planned.
            if (Running())
                nextTick_ = std::min(nextTick_, Clock::now() +
                    std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(settingsSeen_.interval)));
            break;
        }
    }
    static CabbirdStatusV1 CABBIRD_CALL Work(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
        auto& p = *static_cast<Panel*>(raw);
        try {
            if (!api || api->struct_size < sizeof(*api) || api->api_version != 2) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
            Runtime runtime(*api, &p.metadata_);
            const auto now = Clock::now();
            // Ahead of the layout check: unticking resume is saved even while the layout data is broken.
            if (!p.resumed_.empty() && !p.resumeEnabled_.load()) {
                p.resumed_.clear();
                p.risingResume_.reset();
            }
            try {
                native::Require(p.layoutError_.empty(), p.layoutError_);
                if (!p.resumed_.empty()) {
                    // Ahead of anything the player asked meanwhile, so a start or stop of theirs still wins.
                    p.work_.insert(p.work_.begin(), p.resumed_.begin(), p.resumed_.end());
                    p.resumed_.clear();
                }
                // One by one: a failed refresh must not drop a stop queued behind it.
                std::exception_ptr failed;
                for (const auto& command : p.work_)
                    try { p.Execute(runtime, command); } catch (...) { if (!failed) failed = std::current_exception(); }
                if (failed) std::rethrow_exception(failed);
                if (p.Running() && now >= p.nextTick_) {
                    // Collect toggles, interval and confirm wait follow the latest settings; targets stay as started.
                    p.nextTick_ = now + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(p.settingsSeen_.interval));
                    p.Refresh(runtime, p.local_.detail, p.settingsSeen_);
                    double pause = std::numeric_limits<double>::infinity();
                    const auto observe = [&](const std::optional<home_schedule::Wake>& wake) {
                        if (wake) pause = std::min(pause, home_schedule::PauseSeconds(*wake, p.settingsSeen_.interval));
                    };
                    if (p.hatching_) observe(p.TickHatch(runtime));
                    if (p.cooking_) observe(p.TickCook(runtime));
                    if (p.crafting_) observe(p.TickGoods(runtime));
                    if (p.Running() && std::isfinite(pause))
                        p.nextTick_ = Clock::now() +
                            std::chrono::milliseconds(static_cast<long long>(pause * 1000.0 + 0.5));
                    // Every running task waits for the home: look again in a while, not every interval.
                    if (p.Running() && (!p.hatching_ || p.hatchHome_.waiting) && (!p.cooking_ || p.cookHome_.waiting) &&
                        (!p.crafting_ || p.goodsHome_.waiting))
                        p.nextTick_ = std::max(p.nextTick_, now + 10s);
                }
                p.local_.error.clear();
            } catch (const std::exception& error) {
                if (p.local_.error != error.what()) p.Log(error.what());
                p.local_.error = error.what();
                if (p.Running()) p.nextTick_ = now + 3s;
            }
            p.work_.clear();
            p.local_.hatching = p.hatching_;
            p.local_.cooking = p.cooking_;
            p.local_.crafting = p.crafting_;
            p.SaveResume();
            ++p.local_.version;
            return sdk::Ok();
        } catch (...) {
            p.work_.clear();
            return Status(CABBIRD_STATUS_V1_FAILED);
        }
    }

    // ------------------------------------------------------------------------------------------
    // Render domain

    void Send(Kind kind) { outbox_.push_back({kind, settings_, detail_, false}); }
    void Exchange() {
        std::unique_lock guard(lock_, std::try_to_lock);
        if (!guard) return;
        inbox_.insert(inbox_.end(), outbox_.begin(), outbox_.end());
        outbox_.clear();
        if (status_.version != shown_.version) shown_ = status_;
    }
    void Text(const std::string& text) { ui_->text(ui_->user, StringView(text)); }
    void Wrapped(const std::string& text) { ui_->text_wrapped(ui_->user, StringView(text)); }
    void SameLine() { ui_->same_line(ui_->user, 0, -1); }
    bool Button(const std::string& label, bool enabled = true) {
        return ui_->button_enabled(ui_->user, StringView(label), 0, 0, enabled) != 0;
    }
    bool Selected(const std::string& label, bool selected) {
        return ui_->button_selected ? ui_->button_selected(ui_->user, StringView(label), 0, 0, selected, 1) != 0
                                    : ui_->button(ui_->user, StringView((selected ? "> " : "") + label), 0, 0) != 0;
    }
    void Check(const std::string& label, int& value) { ui_->checkbox(ui_->user, StringView(label), &value); }
    bool Column() { return ui_->table_next_column(ui_->user) != 0; }
    static std::string Price(int percent) {
        return percent > 0 ? "+" + std::to_string(percent) + "%" : percent < 0 ? std::to_string(percent) + "%" : "-";
    }
    bool Units(const std::string& id, int& value, std::int64_t maximum, float width = -1) {
        auto units = static_cast<std::uint32_t>(value);
        ui_->set_next_item_width(ui_->user, width);
        if (!ui_->input_uint32(ui_->user, StringView(id), &units, 1, 10)) return false;
        value = static_cast<int>(std::min<std::int64_t>(units, maximum));
        return true;
    }
    // Quality 1..5 as buttons, the chosen one highlighted; counts (from a scan) follow each quality.
    bool QualityButtons(const std::string& id, int& quality, const std::array<int, kQualities>* counts) {
        bool changed{}, first{true};
        for (int q = 1; q <= kQualities; ++q) {
            if (counts && (*counts)[q - 1] < 0) continue;
            if (!std::exchange(first, false)) SameLine();
            const auto label = (counts ? std::to_string(q) + ":" + std::to_string((*counts)[q - 1]) : std::to_string(q)) +
                               "##" + id + "-" + std::to_string(q);
            if (Selected(label, quality == q) && quality != q) {
                quality = q;
                changed = true;
            }
        }
        return changed;
    }
    void StartStop(bool running, Kind start, Kind stop, bool ready) {
        if (running) {
            if (Button(T("workshop.action.stop", "Stop"))) Send(stop);
        } else if (Button(T("workshop.action.start", "Start"), ready && layoutError_.empty())) {
            Send(start);
        }
    }

    void DrawHatch() {
        auto& s = settings_;
        const bool running = shown_.hatching;
        StartStop(running, Kind::StartHatch, Kind::StopHatch, !s.eggKinds.empty());
        if (running) {
            SameLine();
            Text(F("workshop.hatch.running", "Running, {0} eggs queued", {std::to_string(shown_.hatched)}));
            if (shown_.cardSkipped > 0) {
                SameLine();
                Text(F("workshop.hatch.card_skipped", "{0} eggs skipped for lack of catch cards. Change the default capture card",
                    {std::to_string(shown_.cardSkipped)}));
            }
        }
        if (shown_.stakes.empty()) Text(T("workshop.hatch.no_stake", "No hatch stake in the home"));
        for (const auto& stake : shown_.stakes)
            Text(F("workshop.hatch.stake", "Hatch stake queue {0}/{1}, {2} hatched",
                   {std::to_string(stake.queued), std::to_string(stake.max), std::to_string(stake.ready)}));
        Check(T("workshop.hatch.collect", "Collect hatched kibo"), s.hatchCollect);
        if (shown_.kinds.empty()) return;
        if (!ui_->begin_table(ui_->user, StringView("workshop-eggs"), 3, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) return;
        ui_->table_next_row(ui_->user);
        if (Column()) Text(T("workshop.col.egg", "Egg"));
        if (Column()) Text(T("workshop.col.free", "Free"));
        if (Column()) Text(T("workshop.col.hatch", "Hatch"));
        for (const auto& kind : shown_.kinds) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(Label(kind.id, kind.name));
            if (Column()) Text(std::to_string(kind.free));
            if (Column()) {
                const auto at = std::find(s.eggKinds.begin(), s.eggKinds.end(), kind.id);
                int value = at != s.eggKinds.end();
                const auto label = (value ? std::to_string(at - s.eggKinds.begin() + 1) : std::string{}) + "##egg-" + std::to_string(kind.id);
                if (!running && ui_->checkbox(ui_->user, StringView(label), &value)) {
                    if (value && at == s.eggKinds.end() && s.eggKinds.size() < kMaximumEntries) s.eggKinds.push_back(kind.id);
                    if (!value) std::erase(s.eggKinds, kind.id);
                } else if (running) {
                    Text(value ? std::to_string(at - s.eggKinds.begin() + 1) : std::string{"-"});
                }
            }
        }
        ui_->end_table(ui_->user);
    }

    void DrawCook() {
        auto& s = settings_;
        const bool running = shown_.cooking;
        const bool any = std::any_of(s.cook.begin(), s.cook.end(), [](const CookJob& job) { return job.units > 0; });
        StartStop(running, Kind::StartCook, Kind::StopCook, any);
        if (running) {
            SameLine();
            Text(F("workshop.cook.running", "Running, {0} dishes ordered", {std::to_string(shown_.cooked)}));
        }
        if (!running) {
            SameLine();
            if (Button(T("workshop.action.scan", "Scan"), !shown_.recipes.empty())) Send(Kind::ScanCook);
            SameLine();
            if (Button(T("workshop.action.clear_targets", "Clear targets"))) s.cook.clear();
        }
        if (shown_.pots.empty()) Text(T("workshop.cook.no_site", "No cooking pot in the home"));
        for (const auto& pot : shown_.pots)
            Text(F("workshop.site", "Queue {0}/{1}, {2} in production, {3} ready",
                   {std::to_string(pot.queued), std::to_string(pot.max), std::to_string(pot.left), std::to_string(pot.done)}));
        Check(T("workshop.collect", "Collect finished products"), s.cookCollect);
        if (shown_.recipes.empty()) return;
        DrawCookDetail(running);
        if (!ui_->begin_child(ui_->user, StringView("workshop-cook"), 0, 0, 0)) {
            ui_->end_child(ui_->user);
            return;
        }
        if (ui_->begin_table(ui_->user, StringView("workshop-cook-table"), 6, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("workshop.col.recipe", "Recipe"));
            if (Column()) Text(T("workshop.col.price", "Price"));
            if (Column()) Text(T("workshop.col.quality", "Quality"));
            if (Column()) Text(T("workshop.col.possible", "Possible"));
            if (Column()) Text(T("workshop.col.target", "Target"));
            if (Column()) Text(T("workshop.col.left", "Left"));
            for (const auto& recipe : shown_.recipes) {
                if (recipe.locked) continue;
                const auto* job = FindCook(s, recipe.id);
                const auto id = std::to_string(recipe.id);
                ui_->table_next_row(ui_->user);
                if (Column() && Selected(Label(recipe.id, recipe.name) + "##cook-pick-" + id, detail_ == recipe.id))
                    detail_ = detail_ == recipe.id ? 0 : recipe.id;
                if (Column()) Text(Price(recipe.price));
                const auto scan = shown_.cookScan.find(recipe.id);
                const auto* counts = scan == shown_.cookScan.end() ? nullptr : &scan->second;
                int quality = job ? job->quality : 1;
                if (Column()) {
                    if (running) Text(job && job->custom ? T("workshop.cook.custom", "Custom") : std::to_string(quality));
                    else if (QualityButtons("cook-quality-" + id, quality, counts)) {
                        if (auto* edit = EditCook(s, recipe.id)) edit->quality = quality;
                    }
                }
                if (Column()) {
                    const auto possible = shown_.cookPossible.find(recipe.id);
                    Text(possible != shown_.cookPossible.end() ? std::to_string(possible->second)
                         : counts && (*counts)[quality - 1] >= 0 ? std::to_string((*counts)[quality - 1]) : std::string{"-"});
                }
                if (Column()) {
                    int units = job ? job->units : 0;
                    if (running) Text(std::to_string(units));
                    else if (Units("##cook-units-" + id, units, kMaximumUnits)) {
                        if (auto* edit = EditCook(s, recipe.id)) edit->units = units;
                    }
                }
                if (Column()) {
                    const auto left = shown_.cookLeft.find(recipe.id);
                    Text(running && left != shown_.cookLeft.end() ? std::to_string(left->second) : std::string{"-"});
                }
            }
            ui_->end_table(ui_->user);
        }
        ui_->end_child(ui_->user);
        std::erase_if(s.cook, [](const CookJob& job) { return job.units == 0 && job.quality == 1 && !job.custom; });
    }
    // The picked recipe: its materials at the chosen quality and, when custom, a quality per material group.
    void DrawCookDetail(bool running) {
        const auto recipe = std::find_if(shown_.recipes.begin(), shown_.recipes.end(), [&](const CookRecipe& e) { return e.id == detail_; });
        if (recipe == shown_.recipes.end()) return;
        auto& s = settings_;
        Text(F("workshop.cook.detail", "{0} materials:", {Label(recipe->id, recipe->name)}));
        if (shown_.detail == detail_)
            for (const auto& material : shown_.detailMaterials)
                Text(F("workshop.material", "  {0} x{1} (have {2})",
                       {Label(material.item, material.name), std::to_string(material.per), std::to_string(material.have)}));
        if (running) return;
        const auto* job = FindCook(s, recipe->id);
        int custom = job ? job->custom : 0;
        if (ui_->checkbox(ui_->user, StringView(T("workshop.cook.custom_toggle", "Set a quality per material")), &custom)) {
            auto* edit = EditCook(s, recipe->id);
            if (!edit) return;
            edit->custom = custom;
            if (custom && edit->groups.empty())
                for (const auto& group : recipe->groups) edit->groups.push_back({group.group, edit->quality});
        }
        if (!custom) return;
        auto* found = EditCook(s, recipe->id);
        if (!found) return;
        auto& edit = *found;
        for (const auto& group : recipe->groups) {
            auto it = std::find_if(edit.groups.begin(), edit.groups.end(), [&](const GroupQuality& g) { return g.group == group.group; });
            if (it == edit.groups.end()) {
                edit.groups.push_back({group.group, edit.quality});
                it = edit.groups.end() - 1;
            }
            // Named after the group's material in the list above.
            std::string name = std::to_string(group.group);
            for (const auto& material : shown_.detailMaterials)
                if (std::any_of(group.items.begin(), group.items.end(), [&](const auto& pair) { return pair.second == material.item; }))
                    name = Label(material.item, material.name);
            Text(name);
            SameLine();
            QualityButtons("cook-group-" + std::to_string(group.group), it->quality, nullptr);
        }
    }

    void DrawGoods() {
        auto& s = settings_;
        const bool running = shown_.crafting;
        const bool any = s.goodsMode == 1 || std::any_of(s.goods.begin(), s.goods.end(), [](const GoodsJob& job) { return job.units > 0; });
        StartStop(running, Kind::StartGoods, Kind::StopGoods, any);
        if (running) {
            SameLine();
            Text(F("workshop.goods.running", "Running, {0} goods ordered", {std::to_string(shown_.crafted)}));
        }
        if (shown_.benches.empty()) Text(T("workshop.goods.no_site", "No workbench or studio in the home"));
        for (const auto& bench : shown_.benches)
            Text(F("workshop.site", "Queue {0}/{1}, {2} in production, {3} ready",
                   {std::to_string(bench.queued), std::to_string(bench.max), std::to_string(bench.left), std::to_string(bench.done)}));
        if (!running) {
            if (Selected(T("workshop.goods.manual", "Manual targets"), s.goodsMode == 0)) s.goodsMode = 0;
            SameLine();
            if (Selected(T("workshop.goods.rising", "Today's rising goods"), s.goodsMode == 1)) s.goodsMode = 1;
            if (s.goodsMode == 1) {
                Units(T("workshop.goods.rising_units", "Units of each rising good"), s.risingUnits, kMaximumUnits, 160);
                s.risingUnits = std::max(1, s.risingUnits);
            }
        }
        Check(T("workshop.collect", "Collect finished products"), s.goodsCollect);
        if (shown_.goods.empty()) return;
        const bool manual = s.goodsMode == 0;
        if (!ui_->begin_child(ui_->user, StringView("workshop-goods"), 0, 0, 0)) {
            ui_->end_child(ui_->user);
            return;
        }
        if (ui_->begin_table(ui_->user, StringView("workshop-goods-table"), 6, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("workshop.col.good", "Good"));
            if (Column()) Text(T("workshop.col.price", "Price"));
            if (Column()) Text(T("workshop.col.materials", "Materials"));
            if (Column()) Text(T("workshop.col.possible", "Possible"));
            if (Column()) Text(T("workshop.col.target", "Target"));
            if (Column()) Text(T("workshop.col.left", "Left"));
            for (const auto& good : shown_.goods) {
                ui_->table_next_row(ui_->user);
                const auto id = std::to_string(good.id);
                if (Column()) Text(Label(good.out, good.name));
                if (Column()) Text(Price(good.price));
                int possible = good.materials.empty() ? 0 : INT32_MAX;
                std::string materials;
                for (const auto& material : good.materials) {
                    materials += (materials.empty() ? "" : ", ") + Label(material.item, material.name) + " x" + std::to_string(material.per);
                    possible = std::min(possible, material.per > 0 ? material.have / material.per : 0);
                }
                if (Column()) Text(materials);
                if (Column()) Text(good.locked ? T("workshop.locked", "Locked") : std::to_string(possible));
                if (Column()) {
                    auto it = std::find_if(s.goods.begin(), s.goods.end(), [&](const GoodsJob& job) { return job.recipe == good.id; });
                    int units = it == s.goods.end() ? 0 : it->units;
                    if (!manual) Text(good.price > 0 ? std::to_string(s.risingUnits) : std::string{"-"});
                    else if (running || good.locked) Text(std::to_string(units));
                    else if (Units("##goods-units-" + id, units, kMaximumUnits)) {
                        if (it != s.goods.end()) it->units = units;
                        else if (units > 0 && s.goods.size() < kMaximumEntries) s.goods.push_back({good.id, units});
                    }
                }
                if (Column()) {
                    const auto left = shown_.goodsLeft.find(good.id);
                    Text(running && left != shown_.goodsLeft.end() ? std::to_string(left->second) : std::string{"-"});
                }
            }
            ui_->end_table(ui_->user);
        }
        ui_->end_child(ui_->user);
        std::erase_if(s.goods, [](const GoodsJob& job) { return job.units == 0; });
    }

    void DrawOptions() {
        auto& s = settings_;
        ui_->set_next_item_width(ui_->user, 160);
        ui_->slider_float(ui_->user, StringView(T("workshop.option.interval", "Fallback check interval (s)")), &s.interval, kInterval.low, kInterval.high);
        s.interval = std::clamp(s.interval, kInterval.low, kInterval.high);
        ui_->set_next_item_width(ui_->user, 160);
        ui_->slider_float(ui_->user, StringView(T("workshop.option.confirm", "Request confirm wait (s)")), &s.confirmWait,
                          kConfirmWait.low, kConfirmWait.high);
        s.confirmWait = std::clamp(s.confirmWait, kConfirmWait.low, kConfirmWait.high);
    }
    void DrawLog() {
        if (!ui_->begin_child(ui_->user, StringView("workshop-log"), 0, 0, 0)) {
            ui_->end_child(ui_->user);
            return;
        }
        for (auto it = shown_.log.rbegin(); it != shown_.log.rend(); ++it) Wrapped(*it);
        ui_->end_child(ui_->user);
    }
    void DrawContent() {
        const auto now = Clock::now();
        if (now >= nextRefresh_ || detail_ != sentDetail_) {
            nextRefresh_ = now + 3s;
            sentDetail_ = detail_;
            Send(Kind::Refresh);
        }
        if (!layoutError_.empty()) Wrapped(F("workshop.status.error", "Error: {0}", {layoutError_}));
        else if (!shown_.error.empty()) Wrapped(F("workshop.status.error", "Error: {0}", {shown_.error}));
        int resume = resumeEnabled_.load() ? 1 : 0;
        if (ui_->checkbox(ui_->user, StringView(T("workshop.option.resume", "Continue running tasks after the next login")), &resume)) {
            resumeEnabled_.store(resume != 0);
            Send(Kind::Options);  // the game side saves the new choice
            Exchange();
        }
        if (!ui_->begin_tab_bar(ui_->user, StringView("workshop-tabs"), 0)) return;
        const auto tab = [&](const std::string& label, auto&& body) {
            if (ui_->begin_tab_item(ui_->user, StringView(label), nullptr, 0, 1)) {
                body();
                ui_->end_tab_item(ui_->user);
            }
        };
        tab(T("workshop.tab.hatch", "Hatching"), [&] { DrawHatch(); });
        tab(T("workshop.tab.cook", "Cooking"), [&] { DrawCook(); });
        tab(T("workshop.tab.goods", "Goods"), [&] { DrawGoods(); });
        tab(T("workshop.tab.options", "Options"), [&] { DrawOptions(); });
        tab(T("workshop.tab.log", "Log"), [&] { DrawLog(); });
        ui_->end_tab_bar(ui_->user);
    }

    const Localizer* text_{};
    const CabbirdCoreServiceV1* core_{};
    const CabbirdUiServiceV1* ui_{};
    ConfigStore config_;
    ConfigStore resume_;
    std::atomic_bool resumeEnabled_{true};  // Render writes, Game reads
    Resume resumeSaved_;                    // Game: last state written
    std::vector<Command> resumed_;          // Load fills, Game sends once: the last session's runs
    std::optional<std::pair<std::set<int>, std::map<int, int>>> risingResume_;  // Load fills, StartGoods takes
    Home hatchHome_, cookHome_, goodsHome_;
    bool hatchCardWarned_{};  // the unreadable catch cards were logged for this hatching run
    Layout layout_;  // from the package Profile, immutable after Bind
    std::string layoutError_;

    // Render-owned.
    Settings settings_;
    std::vector<Command> outbox_;
    Shared shown_;
    Clock::time_point nextRefresh_{};
    int detail_{}, sentDetail_{-1};

    // Shared; render only try_locks.
    std::mutex lock_;
    std::vector<Command> inbox_;
    Shared status_;

    // Game-owned.
    native::Cache metadata_;
    Hatchery hatchery_;
    Producer cook_, goods_;
    std::map<int, std::set<int>> cookSites_, goodsSites_;
    std::set<int> rising_;
    std::vector<Command> work_;
    Shared local_;
    Settings hatchRun_, cookRun_, goodsRun_, settingsSeen_;
    bool hatching_{}, cooking_{}, crafting_{};
    Clock::time_point nextTick_{};
};
} // namespace cabbird::plugins::workshop
