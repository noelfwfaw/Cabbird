// Sorts the player's accessories and soul essences by rule, then locks the good ones and smelts
// or decomposes the rest at a configurable pace.
//
// The Game domain reads the bag in bounded steps and publishes an immutable view; the window only
// reads that view and hands commands back through atomics. Requests go through the game's own
// manager methods, each item is checked again right before its request, and a smelt counts only
// once its items have left the bag.
#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "equip_native.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <windows.h>

namespace {
namespace sdk = cabbird::sdk;
namespace native = cabbird::plugins::native;
using namespace cabbird::plugins;
using equiphelper::Block;
using equiphelper::Guards;
using equiphelper::Item;
using equiphelper::Kind;
using equiphelper::Rule;
using equiphelper::game::Action;
using sdk::Ok;
using sdk::StringView;
using sdk::Succeeded;

constexpr std::string_view kId = "sakuya.equip-helper";
constexpr std::string_view kSettingsId = "equip-helper-settings";
constexpr std::size_t kScanStep = 150;     // items read per Game frame while scanning
constexpr std::size_t kShownRows = 500;    // rows drawn per list; a smelt covers only these, a lock every match

struct Settings {
    Rule accessoryLock, accessorySmelt, soulLock, soulSmelt;
    Guards guards;
    double lockDelay{0.8};
    double smeltDelay{1.5};
    double replyTimeout{12.0};
    int smeltBatch{100};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, accessoryLock, accessorySmelt, soulLock, soulSmelt, guards,
    lockDelay, smeltDelay, replyTimeout, smeltBatch)

Json IntList() { return Json{{"type", "array"}, {"items", Json{{"type", "integer"}}}}; }
Json RuleSchema() {
    return ObjectSchema({
        {"rarities", IntList()}, {"slots", IntList()}, {"sets", IntList()}, {"qualities", IntList()}, {"configs", IntList()},
        {"scoreMin", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 999}}},
        {"scoreMax", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 999}}},
    });
}
Json Schema() {
    return ObjectSchema({
        {"accessoryLock", RuleSchema()}, {"accessorySmelt", RuleSchema()},
        {"soulLock", RuleSchema()}, {"soulSmelt", RuleSchema()},
        {"guards", ObjectSchema({{"enhanced", ToggleSchema()}, {"starred", ToggleSchema()},
            {"gold", ToggleSchema()}, {"legend", ToggleSchema()}})},
        {"lockDelay", NumberSchema(0.2, 10.0)},
        {"smeltDelay", NumberSchema(0.5, 30.0)},
        {"replyTimeout", NumberSchema(3.0, 60.0)},
        {"smeltBatch", Json{{"type", "integer"}, {"minimum", 1}, {"maximum", 500}}},
    });
}
bool ValidRule(const Rule& rule) {
    return rule.scoreMin >= 0 && rule.scoreMax <= 999 && rule.scoreMin <= rule.scoreMax;
}
bool Valid(const Settings& s) {
    return ValidRule(s.accessoryLock) && ValidRule(s.accessorySmelt) && ValidRule(s.soulLock) && ValidRule(s.soulSmelt) &&
        Toggle(s.guards.enhanced) && Toggle(s.guards.starred) && Toggle(s.guards.gold) && Toggle(s.guards.legend) &&
        Range(s.lockDelay, 0.2, 10.0) && Range(s.smeltDelay, 0.5, 30.0) && Range(s.replyTimeout, 3.0, 60.0) &&
        s.smeltBatch >= 1 && s.smeltBatch <= 500;
}
Rule& LockRule(Settings& s, Kind kind) { return kind == Kind::Accessory ? s.accessoryLock : s.soulLock; }
Rule& SmeltRule(Settings& s, Kind kind) { return kind == Kind::Accessory ? s.accessorySmelt : s.soulSmelt; }
const Rule& LockRule(const Settings& s, Kind kind) { return kind == Kind::Accessory ? s.accessoryLock : s.soulLock; }
const Rule& SmeltRule(const Settings& s, Kind kind) { return kind == Kind::Accessory ? s.accessorySmelt : s.soulSmelt; }

// Chinese names keyed by game id. The JP client's own names are Japanese; a Chinese plugin UI
// shows these instead. assets/equip-names.json: {"zh-CN"|"zh-TW": {"accessory"|"set"|"soul": {id: name}}}.
class Names final {
public:
    enum Table { Accessory, Set, Soul, Count };
    // False when a Chinese UI finds no usable names; other languages need none.
    bool Load(const std::filesystem::path& file, std::string_view locale) {
        if (locale.starts_with("zh-TW") || locale.starts_with("zh-HK") || locale.starts_with("zh-Hant")) language_ = "zh-TW";
        else if (locale.starts_with("zh")) language_ = "zh-CN";
        else return true;
        std::ifstream input(file, std::ios::binary);
        if (!input) return false;
        const auto document = Json::parse(input, nullptr, false);
        const auto found = document.is_object() ? document.find(language_) : document.end();
        if (found == document.end() || !found->is_object()) return false;
        constexpr std::array<const char*, Count> sections{"accessory", "set", "soul"};
        for (std::size_t table{}; table < sections.size(); ++table) {
            const auto entries = found->find(sections[table]);
            if (entries == found->end() || !entries->is_object()) continue;
            for (const auto& [id, name] : entries->items()) {
                int key{};
                const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), key);
                if (error == std::errc{} && end == id.data() + id.size() && name.is_string())
                    tables_[table][key] = name.get<std::string>();
            }
        }
        return true;
    }
    const std::string* Find(Table table, int id) const {
        const auto found = tables_[table].find(id);
        return found == tables_[table].end() ? nullptr : &found->second;
    }
private:
    std::string language_;
    std::array<std::unordered_map<int, std::string>, Count> tables_;
};

struct Row {
    Item item;
    std::string name, setName;
};
using Rows = std::array<std::vector<Row>, 2>;
struct View {
    std::uint64_t generation{};
    std::uint32_t owner{};
    std::shared_ptr<const Rows> rows;   // shared by every view of the same scan
    bool ready{};      // a complete scan exists
    bool scanning{};
    bool unavailable{}; // the last scan could not reach the bag yet
    bool stale{};       // a scan is owed after a run; the rows may be out of date
};
struct OpView {
    bool active{};
    Kind kind{};
    Action action{};
    int total{}, done{}, skipped{};
    std::int32_t code{};
    bool changed{};    // the run was refused because the list changed or was being read
};
struct Command {
    enum Type { Scan, Run, Cancel } type{Scan};
    Kind kind{};
    Action action{};
    std::vector<std::int32_t> guids;
    std::uint64_t generation{};
};

// Render domain: text derived from one scan, the filter choices with their counts and the
// localized cells of every row. Rebuilt when the scan or the language changes, not every frame.
struct Section {
    char rule{};   // which rule list it edits: r rarity, p slot, t set, q quality, i item
    std::string title;
    std::vector<int> values;
    std::vector<std::string> labels;
};
struct Derived {
    std::uint64_t generation{};
    std::string locale;
    std::vector<Section> sections;
    std::vector<std::array<std::string, 3>> cells;   // slot, rarity, quality by row index
    std::array<std::string, 10> blocks;              // state text by Block
    std::string equipped, locked, equippedLocked;
};
struct Candidate {
    std::size_t index{};   // into the scan's rows of this kind
    Block block{};
    bool ticked{};
};
// The rows the current rule matches, sorted, and the guids each action would send. Rebuilt when
// the scan, the rules, the guards or the ticks change.
struct Selection {
    std::uint64_t generation{};
    int mode{-1};
    Rule rule, keep;
    Guards guards;
    std::uint64_t ticks{};
    std::vector<Candidate> list;
    std::vector<std::int32_t> lockIds, unlockIds, smeltIds;
};

