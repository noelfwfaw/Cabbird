#pragma once

// Workshop tab: hatches eggs of the chosen kinds, cooks dishes and crafts goods for the trading post.
// - Hatching keeps every hatch stake queue full with eggs of the chosen kinds (locked eggs are kept) and
//   collects finished hatches until stopped.
// - Cooking orders a number of dishes per recipe. Materials keep one quality (the game's own default set
//   for the chosen quality) unless the recipe has its own quality per material group.
// - Goods: manual targets, rising targets or a continuous priority queue; raw materials are not goods.
// The game work lives in workshop_native.hpp.
// Runs still going when the game closes are saved with what they have left and picked up in the next session.
// Bind in Load, Draw in Render, Update and Cleanup in Game, Stop in Lifecycle.
#include "element_furnace.hpp"
#include "workshop_native.hpp"
#include "production_read.hpp"
#include "seed_shop.hpp"
#include <memory>
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/il2cpp.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cabbird::plugins::production {
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(RecipeGoal, recipe, target)
} // namespace cabbird::plugins::production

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
using PlanRecipe = production::RecipeGoal;

// Kept apart from the settings so a saved run never changes what the player set.
struct Resume {
    int enabled{1};
    int hatch{0}, cook{0}, goods{0}, smart{0}, element{0};
    std::vector<GoodsJob> cookLeft, goodsLeft;  // recipe and units each run still had to order
    std::vector<int> rising;                     // rising mode: the rising goods the goods left belong to
    bool operator==(const Resume&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Resume, enabled, hatch, cook, goods, smart, element, cookLeft, goodsLeft, rising)

struct DailyOutputEntry {
    int kind{};     // 0 = cook, 1 = goods
    int id{};
    int quality{};  // 1..5 for cook, 0 if unknown / goods
    std::string name;
    std::uint64_t count{};
    bool operator==(const DailyOutputEntry&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(DailyOutputEntry, kind, id, quality, name, count)
struct DailyOutputStats {
    std::string date;
    std::vector<DailyOutputEntry> entries;
    bool operator==(const DailyOutputStats&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(DailyOutputStats, date, entries)

struct Settings {
    int trees{3}, target{}, cotton{1};
    int planInitialized{0};
    std::vector<PlanRecipe> planRecipes;
    std::vector<int> prioritySeeds;
    std::vector<int> eggKinds;  // in priority order
    int hatchCollect{1};
    std::vector<CookJob> cook;
    int cookCollect{1};
    int goodsMode{0};  // 0 manual targets, 1 rising goods, 2 continuous board and market production
    std::vector<GoodsJob> goods;
    std::vector<int> goodsSelected;
    int goodsAutoBatch{1};
    int risingUnits{10}, goodsBatch{10};
    int goodsCollect{1};
    int elementCollect{1}, elementToRare{0};
    int smartHut{1}, smartClaim{0}, smartMill{1}, smartCook{1}, smartBuy{1};
    int offlineHours{8}, offlineCycleMin{15};
    int shopKeepHome{seed_shop::kDefaultKeepHome};
    float interval{2.f};     // seconds between two checks
    float confirmWait{5.f};  // seconds a request may take before it counts as refused
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, eggKinds, hatchCollect, cook, cookCollect, goodsMode, goods,
                                                goodsSelected, goodsAutoBatch, risingUnits, goodsBatch, goodsCollect,
                                                elementCollect, elementToRare,
                                                interval, confirmWait, trees, target, cotton, planInitialized, planRecipes,
                                                prioritySeeds, smartHut, smartClaim, smartMill, smartCook, smartBuy,
                                                offlineHours, offlineCycleMin, shopKeepHome)

class Panel final {
    static constexpr std::size_t kLogLines = 80;
    static constexpr std::size_t kMaximumEntries = 256;
    static constexpr std::int64_t kMaximumId = 99999999, kMaximumUnits = 100000;
    static constexpr int kQualities = 5;
    struct Range2 { float low, high; };
    static constexpr Range2 kInterval{1.f, 30.f}, kConfirmWait{2.f, 30.f};

    enum class Kind {
        StartHatch, StopHatch, StartCook, StopCook, StartGoods, StopGoods,
        StartElement, StopElement,
        Refresh, ScanCook, Options, Preview,
        StartHut, StopHut, HutStepOnce, HutWithdraw, HutDeposit,
        StartSmart, StopSmart,
        StartOffline, StopOffline,
        BuySeeds, ResetShopSkip, ResetOutput
    };
    struct Command {
        Kind kind{};
        Settings settings;
        int detail{};  // Refresh: the cooking recipe whose materials are shown
        bool resumed{};  // Start: picked up from the last session
        production::HutOp hutOp;
    };
    struct Home {
        bool seen{}, waiting{};
        Clock::time_point next{};
    };
    struct Shared {
        std::shared_ptr<const production::Snapshot> preview;
        std::string previewError;
        bool hatching{}, cooking{}, crafting{}, elementRunning{}, hutManaging{}, hutPending{}, smartRunning{}, offlineRunning{}, buyingSeeds{};
        bool shopBalanceKnown{};
        double shopBalance{};
        production::HutOp hutPendingOp;
        std::uint64_t hutDeposited{}, hutWithdrawn{}, hutSwapped{};
        std::uint64_t smartMilled{}, smartCooked{}, offlineStepsDone{}, shopBought{}, elementBalanced{};
        std::uint32_t shopSkipped{};
        std::vector<Stake> stakes;
        std::vector<EggKind> kinds;
        std::vector<CookRecipe> recipes;
        std::vector<Site> pots;
        std::map<int, int> cookPossible;  // recipe -> units the stock allows with the job's materials
        std::map<int, std::array<int, kQualities>> cookScan;  // recipe -> units per quality, -1 = no such quality
        int detail{};
        std::vector<Material> detailMaterials;
        std::vector<Good> goods;
        std::string marketError;
        std::vector<Site> benches;
        std::vector<Site> craftSites;
        std::vector<Site> elementFurnaces;
        std::vector<element_furnace::ParticleStatus> particles;
        std::vector<ActiveOutput> activeOutputs;
        DailyOutputStats dailyOutput;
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
        const auto status = config_.Bind(host, "home-automation-v2-workshop", Schema());
        if (!Succeeded(status)) return status;
        try {
            if (const auto json = config_.Read()) {
                auto loaded = json->get<Settings>();
                if (Valid(loaded)) {
                    for (auto& job : loaded.cook)
                        if (job.recipe == production::kSmallBoboCake) job = {job.recipe, 1, job.units};
                    settings_ = std::move(loaded);
                }
            }
        } catch (...) {
            Log("invalid saved workshop settings; using defaults");
        }
        const auto resume = resume_.Bind(host, "home-automation-v2-workshop-resume", ResumeSchema());
        if (!Succeeded(resume)) return resume;
        try {
            if (const auto json = resume_.Read()) Restore(json->get<Resume>());
        } catch (...) {
            Log("invalid saved workshop runs; not picking them up");
        }
        const auto outputStat = outputStatsStore_.Bind(host, "home-automation-v2-output-stats", OutputStatsSchema());
        if (!Succeeded(outputStat)) return outputStat;
        try {
            if (const auto json = outputStatsStore_.Read()) {
                auto loaded = json->get<DailyOutputStats>();
                if (loaded.date == TodayDate()) {
                    outputStats_ = std::move(loaded);
                    local_.dailyOutput = outputStats_;
                    status_ = local_;
                }
            }
        } catch (...) {
            Log("invalid saved output stats; starting fresh");
        }
        EnsureOutputDate();
        const auto profile = sdk::LoadProfile(sdk::Host(host), "compatibility.profile.json",
            {"ap", "GameAssembly.dll", "il2cpp", "cabbird.home.v2"});
        if (profile) {
            try {
                const auto& value = profile.value();
                const auto read = [&](const char* key) { return static_cast<std::int32_t>(value.Value(key, INT32_MAX)); };
                layout_ = {read("cookGroupId"), read("cookShopGroupId"), read("workbenchGroupId"), read("studioGroupId"),
                           read("goodsTabId"), read("goodsItemType"), read("elementFurnaceGroupId")};
                productionLayout_ = {read("previewRecipeId"), read("plantingHutId"), read("prioritySeedItemId"),
                                     {read("millGroupId"), read("itemTypeLow"), read("itemTypeHigh")}};
                if (!settings_.planInitialized) {
                    settings_.planInitialized = 1;
                    if (settings_.planRecipes.empty() && productionLayout_.recipe > 0)
                        settings_.planRecipes.push_back({productionLayout_.recipe, settings_.target});
                    if (settings_.prioritySeeds.empty() && productionLayout_.priority > 0)
                        settings_.prioritySeeds.push_back(productionLayout_.priority);
                }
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
        hatching_ = cooking_ = crafting_ = elementRunning_ = hutManaging_ = smartRunning_ = offlineRunning_ = buyingSeeds_ = false;
        work_.clear();
        hatchery_.Reset();
        cook_.Reset();
        goods_.Reset();
        elementFurnace_.Reset();
        hutController_.Reset();
        seedShop_.ResetPending();
        smartMillState_ = {};
        smartCookProducer_.Reset();
        goodsChain_ = {};
        craftSites_.clear();
        buildingMeta_.clear();
        local_.craftSites.clear();
        local_.activeOutputs.clear();
        offlineFrozenPlan_ = {};
        local_.hatching = local_.cooking = local_.crafting = local_.hutManaging = local_.hutPending =
            local_.smartRunning = local_.offlineRunning = local_.buyingSeeds = false;
        local_.hutPendingOp = {};
        local_.cardSkipped = 0;
        local_.preview.reset();
        local_.previewError.clear();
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
        const bool stats = outputStatsStore_.Stop();
        return resume_.Stop() && settings && stats;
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
        const auto planRecipe = ObjectSchema({{"recipe", id}, {"target", IntegerSchema(0, kMaximumUnits)}});
        return ObjectSchema({{"eggKinds", ListSchema(id)}, {"hatchCollect", ToggleSchema()},
                             {"trees", IntegerSchema(0, 4096)}, {"target", IntegerSchema(0, kMaximumUnits)}, {"cotton", ToggleSchema()},
                             {"planInitialized", ToggleSchema()}, {"planRecipes", ListSchema(planRecipe)}, {"prioritySeeds", ListSchema(id)},
                             {"smartHut", ToggleSchema()}, {"smartClaim", ToggleSchema()}, {"smartMill", ToggleSchema()}, {"smartCook", ToggleSchema()}, {"smartBuy", ToggleSchema()},
                             {"offlineHours", IntegerSchema(1, 48)}, {"offlineCycleMin", IntegerSchema(5, 120)},
                             {"shopKeepHome", IntegerSchema(0, seed_shop::kMaxKeepHome)},
                             {"cook", ListSchema(cook)}, {"cookCollect", ToggleSchema()},
                             {"goodsMode", IntegerSchema(0, 2)}, {"goodsBatch", IntegerSchema(1, kMaximumUnits)},
                             {"goodsAutoBatch", ToggleSchema()}, {"goods", ListSchema(goods)},
                             {"goodsSelected", ListSchema(id)},
                             {"risingUnits", IntegerSchema(1, kMaximumUnits)}, {"goodsCollect", ToggleSchema()},
                             {"elementCollect", ToggleSchema()}, {"elementToRare", ToggleSchema()},
                             {"interval", NumberSchema(kInterval.low, kInterval.high)},
                             {"confirmWait", NumberSchema(kConfirmWait.low, kConfirmWait.high)}});
    }
    static Json ResumeSchema() {
        const auto left = ObjectSchema({{"recipe", IntegerSchema(1, kMaximumId)}, {"units", IntegerSchema(1, kMaximumUnits)}});
        return ObjectSchema({{"enabled", ToggleSchema()}, {"hatch", ToggleSchema()}, {"cook", ToggleSchema()},
                             {"goods", ToggleSchema()}, {"smart", ToggleSchema()}, {"element", ToggleSchema()},
                             {"cookLeft", ListSchema(left)}, {"goodsLeft", ListSchema(left)},
                             {"rising", ListSchema(IntegerSchema(1, kMaximumId))}});
    }
    static Json OutputStatsSchema() {
        const auto entry = ObjectSchema({{"kind", IntegerSchema(0, 1)},
                                         {"id", IntegerSchema(1, kMaximumId)},
                                         {"quality", IntegerSchema(0, kQualities)},
                                         {"name", {{"type", "string"}, {"maxLength", 128}}},
                                         {"count", IntegerSchema(0, 1000000000)}});
        return ObjectSchema({{"date", {{"type", "string"}, {"maxLength", 32}}},
                             {"entries", ListSchema(entry)}});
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
        if (saved.goods && ((run.goodsMode == 0 ? any(run.goods) : !run.goodsSelected.empty()) || run.goodsCollect))
            resumed_.push_back({Kind::StartGoods, run, 0, true});
        if (saved.smart) resumed_.push_back({Kind::StartSmart, run, 0, true});
        if (saved.element) resumed_.push_back({Kind::StartElement, run, 0, true});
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
        Resume state{enabled ? 1 : 0, enabled && hatching_, enabled && cooking_, enabled && crafting_,
                     enabled && smartRunning_, enabled && elementRunning_, {}, {}, {}};
        const auto list = [](const std::map<int, int>& left, std::vector<GoodsJob>& out) {
            for (const auto& [recipe, units] : left)
                if (units > 0 && out.size() < kMaximumEntries)
                    out.push_back({recipe, static_cast<int>(std::min<std::int64_t>(units, kMaximumUnits))});
        };
        if (state.cook) list(local_.cookLeft, state.cookLeft);
        if (state.goods && goodsRun_.goodsMode != 2) list(local_.goodsLeft, state.goodsLeft);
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
        return s.trees >= 0 && s.trees <= 4096 && units(s.target) && Toggle(s.cotton) && Toggle(s.planInitialized) &&
               s.planRecipes.size() <= kMaximumEntries &&
               std::all_of(s.planRecipes.begin(), s.planRecipes.end(),
                           [&](const PlanRecipe& p) { return id(p.recipe) && units(p.target); }) &&
               s.prioritySeeds.size() <= kMaximumEntries && std::all_of(s.prioritySeeds.begin(), s.prioritySeeds.end(), id) &&
               Toggle(s.smartHut) && Toggle(s.smartClaim) && Toggle(s.smartMill) && Toggle(s.smartCook) && Toggle(s.smartBuy) &&
               s.offlineHours >= 1 && s.offlineHours <= 48 && s.offlineCycleMin >= 5 && s.offlineCycleMin <= 120 &&
               s.shopKeepHome >= 0 && s.shopKeepHome <= seed_shop::kMaxKeepHome &&
               s.eggKinds.size() <= kMaximumEntries && std::all_of(s.eggKinds.begin(), s.eggKinds.end(), id) &&
               s.cook.size() <= kMaximumEntries &&
               std::all_of(s.cook.begin(), s.cook.end(), [&](const CookJob& job) {
                   return id(job.recipe) && quality(job.quality) && units(job.units) && Toggle(job.custom) &&
                          job.groups.size() <= kMaximumEntries &&
                          std::all_of(job.groups.begin(), job.groups.end(),
                                      [&](const GroupQuality& g) { return id(g.group) && quality(g.quality); });
               }) &&
               s.goods.size() <= kMaximumEntries &&
               std::all_of(s.goods.begin(), s.goods.end(), [&](const GoodsJob& job) { return id(job.recipe) && units(job.units); }) &&
               s.goodsSelected.size() <= kMaximumEntries && std::all_of(s.goodsSelected.begin(), s.goodsSelected.end(), id) &&
               Toggle(s.goodsAutoBatch) &&
               s.goodsMode >= 0 && s.goodsMode <= 2 && s.goodsBatch > 0 && units(s.goodsBatch) && s.risingUnits >= 1 && s.risingUnits <= kMaximumUnits &&
               Toggle(s.hatchCollect) && Toggle(s.cookCollect) && Toggle(s.goodsCollect) &&
               Toggle(s.elementCollect) && Toggle(s.elementToRare) &&
               Range(s.interval, kInterval.low, kInterval.high) && Range(s.confirmWait, kConfirmWait.low, kConfirmWait.high);
    }

    std::string T(std::string_view key, std::string_view english) const { return text_->Text(key, english); }
    std::string F(std::string_view key, std::string_view english, std::initializer_list<std::string_view> arguments) const {
        return text_->Format(key, english, std::span<const std::string_view>(arguments.begin(), arguments.size()));
    }
    void Log(std::string_view message, CabbirdCoreLogLevelV1 level = CABBIRD_CORE_LOG_LEVEL_V1_WARNING) const noexcept {
        if (!core_ || !core_->log) return;
        try {
            const auto line = "HomeAutomationV2: " + std::string(message);
            core_->log(core_->user, level, StringView(line));
        } catch (...) {}
    }
    static std::string Label(int id, const std::string& name) { return name.empty() ? std::to_string(id) : name; }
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
    bool Running() const {
        return hatching_ || cooking_ || crafting_ || elementRunning_ || hutManaging_ || smartRunning_ ||
               offlineRunning_ || buyingSeeds_ || hutController_.Pending() || seedShop_.Pending() ||
               elementFurnace_.HasPending();
    }

    // ------------------------------------------------------------------------------------------
    // Game domain

    void Note(std::string line) {
        Log(line, CABBIRD_CORE_LOG_LEVEL_V1_INFO);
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
        for (const auto& entry : goodsChain_.recipes) if (entry.id == recipe) return Label(entry.out, entry.name);
        return std::to_string(recipe);
    }
    void Refresh(Runtime& r, int detail, const Settings& settings) {
        EnsureOutputDate();
        local_.stakes = hatchery_.Stakes(r);
        local_.kinds = hatchery_.Kinds(r);
        local_.recipes = CookRecipes(r, layout_, cookSites_);
        const auto pots = CookBuildings(r, layout_);
        local_.pots = cook_.Sites(r, pots);
        local_.goods = Goods(r, layout_, goodsSites_);
        const auto benches = GoodsBuildings(r, layout_);
        local_.benches = goods_.Sites(r, benches);
        local_.activeOutputs = ReadActiveOutputs(r, pots, local_.recipes, benches, local_.goods);
        local_.dailyOutput = outputStats_;
        try {
            const auto furnaces = element_furnace::Furnaces(r, layout_.elementFurnaceGroup);
            local_.elementFurnaces = goods_.Sites(r, furnaces);
            std::string diag;
            const auto elementRecipes = element_furnace::ReadRecipes(r, furnaces, &diag);
            if (elementRecipes.empty() && !furnaces.empty()) LogElementDiag(diag);
            local_.particles = element_furnace::ReadStatuses(r, furnaces, elementRecipes);
        } catch (const std::exception& error) {
            local_.elementFurnaces.clear();
            local_.particles.clear();
            LogElementDiag(std::string("refresh failed: ") + error.what());
        } catch (...) {
            local_.elementFurnaces.clear();
            local_.particles.clear();
            LogElementDiag("refresh failed: unknown error");
        }
        if ((crafting_ ? goodsRun_ : settings).goodsMode == 2 && !local_.goods.empty()) {
            const auto chainBuildings =
                ReadGoodsChain(r, layout_, local_.goods, goodsSites_, goodsChain_, craftSites_, &buildingMeta_,
                               &unsupportedRecipes_, SoftwoodCharcoalOption(r));
            std::set<std::uint32_t> benchGuids;
            for (const auto& b : benches) benchGuids.insert(b.guid);
            std::vector<Building> extraBuildings;
            for (const auto& b : chainBuildings)
                if (!benchGuids.contains(b.guid)) extraBuildings.push_back(b);
            local_.craftSites = goods_.Sites(r, extraBuildings);
            try {
                const bool hadError = !local_.marketError.empty();
                ReadMarket(r, chainBuildings, local_.goods, goodsChain_, crafting_, nextBoardRequest_);
                local_.marketError.clear();
                if (hadError && crafting_)
                    Note(T("workshop.log.goods_market_ready", "Order board ready, resumed goods planning"));
            } catch (const std::exception& error) {
                if (local_.marketError != error.what()) {
                    Log(std::string("Goods market: ") + error.what());
                    if (crafting_)
                        Note(F("workshop.log.goods_market_wait", "Paused goods planning: {0}", {error.what()}));
                }
                local_.marketError = error.what();
            }
        } else {
            local_.marketError.clear();
            local_.craftSites.clear();
            goodsChain_ = {};
            craftSites_.clear();
            buildingMeta_.clear();
        }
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
                if (recipe.id == production::kSmallBoboCake && quality != 1) continue;
                if (!CookProduct(r, recipe.id, quality)) continue;
                const auto materials = CookMaterials(r, recipe, quality, {});
                int possible = materials.empty() ? 0 : INT32_MAX;
                for (const auto& material : materials) possible = std::min(possible, material.per > 0 ? material.have / material.per : 0);
                row[quality - 1] = possible;
            }
        }
    }

    Clock::time_point NextCheck(home_schedule::Wake wake, bool watchStock = false) const {
        double delay = home_schedule::PauseSeconds(wake, settingsSeen_.interval);
        // Continuous runs also depend on incoming stock, board changes and 60-second order retries.
        if (watchStock) delay = std::min(delay, home_schedule::kIdleRecheckSeconds);
        return Clock::now() + std::chrono::milliseconds(static_cast<long long>(delay * 1000 + 0.5));
    }

    void TickHatch(Runtime& r) {
        const auto [sent, collected, skipped, missingCard, cardError, wake] =
            hatchery_.Tick(r, hatchRun_.eggKinds, settingsSeen_.hatchCollect != 0, settingsSeen_.confirmWait);
        if (!cardError.empty() && !hatchCardWarned_) {
            hatchCardWarned_ = true;
            Log("catch cards unreadable, hatching without the card check: " + cardError);
        }
        local_.hatched += static_cast<std::uint64_t>(sent);
        local_.collected += static_cast<std::uint64_t>(collected);
        if (sent > 0) Note(F("workshop.log.hatch_sent", "Queued {0} eggs", {std::to_string(sent)}));
        if (collected > 0) Note(F("workshop.log.hatch_collected", "Collected {0} hatches", {std::to_string(collected)}));
        // Eggs without cards are skipped and the run goes on collecting; they go out once cards are added.
        // Counted only with the home loaded, and logged once each time skipping starts, not every check.
        if (!local_.stakes.empty()) {
            if (skipped > 0 && local_.cardSkipped == 0) {
                Note(F("workshop.hatch.card_skipped", "{0} eggs skipped for lack of catch cards", {std::to_string(skipped)}));
                Log("skipping " + std::to_string(skipped) + " eggs: no catch card " + std::to_string(missingCard) + " left",
                    CABBIRD_CORE_LOG_LEVEL_V1_INFO);
            }
            local_.cardSkipped = skipped;
            hatchHome_ = {true, false, NextCheck(wake)};
        } else if (!WaitForHome(hatchHome_)) {
            hatching_ = false;
            Note(T("workshop.log.no_stake", "Hatching stopped: no hatch stake in the home"));
        }
    }

    static std::string TodayDate() {
        const auto now = std::time(nullptr);
        std::tm local{};
        char buf[16]{};
        if (localtime_s(&local, &now) == 0 && std::strftime(buf, sizeof(buf), "%Y-%m-%d", &local) > 0)
            return buf;
        return "unknown";
    }
    static std::string TruncateUtf8(const std::string& text, std::size_t maxBytes) {
        if (text.size() <= maxBytes) return text;
        std::size_t len = maxBytes;
        while (len > 0 && (static_cast<unsigned char>(text[len]) & 0xC0) == 0x80) --len;
        return text.substr(0, len);
    }
    void EnsureOutputDate() {
        const auto today = TodayDate();
        if (outputStats_.date == today) return;
        outputStats_.date = today;
        outputStats_.entries.clear();
        local_.dailyOutput = outputStats_;
        if (!outputStatsStore_.Queue(Json(outputStats_))) Log("daily output stats could not be queued for saving");
    }
    void RecordFinalOutput(int kind, int id, int quality, const std::string& name, std::uint64_t units) {
        if (id <= 0 || id > kMaximumId || units == 0) return;
        EnsureOutputDate();
        const int clampQ = std::clamp(quality, 0, kQualities);
        const std::string safeName = TruncateUtf8(name.empty() ? std::to_string(id) : name, 128);
        auto it = std::find_if(outputStats_.entries.begin(), outputStats_.entries.end(),
            [&](const DailyOutputEntry& e) { return e.kind == kind && e.id == id && e.quality == clampQ; });
        if (it != outputStats_.entries.end()) {
            it->name = safeName;
            it->count = std::min<std::uint64_t>(1000000000ULL, it->count + units);
        } else if (outputStats_.entries.size() < kMaximumEntries) {
            outputStats_.entries.push_back({kind, id, clampQ, safeName, std::min<std::uint64_t>(1000000000ULL, units)});
        }
        local_.dailyOutput = outputStats_;
        if (!outputStatsStore_.Queue(Json(outputStats_))) Log("daily output stats could not be queued for saving");
    }

    void TickCook(Runtime& r) {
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
        if (result.confirmedKey > 0) {
            int quality = 1;
            if (const auto* job = FindCook(cookRun_, result.confirmedKey))
                quality = job->custom ? 0 : job->quality;
            RecordFinalOutput(0, result.confirmedKey, quality, RecipeName(result.confirmedKey),
                              static_cast<std::uint64_t>(std::max(0, result.confirmedUnits)));
        }
        Account(result, local_.cookLeft, local_.cooked, cooking_, cookHome_, false, local_.pots, settingsSeen_.cookCollect != 0,
            [&](int key) { return RecipeName(key); }, kCookMessages);
        cookHome_.next = NextCheck(result.wake);
    }

    void TickGoods(Runtime& r) {
        if (goodsRun_.goodsMode == 1) {
            const std::set<int> selected(goodsRun_.goodsSelected.begin(), goodsRun_.goodsSelected.end());
            std::set<int> rising;
            for (const auto& good : local_.goods)
                if (good.price > 0 && !good.locked && selected.contains(good.id)) rising.insert(good.id);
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
        const bool smart = goodsRun_.goodsMode == 2;
        const bool autoBatch = smart && goodsRun_.goodsAutoBatch != 0;
        const auto buildings = smart ? ChainBuildings(r, layout_, craftSites_) : GoodsBuildings(r, layout_);
        if (smart && local_.marketError.empty()) {
            const int planBatch = autoBatch ? kMaxGoodsPlanUnits : goodsRun_.goodsBatch;
            const auto selectedGoods = FilterGoods(local_.goods, goodsRun_.goodsSelected);
            if (!loggedGoodsTiers_ && !selectedGoods.empty()) {
                std::string tiers;
                for (const auto& g : selectedGoods) {
                    if (g.locked) continue;
                    tiers += " " + std::to_string(g.id) + "=" + std::to_string(g.rarity);
                    if (g.demand > 0)
                        tiers += "[demand=" + std::to_string(g.demand) + " missing=" + std::to_string(g.Shortfall()) +
                                 " craftable=" + std::to_string(g.craftable) + "]";
                }
                for (const auto& rec : goodsChain_.recipes)
                    if (rec.selectId) tiers += " select:" + std::to_string(rec.id) + "=" + std::to_string(rec.selectId);
                Log("Goods rarity:" + tiers, CABBIRD_CORE_LOG_LEVEL_V1_INFO);
                loggedGoodsTiers_ = true;
            }
            const auto freeBenchCap = ComputeFreeBenchCapacity(r, buildings, selectedGoods, craftSites_, buildingMeta_);
            orders = PlanGoods(selectedGoods, goodsChain_, planBatch, &freeBenchCap);
        }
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
        if (goodsRun_.goodsMode == 1 && orders.size() > 1) {
            const auto rarityOf = [&](int id) {
                for (const auto& g : local_.goods)
                    if (g.id == id) return g.rarity;
                return 0;
            };
            std::sort(orders.begin(), orders.end(), [&](const auto& a, const auto& b) {
                const int ra = rarityOf(a.first.recipe);
                const int rb = rarityOf(b.first.recipe);
                if (ra != rb) return ra > rb;
                return a.first.recipe < b.first.recipe;
            });
        }
        const auto& allowedSites = smart ? craftSites_ : goodsSites_;
        const auto result = goods_.Tick(r, buildings, orders,
            [&](int building, int recipe) {
                const auto it = allowedSites.find(recipe);
                return it != allowedSites.end() && it->second.contains(building);
            },
            false, settingsSeen_.goodsCollect != 0, settingsSeen_.confirmWait, smart, autoBatch,
            smart ? &buildingMeta_ : nullptr, elementFurnace_.PendingBuilding());
        if (result.confirmedKey > 0) {
            for (const auto& g : local_.goods) {
                if (g.id != result.confirmedKey) continue;
                const auto qty = static_cast<std::uint64_t>(std::max(0, result.confirmedUnits)) *
                                 static_cast<std::uint64_t>(std::max(1, g.yield));
                RecordFinalOutput(1, g.id, 0, Label(g.out, g.name), qty);
                break;
            }
        }
        Account(result, local_.goodsLeft, local_.crafted, crafting_, goodsHome_, goodsRun_.goodsMode != 0, local_.benches,
            settingsSeen_.goodsCollect != 0, [&](int key) { return GoodName(key); }, kGoodsMessages, smart);
        if (local_.marketError.empty() || !smart) goodsHome_.next = NextCheck(result.wake, goodsRun_.goodsMode != 0);
    }

    // Burn softwood only. The alternative consumes the hardwood needed for music boxes.
    static int SoftwoodCharcoalOption(Runtime& r) {
        try {
            constexpr int option = 117;
            auto* row = Row(r, "TDProductsMaterialGroup", option);
            if (!row) return 0;
            const int group = Int(r, row, "get_materialGroupId");
            const auto groups = element_furnace::ReadMaterialSelectGroups(r, Row(r, "TDProducts", 301002));
            if (group <= 0 || groups.size() != 1 || groups.front() != group) return 0;
            const auto inputs = element_furnace::ReadTypedTriples(r, row, "get_material");
            if (inputs.size() == 1 && inputs.front() == std::array<int, 3>{3, 300000, 1}) return option;
        } catch (...) {}
        return 0;
    }

    std::string ParticleName(int currency) const {
        for (const auto& p : local_.particles)
            if (p.currency == currency && !p.name.empty()) return p.name;
        return std::to_string(currency);
    }

    void LogElementDiag(const std::string& diag) {
        if (diag.empty() || diag == lastElementDiag_) return;
        lastElementDiag_ = diag;
        Log("ElementFurnace: " + diag, CABBIRD_CORE_LOG_LEVEL_V1_INFO);
    }

    void TickElement(Runtime& r) {
        std::string diag;
        const auto res = elementFurnace_.Tick(
            r, layout_.elementFurnaceGroup, settingsSeen_.elementCollect != 0,
            settingsSeen_.elementToRare != 0, settingsSeen_.confirmWait, &diag,
            goods_.PendingBuilding());
        LogElementDiag(diag);
        local_.collected += static_cast<std::uint64_t>(std::max(0, res.collected));
        if (res.outcome == element_furnace::TickResult::Outcome::NoSite) {
            if (WaitForHome(elementHome_)) return;
            elementRunning_ = false;
            Note(T("workshop.log.element_no_site", "Element balance stopped: no elemental stone furnace in the home"));
            return;
        }
        elementHome_ = {true, false, NextCheck(res.wake, true)};
        if (res.confirmedUnits > 0) {
            local_.elementBalanced += static_cast<std::uint64_t>(res.confirmedUnits);
            Note(F("workshop.log.element_balanced", "Elemental conversion {0} -> {1} x{2}",
                   {ParticleName(res.confirmedSrc), ParticleName(res.confirmedDst), std::to_string(res.confirmedUnits)}));
        }
        if (res.refusedDst > 0) {
            Note(F("workshop.log.element_retry", "Conversion not confirmed for {0}, retrying in 60s",
                   {ParticleName(res.refusedDst)}));
        }
    }

    // Applies one order tick to a cooking or goods run and stops it when it is done or stuck (endless: never).
    template<class Name>
    void Account(const OrderResult& result, std::map<int, int>& left, std::uint64_t& ordered, bool& running, Home& home, bool endless,
                 const std::vector<Site>& sites, bool collect, Name&& name, const Messages& m, bool retry = false) {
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
            if (!result.confirmedSite.empty()) {
                Note(F("workshop.log.crafted_at", "Crafting {0} x{1} ({2})",
                       {name(key), std::to_string(result.confirmedUnits), result.confirmedSite}));
            } else {
                Note(F(m.sentKey, m.sent, {name(key), std::to_string(result.confirmedUnits)}));
            }
        }
        if (const int key = result.refusedKey; key > 0)
            Note(retry ? F("workshop.log.goods_retry", "Order not confirmed for {0}, retrying in 60s", {name(key)})
                       : F(m.refusedKey, m.refused, {name(key)}));
        // Full with no target left: the queues may only hold finished products nobody collects.
        if (result.outcome != Outcome::Idle && !(result.outcome == Outcome::Full && left.empty())) return;
        int busy = 0;
        for (const auto& site : sites) busy += site.left + (collect ? site.done : 0);
        if (busy > 0 || endless) return;
        running = false;
        Note(left.empty() ? T(m.doneKey, m.done) : T(m.shortKey, m.shortage));
    }

    void RefreshPreview(Runtime& r, const Settings& s) {
        try {
            std::vector<int> selectedIds;
            for (const auto& entry : s.planRecipes) selectedIds.push_back(entry.recipe);
            auto data = std::make_shared<production::Snapshot>(production::Read(r, productionLayout_, layout_, selectedIds));
            if (!data->hutError.empty() && (!local_.preview || local_.preview->hutError != data->hutError))
                Log(data->hutError);
            if (!data->recipeError.empty() && (!local_.preview || local_.preview->recipeError != data->recipeError))
                Log(data->recipeError);
            local_.preview = std::move(data);
            local_.previewError.clear();
        } catch (const std::exception& e) {
            local_.preview.reset();
            if (local_.previewError != e.what()) Log(e.what());
            local_.previewError = e.what();
        }
    }

    static std::vector<int> ActivePrioritySeeds(const Settings& s) {
        return s.cotton != 0 ? s.prioritySeeds : std::vector<int>{};
    }

    void CheckHomeLevelUp(Runtime& r, Clock::time_point now) {
        if (now < nextLevelUpCheck_) return;
        nextLevelUpCheck_ = now + 3s;
        try {
            std::string diag;
            if (production::CloseHomeLevelUp(r, &diag)) {
                lastLevelUpDiag_.clear();
                Note(T("workshop.log.level_up_dismissed", "Dismissed home level-up notice"));
            } else if (!diag.empty() && diag != lastLevelUpDiag_) {
                lastLevelUpDiag_ = diag;
                Log("HomeLevelUp: " + diag, CABBIRD_CORE_LOG_LEVEL_V1_INFO);
            }
        } catch (const std::exception& error) {
            nextLevelUpCheck_ = now + 30s;
            Log(std::string("Home level-up notice check failed: ") + error.what());
        }
    }

    void CheckHutTip(Runtime& r, Clock::time_point now) {
        if (now < nextTipCheck_ || !(hutManaging_ || offlineRunning_ || hutController_.Pending() ||
                                     smartRunning_ || hatching_ ||
                                     crafting_ || cooking_ || elementRunning_ ||
                                     goods_.HasPending() || cook_.HasPending() || smartCookProducer_.HasPending() ||
                                     smartMillState_.HasPending() || elementFurnace_.HasPending()))
            return;
        nextTipCheck_ = now + 1s;
        try {
            const auto tip = production::CloseNetCommonTip(r);
            if (tip == production::DismissedTip::None) return;
            if (tip == production::DismissedTip::MissingSeed) {
                const auto op = hutController_.PendingOp();
                hutController_.Reject();
                Note(F("hut.log.missing_seed", "Dismissed missing seed notice, refreshing hut in 10s ({0})",
                       {op.name.empty() ? "-" : op.name}));
                return;
            }
            if (tip == production::DismissedTip::ProductionQueueFull) {
                goods_.ClearPending();
                cook_.ClearPending();
                smartCookProducer_.ClearPending();
                smartMillState_.ClearPending();
                elementFurnace_.ClearPending();
                Note(T("workshop.log.queue_full_dismissed", "Dismissed production queue full notice"));
                return;
            }
            if (const int rejectedGoods = goods_.RejectPending(); rejectedGoods > 0) {
                unsupportedRecipes_.insert(rejectedGoods);
                std::erase_if(goodsChain_.recipes, [&](const CraftRecipe& rec) { return rec.id == rejectedGoods; });
                Note(F("workshop.log.select_material_skip",
                       "Dismissed select-material mismatch notice and skipped {0}", {GoodName(rejectedGoods)}));
                Log("Select-material mismatch on recipe " + std::to_string(rejectedGoods) + ": " +
                        DescribeProductGetters(r, rejectedGoods), CABBIRD_CORE_LOG_LEVEL_V1_WARNING);
                return;
            }
            if (const int rejectedCook = cook_.RejectPending(); rejectedCook > 0) {
                Note(F("workshop.log.select_material_skip",
                       "Dismissed select-material mismatch notice and skipped {0}", {RecipeName(rejectedCook)}));
                return;
            }
            if (const int rejectedSmart = smartCookProducer_.RejectPending(); rejectedSmart > 0) {
                const int rid = rejectedSmart / 10;
                Note(F("workshop.log.select_material_skip",
                       "Dismissed select-material mismatch notice and skipped {0}", {RecipeName(rid)}));
                return;
            }
            if (const auto [rejSrc, rejDst] = elementFurnace_.RejectPending(); rejDst > 0) {
                Note(F("workshop.log.select_material_skip",
                       "Dismissed select-material mismatch notice and skipped {0}",
                       {ParticleName(rejSrc) + " -> " + ParticleName(rejDst)}));
                return;
            }
            Note(T("workshop.log.select_material_dismissed", "Dismissed select-material mismatch notice"));
        } catch (const std::exception& error) {
            nextTipCheck_ = now + 30s;
            Log(std::string("Seed notice check failed: ") + error.what());
        }
    }

    void LogHutSent(const production::HutOp& op) {
        if (op.kind == production::HutOpKind::Withdraw)
            Note(F("hut.log.withdraw_sent", "Withdrawing stack {0} × {1}", {op.name, std::to_string(op.count)}));
        else if (op.kind == production::HutOpKind::Deposit)
            Note(F("hut.log.deposit_sent", "Depositing {0} × {1}", {op.name, std::to_string(op.count)}));
        else if (op.kind == production::HutOpKind::Swap)
            Note(F("hut.log.swap_sent", "Reordering {0} ahead", {op.name}));
    }

    bool StepHutControl(Runtime& r, const production::Snapshot& data, const production::Plan& plan, bool allowSend,
                        bool topUpExisting = false) {
        if (!data.hutKnown) return false;
        bool confirmed = false;
        const auto conf = hutController_.CheckConfirm(data, settingsSeen_.confirmWait);
        if (conf.state == production::HutController::ConfirmState::Confirmed) {
            confirmed = true;
            if (conf.op.kind == production::HutOpKind::Withdraw) {
                local_.hutWithdrawn += static_cast<std::uint64_t>(std::max(0, conf.op.count));
                Note(F("hut.log.withdraw_ok", "Withdrew {0} × {1}", {conf.op.name, std::to_string(conf.op.count)}));
            } else if (conf.op.kind == production::HutOpKind::Deposit) {
                local_.hutDeposited += static_cast<std::uint64_t>(std::max(0, conf.op.count));
                Note(F("hut.log.deposit_ok", "Deposited {0} × {1}", {conf.op.name, std::to_string(conf.op.count)}));
            } else if (conf.op.kind == production::HutOpKind::Swap) {
                ++local_.hutSwapped;
                Note(F("hut.log.swap_ok", "Reordered {0} ahead", {conf.op.name}));
            }
        } else if (conf.state == production::HutController::ConfirmState::TimedOut) {
            if (conf.op.kind == production::HutOpKind::Swap)
                Note(F("hut.log.swap_timeout", "Hut reorder timed out for {0}", {conf.op.name}));
            else
                Note(F("hut.log.timeout", "Hut operation timed out for {0} × {1}", {conf.op.name, std::to_string(conf.op.count)}));
        } else if (conf.state == production::HutController::ConfirmState::Waiting) {
            return false;
        }
        if (!allowSend || hutController_.InCooldown()) return confirmed;
        const auto step = production::NextHutStep(data, plan, ActivePrioritySeeds(settingsSeen_), topUpExisting);
        if (step.kind == production::HutOpKind::Withdraw ||
            step.kind == production::HutOpKind::Deposit ||
            step.kind == production::HutOpKind::Swap) {
            hutController_.Send(r, productionLayout_, data, step);
            LogHutSent(step);
        }
        return confirmed;
    }

    void TickHut(Runtime& r) {
        RefreshPreview(r, settingsSeen_);
        if (!local_.preview || !local_.preview->hutKnown) return;
        const auto plan = production::Preview(*local_.preview, settingsSeen_.trees, settingsSeen_.planRecipes,
                                              settingsSeen_.prioritySeeds, settingsSeen_.cotton != 0);
        StepHutControl(r, *local_.preview, plan, hutManaging_);
    }

    void TickOffline(Runtime& r) {
        RefreshPreview(r, settingsSeen_);
        if (!local_.preview || !local_.preview->hutKnown) return;
        const auto& data = *local_.preview;
        const auto plan = offlineFrozenPlan_.AsPlan();
        if (StepHutControl(r, data, plan, true, true)) ++local_.offlineStepsDone;
        if (!hutController_.Pending()) {
            const auto next = production::NextHutStep(data, plan, ActivePrioritySeeds(settingsSeen_), true);
            if (next.kind == production::HutOpKind::None || next.kind == production::HutOpKind::Wait) {
                offlineRunning_ = false;
                Note(T("offline.log.done", "Offline pre-seeding queue is in place"));
            }
        }
    }

    seed_shop::Controller::StepKind StepSeedShop(Runtime& r, const production::Snapshot& data, const Settings& s) {
        using SK = seed_shop::Controller::StepKind;
        try {
            const auto needed = seed_shop::CollectNeededSeeds(data, s.planRecipes, ActivePrioritySeeds(s));
            std::string diag;
            const auto res = seedShop_.Step(r, data, needed, s.shopKeepHome, &diag);
            if (!diag.empty()) Log("SeedShop " + diag, CABBIRD_CORE_LOG_LEVEL_V1_INFO);
            if (res.kind == SK::Sent)
                Note(F("shop.log.sent", "Buying {0} × {1}", {res.name, std::to_string(res.count)}));
            else if (res.kind == SK::Purchased)
                Note(F("shop.log.bought", "Bought {0} × {1}", {res.name, std::to_string(res.count)}));
            else if (res.kind == SK::Skipped)
                Note(F("shop.log.skipped", "Skipped buying {0} today", {res.name}));
            local_.shopBought = seedShop_.PurchasedTotal();
            local_.shopSkipped = static_cast<std::uint32_t>(seedShop_.SkippedCount());
            if (const auto bal = seedShop_.Balance()) {
                local_.shopBalanceKnown = true;
                local_.shopBalance = *bal;
            }
            return res.kind;
        } catch (const std::exception& e) {
            seedShop_.ResetPending();
            Log(std::string("Seed shop step failed: ") + e.what());
            return SK::Idle;
        }
    }

    static std::string BatchMaterials(const production::CookBatch& batch) {
        std::string line;
        for (const auto& item : batch.ingredients) {
            if (!line.empty()) line += ", ";
            line += Label(item.item, item.name);
            if (item.quality) line += " " + std::to_string(item.quality) + "★";
            line += " ×" + std::to_string(item.per);
        }
        return line;
    }

    void TickSmart(Runtime& r) {
        RefreshPreview(r, settingsSeen_);
        if (!local_.preview) return;
        const auto& data = *local_.preview;
        const auto plan = production::Preview(data, settingsSeen_.trees, settingsSeen_.planRecipes,
                                              settingsSeen_.prioritySeeds, settingsSeen_.cotton != 0);

        if (settingsSeen_.smartBuy || seedShop_.Pending())
            StepSeedShop(r, data, settingsSeen_);

        if (settingsSeen_.smartHut || hutController_.Pending())
            StepHutControl(r, data, plan, settingsSeen_.smartHut != 0);

        // Send one production order per snapshot, then refresh after confirmation.
        if (cooking_ && cook_.HasPending()) return;
        if (!smartMillState_.HasPending() && (smartCookProducer_.HasPending() ||
            (settingsSeen_.smartCook && !cooking_ && Clock::now() >= smartCookNext_))) {
            std::vector<std::pair<Order, int>> orders;
            std::vector<const production::CookBatch*> batches;
            for (std::size_t i = 0; i < plan.recipes.size(); ++i) {
                const auto& rp = plan.recipes[i];
                for (const auto& batch : rp.batches) {
                    const auto& grades = data.recipes[i].grades;
                    const auto grade = std::find_if(grades.begin(), grades.end(),
                        [&](const auto& g) { return g.quality == batch.base; });
                    if (grade == grades.end() || !grade->product) continue;
                    // A queue receipt confirms quantity, not the randomized final grade.
                    const int quality = batch.fraction > 0 ? 0 : batch.base;
                    Order order{rp.id * 10 + quality, rp.id, grade->product, {}, {}};
                    for (const auto& item : batch.ingredients) {
                        order.items.push_back(item.item);
                        order.per.push_back(item.per);
                    }
                    orders.emplace_back(std::move(order), static_cast<int>(std::min<production::Count>(batch.units, kMaximumUnits)));
                    batches.push_back(&batch);
                }
            }
            const auto res = smartCookProducer_.Tick(
                r, CookBuildings(r, layout_), orders,
                [&](int building, int recipe) {
                    const auto it = data.cookSites.find(recipe);
                    return it != data.cookSites.end() && it->second.contains(building);
                },
                true, true, settingsSeen_.confirmWait, true);
            // A full queue cannot accept new materials. Idle machines still watch the changing plan.
            smartCookNext_ = res.outcome == Outcome::Full ? NextCheck(res.wake) : Clock::time_point{};
            const int key = res.sentKey ? res.sentKey : (res.confirmedKey ? res.confirmedKey : res.refusedKey);
            if (key > 0) {
                const int rid = key / 10;
                const int q = key % 10;
                std::string rname = RecipeName(rid);
                for (const auto& e : data.recipes) if (e.id == rid) { rname = Label(e.id, e.name); break; }
                const auto grade = q ? std::to_string(q) + "★" : T("smart.mixed", "Mixed grades");
                if (res.sentKey) {
                    const auto& batch = *batches[res.sentIndex];
                    Note(F("smart.log.cook_sent", "Smart cook sent {0} ({1}) × {2}, per dish {3}",
                           {rname, grade, std::to_string(res.sentUnits), BatchMaterials(batch)}));
                } else if (res.confirmedKey) {
                    local_.smartCooked += static_cast<std::uint64_t>(res.confirmedUnits);
                    RecordFinalOutput(0, rid, q, rname, static_cast<std::uint64_t>(std::max(0, res.confirmedUnits)));
                    Note(F("smart.log.cooked", "Smart cook confirmed {0} ({1}) × {2}",
                           {rname, grade, std::to_string(res.confirmedUnits)}));
                } else {
                    Note(F("smart.log.cook_timeout", "Cook confirmation timed out, retrying {0} ({1}) in 60s",
                           {rname, grade}));
                }
            }
            if (smartCookProducer_.HasPending() || res.outcome == Outcome::Wait) return;
        }

        if ((settingsSeen_.smartMill && Clock::now() >= smartMillNext_) || smartMillState_.HasPending()) {
            std::vector<mill::Job> jobs;
            std::map<int, std::size_t> jobIndex;
            for (const auto& d : plan.demands) {
                if (d.rawItem <= 0 || d.millJobs <= 0) continue;
                const int units = static_cast<int>(std::min<production::Count>(d.millJobs, kMaximumUnits));
                if (const auto it = jobIndex.find(d.rawItem); it != jobIndex.end()) {
                    jobs[it->second].units = static_cast<int>(
                        std::min<production::Count>(kMaximumUnits, production::Count(jobs[it->second].units) + units));
                } else {
                    jobIndex[d.rawItem] = jobs.size();
                    jobs.push_back({d.rawItem, units});
                }
            }
            const auto res = smartMillState_.Tick(r, productionLayout_.mill, jobs, 0, true, settingsSeen_.confirmWait, true);
            smartMillNext_ = res.outcome == mill::Outcome::Full ? NextCheck(res.wake) : Clock::time_point{};
            if (res.sentCrop > 0) {
                Note(F("smart.log.mill_sent", "Smart mill sent {0} × {1}, stock {2}",
                       {mill::ItemName(r, res.sentCrop), std::to_string(res.sentUnits),
                        std::to_string(mill::Have(r, mill::Bag(r), res.sentCrop))}));
            } else if (res.refusedCrop > 0) {
                Note(F("smart.log.mill_timeout", "Mill confirmation timed out, retrying {0} in 60s",
                       {mill::ItemName(r, res.refusedCrop)}));
            } else if (res.confirmedCrop > 0) {
                local_.smartMilled += static_cast<std::uint64_t>(std::max(0, res.confirmedUnits));
                Note(F("smart.log.milled", "Smart mill confirmed {0} × {1}",
                       {mill::ItemName(r, res.confirmedCrop), std::to_string(res.confirmedUnits)}));
            }
        }
    }

    void Execute(Runtime& r, const Command& command) {
        switch (command.kind) {
        case Kind::Preview:
            RefreshPreview(r, command.settings);
            break;
        case Kind::StartSmart:
            settingsSeen_ = command.settings;
            hutManaging_ = false;
            offlineRunning_ = false;
            hutController_.Reset();
            smartMillState_ = {};
            smartCookProducer_.Reset();
            smartCookNext_ = smartMillNext_ = {};
            smartRunning_ = true;
            nextTick_ = {};
            Note(command.resumed ? T("smart.log.resumed", "Smart production picked up from the last session")
                                 : T("smart.log.start", "Started smart closed-loop production"));
            break;
        case Kind::StopSmart:
            if (smartRunning_) Note(T("smart.log.stop", "Stopped smart closed-loop production"));
            smartRunning_ = false;
            break;
        case Kind::StartOffline:
            settingsSeen_ = command.settings;
            smartRunning_ = false;
            hutManaging_ = false;
            hutController_.Reset();
            RefreshPreview(r, command.settings);
            if (!local_.preview || !local_.preview->hutKnown) {
                Note(T("hut.log.unavailable", "Planting hut data unavailable"));
                break;
            }
            offlineFrozenPlan_ = production::PlanOffline(
                *local_.preview, command.settings.trees, command.settings.planRecipes,
                ActivePrioritySeeds(command.settings),
                command.settings.offlineHours, command.settings.offlineCycleMin);
            if (offlineFrozenPlan_.order.empty()) {
                Note(T("offline.log.none", "No seeds available for offline pre-seeding"));
                break;
            }
            local_.offlineStepsDone = 0;
            offlineRunning_ = true;
            nextTick_ = {};
            Note(F("offline.log.start", "Started offline pre-seeding ({0} h, {1} seeds planned)",
                   {std::to_string(command.settings.offlineHours), std::to_string(offlineFrozenPlan_.totalAssigned)}));
            break;
        case Kind::StopOffline:
            if (offlineRunning_) Note(T("offline.log.stop", "Stopped offline pre-seeding"));
            offlineRunning_ = false;
            break;
        case Kind::BuySeeds:
            settingsSeen_ = command.settings;
            buyingSeeds_ = true;
            nextTick_ = {};
            Note(T("shop.log.start", "Checking home shop for needed seeds"));
            break;
        case Kind::ResetShopSkip:
            seedShop_.ResetSkipped();
            local_.shopSkipped = 0;
            Note(T("shop.log.reset_skip", "Cleared today's skipped seed purchases"));
            break;
        case Kind::ResetOutput:
            outputStats_.date = TodayDate();
            outputStats_.entries.clear();
            local_.dailyOutput = outputStats_;
            if (!outputStatsStore_.Queue(Json(outputStats_))) Log("daily output stats could not be queued for saving");
            break;
        case Kind::StartHut:
            settingsSeen_ = command.settings;
            offlineRunning_ = false;
            hutController_.Reset();
            hutManaging_ = true;
            nextTick_ = {};
            Note(T("hut.log.start", "Started planting hut management"));
            break;
        case Kind::StopHut:
            if (hutManaging_) Note(T("hut.log.stop", "Stopped planting hut management"));
            hutManaging_ = false;
            break;
        case Kind::HutStepOnce:
            if (hutController_.Pending()) {
                Note(T("hut.log.busy", "Waiting for the previous hut operation to confirm"));
                break;
            }
            RefreshPreview(r, command.settings);
            if (!local_.preview || !local_.preview->hutKnown) {
                Note(T("hut.log.unavailable", "Planting hut data unavailable"));
                break;
            }
            {
                const auto plan = production::Preview(*local_.preview, command.settings.trees, command.settings.planRecipes,
                                                      command.settings.prioritySeeds, command.settings.cotton != 0);
                const auto step = production::NextHutStep(*local_.preview, plan, ActivePrioritySeeds(command.settings));
                if (step.kind == production::HutOpKind::Withdraw ||
                    step.kind == production::HutOpKind::Deposit ||
                    step.kind == production::HutOpKind::Swap) {
                    hutController_.Send(r, productionLayout_, *local_.preview, step);
                    LogHutSent(step);
                    nextTick_ = Clock::now() + 1s;
                } else if (step.kind == production::HutOpKind::Wait) {
                    Note(F("hut.log.wait", "Waiting for {0} in storage to run out", {step.name}));
                } else {
                    Note(T("hut.log.none", "No planting hut action needed"));
                }
            }
            break;
        case Kind::HutWithdraw:
        case Kind::HutDeposit:
            if (hutController_.Pending()) {
                Note(T("hut.log.busy", "Waiting for the previous hut operation to confirm"));
                break;
            }
            RefreshPreview(r, command.settings);
            if (!local_.preview || !local_.preview->hutKnown) {
                Note(T("hut.log.unavailable", "Planting hut data unavailable"));
                break;
            }
            hutController_.Send(r, productionLayout_, *local_.preview, command.hutOp);
            LogHutSent(command.hutOp);
            nextTick_ = Clock::now() + 1s;
            break;
        case Kind::StartHatch:
            hatchRun_ = settingsSeen_ = command.settings;
            hatchery_.Reset();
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
            loggedGoodsTiers_ = false;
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
            else if (goodsRun_.goodsMode == 2) Note(T("workshop.log.goods_smart", "Started continuous goods production"));
            else Note(goodsRun_.goodsMode == 0 ? T("workshop.log.goods_start", "Goods started: manual targets")
                                          : T("workshop.log.goods_rising", "Goods started: today's rising goods"));
            break;
        case Kind::StopGoods:
            if (crafting_) Note(T("workshop.log.goods_stop", "Goods stopped"));
            crafting_ = false;
            break;
        case Kind::StartElement:
            settingsSeen_ = command.settings;
            elementFurnace_.Reset();
            lastElementDiag_.clear();
            nextTick_ = {};
            elementRunning_ = true;
            elementHome_ = {command.resumed, false};
            Note(command.resumed ? T("workshop.log.element_resumed", "Elemental balance picked up from the last session")
                                 : T("workshop.log.element_start", "Started elemental particle balancing"));
            break;
        case Kind::StopElement:
            if (elementRunning_) Note(T("workshop.log.element_stop", "Stopped elemental particle balancing"));
            elementRunning_ = false;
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
            hatchHome_.next = cookHome_.next = goodsHome_.next = elementHome_.next = {};
            smartCookNext_ = smartMillNext_ = {};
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
                    p.CheckHomeLevelUp(runtime, now);
                    p.CheckHutTip(runtime, now);
                    // Collect toggles, interval and confirm wait follow the latest settings; targets stay as started.
                    p.nextTick_ = now + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<float>(p.settingsSeen_.interval));
                    const bool hatch = p.hatching_ && now >= p.hatchHome_.next;
                    const bool cook = p.cooking_ && now >= p.cookHome_.next;
                    const bool goods = p.crafting_ && now >= p.goodsHome_.next;
                    const bool element = p.elementRunning_ && now >= p.elementHome_.next;
                    if (hatch || cook || goods || element) p.Refresh(runtime, p.local_.detail, p.settingsSeen_);
                    if (hatch) p.TickHatch(runtime);
                    if (cook) p.TickCook(runtime);
                    if (goods) p.TickGoods(runtime);
                    if (element) p.TickElement(runtime);
                    if (p.smartRunning_) p.TickSmart(runtime);
                    else if (p.offlineRunning_) p.TickOffline(runtime);
                    else if (p.hutManaging_ || p.hutController_.Pending()) p.TickHut(runtime);
                    if (!p.smartRunning_ && (p.buyingSeeds_ || p.seedShop_.Pending())) {
                        if (!p.local_.preview) p.RefreshPreview(runtime, p.settingsSeen_);
                        if (p.local_.preview) {
                            const auto sk = p.StepSeedShop(runtime, *p.local_.preview, p.settingsSeen_);
                            if (p.buyingSeeds_ && sk == seed_shop::Controller::StepKind::Idle && !p.seedShop_.Pending()) {
                                p.buyingSeeds_ = false;
                                p.Note(p.T("shop.log.done", "Seed purchase check finished"));
                            }
                        }
                    }
                    // Keep popup handling responsive while expensive queue scans sleep.
                    if (!p.smartRunning_ && !p.offlineRunning_ && !p.hutManaging_ && !p.hutController_.Pending())
                        p.nextTick_ = p.nextLevelUpCheck_;
                    const auto schedule = [&](bool running, const Home& home) {
                        if (running) p.nextTick_ = std::min(p.nextTick_, home.next > now ? home.next : p.NextCheck({}));
                    };
                    schedule(p.hatching_, p.hatchHome_);
                    schedule(p.cooking_, p.cookHome_);
                    schedule(p.crafting_, p.goodsHome_);
                    schedule(p.elementRunning_, p.elementHome_);
                    if (p.seedShop_.Pending() || p.buyingSeeds_)
                        p.nextTick_ = std::min(p.nextTick_, now + 200ms);
                    // Every running task waits for the home: look again in a while, not every interval.
                    if (p.Running() && !p.smartRunning_ && !p.offlineRunning_ && !p.hutManaging_ && !p.buyingSeeds_ &&
                        !p.hutController_.Pending() && !p.seedShop_.Pending() &&
                        (!p.hatching_ || p.hatchHome_.waiting) && (!p.cooking_ || p.cookHome_.waiting) &&
                        (!p.crafting_ || p.goodsHome_.waiting) && (!p.elementRunning_ || p.elementHome_.waiting))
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
            p.local_.elementRunning = p.elementRunning_;
            p.local_.hutManaging = p.hutManaging_;
            p.local_.smartRunning = p.smartRunning_;
            p.local_.offlineRunning = p.offlineRunning_;
            p.local_.buyingSeeds = p.buyingSeeds_;
            p.local_.hutPending = p.hutController_.Pending();
            p.local_.hutPendingOp = p.hutController_.PendingOp();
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

    void Send(Kind kind) { outbox_.push_back({kind, settings_, detail_, false, {}}); }
    void SendHutOp(Kind kind, production::HutOp op) { outbox_.push_back({kind, settings_, detail_, false, std::move(op)}); }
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
                Text(F("workshop.hatch.card_skipped", "{0} eggs skipped for lack of catch cards", {std::to_string(shown_.cardSkipped)}));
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
            Text(pot.name.empty()
                     ? F("workshop.site", "Queue {0}/{1}, {2} in production, {3} ready",
                         {std::to_string(pot.queued), std::to_string(pot.max), std::to_string(pot.left), std::to_string(pot.done)})
                     : F("workshop.site_named", "{0}  Queue {1}/{2}, {3} in production, {4} ready",
                         {pot.name, std::to_string(pot.queued), std::to_string(pot.max), std::to_string(pot.left), std::to_string(pot.done)}));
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
                    if (running || recipe.id == production::kSmallBoboCake)
                        Text(job && job->custom ? T("workshop.cook.custom", "Custom") : std::to_string(quality));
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
        if (running || recipe->id == production::kSmallBoboCake) return;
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
        const bool any = s.goodsMode == 0
            ? std::any_of(s.goods.begin(), s.goods.end(), [](const GoodsJob& job) { return job.units > 0; })
            : !s.goodsSelected.empty();
        StartStop(running, Kind::StartGoods, Kind::StopGoods, any);
        if (running) {
            SameLine();
            Text(F("workshop.goods.running", "Running, {0} goods ordered", {std::to_string(shown_.crafted)}));
        }
        if (shown_.benches.empty()) Text(T("workshop.goods.no_site", "No workbench or studio in the home"));
        for (const auto& bench : shown_.benches)
            Text(bench.name.empty()
                     ? F("workshop.site", "Queue {0}/{1}, {2} in production, {3} ready",
                         {std::to_string(bench.queued), std::to_string(bench.max), std::to_string(bench.left), std::to_string(bench.done)})
                     : F("workshop.site_named", "{0}  Queue {1}/{2}, {3} in production, {4} ready",
                         {bench.name, std::to_string(bench.queued), std::to_string(bench.max), std::to_string(bench.left), std::to_string(bench.done)}));
        if (s.goodsMode == 2 && !shown_.craftSites.empty()) {
            int totalQueued{}, totalMax{}, totalLeft{}, totalDone{};
            for (const auto& site : shown_.craftSites) {
                totalQueued += site.queued;
                totalMax += site.max;
                totalLeft += site.left;
                totalDone += site.done;
            }
            Text(F("workshop.goods.chain_sites",
                   "Intermediate buildings {0}, queue {1}/{2}, {3} in production, {4} ready",
                   {std::to_string(shown_.craftSites.size()), std::to_string(totalQueued),
                    std::to_string(totalMax), std::to_string(totalLeft), std::to_string(totalDone)}));
        }
        if (!running) {
            if (Selected(T("workshop.goods.manual", "Manual targets"), s.goodsMode == 0)) s.goodsMode = 0;
            SameLine();
            if (Selected(T("workshop.goods.rising", "Today's rising goods"), s.goodsMode == 1)) s.goodsMode = 1;
            SameLine();
            if (Selected(T("workshop.goods.smart", "Continuous production"), s.goodsMode == 2) && s.goodsMode != 2) {
                s.goodsMode = 2;
                Send(Kind::Refresh);
            }
            if (s.goodsMode == 2) {
                Check(T("workshop.goods.auto_batch", "Smart batch size"), s.goodsAutoBatch);
                if (!s.goodsAutoBatch) {
                    Units(T("workshop.goods.batch", "Max crafts per batch"), s.goodsBatch, kMaximumUnits, 160);
                    s.goodsBatch = std::max(1, s.goodsBatch);
                }
            }
            if (s.goodsMode == 1) {
                Units(T("workshop.goods.rising_units", "Units of each rising good"), s.risingUnits, kMaximumUnits, 160);
                s.risingUnits = std::max(1, s.risingUnits);
            }
            if (s.goodsMode != 0 && !shown_.goods.empty()) {
                if (Button(T("workshop.goods.select_all", "Select all") + "##goods-sel-all")) {
                    s.goodsSelected.clear();
                    for (const auto& good : shown_.goods) {
                        if (!good.locked && s.goodsSelected.size() < kMaximumEntries)
                            s.goodsSelected.push_back(good.id);
                    }
                }
                SameLine();
                if (Button(T("workshop.goods.clear_selected", "Clear") + "##goods-sel-clr", !s.goodsSelected.empty()))
                    s.goodsSelected.clear();
            }
        }
        Check(T("workshop.collect", "Collect finished products"), s.goodsCollect);
        if (shown_.goods.empty()) return;
        const bool manual = s.goodsMode == 0;
        const bool smart = s.goodsMode == 2;
        if (smart && !shown_.marketError.empty()) {
            Text(T("workshop.goods.unavailable", "Cannot read the board or prices, new orders paused"));
            return;
        }
        if (!ui_->begin_child(ui_->user, StringView("workshop-goods"), 0, 0, 0)) {
            ui_->end_child(ui_->user);
            return;
        }
        const char* tableId = manual ? "workshop-goods-manual-table"
                                     : (smart ? "workshop-goods-smart-table" : "workshop-goods-rising-table");
        const int tableCols = manual ? 6 : (smart ? 9 : 7);
        if (ui_->begin_table(ui_->user, StringView(tableId), tableCols, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (!manual && Column()) Text(T("workshop.col.produce", "Produce"));
            if (Column()) Text(T("workshop.col.good", "Good"));
            if (Column()) Text(T("workshop.col.price", "Price"));
            if (Column()) Text(T("workshop.col.materials", "Materials"));
            if (Column()) Text(T("workshop.col.possible", "Possible"));
            if (smart && Column()) Text(T("workshop.goods.sell", "Unit price"));
            if (smart && Column()) Text(T("workshop.goods.stock", "Stock + queued"));
            if (Column()) Text(smart ? T("workshop.goods.need", "Board demand") : T("workshop.col.target", "Target"));
            if (Column()) Text(smart ? T("workshop.goods.short", "Shortfall") : T("workshop.col.left", "Left"));
            for (const auto& good : shown_.goods) {
                ui_->table_next_row(ui_->user);
                const auto id = std::to_string(good.id);
                auto selIt = std::find(s.goodsSelected.begin(), s.goodsSelected.end(), good.id);
                int checked = selIt != s.goodsSelected.end() ? 1 : 0;
                if (!manual && Column()) {
                    if (good.locked) Text("-");
                    else if (!running) {
                        if (ui_->checkbox(ui_->user, StringView("##goods-sel-" + id), &checked)) {
                            if (checked && selIt == s.goodsSelected.end() && s.goodsSelected.size() < kMaximumEntries)
                                s.goodsSelected.push_back(good.id);
                            else if (!checked)
                                std::erase(s.goodsSelected, good.id);
                        }
                    } else {
                        Text(checked ? T("workshop.yes", "Yes") : std::string{"-"});
                    }
                }
                if (Column()) Text(Label(good.out, good.name));
                if (Column()) Text(Price(good.price));
                int possible = good.materials.empty() ? 0 : INT32_MAX;
                std::string materials;
                for (const auto& material : good.materials) {
                    materials += (materials.empty() ? "" : ", ") + Label(material.item, material.name) + " x" + std::to_string(material.per);
                    possible = std::min(possible, material.per > 0 ? material.have / material.per : 0);
                }
                if (Column()) Text(materials);
                if (Column()) {
                    const int shownPossible = (smart && good.craftable >= 0) ? good.craftable : possible;
                    Text(good.locked ? T("workshop.locked", "Locked") : std::to_string(shownPossible));
                }
                if (smart) {
                    if (Column()) Text(good.sell > 0 ? std::to_string(good.sell) : "-");
                    if (Column()) Text(F("workshop.goods.available", "{0} + {1}", {std::to_string(good.owned), std::to_string(good.queued)}));
                    if (Column()) Text(std::to_string(good.demand));
                    if (Column()) Text(std::to_string(good.Shortfall()));
                    continue;
                }
                if (Column()) {
                    auto it = std::find_if(s.goods.begin(), s.goods.end(), [&](const GoodsJob& job) { return job.recipe == good.id; });
                    int units = it == s.goods.end() ? 0 : it->units;
                    if (!manual) Text(good.price > 0 && !good.locked && checked ? std::to_string(s.risingUnits) : std::string{"-"});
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

    void DrawElement() {
        auto& s = settings_;
        const bool running = shown_.elementRunning;
        StartStop(running, Kind::StartElement, Kind::StopElement, true);
        if (running) {
            SameLine();
            Text(F("workshop.element.running", "Running, {0} balanced conversions ordered",
                   {std::to_string(shown_.elementBalanced)}));
        }
        if (shown_.elementFurnaces.empty()) Text(T("workshop.element.no_site", "No elemental stone furnace in the home"));
        for (const auto& furnace : shown_.elementFurnaces) {
            Text(furnace.name.empty()
                     ? F("workshop.site", "Queue {0}/{1}, {2} in production, {3} ready",
                         {std::to_string(furnace.queued), std::to_string(furnace.max),
                          std::to_string(furnace.left), std::to_string(furnace.done)})
                     : F("workshop.site_named", "{0}  Queue {1}/{2}, {3} in production, {4} ready",
                         {furnace.name, std::to_string(furnace.queued), std::to_string(furnace.max),
                          std::to_string(furnace.left), std::to_string(furnace.done)}));
        }
        Check(T("workshop.collect", "Collect finished products"), s.elementCollect);
        Check(T("workshop.element.to_rare", "Allow common -> light/dark (10:1)"), s.elementToRare);
        if (shown_.particles.empty()) {
            Text(T("workshop.element.empty", "No elemental particle recipes found"));
            return;
        }
        if (!ui_->begin_child(ui_->user, StringView("workshop-element"), 0, 0, 0)) {
            ui_->end_child(ui_->user);
            return;
        }
        if (ui_->begin_table(ui_->user, StringView("workshop-element-table"), 4, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("workshop.col.particle", "Particle"));
            if (Column()) Text(T("workshop.col.current", "Current"));
            if (Column()) Text(T("workshop.col.cap", "Cap"));
            if (Column()) Text(T("workshop.col.queued", "Queued"));
            for (const auto& p : shown_.particles) {
                ui_->table_next_row(ui_->user);
                if (Column()) Text(Label(p.currency, p.name));
                if (Column()) Text(std::to_string(p.have));
                if (Column()) Text(p.cap > 0 ? std::to_string(p.cap) : std::string{"-"});
                if (Column()) Text(p.queued > 0 ? std::to_string(p.queued) : std::string{"-"});
            }
            ui_->end_table(ui_->user);
        }
        ui_->end_child(ui_->user);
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
    std::string OutputProductLabel(int kind, const std::string& name, int quality) const {
        if (kind == 0 && quality > 0)
            return F("workshop.output.dish_quality", "{0} ({1}*)", {name, std::to_string(quality)});
        return name;
    }
    void DrawOutput() {
        using std::to_string;
        std::uint64_t totalCook{}, totalGoods{};
        for (const auto& e : shown_.dailyOutput.entries) {
            if (e.kind == 0) totalCook += e.count;
            else totalGoods += e.count;
        }
        Text(F("workshop.output.summary", "Today's final output: {0} (Goods {1}, Cook {2})",
               {to_string(totalCook + totalGoods), to_string(totalGoods), to_string(totalCook)}));
        SameLine();
        if (Button(T("workshop.output.reset", "Clear today") + "##output-reset", !shown_.dailyOutput.entries.empty())) {
            Send(Kind::ResetOutput);
            Exchange();
        }
        if (!ui_->begin_child(ui_->user, StringView("workshop-output"), 0, 0, 0)) {
            ui_->end_child(ui_->user);
            return;
        }
        Text(T("workshop.output.active", "In production (final products)"));
        if (shown_.activeOutputs.empty()) {
            Text(T("workshop.output.active_empty", "No final products currently in production"));
        } else if (ui_->begin_table(ui_->user, StringView("workshop-output-active-table"), 5, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("workshop.col.kind", "Category"));
            if (Column()) Text(T("workshop.col.product", "Product"));
            if (Column()) Text(T("workshop.col.site", "Building"));
            if (Column()) Text(T("workshop.col.in_prod", "In production"));
            if (Column()) Text(T("workshop.col.ready", "Ready"));
            for (const auto& row : shown_.activeOutputs) {
                ui_->table_next_row(ui_->user);
                if (Column()) Text(row.kind == 0 ? T("workshop.output.kind_cook", "Cook") : T("workshop.output.kind_goods", "Goods"));
                if (Column()) Text(OutputProductLabel(row.kind, row.name, row.quality));
                if (Column()) Text(row.site.empty() ? std::string{"-"} : row.site);
                if (Column()) Text(to_string(row.left));
                if (Column()) Text(to_string(row.done));
            }
            ui_->end_table(ui_->user);
        }
        ui_->separator(ui_->user);
        Text(F("workshop.output.today", "Produced today ({0})",
               {shown_.dailyOutput.date.empty() ? TodayDate() : shown_.dailyOutput.date}));
        if (shown_.dailyOutput.entries.empty()) {
            Text(T("workshop.output.today_empty", "No final output recorded today"));
        } else if (ui_->begin_table(ui_->user, StringView("workshop-output-today-table"), 3, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("workshop.col.kind", "Category"));
            if (Column()) Text(T("workshop.col.product", "Product"));
            if (Column()) Text(T("workshop.col.today_count", "Today's output"));
            auto sorted = shown_.dailyOutput.entries;
            std::sort(sorted.begin(), sorted.end(), [](const DailyOutputEntry& a, const DailyOutputEntry& b) {
                if (a.kind != b.kind) return a.kind > b.kind;
                if (a.count != b.count) return a.count > b.count;
                if (a.id != b.id) return a.id < b.id;
                return a.quality > b.quality;
            });
            for (const auto& e : sorted) {
                ui_->table_next_row(ui_->user);
                if (Column()) Text(e.kind == 0 ? T("workshop.output.kind_cook", "Cook") : T("workshop.output.kind_goods", "Goods"));
                if (Column()) Text(OutputProductLabel(e.kind, e.name, e.quality));
                if (Column()) Text(to_string(e.count));
            }
            ui_->end_table(ui_->user);
        }
        ui_->end_child(ui_->user);
    }
    void DrawPreview() {
        const auto now = Clock::now();
        std::vector<int> currentRecipeIds;
        for (const auto& r : settings_.planRecipes) currentRecipeIds.push_back(r.recipe);
        if (shown_.smartRunning) {
            if (Button(T("smart.action.stop", "Stop smart production"))) {
                Send(Kind::StopSmart);
                Exchange();
            }
        } else {
            const bool canStartSmart = layoutError_.empty() && !shown_.offlineRunning &&
                                       (!shown_.preview || shown_.preview->hutKnown || !settings_.smartHut);
            if (Button(T("smart.action.start", "Start smart production"), canStartSmart)) {
                Send(Kind::StartSmart);
                Exchange();
            }
        }
        SameLine();
        if (Button(T("preview.refresh", "Refresh preview")) || now >= nextPreview_ || currentRecipeIds != lastPreviewRecipes_) {
            nextPreview_ = now + 15s;
            lastPreviewRecipes_ = currentRecipeIds;
            Send(Kind::Preview);
            Exchange();
        }
        if (shown_.smartRunning) {
            using std::to_string;
            Wrapped(F("smart.status.running", "Smart running   Hut +{0}/-{1}/swap {2}   Milled {3}   Cooked {4}   Bought {5}",
                      {to_string(shown_.hutDeposited), to_string(shown_.hutWithdrawn), to_string(shown_.hutSwapped),
                       to_string(shown_.smartMilled), to_string(shown_.smartCooked), to_string(shown_.shopBought)}));
        }
        const auto treesBefore = settings_.trees;
        const auto cottonBefore = settings_.cotton;
        const auto recipesBefore = settings_.planRecipes;
        const auto priorityBefore = settings_.prioritySeeds;
        const auto hoursBefore = settings_.offlineHours;
        const auto cycleBefore = settings_.offlineCycleMin;
        Check(T("smart.opt.hut", "Hut queue"), settings_.smartHut);
        SameLine();
        Check(T("smart.opt.mill", "Smart mill"), settings_.smartMill);
        SameLine();
        Check(T("smart.opt.cook", "Optimize cooking sales"), settings_.smartCook);
        SameLine();
        Check(T("smart.opt.buy", "Auto buy seeds"), settings_.smartBuy);
        Units(T("preview.trees", "Plots occupied by trees"), settings_.trees, 4096, 180);
        const int hutCount = shown_.preview && shown_.preview->hutKnown
            ? static_cast<int>(shown_.preview->hutStacks.size()) : 0;
        if (Selected(T("preview.sub.overview", "Overview"), previewSubTab_ == 0)) previewSubTab_ = 0;
        SameLine();
        if (Selected(F("preview.sub.hut", "Planting hut ({0}/11)", {std::to_string(hutCount)}), previewSubTab_ == 1))
            previewSubTab_ = 1;
        SameLine();
        if (Selected(T("preview.sub.offline", "Offline prep"), previewSubTab_ == 2)) previewSubTab_ = 2;
        SameLine();
        if (Selected(F("preview.sub.dishes", "Dishes ({0})", {std::to_string(settings_.planRecipes.size())}), previewSubTab_ == 3))
            previewSubTab_ = 3;
        SameLine();
        if (Selected(F("preview.sub.priority", "Priority seeds ({0})", {std::to_string(settings_.prioritySeeds.size())}), previewSubTab_ == 4))
            previewSubTab_ = 4;

        if (!shown_.previewError.empty())
            Wrapped(T("preview.failed", "Cannot read home data. Refresh after the home loads"));
        if (!shown_.preview) return;
        const auto& data = *shown_.preview;
        const bool planChanged = treesBefore != settings_.trees || cottonBefore != settings_.cotton ||
                                 recipesBefore != settings_.planRecipes || priorityBefore != settings_.prioritySeeds;
        const bool offlineChanged = planChanged || hoursBefore != settings_.offlineHours ||
                                    cycleBefore != settings_.offlineCycleMin;
        if (planChanged || planned_ != shown_.preview) {
            plan_ = production::Preview(data, settings_.trees, settings_.planRecipes, settings_.prioritySeeds, settings_.cotton != 0);
        }
        if (offlineChanged || planned_ != shown_.preview) {
            offlinePlan_ = production::PlanOffline(data, settings_.trees, settings_.planRecipes,
                                                   ActivePrioritySeeds(settings_),
                                                   settings_.offlineHours, settings_.offlineCycleMin);
        }
        planned_ = shown_.preview;
        if (ui_->begin_child(ui_->user, StringView("production-preview"), 0, 0, 0)) {
            if (previewSubTab_ == 0) DrawPreviewOverview(data);
            else if (previewSubTab_ == 1) DrawPreviewHut(data);
            else if (previewSubTab_ == 2) DrawPreviewOffline(data);
            else if (previewSubTab_ == 3) DrawPreviewDishes(data);
            else DrawPreviewPriority(data);
        }
        ui_->end_child(ui_->user);
    }

    void DrawSwitchWarning(const production::Snapshot& data) {
        if (!data.cropSettingsKnown || (!data.autoHarvestSeedToPlant && !data.chooseMoreStarsSeedToPlant)) return;
        Wrapped(F("hut.switch.warn", "Turn off in-game Auto-seed ({0}) and Higher-star ({1}) switches",
                  {data.autoHarvestSeedToPlant ? T("hut.switch.on", "ON") : T("hut.switch.off", "OFF"),
                   data.chooseMoreStarsSeedToPlant ? T("hut.switch.on", "ON") : T("hut.switch.off", "OFF")}));
    }

    std::string FormatDuration(production::Count sec) const {
        using std::to_string;
        sec = std::max<production::Count>(0, sec);
        const auto h = sec / 3600;
        const auto m = (sec % 3600) / 60;
        const auto s = sec % 60;
        if (h > 0) return F("offline.dur.hm", "{0}h {1}m", {to_string(h), to_string(m)});
        if (s > 0) return F("offline.dur.ms", "{0}m {1}s", {to_string(m), to_string(s)});
        return F("offline.dur.m", "{0}m", {to_string(m)});
    }

    void DrawPreviewOffline(const production::Snapshot& data) {
        using std::to_string;
        DrawSwitchWarning(data);
        const bool hasGrowTimes = std::any_of(data.seeds.begin(), data.seeds.end(),
                                              [](const auto& kv) { return kv.second.growSec > 0; });
        Units(T("offline.hours", "Offline duration (h)"), settings_.offlineHours, 48, 180);
        settings_.offlineHours = std::clamp(settings_.offlineHours, 1, 48);
        if (!hasGrowTimes) {
            Units(T("offline.cycle", "Cycle interval (min)"), settings_.offlineCycleMin, 120, 180);
            settings_.offlineCycleMin = std::clamp(settings_.offlineCycleMin, 5, 120);
        }
        if (shown_.offlineRunning) {
            if (Button(T("offline.action.stop", "Stop offline pre-seeding"))) {
                Send(Kind::StopOffline);
                Exchange();
            }
        } else {
            const bool canStartOffline = !shown_.smartRunning && !shown_.hutManaging && !shown_.hutPending &&
                                         data.hutKnown && layoutError_.empty() && !offlinePlan_.order.empty();
            if (Button(T("offline.action.start", "Run offline pre-seeding"), canStartOffline)) {
                Send(Kind::StartOffline);
                Exchange();
            }
        }
        if (shown_.offlineRunning) {
            Wrapped(F("offline.status.running", "Offline pre-seeding running   Done {0}",
                      {to_string(shown_.offlineStepsDone)}));
        }
        Wrapped(F("offline.summary", "Rotation {0}   Target {1}h   Covered {2}   Planned {3} ({4}/11 slots)",
                  {to_string(offlinePlan_.rotation), to_string(offlinePlan_.hours),
                   FormatDuration(offlinePlan_.coveredSec), to_string(offlinePlan_.totalAssigned),
                   to_string(offlinePlan_.order.size())}));
        if (!data.hutKnown) {
            Wrapped(T("preview.no_hut", "Seed storage unavailable. Estimates exclude stored seeds"));
            return;
        }
        if (offlinePlan_.order.empty()) {
            Text(T("offline.empty", "No seeds available for offline pre-seeding"));
            return;
        }
        if (ui_->begin_table(ui_->user, StringView("offline-plan-table"), 5, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("preview.col.seed", "Seed"));
            if (Column()) Text(T("offline.col.grow", "Grow time"));
            if (Column()) Text(T("preview.col.bag", "Bag"));
            if (Column()) Text(T("preview.col.stored", "Stored"));
            if (Column()) Text(T("offline.col.target", "Target"));
            for (int seedId : offlinePlan_.order) {
                const auto it = data.seeds.find(seedId);
                if (it == data.seeds.end()) continue;
                ui_->table_next_row(ui_->user);
                if (Column()) Text(it->second.name);
                if (Column()) Text(it->second.growSec > 0 ? FormatDuration(it->second.growSec) : std::string{"-"});
                if (Column()) Text(to_string(it->second.bag));
                if (Column()) Text(to_string(it->second.hut));
                if (Column()) Text(to_string(offlinePlan_.sow.at(seedId)));
            }
            ui_->end_table(ui_->user);
        }
    }

    void DrawNextHutStep(const production::HutOp& nextOp) {
        using std::to_string;
        if (nextOp.kind == production::HutOpKind::Withdraw)
            Wrapped(F("hut.next.withdraw", "Next planned step: withdraw {0} × {1}", {nextOp.name, to_string(nextOp.count)}));
        else if (nextOp.kind == production::HutOpKind::Deposit)
            Wrapped(F("hut.next.deposit", "Next planned step: deposit {0} × {1}", {nextOp.name, to_string(nextOp.count)}));
        else if (nextOp.kind == production::HutOpKind::Swap)
            Wrapped(F("hut.next.swap", "Next planned step: reorder {0} ahead", {nextOp.name}));
        else if (nextOp.kind == production::HutOpKind::Wait)
            Wrapped(F("hut.next.wait", "Next planned step: wait for {0} × {1} to run out", {nextOp.name, to_string(nextOp.count)}));
        else
            Wrapped(T("hut.next.none", "Next planned step: no hut action needed"));
    }

    void DrawPreviewHut(const production::Snapshot& data) {
        using std::to_string;
        const auto nextOp = production::NextHutStep(data, plan_, ActivePrioritySeeds(settings_));
        const bool busy = shown_.smartRunning || shown_.hutManaging || shown_.offlineRunning || shown_.hutPending;
        if (shown_.hutManaging) {
            if (Button(T("hut.action.stop", "Stop auto hut"))) {
                Send(Kind::StopHut);
                Exchange();
            }
        } else {
            const bool canStart = !shown_.smartRunning && !shown_.offlineRunning && data.hutKnown && layoutError_.empty();
            if (Button(T("hut.action.start", "Start auto hut"), canStart)) {
                Send(Kind::StartHut);
                Exchange();
            }
        }
        SameLine();
        const bool canStep = !busy && data.hutKnown && layoutError_.empty() &&
            (nextOp.kind == production::HutOpKind::Withdraw ||
             nextOp.kind == production::HutOpKind::Deposit ||
             nextOp.kind == production::HutOpKind::Swap);
        if (Button(T("hut.action.step", "Run one planned step"), canStep)) {
            Send(Kind::HutStepOnce);
            Exchange();
        }
        DrawSwitchWarning(data);
        if (shown_.hutManaging) {
            Wrapped(F("hut.status.running", "Auto hut running   Deposited {0}   Withdrawn {1}",
                      {to_string(shown_.hutDeposited), to_string(shown_.hutWithdrawn)}));
        }
        if (shown_.hutPending) {
            const auto& op = shown_.hutPendingOp;
            if (op.kind == production::HutOpKind::Withdraw)
                Wrapped(F("hut.status.pending_withdraw", "Waiting confirm: withdraw {0} × {1}", {op.name, to_string(op.count)}));
            else if (op.kind == production::HutOpKind::Deposit)
                Wrapped(F("hut.status.pending_deposit", "Waiting confirm: deposit {0} × {1}", {op.name, to_string(op.count)}));
            else if (op.kind == production::HutOpKind::Swap)
                Wrapped(F("hut.status.pending_swap", "Waiting confirm: reorder {0} ahead", {op.name}));
        }
        if (data.cropSettingsKnown) {
            Wrapped(F("hut.game_settings", "Game switches   Auto-seed: {0}   Higher-star first: {1}",
                      {data.autoHarvestSeedToPlant ? T("hut.switch.on", "ON") : T("hut.switch.off", "OFF"),
                       data.chooseMoreStarsSeedToPlant ? T("hut.switch.on", "ON") : T("hut.switch.off", "OFF")}));
        }
        if (!data.hutKnown) {
            Wrapped(T("preview.no_hut", "Seed storage unavailable. Estimates exclude stored seeds"));
            return;
        }
        Wrapped(F("hut.rewards_box", "Harvest box: {0} items   EXP {1}",
                  {to_string(data.hutRewardCount), to_string(data.hutExp)}));
        DrawNextHutStep(nextOp);

        ui_->separator(ui_->user);
        Units(T("shop.keep_home", "Home coin reserve"), settings_.shopKeepHome, seed_shop::kMaxKeepHome, 180);
        if (Button(T("shop.action.buy", "Buy needed seeds"), !shown_.buyingSeeds && !shown_.smartRunning && layoutError_.empty())) {
            Send(Kind::BuySeeds);
            Exchange();
        }
        SameLine();
        if (Button(T("shop.action.reset_skip", "Reset today's skips"))) {
            Send(Kind::ResetShopSkip);
            Exchange();
        }
        if (shown_.shopBalanceKnown) {
            Wrapped(F("shop.status.line", "Home coin {0}   Bought {1}   Skipped today {2}",
                      {to_string(static_cast<std::int64_t>(shown_.shopBalance)),
                       to_string(shown_.shopBought), to_string(shown_.shopSkipped)}));
        } else if (shown_.shopBought > 0 || shown_.shopSkipped > 0) {
            Wrapped(F("shop.status.no_balance", "Bought {0}   Skipped today {1}",
                      {to_string(shown_.shopBought), to_string(shown_.shopSkipped)}));
        }

        ui_->separator(ui_->user);
        Wrapped(F("hut.stored_title", "Current planting hut storage ({0}/11)", {to_string(data.hutStacks.size())}));
        if (data.hutStacks.empty()) {
            Text(T("hut.stored_empty", "Planting hut storage is empty"));
        } else if (ui_->begin_table(ui_->user, StringView("hut-stacks-table"), 4, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("preview.col.seed", "Seed"));
            if (Column()) Text(T("hut.col.count", "Count"));
            if (Column()) Text(T("hut.col.guid", "Slot GUID"));
            if (Column()) Text(T("preview.col.action", "Action"));
            for (const auto& stack : data.hutStacks) {
                ui_->table_next_row(ui_->user);
                if (Column()) Text(stack.name);
                if (Column()) Text(to_string(stack.count));
                if (Column()) Text(to_string(stack.guid));
                if (Column()) {
                    if (Button(T("hut.action.withdraw", "Withdraw stack") + "##hut-wd-" + to_string(stack.guid), !busy)) {
                        SendHutOp(Kind::HutWithdraw,
                                  {production::HutOpKind::Withdraw, stack.item, stack.rawItemId, stack.count, stack.guid, stack.name, 0});
                        Exchange();
                    }
                }
            }
            ui_->end_table(ui_->user);
        }

        ui_->separator(ui_->user);
        Units(T("hut.deposit_count", "Manual deposit count"), hutDepositCount_, production::kHutStackCap, 180);
        hutDepositCount_ = std::clamp(hutDepositCount_, 1, production::kHutStackCap);
        std::vector<std::pair<int, const production::Seed*>> bagSeeds;
        for (const auto& [id, seed] : data.seeds)
            if (seed.bag > 0) bagSeeds.emplace_back(id, &seed);
        if (bagSeeds.empty()) {
            Text(T("hut.bag_empty", "No seeds in bag"));
        } else if (ui_->begin_table(ui_->user, StringView("hut-bag-table"), 4, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("preview.col.seed", "Seed"));
            if (Column()) Text(T("preview.col.bag", "Bag"));
            if (Column()) Text(T("preview.col.stored", "Stored"));
            if (Column()) Text(T("preview.col.action", "Action"));
            for (const auto& [id, seed] : bagSeeds) {
                std::uint64_t existingGuid = 0;
                std::uint32_t rawId = static_cast<std::uint32_t>(id);
                int existingCount = 0;
                for (const auto& st : data.hutStacks) {
                    if (st.item != id || st.guid == 0 || st.count >= production::kHutStackCap) continue;
                    existingGuid = st.guid;
                    if (st.rawItemId) rawId = st.rawItemId;
                    existingCount = st.count;
                    break;
                }
                const int amount = existingGuid != 0
                                       ? std::min({hutDepositCount_, seed->bag, production::kHutStackCap - existingCount})
                                       : std::min(hutDepositCount_, seed->bag);
                const bool hasSlot = existingGuid != 0 || data.hutStacks.size() < 11;
                ui_->table_next_row(ui_->user);
                if (Column()) Text(seed->name);
                if (Column()) Text(to_string(seed->bag));
                if (Column()) Text(to_string(seed->hut));
                if (Column()) {
                    if (Button(T("hut.action.deposit", "Deposit") + "##hut-dp-" + to_string(id),
                               !busy && hasSlot && amount > 0)) {
                        SendHutOp(Kind::HutDeposit,
                                  {production::HutOpKind::Deposit, id, rawId, amount, existingGuid, seed->name, 0});
                        Exchange();
                    }
                }
            }
            ui_->end_table(ui_->user);
        }
    }

    void DrawPreviewOverview(const production::Snapshot& data) {
        using std::to_string;
        DrawSwitchWarning(data);
        const auto& p = plan_;
        Wrapped(F("preview.fields", "Plots {0}   Growing {1}   Dry {2}   Mature {3}   Empty {4}   Rotation {5}",
            {to_string(data.Fields()), to_string(data.growing), to_string(data.dry), to_string(data.ripe),
             to_string(data.empty), to_string(p.rotation)}));
        if (settings_.trees > data.Fields() - data.empty)
            Wrapped(T("preview.too_many", "Tree-occupied plots exceed non-empty plots"));
        if (settings_.cotton && !settings_.prioritySeeds.empty()) {
            for (int id : settings_.prioritySeeds) {
                const auto it = data.seeds.find(id);
                if (it == data.seeds.end()) continue;
                Wrapped(F("preview.priority_row", "{0}   Bag {1}   Stored {2}   Planted {3}",
                    {it->second.name, to_string(it->second.bag), to_string(it->second.hut), to_string(it->second.planted)}));
            }
        }
        if (data.hutKnown) {
            int occupied{};
            std::string stock;
            for (const auto& [id, seed] : data.seeds) {
                if (!seed.hut) continue;
                ++occupied;
                stock += F("preview.stack", "{0} × {1}   ", {seed.name, to_string(seed.hut)});
            }
            Wrapped(F("preview.hut", "Seed storage {0}/11   {1}", {to_string(occupied), stock}));
            const auto activePri = ActivePrioritySeeds(settings_);
            const auto nextOp = production::NextHutStep(data, p, activePri);
            // Fully planted plots can still leave stacks to withdraw or consume.
            if (p.order.empty() ||
                (nextOp.kind == production::HutOpKind::Deposit && data.seeds.contains(nextOp.seed) &&
                 data.seeds.at(nextOp.seed).hut > 0)) {
                if (nextOp.kind != production::HutOpKind::None) DrawNextHutStep(nextOp);
            } else {
                const auto action = production::ClassifyHut(data, p, activePri);
                if (action != production::HutAction::None) {
                    const int first = p.order.front();
                    const auto& seed = data.seeds.at(first);
                    if (action == production::HutAction::KeepPriority)
                        Wrapped(F("preview.keep_priority", "Return other seed stacks in full and keep {0} × {1} in storage",
                                  {seed.name, to_string(seed.hut)}));
                    else if (action == production::HutAction::Separate)
                        Wrapped(F("preview.separate", "Return other or excess stacks in full. Keep only {0} × {1} for the first batch",
                                  {seed.name, to_string(p.sow.at(first))}));
                    else
                        Wrapped(F("preview.wait", "Let the current stack of {0} run out before restocking", {seed.name}));
                }
            }
        } else Wrapped(T("preview.no_hut", "Seed storage unavailable. Estimates exclude stored seeds"));
        if (data.unmapped)
            Wrapped(F("preview.unknown", "Unidentified plots excluded from yield estimates: {0}", {to_string(data.unmapped)}));
        if (!data.queuesKnown)
            Wrapped(T("preview.no_queue", "Unidentified orders excluded from estimates"));

        ui_->separator(ui_->user);
        if (settings_.planRecipes.empty()) {
            Wrapped(T("preview.no_selection", "No dishes selected. Open the Dishes tab to choose recipes"));
        } else if (!data.recipeError.empty() && p.recipes.empty()) {
            Wrapped(T("preview.no_recipes", "Selected recipes could not be read. Check unlocked dishes and kitchen"));
        } else if (!p.recipes.empty()) {
            if (ui_->begin_table(ui_->user, StringView("preview-recipes-table"), 7, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
                ui_->table_next_row(ui_->user);
                if (Column()) Text(T("preview.col.recipe", "Recipe"));
                if (Column()) Text(T("preview.col.target", "Target"));
                if (Column()) Text(T("preview.col.owned", "Owned"));
                if (Column()) Text(T("preview.col.orders", "Orders"));
                if (Column()) Text(T("preview.col.remaining", "Left"));
                if (Column()) Text(T("preview.col.cook_now", "Cook"));
                if (Column()) Text(T("preview.col.extra", "Extra"));
                for (const auto& rp : p.recipes) {
                    production::Count totalCook{}, totalFuture{};
                    for (const auto& [q, c] : rp.cook) totalCook += c;
                    for (const auto& [q, f] : rp.future) totalFuture += f;
                    ui_->table_next_row(ui_->user);
                    if (Column() && Selected(rp.name + "##prev-rec-" + to_string(rp.id), previewRecipe_ == rp.id))
                        previewRecipe_ = rp.id;
                    if (Column()) Text(rp.target ? to_string(rp.target) : T("preview.continuous", "Continuous"));
                    if (Column()) Text(to_string(rp.owned));
                    if (Column()) Text(to_string(rp.queued));
                    if (Column()) Text(rp.target ? to_string(rp.shortage) : T("preview.continuous", "Continuous"));
                    if (Column()) Text(to_string(totalCook));
                    if (Column()) Text(to_string(totalFuture));
                }
                ui_->end_table(ui_->user);
            }

            const production::RecipeSnapshot* activeSnap{};
            const production::RecipePlan* activePlan{};
            for (std::size_t i = 0; i < data.recipes.size(); ++i) {
                if (data.recipes[i].id == previewRecipe_) {
                    activeSnap = &data.recipes[i];
                    activePlan = &p.recipes[i];
                    break;
                }
            }
            if (!activeSnap && !data.recipes.empty()) {
                activeSnap = &data.recipes.front();
                activePlan = &p.recipes.front();
                previewRecipe_ = activeSnap->id;
            }
            if (p.cookLimited) Wrapped(T("preview.cook_limited", "Large menu: showing the best combination found so far"));
            if (activeSnap && activePlan) {
                if (activePlan->missingPrice) Wrapped(T("preview.no_price", "Prices unavailable for this dish, using matching grades"));
                double sales = 0;
                for (const auto& batch : activePlan->batches) {
                    if (batch.value <= 0) continue;
                    sales += batch.value * static_cast<double>(batch.units);
                    const auto outcome = batch.fraction > 0
                        ? F("preview.upgrade", "{0}★, estimated {1}% to {2}★",
                            {to_string(batch.base), to_string(std::lround(100 * batch.fraction)), to_string(batch.base + 1)})
                        : to_string(batch.base) + "★";
                    Wrapped(F("preview.batch", "{0} × {1}   Estimated sales {2}   Per dish {3}",
                              {outcome, to_string(batch.units), to_string(std::llround(batch.value * static_cast<double>(batch.units))),
                               BatchMaterials(batch)}));
                }
                if (sales > 0) Text(F("preview.sales", "{0}   Estimated total sales {1}", {activeSnap->name, to_string(std::llround(sales))}));
                Wrapped(F("preview.detail_title", "{0}   Grade breakdown:", {activeSnap->name}));
                for (const auto& grade : activeSnap->grades) {
                    const int q = grade.quality;
                    if (Selected(F("preview.grade", "{0}★   Matching grades {1}   Planned base {2}   Potential extra {3}",
                                   {to_string(q), to_string(activePlan->possible.at(q)), to_string(activePlan->cook.at(q)),
                                    to_string(activePlan->future.at(q))}),
                                 previewGrade_ == q)) previewGrade_ = q;
                    if (grade.sell > 0) {
                        SameLine();
                        Text(F("preview.price", "Price {0}", {(grade.estimated ? "~" : "") + to_string(grade.sell)}));
                    }
                    SameLine();
                    Text(F("preview.owned", "Owned {0}   Orders {1}", {to_string(grade.owned), to_string(grade.queued)}));
                }
            }
        }

        ui_->separator(ui_->user);
        Wrapped(T("preview.demands_title", "Aggregated material demand"));
        if (p.demands.empty()) {
            Text(T("preview.no_demands", "No material demand yet"));
        } else if (ui_->begin_table(ui_->user, StringView("preview-demands-table"), 7, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("preview.col.grade", "Grade"));
            if (Column()) Text(T("preview.col.material", "Material"));
            if (Column()) Text(T("preview.col.need", "Need"));
            if (Column()) Text(T("preview.col.stock", "Stock"));
            if (Column()) Text(T("preview.col.mill_queue", "Mill queue"));
            if (Column()) Text(T("preview.col.missing", "Missing"));
            if (Column()) Text(T("preview.col.mill_now", "Mill now"));
            for (const auto& d : p.demands) {
                ui_->table_next_row(ui_->user);
                if (Column()) Text(to_string(d.quality));
                if (Column()) Text(d.name);
                if (Column()) Text(to_string(d.need));
                if (Column()) Text(to_string(d.stock));
                if (Column()) Text(to_string(d.queued));
                if (Column()) Text(to_string(d.missing));
                if (Column()) Text(d.millJobs > 0 ? to_string(d.millJobs) : std::string{"-"});
            }
            ui_->end_table(ui_->user);
        }

        ui_->separator(ui_->user);
        Wrapped(T("preview.rotation", "Next rotation (by per-seed min yield)"));
        if (p.hasSchedule) {
            if (ui_->begin_table(ui_->user, StringView("overview-schedule-table"), 6, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
                ui_->table_next_row(ui_->user);
                if (Column()) Text(T("preview.col.seed", "Seed"));
                if (Column()) Text(T("offline.col.grow", "Grow time"));
                if (Column()) Text(T("preview.col.yield", "Min yield"));
                if (Column()) Text(T("preview.col.planted", "Planted"));
                if (Column()) Text(T("preview.col.target_plots", "Target plots"));
                if (Column()) Text(T("preview.col.deposit_now", "Deposit"));
                for (int id : p.targetOrder) {
                    const auto it = data.seeds.find(id);
                    if (it == data.seeds.end()) continue;
                    ui_->table_next_row(ui_->user);
                    if (Column()) Text(it->second.name);
                    if (Column()) Text(it->second.growSec > 0 ? FormatDuration(it->second.growSec) : std::string{"-"});
                    if (Column()) Text(to_string(it->second.yield()));
                    if (Column()) Text(to_string(it->second.planted));
                    if (Column()) Text(to_string(p.targetPlots.at(id)));
                    if (Column()) Text(to_string(p.sow.contains(id) ? p.sow.at(id) : 0));
                }
                ui_->end_table(ui_->user);
            }
        } else {
            if (p.order.empty()) Text(T("preview.none", "No additional seeds suggested"));
            int step{};
            for (int id : p.order)
                Wrapped(F("preview.step", "{0}. {1} × {2}", {to_string(++step), data.seeds.at(id).name, to_string(p.sow.at(id))}));
        }
    }

    void DrawPreviewDishes(const production::Snapshot& data) {
        using std::to_string;
        if (Button(T("preview.dishes.clear", "Clear"))) settings_.planRecipes.clear();
        if (data.unlockedRecipes.empty()) {
            Wrapped(T("preview.dishes.empty", "No unlocked dishes found"));
            return;
        }
        if (!ui_->begin_table(ui_->user, StringView("preview-dishes-table"), 4, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) return;
        ui_->table_next_row(ui_->user);
        if (Column()) Text(T("preview.col.use", "Use"));
        if (Column()) Text(T("preview.col.recipe", "Recipe"));
        if (Column()) Text(T("preview.col.target_hint", "Target (0=continuous)"));
        if (Column()) Text(T("preview.col.order", "Order"));
        for (const auto& [id, name] : data.unlockedRecipes) {
            auto it = std::find_if(settings_.planRecipes.begin(), settings_.planRecipes.end(),
                                   [&](const PlanRecipe& p) { return p.recipe == id; });
            int enabled = it != settings_.planRecipes.end() ? 1 : 0;
            const auto sid = to_string(id);
            ui_->table_next_row(ui_->user);
            if (Column() && ui_->checkbox(ui_->user, StringView("##plan-use-" + sid), &enabled)) {
                if (enabled && it == settings_.planRecipes.end() && settings_.planRecipes.size() < kMaximumEntries) {
                    settings_.planRecipes.push_back({id, 0});
                    it = settings_.planRecipes.end() - 1;
                } else if (!enabled && it != settings_.planRecipes.end()) {
                    settings_.planRecipes.erase(it);
                    it = settings_.planRecipes.end();
                }
            }
            if (Column()) Text(name);
            if (Column()) {
                if (it != settings_.planRecipes.end()) Units("##plan-target-" + sid, it->target, kMaximumUnits, 170);
                else Text("-");
            }
            if (Column()) {
                if (it != settings_.planRecipes.end()) {
                    const std::size_t idx = static_cast<std::size_t>(it - settings_.planRecipes.begin());
                    if (Button("^##rec-up-" + sid, idx > 0))
                        std::swap(settings_.planRecipes[idx], settings_.planRecipes[idx - 1]);
                    SameLine();
                    if (Button("v##rec-dn-" + sid, idx + 1 < settings_.planRecipes.size()))
                        std::swap(settings_.planRecipes[idx], settings_.planRecipes[idx + 1]);
                } else Text("-");
            }
        }
        ui_->end_table(ui_->user);
    }

    void DrawPreviewPriority(const production::Snapshot& data) {
        using std::to_string;
        Check(T("preview.priority.enable", "Enable priority planting"), settings_.cotton);
        if (settings_.prioritySeeds.empty()) {
            Wrapped(T("preview.priority.empty", "No priority seeds configured"));
        } else if (ui_->begin_table(ui_->user, StringView("preview-priority-table"), 6, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("preview.col.order", "Order"));
            if (Column()) Text(T("preview.col.seed", "Seed"));
            if (Column()) Text(T("preview.col.bag", "Bag"));
            if (Column()) Text(T("preview.col.stored", "Stored"));
            if (Column()) Text(T("preview.col.planted", "Planted"));
            if (Column()) Text(T("preview.col.action", "Action"));
            int removeIdx = -1;
            int swapIdx = -1;
            for (std::size_t i = 0; i < settings_.prioritySeeds.size(); ++i) {
                const int id = settings_.prioritySeeds[i];
                const auto sid = to_string(id);
                const auto it = data.seeds.find(id);
                ui_->table_next_row(ui_->user);
                if (Column()) Text(to_string(i + 1));
                if (Column()) Text(it != data.seeds.end() ? it->second.name : sid);
                if (Column()) Text(it != data.seeds.end() ? to_string(it->second.bag) : "-");
                if (Column()) Text(it != data.seeds.end() ? to_string(it->second.hut) : "-");
                if (Column()) Text(it != data.seeds.end() ? to_string(it->second.planted) : "-");
                if (Column()) {
                    if (Button("^##pri-up-" + sid, i > 0)) swapIdx = static_cast<int>(i - 1);
                    SameLine();
                    if (Button("v##pri-dn-" + sid, i + 1 < settings_.prioritySeeds.size())) swapIdx = static_cast<int>(i);
                    SameLine();
                    if (Button(T("preview.priority.remove", "Remove") + "##pri-rm-" + sid)) removeIdx = static_cast<int>(i);
                }
            }
            ui_->end_table(ui_->user);
            if (swapIdx >= 0 && static_cast<std::size_t>(swapIdx + 1) < settings_.prioritySeeds.size())
                std::swap(settings_.prioritySeeds[swapIdx], settings_.prioritySeeds[swapIdx + 1]);
            if (removeIdx >= 0 && static_cast<std::size_t>(removeIdx) < settings_.prioritySeeds.size())
                settings_.prioritySeeds.erase(settings_.prioritySeeds.begin() + removeIdx);
        }

        ui_->separator(ui_->user);
        Check(T("preview.priority.only_stock", "Only show seeds with stock"), priorityOnlyStock_);
        std::vector<std::pair<int, const production::Seed*>> candidates;
        for (const auto& [id, seed] : data.seeds) {
            if (std::find(settings_.prioritySeeds.begin(), settings_.prioritySeeds.end(), id) != settings_.prioritySeeds.end())
                continue;
            if (priorityOnlyStock_ && seed.bag + seed.hut + seed.planted <= 0) continue;
            candidates.emplace_back(id, &seed);
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
            const auto ta = a.second->bag + a.second->hut + a.second->planted;
            const auto tb = b.second->bag + b.second->hut + b.second->planted;
            if (ta != tb) return ta > tb;
            return a.second->name < b.second->name;
        });
        if (!candidates.empty() && ui_->begin_table(ui_->user, StringView("preview-seed-cand"), 5, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui_->table_next_row(ui_->user);
            if (Column()) Text(T("preview.col.seed", "Seed"));
            if (Column()) Text(T("preview.col.bag", "Bag"));
            if (Column()) Text(T("preview.col.stored", "Stored"));
            if (Column()) Text(T("preview.col.planted", "Planted"));
            if (Column()) Text(T("preview.col.action", "Action"));
            for (const auto& [id, seed] : candidates) {
                ui_->table_next_row(ui_->user);
                if (Column()) Text(seed->name);
                if (Column()) Text(to_string(seed->bag));
                if (Column()) Text(to_string(seed->hut));
                if (Column()) Text(to_string(seed->planted));
                if (Column()) {
                    if (Button(T("preview.priority.add", "Add") + "##pri-add-" + to_string(id),
                               settings_.prioritySeeds.size() < kMaximumEntries))
                        settings_.prioritySeeds.push_back(id);
                }
            }
            ui_->end_table(ui_->user);
        }
    }

    void DrawContent() {
        const auto now = Clock::now();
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
        bool preview{};
        tab(T("preview.tab", "Production preview"), [&] {
            preview = true;
            DrawPreview();
        });
        if (!preview && (now >= nextRefresh_ || detail_ != sentDetail_)) {
            nextRefresh_ = now + 3s;
            sentDetail_ = detail_;
            Send(Kind::Refresh);
        }
        tab(T("workshop.tab.hatch", "Hatching"), [&] { DrawHatch(); });
        tab(T("workshop.tab.cook", "Cooking"), [&] { DrawCook(); });
        tab(T("workshop.tab.goods", "Goods"), [&] { DrawGoods(); });
        tab(T("workshop.tab.element", "Elemental Furnace"), [&] { DrawElement(); });
        tab(T("workshop.tab.output", "Output"), [&] { DrawOutput(); });
        tab(T("workshop.tab.options", "Options"), [&] { DrawOptions(); });
        tab(T("workshop.tab.log", "Log"), [&] { DrawLog(); });
        ui_->end_tab_bar(ui_->user);
    }

    const Localizer* text_{};
    const CabbirdCoreServiceV1* core_{};
    const CabbirdUiServiceV1* ui_{};
    ConfigStore config_;
    ConfigStore resume_;
    ConfigStore outputStatsStore_;
    std::atomic_bool resumeEnabled_{true};  // Render writes, Game reads
    Resume resumeSaved_;                    // Game: last state written
    std::vector<Command> resumed_;          // Load fills, Game sends once: the last session's runs
    std::optional<std::pair<std::set<int>, std::map<int, int>>> risingResume_;  // Load fills, StartGoods takes
    Home hatchHome_, cookHome_, goodsHome_, elementHome_;
    Clock::time_point smartCookNext_{}, smartMillNext_{};
    bool hatchCardWarned_{};  // the unreadable catch cards were logged for this hatching run
    Layout layout_;  // from the package Profile, immutable after Bind
    production::Layout productionLayout_;
    std::string layoutError_;

    // Render-owned.
    Settings settings_;
    std::vector<Command> outbox_;
    Shared shown_;
    Clock::time_point nextRefresh_{};
    Clock::time_point nextPreview_{};
    std::shared_ptr<const production::Snapshot> planned_;
    production::Plan plan_;
    production::OfflinePlan offlinePlan_;
    int previewSubTab_{0};
    int previewRecipe_{0};
    int previewGrade_{1};
    int priorityOnlyStock_{1};
    int hutDepositCount_{10};
    std::vector<int> lastPreviewRecipes_;
    int detail_{}, sentDetail_{-1};

    // Shared; render only try_locks.
    std::mutex lock_;
    std::vector<Command> inbox_;
    Shared status_;

    // Game-owned.
    native::Cache metadata_;
    Hatchery hatchery_;
    Producer cook_, goods_, smartCookProducer_;
    element_furnace::Controller elementFurnace_;
    mill::State smartMillState_;
    production::HutController hutController_;
    seed_shop::Controller seedShop_;
    std::map<int, std::set<int>> cookSites_, goodsSites_, craftSites_;
    std::map<int, BuildingMeta> buildingMeta_;
    GoodsChain goodsChain_;
    bool loggedGoodsTiers_{};
    std::set<int> rising_, unsupportedRecipes_;
    std::string lastElementDiag_, lastLevelUpDiag_;
    std::vector<Command> work_;
    DailyOutputStats outputStats_;
    Shared local_;
    Settings hatchRun_, cookRun_, goodsRun_, settingsSeen_;
    bool hatching_{}, cooking_{}, crafting_{}, elementRunning_{}, hutManaging_{}, smartRunning_{}, offlineRunning_{}, buyingSeeds_{};
    production::OfflinePlan offlineFrozenPlan_;
    Clock::time_point nextTick_{}, nextTipCheck_{}, nextBoardRequest_{}, nextLevelUpCheck_{};
};
} // namespace cabbird::plugins::workshop