struct Context {
    const CabbirdCoreServiceV1* core{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    sdk::Localizer text;
    ConfigStore config;
    Names names;
    CabbirdGenerationHandleV1 window{}, cleanup{};
    native::Cache cache;

    // Game domain.
    Settings settings;
    equiphelper::game::Tables tables;
    equiphelper::game::Runner runner;
    struct Scan {
        bool active{};
        int kind{};
        bool listed{};
        std::vector<std::int32_t> guids;
        std::size_t index{};
        std::array<std::vector<Row>, 2> rows;
        std::uint32_t owner{};
    } scan;
    std::uint64_t generation{};
    bool rescan{};   // a run ended on a failure; read the bag again once the game answers
    ULONGLONG nextTick{}, retryAt{};
    ULONGLONG heldUntil{};   // a command the runtime did not take waits this long before the next try
    int failures{};   // scan starts or steps failed in a row, for the retry backoff
    std::string lastError;

    // Shared through atomics only.
    std::atomic<std::shared_ptr<const View>> view;
    std::atomic<std::shared_ptr<const OpView>> op;
    std::atomic<std::shared_ptr<const Settings>> pendingSettings;
    std::atomic<std::shared_ptr<const Command>> command;
    std::atomic<ULONGLONG> seenAt{0};

    // Render domain.
    Settings draft;
    int tab{};
    std::array<int, 2> mode{};   // 0 lock rule, 1 smelt rule
    std::array<std::set<std::int32_t>, 4> excluded;   // unticked guids by kind and mode
    std::array<std::uint64_t, 4> excludedVersion{};
    std::array<Derived, 2> derived;
    std::array<Selection, 2> selections;
    bool showSettings{};
    bool armed{};                // the first click of a two-click action
    Action armedAction{};
    std::uint64_t armedGeneration{};
    std::vector<std::int32_t> armedIds;   // exactly what the second click would send
    std::uint32_t ticksOwner{};           // the account the unticked guids belong to
    ULONGLONG lastDrawAt{};               // on_draw stops while the window is closed or the overlay hidden
    std::string openSection;
    std::map<std::string, int> sectionPage;
};

void Log(Context& c, std::uint32_t level, const std::string& line) {
    c.core->log(c.core->user, level, StringView("EquipHelper: " + line));
}

std::string ActionName(const sdk::Localizer& text, Kind kind, Action action) {
    switch (action) {
    case Action::Lock: return text.Text("op.lock", "Lock");
    case Action::Unlock: return text.Text("op.unlock", "Unlock");
    default: return kind == Kind::Accessory ? text.Text("op.smelt", "Smelt") : text.Text("op.decompose", "Decompose");
    }
}
std::string CodeText(const sdk::Localizer& text, std::int32_t code) {
    using namespace equiphelper::game;
    switch (code) {
    case kTooFrequent: return text.Text("error.too-frequent", "requests too frequent");
    case kNoReply: return text.Text("error.no-reply", "the server did not answer");
    case kUnconfirmed: return text.Text("error.unconfirmed", "answered but the items are still in the bag; not sent again");
    case kAccountChanged: return text.Text("error.account", "the account changed");
    case kCancelled: return text.Text("error.cancelled", "stopped");
    case kUnavailable: return text.Text("error.unavailable", "the bag is not available");
    case kSendFailed: return text.Text("error.send", "the request could not be sent");
    case 10019: case 10013: case 10036: return text.Text("error.equipped", "an item is equipped");
    case 10021: case 10035: return text.Text("error.locked", "an item is locked");
    case 10027: case 10026: return text.Text("error.missing", "an item no longer exists");
    case 10591: return text.Text("error.smelt-limit", "the smelt limit is reached");
    default: {
        const auto value = std::to_string(code);
        const std::string_view args[]{value};
        return text.Format("error.code", "server code {0}", args);
    }
    }
}

// ---------------------------------------------------------------- Game domain

void Publish(Context& c, bool unavailable = false) {
    auto view = std::make_shared<View>();
    if (const auto old = c.view.load()) { view->rows = old->rows; view->ready = old->ready; view->owner = old->owner; }
    view->generation = c.generation;
    view->scanning = c.scan.active;
    view->unavailable = unavailable;
    view->stale = c.rescan;
    c.view.store(std::move(view));
}
void PublishOp(Context& c) {
    auto op = std::make_shared<OpView>();
    op->active = c.runner.Active();
    op->kind = c.runner.GetKind();
    op->action = c.runner.GetAction();
    op->total = c.runner.Total();
    op->done = c.runner.Done();
    op->skipped = c.runner.Skipped();
    op->code = c.runner.Code();
    c.op.store(std::move(op));
}
// A run that never started: code 0 means the list changed under the window.
void PublishRefusal(Context& c, const Command& command, std::int32_t code) {
    auto op = std::make_shared<OpView>();
    op->kind = command.kind;
    op->action = command.action;
    op->total = static_cast<int>(command.guids.size());
    op->code = code;
    op->changed = code == 0;
    c.op.store(std::move(op));
}
// The bag must be read again from `at` on; until then the window treats its list as out of date.
void Owe(Context& c, ULONGLONG at) {
    c.rescan = true;
    c.retryAt = at;
    Publish(c);
}
// 2 s, doubling up to 30 s while the bag keeps failing to read; Refresh starts over.
ULONGLONG Backoff(Context& c, ULONGLONG now) {
    const auto wait = std::min<ULONGLONG>(30000, 2000ULL << std::min(c.failures, 4));
    ++c.failures;
    return now + wait;
}
bool Empty(const View& view) { return !view.rows || ((*view.rows)[0].empty() && (*view.rows)[1].empty()); }

// A requested scan stays owed (rescan) until one completes, so a start that fails or a scan that
// is cut off is tried again once the game answers.
void StartScan(Context& c, native::Runtime& r, ULONGLONG now) {
    c.rescan = true;
    const auto owner = cabbird::plugins::inventory::Owner(r);
    if (owner == 0 || !equiphelper::game::TablesReady(r) || !equiphelper::game::Manager(r, Kind::Accessory) ||
        !equiphelper::game::Manager(r, Kind::Soul)) {
        c.retryAt = Backoff(c, now);
        Publish(c, true);
        return;
    }
    c.scan = {};
    c.scan.active = true;
    c.scan.owner = owner;
    Publish(c);
}

void ScanStep(Context& c, native::Runtime& r, ULONGLONG now) {
    auto& scan = c.scan;
    // A scan spans many frames; one cut by a logout or account switch is dropped and read again.
    if (cabbird::plugins::inventory::Owner(r) != scan.owner) {
        scan = {};
        Owe(c, now);
        return;
    }
    const auto kind = static_cast<Kind>(scan.kind);
    auto* manager = equiphelper::game::Manager(r, kind);
    native::Require(manager != nullptr, "item manager unavailable");
    if (!scan.listed) {
        scan.guids = equiphelper::game::Guids(r, manager, kind);
        scan.index = 0;
        scan.listed = true;
        return;
    }
    for (std::size_t n{}; n < kScanStep && scan.index < scan.guids.size(); ++n) {
        auto* object = equiphelper::game::Find(r, manager, kind, scan.guids[scan.index++]);
        if (!object) continue;
        Row row;
        row.item = equiphelper::game::ReadItem(r, c.tables, kind, object);
        const auto& info = c.tables.Get(r, kind, row.item.config);
        const auto* name = c.names.Find(kind == Kind::Accessory ? Names::Accessory : Names::Soul, row.item.config);
        row.name = name ? *name : info.name;
        if (row.name.empty()) row.name = "#" + std::to_string(row.item.config);
        if (kind == Kind::Accessory && row.item.set > 0) {
            const auto* set = c.names.Find(Names::Set, row.item.set);
            row.setName = set ? *set : c.tables.SetName(r, row.item.set);
            if (row.setName.empty()) row.setName = "#" + std::to_string(row.item.set);
        }
        scan.rows[scan.kind].push_back(std::move(row));
    }
    if (scan.index < scan.guids.size()) return;
    if (scan.kind == 0) { scan.kind = 1; scan.listed = false; return; }
    auto view = std::make_shared<View>();
    view->rows = std::make_shared<const Rows>(std::move(scan.rows));
    view->owner = scan.owner;
    view->ready = true;
    view->generation = ++c.generation;
    scan = {};
    c.rescan = false;
    c.failures = 0;
    // Right after login the bag may not have arrived yet; an empty bag is read again shortly.
    if (Empty(*view)) c.retryAt = now + 3000;
    c.view.store(std::move(view));
}

bool AllowedNow(Context& c, native::Runtime& r, Kind kind, Action action, native::Object* object) {
    const auto item = equiphelper::game::ReadItem(r, c.tables, kind, object);
    switch (action) {
    case Action::Lock: return item.known && !item.locked;
    case Action::Unlock: return item.known && item.locked;
    default:
        return equiphelper::Matches(item, SmeltRule(c.settings, kind), kind) &&
            equiphelper::SmeltBlock(item, kind, LockRule(c.settings, kind), c.settings.guards) == Block::None;
    }
}

struct TickInput {
    Context* context{};
    std::shared_ptr<const Command> command;
    bool autoScan{};
    ULONGLONG now{};
    bool entered{};   // Tick ran; otherwise the command was not handled
};

void LogFinished(Context& c) {
    Log(c, c.runner.Code() == 0 ? CABBIRD_CORE_LOG_LEVEL_V1_INFO : CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
        "done " + std::to_string(c.runner.Done()) + "/" + std::to_string(c.runner.Total()) +
        " skipped=" + std::to_string(c.runner.Skipped()) + " code=" + std::to_string(c.runner.Code()));
}

CabbirdStatusV1 CABBIRD_CALL Tick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& input = *static_cast<TickInput*>(raw);
    auto& c = *input.context;
    input.entered = true;
    bool answered = false;   // the Run command was started or refused
    try {
        native::Runtime r(*api, &c.cache);
        if (const auto& command = input.command) {
            if (command->type == Command::Cancel) {
                if (c.runner.Active()) {
                    // A smelt still on its way changes the bag later; read it once the reply would be due.
                    const bool pending = c.runner.Cancel(r);
                    PublishOp(c);
                    LogFinished(c);
                    Owe(c, input.now + (pending ? static_cast<ULONGLONG>(c.settings.replyTimeout * 1000.0) : 0));
                } else if (const auto op = c.op.load(); op && op->active) {
                    PublishOp(c);
                }
            } else if (command->type == Command::Scan) {
                if (!c.scan.active && !c.runner.Active()) { c.failures = 0; StartScan(c, r, input.now); }
            } else if (c.runner.Active()) {
                answered = true;   // the window already shows the run in progress
            } else {
                const auto view = c.view.load();
                if (c.scan.active || c.rescan || !view || !view->ready || view->generation != command->generation ||
                    command->guids.empty()) {
                    PublishRefusal(c, *command, 0);
                    answered = true;
                } else if (view->owner == 0 || cabbird::plugins::inventory::Owner(r) != view->owner) {
                    PublishRefusal(c, *command, equiphelper::game::kAccountChanged);
                    answered = true;
                    Owe(c, input.now);
                } else {
                    c.runner.Begin(r, view->owner, command->kind, command->action, command->guids);
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "start " + std::to_string(static_cast<int>(command->action)) +
                        " kind=" + std::to_string(static_cast<int>(command->kind)) + " items=" + std::to_string(command->guids.size()));
                    PublishOp(c);
                    answered = true;
                }
            }
        }
        if (input.autoScan && input.now >= c.retryAt && !c.scan.active && !c.runner.Active()) StartScan(c, r, input.now);
        if (c.scan.active) ScanStep(c, r, input.now);
        if (c.runner.Active()) {
            const auto kind = c.runner.GetKind();
            const auto action = c.runner.GetAction();
            equiphelper::game::Pace pace;
            pace.delay = action == Action::Smelt ? c.settings.smeltDelay : c.settings.lockDelay;
            pace.batch = static_cast<std::size_t>(c.settings.smeltBatch);
            pace.timeout = c.settings.replyTimeout;
            c.runner.Tick(r, input.now, pace, [&](native::Runtime& rt, native::Object* object) {
                return AllowedNow(c, rt, kind, action, object);
            });
            PublishOp(c);
            if (!c.runner.Active()) {
                LogFinished(c);
                Owe(c, input.now);
            }
        }
        c.lastError.clear();
        return Ok();
    } catch (const std::exception& error) {
        // Before the world is ready these classes are missing; retry quietly and log a new reason once.
        try {
            if (c.scan.active) { c.scan = {}; Publish(c, true); }
            c.retryAt = Backoff(c, input.now);
            if (c.lastError != error.what()) {
                c.lastError = error.what();
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, c.lastError);
            }
            // The runner ends itself once a step keeps failing past the reply timeout, or at once when a
            // request cannot be sent; a run whose end is not shown yet is published, logged and rescanned.
            const auto shown = c.op.load();
            if (c.runner.Active() || (shown && shown->active)) {
                PublishOp(c);
                if (!c.runner.Active()) { LogFinished(c); c.rescan = true; Publish(c); }
            } else if (!answered && input.command && input.command->type == Command::Run) {
                PublishRefusal(c, *input.command, equiphelper::game::kUnavailable);
            }
        } catch (...) {}
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (auto settings = c.pendingSettings.exchange(nullptr)) {
            c.settings = *settings;
            if (!c.config.Queue(Json(c.settings))) Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "settings could not be queued");
        }
        const auto now = GetTickCount64();
        if (now < c.heldUntil) return;
        auto command = c.command.exchange(nullptr);
        const auto seen = c.seenAt.load();
        // The window stamps seenAt on the Render thread, possibly just after `now` was read.
        const bool visible = seen != 0 && (now <= seen || now - seen < 1500);
        const auto view = c.view.load();
        const bool autoScan = !c.scan.active && now >= c.retryAt &&
            (c.rescan || (visible && (!view || !view->ready || Empty(*view))));
        if (!command && !autoScan && !c.scan.active && !c.runner.Active()) return;
        if (!command && !c.scan.active && now < c.nextTick) return;
        c.nextTick = now + 150;
        TickInput input{&c, std::move(command), autoScan, now};
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, Tick, &input));
        if (!input.entered && input.command) {
            // The runtime was not entered this frame: a refused run says so, a stop or refresh waits
            // for the next frame unless the window has sent a newer command meanwhile.
            if (input.command->type == Command::Run) {
                // A run already in progress keeps its progress on screen.
                if (!c.runner.Active()) PublishRefusal(c, *input.command, equiphelper::game::kUnavailable);
            } else {
                std::shared_ptr<const Command> empty;
                c.command.compare_exchange_strong(empty, input.command);
                c.heldUntil = now + 150;
            }
        }
    } catch (...) {}
}

// ---------------------------------------------------------------- Render domain

std::string Count(std::size_t value) { return std::to_string(value); }

std::string RarityName(const sdk::Localizer& text, Kind kind, int rarity) {
    if (kind == Kind::Soul) {
        switch (rarity) {
        case 2: return "R";
        case 3: return "SR";
        case 4: return "SSR";
        default: return "#" + std::to_string(rarity);
        }
    }
    switch (rarity) {
    case 0: return text.Text("rarity.0", "White");
    case 1: return text.Text("rarity.1", "Green");
    case 2: return text.Text("rarity.2", "Blue");
    case 3: return text.Text("rarity.3", "Purple");
    case 4: return text.Text("rarity.4", "Gold");
    default: return "#" + std::to_string(rarity);
    }
}
std::string SlotName(const sdk::Localizer& text, int slot) {
    switch (slot) {
    case 1: return text.Text("slot.1", "Weapon");
    case 2: return text.Text("slot.2", "Top");
    case 3: return text.Text("slot.3", "Bottom");
    case 4: return text.Text("slot.4", "Headwear");
    case 5: return text.Text("slot.5", "Bracelet");
    default: return "#" + std::to_string(slot);
    }
}
std::string QualityName(const sdk::Localizer& text, int quality) {
    switch (quality) {
    case 1: return text.Text("quality.1", "Normal");
    case 2: return text.Text("quality.2", "Uncommon");
    case 3: return text.Text("quality.3", "Rare");
    case 4: return text.Text("quality.4", "Epic");
    case 5: return text.Text("quality.5", "Legend");
    default: return "#" + std::to_string(quality);
    }
}
std::string BlockName(const sdk::Localizer& text, Kind kind, Block block) {
    switch (block) {
    case Block::Unknown: return text.Text("state.unknown", "Unknown item");
    case Block::Equipped: return text.Text("state.equipped", "Equipped");
    case Block::Locked: return text.Text("state.locked", "Locked");
    case Block::KeepRule: return text.Text("state.keep", "Kept by lock rule");
    case Block::Enhanced: return text.Text("state.enhanced", "Enhanced");
    case Block::Starred: return text.Text("state.starred", "Starred");
    case Block::Gold: return kind == Kind::Accessory ? text.Text("state.gold", "Gold") : "SSR";
    case Block::Legend: return text.Text("state.legend", "Legend quality");
    case Block::NoReward: return text.Text("state.no-reward", "Cannot be decomposed");
    default: return kind == Kind::Accessory ? text.Text("state.smelt", "Will smelt") : text.Text("state.decompose", "Will decompose");
    }
}

// A filter: a button that unfolds a paged list of switches with select-all and clear.
void DrawSection(Context& c, const CabbirdUiServiceV1* ui, const std::string& id, const std::string& title,
                 const std::vector<int>& values, const std::vector<std::string>& labels, std::vector<int>& chosen) {
    const bool open = c.openSection == id;
    const std::string head = title + (chosen.empty() ? "" : " (" + Count(chosen.size()) + ")") +
        (open ? "  [-]" : "  [+]") + "###sec-" + id;
    if (ui->button(ui->user, StringView(head), 0, 0)) c.openSection = open ? std::string{} : id;
    if (!open) return;
    constexpr int kPage = 8;
    if (ui->button(ui->user, StringView(c.text.Text("filter.all", "Select all") + "###all-" + id), 0, 0)) chosen = values;
    ui->same_line(ui->user, 0, 8);
    if (ui->button(ui->user, StringView(c.text.Text("filter.none", "Clear") + "###none-" + id), 0, 0)) chosen.clear();
    const int pages = std::max(1, static_cast<int>((values.size() + kPage - 1) / kPage));
    int& page = c.sectionPage[id];
    page = std::clamp(page, 0, pages - 1);
    for (int index = page * kPage; index < (page + 1) * kPage && index < static_cast<int>(values.size()); ++index) {
        const auto value = values[static_cast<std::size_t>(index)];
        int checked = std::find(chosen.begin(), chosen.end(), value) != chosen.end() ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(labels[static_cast<std::size_t>(index)] + "###" + id + "-" + std::to_string(value)), &checked)) {
            if (checked) chosen.push_back(value);
            else chosen.erase(std::remove(chosen.begin(), chosen.end(), value), chosen.end());
        }
    }
    if (pages > 1) {
        if (ui->button(ui->user, StringView("<##-" + id), 0, 0) && page > 0) --page;
        ui->same_line(ui->user, 0, 8);
        if (ui->button(ui->user, StringView(">##+" + id), 0, 0) && page < pages - 1) ++page;
        ui->same_line(ui->user, 0, 8);
        ui->text(ui->user, StringView(std::to_string(page + 1) + "/" + std::to_string(pages)));
    }
}

std::vector<int>& RuleList(Rule& rule, char list) {
    switch (list) {
    case 'r': return rule.rarities;
    case 'p': return rule.slots;
    case 't': return rule.sets;
    case 'q': return rule.qualities;
    default: return rule.configs;
    }
}
// True when the rule has no condition, so it matches every known item.
bool MatchesAll(const Rule& rule, Kind kind) {
    if (!rule.rarities.empty() || !rule.configs.empty()) return false;
    return kind == Kind::Soul || (rule.slots.empty() && rule.sets.empty() && rule.qualities.empty() &&
        rule.scoreMin <= 0 && rule.scoreMax >= 999);
}

void Derive(Context& c, const Rows& rows, std::uint64_t generation, const std::string& locale, Kind kind, Derived& d) {
    d = {};
    d.generation = generation;
    d.locale = locale;
    const auto& list = rows[static_cast<std::size_t>(kind)];
    const auto noSet = c.text.Text("set.none", "No set");
    std::map<int, int> rarities, slots, sets, qualities, configs;
    std::map<int, std::string> setNames, configNames;
    for (const auto& row : list) {
        if (!row.item.known) continue;
        ++rarities[row.item.rarity];
        if (++configs[row.item.config] == 1) configNames[row.item.config] = row.name;
        if (kind == Kind::Accessory) {
            ++slots[row.item.slot]; ++qualities[row.item.quality];
            if (++sets[row.item.set] == 1) setNames[row.item.set] = row.item.set > 0 ? row.setName : noSet;
        }
    }
    const auto add = [&](char rule, std::string title, const std::map<int, int>& counts, auto&& label) {
        Section section{rule, std::move(title)};
        for (const auto& [value, count] : counts) {
            section.values.push_back(value);
            section.labels.push_back(label(value) + " (" + std::to_string(count) + ")");
        }
        d.sections.push_back(std::move(section));
    };
    add('r', c.text.Text("filter.rarity", "Rarity"), rarities, [&](int v) { return RarityName(c.text, kind, v); });
    if (kind == Kind::Accessory) {
        add('p', c.text.Text("filter.slot", "Slot"), slots, [&](int v) { return SlotName(c.text, v); });
        add('t', c.text.Text("filter.set", "Set"), sets, [&](int v) { return setNames[v]; });
        add('q', c.text.Text("filter.quality", "Quality"), qualities, [&](int v) { return QualityName(c.text, v); });
    }
    add('i', c.text.Text("filter.item", "Item"), configs, [&](int v) { return configNames[v]; });

    std::map<int, std::string> slotText, rarityText, qualityText;
    const auto once = [](std::map<int, std::string>& seen, int value, auto&& make) -> const std::string& {
        auto found = seen.find(value);
        if (found == seen.end()) found = seen.emplace(value, make(value)).first;
        return found->second;
    };
    d.cells.reserve(list.size());
    for (const auto& row : list) {
        if (kind == Kind::Accessory) {
            d.cells.push_back({once(slotText, row.item.slot, [&](int v) { return SlotName(c.text, v); }),
                once(rarityText, row.item.rarity, [&](int v) { return RarityName(c.text, kind, v); }),
                once(qualityText, row.item.quality, [&](int v) { return QualityName(c.text, v); })});
        } else {
            d.cells.push_back({std::string{}, once(rarityText, row.item.rarity, [&](int v) { return RarityName(c.text, kind, v); }), std::string{}});
        }
    }
    for (std::size_t block{}; block < d.blocks.size(); ++block) d.blocks[block] = BlockName(c.text, kind, static_cast<Block>(block));
    d.equipped = c.text.Text("state.equipped", "Equipped");
    d.locked = c.text.Text("state.locked", "Locked");
    d.equippedLocked = d.equipped + " / " + d.locked;
}

void Select(Context& c, const Rows& rows, std::uint64_t generation, Kind kind, int mode, const Rule& rule, Selection& s) {
    const auto k = static_cast<std::size_t>(kind);
    const auto slot = k * 2 + static_cast<std::size_t>(mode);
    const auto& keep = LockRule(c.draft, kind);
    if (s.generation == generation && s.mode == mode && s.rule == rule && s.keep == keep && s.guards == c.draft.guards &&
        s.ticks == c.excludedVersion[slot]) return;
    s = {};
    s.generation = generation; s.mode = mode; s.rule = rule; s.keep = keep; s.guards = c.draft.guards;
    s.ticks = c.excludedVersion[slot];
    const bool smeltMode = mode == 1;
    const auto& list = rows[k];
    const auto& excluded = c.excluded[slot];
    for (std::size_t index{}; index < list.size(); ++index) {
        const auto& item = list[index].item;
        if (!equiphelper::Matches(item, rule, kind)) continue;
        Candidate candidate{index, Block::None, !excluded.contains(item.guid)};
        if (smeltMode) candidate.block = equiphelper::SmeltBlock(item, kind, keep, c.draft.guards);
        s.list.push_back(candidate);
    }
    std::stable_sort(s.list.begin(), s.list.end(), [&](const Candidate& l, const Candidate& r) {
        const auto& a = list[l.index].item;
        const auto& b = list[r.index].item;
        if (smeltMode) {
            if ((l.block == Block::None) != (r.block == Block::None)) return l.block == Block::None;
            return std::tie(a.rarity, a.quality, a.score) < std::tie(b.rarity, b.quality, b.score);
        }
        return std::tie(a.rarity, a.quality, a.score) > std::tie(b.rarity, b.quality, b.score);
    });
    for (std::size_t n{}; n < s.list.size(); ++n) {
        const auto& candidate = s.list[n];
        if (!candidate.ticked) continue;
        const auto& item = list[candidate.index].item;
        // A smelt sends only rows the player can see and untick.
        if (smeltMode) { if (candidate.block == Block::None && n < kShownRows) s.smeltIds.push_back(item.guid); }
        else if (item.locked) s.unlockIds.push_back(item.guid);
        else s.lockIds.push_back(item.guid);
    }
}

void DrawFilters(Context& c, const CabbirdUiServiceV1* ui, const Derived& derived, Kind kind, Rule& rule) {
    const std::string prefix = (kind == Kind::Accessory ? "a" : "s") + std::to_string(c.mode[static_cast<std::size_t>(kind)]);
    for (const auto& section : derived.sections) {
        DrawSection(c, ui, prefix + section.rule, section.title, section.values, section.labels, RuleList(rule, section.rule));
        // An unfolded section ends with its own rows; the next button starts a new line below them.
        if (c.openSection != prefix + section.rule) ui->same_line(ui->user, 0, 8);
    }
    ui->text(ui->user, StringView(""));
    if (kind == Kind::Accessory) {
        ui->set_next_item_width(ui->user, 120);
        auto low = static_cast<std::uint32_t>(rule.scoreMin);
        if (ui->input_uint32(ui->user, StringView(c.text.Text("filter.score-min", "Min score") + "###smin-" + prefix), &low, 1, 10))
            rule.scoreMin = static_cast<int>(std::min<std::uint32_t>(low, static_cast<std::uint32_t>(rule.scoreMax)));
        ui->same_line(ui->user, 0, 16);
        ui->set_next_item_width(ui->user, 120);
        auto high = static_cast<std::uint32_t>(rule.scoreMax);
        if (ui->input_uint32(ui->user, StringView(c.text.Text("filter.score-max", "Max score") + "###smax-" + prefix), &high, 1, 10))
            rule.scoreMax = static_cast<int>(std::clamp<std::uint32_t>(high, static_cast<std::uint32_t>(rule.scoreMin), 999));
    }
}

void DrawSettings(Context& c, const CabbirdUiServiceV1* ui, Kind kind) {
    auto& s = c.draft;
    if (kind == Kind::Accessory) {
        const auto toggle = [&](const char* key, const char* fallback, int& value) {
            int checked = value;
            if (ui->checkbox(ui->user, StringView(c.text.Text(key, fallback)), &checked)) { value = checked ? 1 : 0; c.armed = false; }
        };
        toggle("guard.enhanced", "Protect enhanced", s.guards.enhanced);
        toggle("guard.starred", "Protect starred", s.guards.starred);
        toggle("guard.gold", "Protect gold rarity", s.guards.gold);
        toggle("guard.legend", "Protect legend quality", s.guards.legend);
    }
    const auto slider = [&](const char* key, const char* fallback, double& value, float low, float high) {
        auto current = static_cast<float>(value);
        if (ui->slider_float(ui->user, StringView(c.text.Text(key, fallback)), &current, low, high))
            value = std::clamp(static_cast<double>(current), static_cast<double>(low), static_cast<double>(high));
    };
    slider("cfg.lock-delay", "Lock interval (s)", s.lockDelay, 0.2f, 10.f);
    slider("cfg.smelt-delay", "Smelt/decompose interval (s)", s.smeltDelay, 0.5f, 30.f);
    slider("cfg.timeout", "Reply timeout (s)", s.replyTimeout, 3.f, 60.f);
    auto batch = static_cast<std::uint32_t>(s.smeltBatch);
    if (ui->input_uint32(ui->user, StringView(c.text.Text("cfg.batch", "Items per smelt/decompose request")), &batch, 1, 10))
        s.smeltBatch = static_cast<int>(std::clamp<std::uint32_t>(batch, 1, 500));
}

// The run's progress shows on every tab, so a busy tab says why and can stop it; a finished or
// refused run shows on the tab that started it.
void DrawOp(Context& c, const CabbirdUiServiceV1* ui, const OpView* op, Kind kind) {
    if (!op) return;
    const bool here = op->kind == kind;
    if (!op->active && !(here && (op->total > 0 || op->changed))) return;
    auto name = ActionName(c.text, op->kind, op->action);
    if (!here) name = (op->kind == Kind::Accessory ? c.text.Text("tab.accessory", "Accessories") : c.text.Text("tab.soul", "Soul essences")) + " / " + name;
    const auto done = std::to_string(op->done), total = std::to_string(op->total), skipped = std::to_string(op->skipped);
    if (op->changed) {
        ui->text(ui->user, StringView(c.text.Text("error.changed", "The list changed; check it and try again")));
    } else if (op->active) {
        const std::string_view args[]{name, done, total, skipped};
        ui->text(ui->user, StringView(c.text.Format("op.progress", "{0}: {1}/{2} done, {3} skipped", args)));
        ui->same_line(ui->user, 0, 12);
        if (ui->button(ui->user, StringView(c.text.Text("action.stop", "Stop") + "###stop"), 0, 0)) {
            auto command = std::make_shared<Command>();
            command->type = Command::Cancel;
            c.command.store(std::move(command));
        }
    } else if (op->code == 0) {
        const std::string_view args[]{name, done, skipped};
        ui->text(ui->user, StringView(c.text.Format("op.done", "{0} finished: {1} done, {2} skipped", args)));
    } else {
        const auto reason = CodeText(c.text, op->code);
        const std::string_view args[]{name, done, reason};
        ui->text(ui->user, StringView(c.text.Format("op.failed", "{0} stopped after {1} items: {2}", args)));
    }
}

void DrawKind(Context& c, const CabbirdUiServiceV1* ui, const View* view, const OpView* op, Kind kind, const std::string& locale) {
    const auto k = static_cast<std::size_t>(kind);
    // Refresh stays available while the list is only marked out of date; actions wait for the new list.
    const bool reading = (op && op->active) || (view && view->scanning);
    const bool busy = reading || (view && view->stale);
    int& mode = c.mode[k];
    if (ui->button_selected(ui->user, StringView(c.text.Text("mode.lock", "Lock rule") + "###mode-lock-" + std::to_string(k)), 0, 0, mode == 0, 1)) { mode = 0; c.armed = false; }
    ui->same_line(ui->user, 0, 8);
    const auto smeltLabel = kind == Kind::Accessory ? c.text.Text("mode.smelt", "Smelt rule") : c.text.Text("mode.decompose", "Decompose rule");
    if (ui->button_selected(ui->user, StringView(smeltLabel + "###mode-smelt-" + std::to_string(k)), 0, 0, mode == 1, 1)) { mode = 1; c.armed = false; }
    ui->same_line(ui->user, 0, 16);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("action.refresh", "Refresh") + "###refresh-" + std::to_string(k)), 0, 0, !reading)) {
        auto command = std::make_shared<Command>();
        command->type = Command::Scan;
        c.command.store(std::move(command));
        c.armed = false;
    }
    ui->same_line(ui->user, 0, 8);
    if (ui->button_selected(ui->user, StringView(c.text.Text("action.settings", "Settings") + "###settings-" + std::to_string(k)), 0, 0, c.showSettings, 1))
        c.showSettings = !c.showSettings;
    if (c.showSettings) { DrawSettings(c, ui, kind); ui->separator(ui->user); }

    DrawOp(c, ui, op, kind);
    if (!view || !view->ready || !view->rows) {
        ui->text(ui->user, StringView(view && view->unavailable
            ? c.text.Text("status.not-ready", "Item data is not available yet")
            : c.text.Text("status.scanning", "Reading the bag")));
        return;
    }
    if (view->scanning || view->stale) ui->text(ui->user, StringView(c.text.Text("status.scanning", "Reading the bag")));

    const auto& rows = *view->rows;
    auto& derived = c.derived[k];
    if (derived.generation != view->generation || derived.locale != locale) Derive(c, rows, view->generation, locale, kind, derived);
    const bool smeltMode = mode == 1;
    Rule& rule = smeltMode ? SmeltRule(c.draft, kind) : LockRule(c.draft, kind);
    const auto ruleBefore = rule;
    DrawFilters(c, ui, derived, kind, rule);
    if (!(rule == ruleBefore)) c.armed = false;
    auto& selection = c.selections[k];
    Select(c, rows, view->generation, kind, mode, rule, selection);
    const auto& list = selection.list;
    const auto slot = k * 2 + static_cast<std::size_t>(mode);
    auto& excluded = c.excluded[slot];
    const auto untick = [&](std::int32_t guid, bool ticked) {
        if (ticked) excluded.erase(guid); else excluded.insert(guid);
        ++c.excludedVersion[slot];
        c.armed = false;
    };

    {
        const auto matched = Count(list.size());
        const auto ticked = Count(smeltMode ? selection.smeltIds.size() : selection.lockIds.size() + selection.unlockIds.size());
        const std::string_view args[]{matched, ticked};
        ui->text(ui->user, StringView(c.text.Format("status.matched", "{0} matched, {1} ticked for this action", args)));
    }
    if (ui->button(ui->user, StringView(c.text.Text("list.tick-all", "Tick all") + "###tick-all-" + std::to_string(k)), 0, 0))
        for (const auto& candidate : list) untick(rows[k][candidate.index].item.guid, true);
    ui->same_line(ui->user, 0, 8);
    if (ui->button(ui->user, StringView(c.text.Text("list.untick-all", "Untick all") + "###untick-all-" + std::to_string(k)), 0, 0))
        for (const auto& candidate : list) untick(rows[k][candidate.index].item.guid, false);
    ui->same_line(ui->user, 0, 16);

    const auto run = [&](Action action, const std::vector<std::int32_t>& guids) {
        auto command = std::make_shared<Command>();
        command->type = Command::Run;
        command->kind = kind;
        command->action = action;
        command->guids = guids;
        command->generation = view->generation;
        c.command.store(std::move(command));
        c.armed = false;
    };
    // Unlock and smelt take two clicks: the first arms with the exact count, the second sends.
    // Any change of the list, the rules, the guards or the ticks disarms.
    if (c.armed) {
        const auto& ids = c.armedAction == Action::Unlock ? selection.unlockIds : selection.smeltIds;
        if (busy || c.armedGeneration != view->generation || c.armedIds != ids || ids.empty() ||
            (c.armedAction == Action::Smelt) != smeltMode) c.armed = false;
    }
    const auto twoClicks = [&](Action action, const std::vector<std::int32_t>& ids, const std::string& arm, const std::string& confirm) {
        if (c.armed && c.armedAction == action) {
            if (ui->button_enabled(ui->user, StringView(confirm + "###fire-" + std::to_string(k)), 0, 0, !busy)) run(action, ids);
            ui->same_line(ui->user, 0, 8);
            if (ui->button(ui->user, StringView(c.text.Text("action.cancel", "Cancel") + "###cancel-" + std::to_string(k)), 0, 0)) c.armed = false;
            return true;
        }
        if (ui->button_enabled(ui->user, StringView(arm + "###arm-" + std::to_string(k)), 0, 0, !busy && !ids.empty())) {
            c.armed = true; c.armedAction = action; c.armedGeneration = view->generation; c.armedIds = ids;
        }
        return false;
    };
    if (!smeltMode) {
        const auto lockCount = Count(selection.lockIds.size()), unlockCount = Count(selection.unlockIds.size());
        const std::string_view lockArgs[]{lockCount};
        const std::string_view unlockArgs[]{unlockCount};
        if (ui->button_enabled(ui->user, StringView(c.text.Format("action.lock", "Lock {0}", lockArgs) + "###lock-" + std::to_string(k)), 0, 0, !busy && !selection.lockIds.empty()))
            run(Action::Lock, selection.lockIds);
        ui->same_line(ui->user, 0, 8);
        twoClicks(Action::Unlock, selection.unlockIds, c.text.Format("action.unlock", "Unlock {0}", unlockArgs),
            c.text.Format("action.confirm-unlock", "Confirm: unlock {0} items", unlockArgs));
    } else {
        const auto count = Count(selection.smeltIds.size());
        const std::string_view args[]{count};
        const bool armed = kind == Kind::Accessory
            ? twoClicks(Action::Smelt, selection.smeltIds, c.text.Format("action.smelt", "Smelt {0}", args),
                c.text.Format("action.confirm-smelt", "Confirm: smelt {0} items", args))
            : twoClicks(Action::Smelt, selection.smeltIds, c.text.Format("action.decompose", "Decompose {0}", args),
                c.text.Format("action.confirm-decompose", "Confirm: decompose {0} items", args));
        if (armed && kind == Kind::Accessory) {
            std::string off;
            const auto add = [&](int guard, Block block) { if (!guard) off += (off.empty() ? "" : ", ") + derived.blocks[static_cast<std::size_t>(block)]; };
            add(c.draft.guards.enhanced, Block::Enhanced);
            add(c.draft.guards.starred, Block::Starred);
            add(c.draft.guards.gold, Block::Gold);
            add(c.draft.guards.legend, Block::Legend);
            if (!off.empty()) {
                const std::string_view offArgs[]{off};
                ui->text(ui->user, StringView(c.text.Format("status.guards-off", "Protection off: {0}", offArgs)));
            }
        }
        if (MatchesAll(LockRule(c.draft, kind), kind))
            ui->text(ui->user, StringView(c.text.Text("status.keep-all", "The lock rule has no condition and keeps every item; narrow it first")));
    }

    if (list.size() > kShownRows) {
        const auto shown = Count(kShownRows), total = Count(list.size());
        const std::string_view args[]{shown, total};
        ui->text(ui->user, StringView(smeltMode
            ? c.text.Format("status.shown-smelt", "Showing the first {0} of {1}; only the rows shown are sent", args)
            : c.text.Format("status.shown-lock", "Showing the first {0} of {1}; lock and unlock still cover every match", args)));
    }
    static_cast<void>(ui->begin_child(ui->user, StringView("equip-list-" + std::to_string(k)), 0, 0, 0));
    struct EndChild final { const CabbirdUiServiceV1* ui; ~EndChild() { ui->end_child(ui->user); } } endChild{ui};
    const int columns = kind == Kind::Accessory ? 10 : 6;
    if (!ui->begin_table(ui->user, StringView("equip-table-" + std::to_string(k)), columns, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) return;
    struct EndTable final { const CabbirdUiServiceV1* ui; ~EndTable() { ui->end_table(ui->user); } } endTable{ui};
    const auto cell = [&](const std::string& value) { ui->table_next_column(ui->user); ui->text(ui->user, StringView(value)); };
    ui->table_next_row(ui->user);
    cell({});
    cell(c.text.Text("col.name", "Name"));
    if (kind == Kind::Accessory) { cell(c.text.Text("col.slot", "Slot")); cell(c.text.Text("col.set", "Set")); }
    cell(c.text.Text("col.rarity", "Rarity"));
    if (kind == Kind::Accessory) { cell(c.text.Text("col.quality", "Quality")); cell(c.text.Text("col.score", "Score")); }
    cell(c.text.Text("col.star", "Star"));
    cell(c.text.Text("col.level", "Lv"));
    cell(c.text.Text("col.state", "State"));
    const std::string none = "-";
    for (std::size_t n{}; n < list.size() && n < kShownRows; ++n) {
        const auto& candidate = list[n];
        const auto& row = rows[k][candidate.index];
        const auto& item = row.item;
        const auto& text = derived.cells[candidate.index];
        ui->table_next_row(ui->user);
        ui->table_next_column(ui->user);
        int checked = candidate.ticked ? 1 : 0;
        if (ui->checkbox_square(ui->user, StringView("##tick-" + std::to_string(item.guid)), &checked)) untick(item.guid, checked != 0);
        cell(row.name);
        if (kind == Kind::Accessory) {
            cell(text[0]);
            cell(item.set > 0 ? row.setName : none);
        }
        cell(text[1]);
        if (kind == Kind::Accessory) { cell(text[2]); cell(std::to_string(item.score)); }
        cell(std::to_string(item.star));
        cell(std::to_string(item.level));
        if (smeltMode) cell(derived.blocks[static_cast<std::size_t>(candidate.block)]);
        else if (item.equipped) cell(item.locked ? derived.equippedLocked : derived.equipped);
        else cell(item.locked ? derived.locked : none);
    }
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!ui || ui->struct_size < sizeof(*ui) || !c.window.id) return;
        // A first click is forgotten once the window was out of sight: closed or the overlay hidden
        // (on_draw is not called then), or folded (no frame).
        const auto now = GetTickCount64();
        if (c.lastDrawAt == 0 || now - c.lastDrawAt > 500) c.armed = false;
        c.lastDrawAt = now;
        const automation::WindowFrame frame(c.windows, c.window);
        if (!frame) { c.armed = false; return; }
        c.seenAt.store(now);
        const auto view = c.view.load();
        if (view && view->ready && view->owner != c.ticksOwner) {
            // Unticked guids belong to one account; another account starts with every row ticked.
            c.excluded = {};
            for (auto& version : c.excludedVersion) ++version;
            c.ticksOwner = view->owner;
            c.armed = false;
        }
        const auto op = c.op.load();
        const auto locale = c.text.Locale();
        const auto before = c.draft;
        if (ui->begin_tab_bar(ui->user, StringView("equip-helper.tabs"), 0)) {
            struct EndBar final { const CabbirdUiServiceV1* ui; ~EndBar() { ui->end_tab_bar(ui->user); } } bar{ui};
            const auto tab = [&](const std::string& label, const char* id, Kind kind) {
                if (!ui->begin_tab_item(ui->user, StringView(label + "###" + id), nullptr, 0, 1)) return;
                struct EndItem final { const CabbirdUiServiceV1* ui; ~EndItem() { ui->end_tab_item(ui->user); } } item{ui};
                if (c.tab != static_cast<int>(kind)) { c.tab = static_cast<int>(kind); c.armed = false; }
                DrawKind(c, ui, view.get(), op.get(), kind, locale);
            };
            tab(c.text.Text("tab.accessory", "Accessories"), "equip-helper.accessory", Kind::Accessory);
            tab(c.text.Text("tab.soul", "Soul essences"), "equip-helper.soul", Kind::Soul);
        }
        // Settings are handed to the Game domain, which persists them; the window does no I/O.
        if (!(c.draft == before)) c.pendingSettings.store(std::make_shared<const Settings>(c.draft));
    } catch (...) {}
}

// ---------------------------------------------------------------- Lifecycle

CabbirdStatusV1 CABBIRD_CALL CleanupRuntime(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        native::Runtime r(*api, &c.cache);
        c.runner.Reset(r);
        c.scan = {};
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
// Nothing in the game needs restoring: a run only waits for replies. Only the reply inbox's GC
// handles are released here, and an idle plugin skips the runtime so a stop while the game cannot
// be entered (logged out, loading) does not fail the cleanup.
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.scan = {};
        if (!c.runner.HasHandles()) { c.runner.Clear(); return Ok(); }
        const auto status = c.il2cpp->with_runtime_v2(c.il2cpp->user, CleanupRuntime, &c);
        if (Succeeded(status)) return status;
        return c.runner.ReleaseHandles(c.il2cpp) ? Ok() : status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 RegisterCleanup(Context& c) {
    if (c.cleanup.id) return Ok();
    return c.lifecycle->register_stop_cleanup(c.lifecycle->user, Cleanup, &c, &c.cleanup);
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>();
        c->text = sdk::Localizer(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        const auto* ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        const auto extended = sdk::Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        c->il2cpp = extended && extended->struct_size >= sizeof(*extended.get()) ? extended.get() : nullptr;
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->core->plugin_directory ||
            !ui || !ui->button || !ui->button_enabled || !ui->button_selected || !ui->checkbox || !ui->checkbox_square ||
            !ui->slider_float || !ui->input_uint32 || !ui->text || !ui->same_line || !ui->separator || !ui->set_next_item_width ||
            !ui->begin_child || !ui->end_child || !ui->begin_table || !ui->table_next_row || !ui->table_next_column || !ui->end_table ||
            !ui->begin_tab_bar || !ui->end_tab_bar || !ui->begin_tab_item || !ui->end_tab_item ||
            !c->windows || !c->windows->register_window || !c->windows->release_window || !c->windows->begin || !c->windows->end ||
            !c->il2cpp || !c->il2cpp->with_runtime_v2 || !c->il2cpp->release_handles ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto bound = c->config.Bind(host, kSettingsId, Schema());
        if (!Succeeded(bound)) return bound;
        if (const auto saved = c->config.Read()) {
            bool restored{};
            try {
                const auto settings = saved->get<Settings>();
                if (Valid(settings)) { c->settings = settings; restored = true; }
            } catch (...) {}
            if (!restored) Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "saved settings are invalid; defaults retained");
        }
        c->draft = c->settings;
        std::size_t size{};
        auto status = c->core->plugin_directory(c->core->user, nullptr, &size);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) return status;
        std::string directory(size, '\0');
        status = c->core->plugin_directory(c->core->user, directory.data(), &size);
        if (!Succeeded(status)) return status;
        while (!directory.empty() && directory.back() == '\0') directory.pop_back();
        if (!c->names.Load(std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(directory.data()), directory.size())) /
                "assets" / "equip-names.json", c->text.Locale()))
            Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "assets/equip-names.json could not be read; the client's own names are shown");
        const auto cleanup = RegisterCleanup(*c);
        if (!Succeeded(cleanup)) return cleanup;
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        // Registered in Load; registered again should a host ever start a stopped plugin.
        const auto cleanup = RegisterCleanup(c);
        if (!Succeeded(cleanup)) return cleanup;
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("equip-helper-main");
        const auto title = c.text.Text("window.title", "Equip Helper");
        spec.title = StringView(title);
        spec.initial_width = 1040; spec.initial_height = 640;
        spec.minimum_width = 640; spec.minimum_height = 320;
        return c.windows->register_window(c.windows->user, &spec, &c.window);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

// Every step runs even when an earlier one fails; the first failure is returned.
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    auto& c = *static_cast<Context*>(raw);
    CabbirdStatusV1 result = Ok();
    const auto keep = [&](const CabbirdStatusV1& status) {
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND && Succeeded(result)) result = status;
    };
    try {
        if (const auto pending = c.pendingSettings.exchange(nullptr)) {
            c.settings = *pending;
            static_cast<void>(c.config.Queue(Json(c.settings)));
        }
        if (!c.config.Stop()) Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "settings could not be saved");
    } catch (...) { keep(Status(CABBIRD_STATUS_V1_FAILED)); }
    try {
        if (c.window.id) keep(c.windows->release_window(c.windows->user, c.window));
    } catch (...) { keep(Status(CABBIRD_STATUS_V1_FAILED)); }
    c.window = {};
    try {
        if (c.cleanup.id) keep(c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup));
    } catch (...) { keep(Status(CABBIRD_STATUS_V1_FAILED)); }
    c.cleanup = {};
    if (!c.runner.ReleaseHandles(c.il2cpp)) keep(Status(CABBIRD_STATUS_V1_FAILED));
    try {
        c.command.store(nullptr);
        c.view.store(nullptr);
        c.op.store(nullptr);
        c.pendingSettings.store(nullptr);
        c.seenAt.store(0);
        c.scan = {};
        c.tables.Clear();
        c.cache = native::Cache{};
        c.nextTick = c.retryAt = c.heldUntil = 0;
        c.failures = 0;
        c.rescan = false;
        c.lastError.clear();
        c.armed = false;
        c.armedIds.clear();
        c.ticksOwner = 0;
        c.lastDrawAt = 0;
        c.excluded = {};
        c.excludedVersion = {};
        c.derived = {};
        c.selections = {};
        c.openSection.clear();
        c.sectionPage.clear();
    } catch (...) { keep(Status(CABBIRD_STATUS_V1_FAILED)); }
    return result;
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try { delete static_cast<Context*>(raw); } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d) || d->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    d->id = StringView(kId);
    d->name = StringView("Equip Helper");
    d->author = StringView("Sakuya");
    d->version = StringView("0.1.0");
    d->struct_size = sizeof(*d);
    d->api_minor = CABBIRD_PLUGIN_API_V1_MINOR;
    d->on_load = Load;
    d->on_start = Start;
    d->on_stop = Stop;
    d->on_unload = Unload;
    d->on_update = Update;
    d->on_draw = Draw;
    return Ok();
}
