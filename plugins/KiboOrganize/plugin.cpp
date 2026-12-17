// Moves the kibo of the pet boxes around.
//
// The boxes are the game's own storage: every caught kibo sits in one, and the box UI shows them
// as a grid. This plugin reads that grid, lets the player filter and sort the kibo, shows the plan
// it would run, and then asks the game to move them one by one with a pause between moves so the
// server sees a human pace. Every read is local; the only calls that leave the process are the
// moves themselves, sent through PetManager.ReqSetPetBox exactly as the box UI does.
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/localization.hpp"
#include "organize_access.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <windows.h>

namespace {
namespace sdk = cabbird::sdk;
using namespace cabbird::plugins;
using cabbird::plugins::native::Object;
using sdk::Ok;
using sdk::StringView;
using sdk::Succeeded;

constexpr std::string_view kId = "sixkn.kibo-organize";
constexpr std::string_view kSettingsId = "kibo-organize-settings";

struct Settings {
    std::vector<int> boxTos;     // one or more target homes, filled in turn
    // Empty means "any"; a set means "one of these".
    std::vector<int> srcBoxes, filterElements, filterPets, filterRanks, lvBands;
    std::vector<std::string> filterRaceKeys;   // the race list as "2+4"
    std::vector<int> filterLabors;   // labor ids the list must include
    std::vector<int> sortLabors;     // when set, the list sorts by the best grade among these
    int sortField{};     // 0 name, 1 element, 2 race, 3 lv, 4 rank, 5 box, 6 pet id
    int sortAsc{1};
    double moveDelay{3.0};   // seconds between two moves, so the server sees a human pace
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, boxTos,
    srcBoxes, filterElements, filterPets, filterRanks, lvBands, filterRaceKeys,
    filterLabors, sortLabors, sortField, sortAsc, moveDelay)
Json Schema() {
    return ObjectSchema({
        {"boxTos", Json{{"type", "array"}, {"items", Json{{"type", "integer"}}}} },
        {"srcBoxes", Json{{"type", "array"}, {"items", Json{{"type", "integer"}}}} },
        {"filterElements", Json{{"type", "array"}, {"items", Json{{"type", "integer"}}}} },
        {"filterPets", Json{{"type", "array"}, {"items", Json{{"type", "integer"}}}} },
        {"filterRaceKeys", Json{{"type", "array"}, {"items", Json{{"type", "string"}}}} },
        {"filterLabors", Json{{"type", "array"}, {"items", Json{{"type", "integer"}}}} },
        {"sortLabors", Json{{"type", "array"}, {"items", Json{{"type", "integer"}}}} },
        {"filterRanks", Json{{"type", "array"}, {"items", Json{{"type", "integer"}}}} },
        {"lvBands", Json{{"type", "array"}, {"items", Json{{"type", "integer"}}}} },
        {"sortField", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 6}}},
        {"sortAsc", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 1}}},
        {"moveDelay", NumberSchema(0.0, 10.0)},
    });
}
bool Valid(const Settings& s) {
    return (s.sortField >= 0 && s.sortField <= 6) &&
        std::isfinite(s.moveDelay) && s.moveDelay >= 0.0 && s.moveDelay <= 10.0 &&
        std::all_of(s.lvBands.begin(), s.lvBands.end(), [](int b) { return b >= 0 && b <= 3; });
}
// The race list is stored joined with '+', and each part names a row of the race table.
inline std::vector<std::string> SplitRace(const std::string& text) {
    std::vector<std::string> out;
    std::size_t start{};
    while (start <= text.size()) {
        const auto cut = text.find('+', start);
        out.push_back(text.substr(start, cut == std::string::npos ? std::string::npos : cut - start));
        if (cut == std::string::npos) break;
        start = cut + 1;
    }
    return out;
}
// The talent table names the level as a plain number; the panel writes it as a Roman numeral.
inline const char* RomanLevel(int level) {
    switch (level) {
    case 1: return "I";
    case 2: return "II";
    case 3: return "III";
    case 4: return "IV";
    case 5: return "V";
    case 6: return "VI";
    default: return "";
    }
}
// Home labor ids as the instance reports them: the nine labors of the live build. Quarrying and
// harvesting existed in the beta only, so ids 8 and 10 stay unnamed on purpose.
inline std::string LaborName(const sdk::Localizer& text, int id) {
    switch (id) {
    case 1: return text.Text("labor.1", "Fire");
    case 2: return text.Text("labor.2", "Handicraft");
    case 3: return text.Text("labor.3", "Logging");
    case 4: return text.Text("labor.4", "Elemental");
    case 5: return text.Text("labor.5", "Farming");
    case 6: return text.Text("labor.6", "Watering");
    case 7: return text.Text("labor.7", "Mining");
    case 9: return text.Text("labor.9", "Caring");
    case 11: return text.Text("labor.11", "Forging");
    default: return text.Text("labor.other", "Labor");
    }
}
struct PetInfo {
    std::uint64_t guid{};
    int petId{}, box{}, element{}, race{}, lv{}, rank{};
    std::string name, elementName, raceName, laborText, talentText;
    std::vector<int> laborIds;
    std::map<int, int> laborGrade;   // laborId -> grade, for the labor sort
};
struct BoxRow {
    int id{}, count{};
    std::string name;
};
// Filter totals and labels the panel needs, computed once per scan so the draw path does not
// walk the whole kibo list for every option on every frame.
struct Model {
    std::vector<PetInfo> pets;
    std::vector<BoxRow> boxes;
    std::map<int, std::string> elementNames;
    std::map<int, std::string> raceNames;
    std::map<int, std::string> petNames;    // petId -> name
    std::map<int, int> elementCount, petCount, stageCount, laborCount;
    std::map<std::string, int> raceCount;
    std::array<int, 4> bandCount{};
    std::map<int, int> laborMax;    // laborId -> highest grade in the current list
};
// Template data by pet id. It never changes within a session, so the scan reads each
// template once instead of once per kibo per tick.
struct PetTemplate {
    std::string name, elementName, raceName;
    int element{}, race{}, rank{};
};
struct Context {
    const CabbirdCoreServiceV1* core{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdIl2CppServiceV2* il2cpp2{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    cabbird::sdk::Localizer text;
    ConfigStore config;
    CabbirdGenerationHandleV1 window{}, cleanup{};
    std::mutex settingsMutex;
    Settings settings;
    std::atomic<std::shared_ptr<const Model>> model;
    ULONGLONG nextScan{};
    std::atomic<ULONGLONG> uiSeenAt{0};
    std::map<int, PetTemplate> petTemplates;
    std::map<int, std::string> talentNames;
    std::map<int, std::string> raceNames;   // race id -> label, cached like the templates
    std::atomic<int> moveSent{0};
    std::atomic<int> moveFailed{0};
    std::atomic<int> moveTotal{0};
    std::mutex queueLock;
    std::vector<std::pair<std::uint64_t, std::pair<int, int>>> moveQueue;
    std::size_t moveIndex{};
    ULONGLONG moveNext{};
    int moveTotalQueued{};
    std::atomic<int> pendingClearPlan{0};
    std::atomic<int> pendingPreview{0};
    std::mutex planLock;
    std::string planText;
    std::set<std::string> openSections;
    std::map<std::string, int> sectionPage;
    std::mutex selectedLock;
    std::set<std::uint64_t> selected;
    std::atomic<int> pendingSelectedMove{0};
    cabbird::plugins::native::Cache cache;
};
Object* PetStore(kiboorganize::Access& a) {
    auto* manager = a.Static("Lens.Gameplay.UI.StoreManager", "Instance");
    auto* dictionary = manager ? a.Get(manager, "m_typeDict") : nullptr;
    if (!dictionary) return nullptr;
    auto* type = a.r.SystemType("Lens.Gameplay.UI.PetStore");
    if (!type || !a.Boolean(a.Call(dictionary, "ContainsKey", {type}))) return nullptr;
    return a.Call(dictionary, "get_Item", {type});
}
// Each filter lists only the values that still exist under the other filters. skip names the
// filter whose own selection is ignored while its options are collected.
bool PassesFilters(const PetInfo& pet, const Settings& settings, int skip) {
    const auto inSet = [](const std::vector<int>& set, int value) {
        return std::find(set.begin(), set.end(), value) != set.end();
    };
    if (skip != 0 && !settings.srcBoxes.empty() && !inSet(settings.srcBoxes, pet.box)) return false;
    if (skip != 1 && !settings.filterElements.empty() && !inSet(settings.filterElements, pet.element)) return false;
    if (skip != 2 && !settings.filterPets.empty() && !inSet(settings.filterPets, pet.petId)) return false;
    if (skip != 3 && !settings.filterRaceKeys.empty() &&
        std::find(settings.filterRaceKeys.begin(), settings.filterRaceKeys.end(), pet.raceName) == settings.filterRaceKeys.end()) return false;
    if (skip != 4 && !settings.lvBands.empty()) {
        bool inside{};
        for (const int band : settings.lvBands) {
            const int low = 1 + band * 10, high = band >= 3 ? 9999 : low + 9;
            if (pet.lv >= low && pet.lv <= high) { inside = true; break; }
        }
        if (!inside) return false;
    }
    if (skip != 5 && !settings.filterRanks.empty() && !inSet(settings.filterRanks, pet.rank)) return false;
    return true;
}
// The sorted list the panel shows; the plan builder walks the same order so the preview matches
// the rows on screen.
std::vector<const PetInfo*> SortedPets(const Model& model, const Settings& settings) {
    std::vector<const PetInfo*> list;
    for (const auto& pet : model.pets) {
        if (!PassesFilters(pet, settings, -1)) continue;
        if (!settings.filterLabors.empty() && std::none_of(settings.filterLabors.begin(), settings.filterLabors.end(),
            [&](int want) { return std::find(pet.laborIds.begin(), pet.laborIds.end(), want) != pet.laborIds.end(); })) continue;
        list.push_back(&pet);
    }
    std::sort(list.begin(), list.end(), [&](const PetInfo* l, const PetInfo* r) {
        int cmp{};
        // A labor sort, when any labor is picked, wins over the field sort: the
        // kibo with the best grade among the picked labors comes first.
        if (!settings.sortLabors.empty()) {
            const auto bestGrade = [&](const PetInfo* pet) {
                int best{};
                for (const int want : settings.sortLabors) {
                    const auto found = pet->laborGrade.find(want);
                    if (found != pet->laborGrade.end() && found->second > best) best = found->second;
                }
                return best;
            };
            const int lv = bestGrade(l), rv = bestGrade(r);
            if (lv != rv) return settings.sortAsc ? lv > rv : lv < rv;
            return false;
        }
        switch (settings.sortField) {
        case 1: cmp = l->element - r->element; break;
        case 2: cmp = l->race - r->race; break;
        case 3: cmp = l->lv - r->lv; break;
        case 4: cmp = l->rank - r->rank; break;
        case 5: cmp = l->box - r->box; break;
        case 6: cmp = (l->petId > r->petId) - (l->petId < r->petId); break;
        default: cmp = l->name.compare(r->name); break;
        }
        return settings.sortAsc ? cmp < 0 : cmp > 0;
    });
    return list;
}
CabbirdStatusV1 CABBIRD_CALL Tick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!api || api->api_version != 2 || api->struct_size < sizeof(*api))
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        native::Runtime runtime(*api, &c.cache);
        kiboorganize::Access a(runtime);
        Settings settings;
        {
            std::scoped_lock lock(c.settingsMutex);
            settings = c.settings;
        }
        auto model = std::make_shared<Model>();
        const int scene = a.Scene();
        if (scene > 0) {
            {
                auto* store = PetStore(a);
                std::map<int, std::string> names;
                std::map<int, int> counts;
                if (store) {
                    // The name table is keyed from 0 while the box UI shows 1-based numbers:
                    // a box shown as N keeps its name at N-1.
                    if (auto* dict = a.Get(store, "petBoxNameDict")) {
                        try {
                            std::vector<int> ids;
                            std::vector<std::string> labels;
                            if (auto* keys = a.Call(dict, "get_Keys")) for (auto* k : a.Items(keys)) ids.push_back(a.Int(k));
                            if (auto* values = a.Call(dict, "get_Values")) for (auto* v : a.Items(values)) labels.push_back(a.Text(v));
                            for (std::size_t i{}; i < ids.size() && i < labels.size(); ++i) names[ids[i]] = labels[i];
                        } catch (...) {}
                    }
                    if (auto* pets = a.Get(store, "petDic")) {
                        // Keys and Values are two views of one dictionary, in the same order,
                        // and the value is the pet itself: no second lookup by guid is needed.
                        if (auto* keys = a.Call(pets, "get_Keys")) {
                            auto guids = a.Items(keys);
                            auto* valuesView = a.Call(pets, "get_Values");
                            auto datas = valuesView ? a.Items(valuesView) : std::vector<Object*>{};
                            for (std::size_t index{}; index < guids.size(); ++index) {
                                auto* guid = guids[index];
                                PetInfo info;
                                try { info.guid = a.r.Value<std::uint64_t>(guid); } catch (...) {}
                                if (info.guid == 0) continue;
                                // GetPetBoxIdx is 0-based: 0 is the box the game calls 1.
                                const int rawBoxIdx = a.Int(a.Call(store, "GetPetBoxIdx", {guid}));
                                if (rawBoxIdx < 0) continue;
                                info.box = rawBoxIdx + 1;
                                // datas[index] is the pet object itself: reuse it for boxId and
                                // the fields below instead of asking GetPet once more.
                                auto* data = index < datas.size() ? datas[index] : nullptr;
                                if (!data) data = a.Call(store, "GetPet", {guid, a.Box<bool>(false)});
                                int rawBoxId{}; bool rawOk{};
                                if (data) { try { rawBoxId = a.Int(a.Get(data, "boxId")); rawOk = true; } catch (...) {} }
                                // A kibo whose stored boxId disagrees with the live map is in no box
                                // (world kibo, deployed kibo): it must not inflate a box count.
                                if (rawOk && static_cast<int>(rawBoxId / 100) != info.box) continue;
                                std::vector<int> talentIds;
                                if (data) {
                                    info.petId = a.Int(a.Get(data, "configId"));
                                    // Home labors: the instance answers {laborId, laborGrade} and
                                    // the grade is the score the panel shows.
                                    try {
                                        if (auto* labors = a.Call(data, "GetLaborInfoList")) {
                                            for (auto* item : a.Items(labors)) {
                                                const int lid = a.Int(a.Get(item, "laborId"));
                                                if (lid <= 0) continue;
                                                const int grade = a.Int(a.Get(item, "laborGrade"));
                                                info.laborIds.push_back(lid);
                                                info.laborGrade[lid] = grade;
                                                if (!info.laborText.empty()) info.laborText += ' ';
                                                info.laborText += LaborName(c.text, lid) + std::to_string(grade);
                                            }
                                        }
                                    } catch (...) {}
                                    try {
                                        if (auto* tids = a.Get(data, "talentIds")) {
                                            for (auto* t : a.Items(tids)) {
                                                const int tid = a.Int(t);
                                                if (tid > 0) talentIds.push_back(tid);
                                            }
                                        }
                                    } catch (...) {}
                                    // Level lives on the instance, not on the template.
                                    for (const char* lvField : {"lv", "level", "petLv"}) {
                                        try {
                                            const int lvValue = a.Int(a.Get(data, lvField));
                                            if (lvValue > 0 && lvValue < 200) { info.lv = lvValue; break; }
                                        } catch (...) {}
                                    }
                                }
                                // Template data is read once per pet id and kept for the session.
                                if (info.petId > 0) {
                                    auto known = c.petTemplates.find(info.petId);
                                    if (known == c.petTemplates.end()) {
                                        PetTemplate fresh;
                                        try {
                                            if (auto* row = a.Table("TDPetTable", info.petId)) {
                                                fresh.name = a.Name(row);
                                                const auto elements = a.Ints(a.Get(row, "element"));
                                                if (!elements.empty()) fresh.element = elements.front();
                                                const auto races = a.Ints(a.Get(row, "race"));
                                                if (!races.empty()) fresh.race = races.front();
                                                for (const int value : races) fresh.raceName += (fresh.raceName.empty() ? "" : "+") + std::to_string(value);
                                                // petStage is the growth stage: baby, growing, mature, perfect.
                                                fresh.rank = a.Int(a.Call(row, "get_petStage"));
                                                if (auto* elementRow = a.Table("TDElementTypeTable", fresh.element)) fresh.elementName = a.Name(elementRow);
                                            }
                                        } catch (...) {}
                                        known = c.petTemplates.emplace(info.petId, std::move(fresh)).first;
                                    }
                                    const auto& tpl = known->second;
                                    info.name = tpl.name;
                                    info.element = tpl.element;
                                    info.elementName = tpl.elementName;
                                    info.race = tpl.race;
                                    info.raceName = tpl.raceName;
                                    info.rank = tpl.rank;
                                }
                                // Talent names are shared by every kibo with the same id.
                                for (const int tid : talentIds) {
                                    auto found = c.talentNames.find(tid);
                                    if (found == c.talentNames.end()) {
                                        std::string shown;
                                        try {
                                            if (auto* trow = a.Table("TDHomeTalentTable", tid)) {
                                                if (auto* value = a.Get(trow, "talentName")) {
                                                    if (a.Type(value) == "System.String") shown = a.Text(value);
                                                    else { auto* inner = a.Get(value, "value"); if (inner) shown = a.Text(inner); }
                                                }
                                                const std::string roman = RomanLevel(a.Int(a.Call(trow, "get_talentLevel")));
                                                if (!shown.empty() && !roman.empty()) shown += " \xC2\xB7 " + roman;
                                            }
                                        } catch (...) {}
                                        if (shown.empty()) shown = "#" + std::to_string(tid);
                                        found = c.talentNames.emplace(tid, std::move(shown)).first;
                                    }
                                    if (!info.talentText.empty()) info.talentText += " \xC2\xB7 ";
                                    info.talentText += found->second;
                                }
                                ++counts[info.box];
                                model->pets.push_back(info);
                            }
                        }
                    }
                }
                std::set<int> allBoxes;
                for (const auto& entry : names) allBoxes.insert(entry.first + 1);
                for (const auto& entry : counts) allBoxes.insert(entry.first);
                for (const int id : allBoxes) {
                    const auto known = names.find(id - 1);
                    const auto counted = counts.find(id);
                    model->boxes.push_back({id, counted == counts.end() ? 0 : counted->second,
                        known == names.end() || known->second.empty() ? "#" + std::to_string(id) : known->second});
                }
                std::sort(model->boxes.begin(), model->boxes.end(), [](const BoxRow& l, const BoxRow& r) { return l.id < r.id; });
                // Element and race labels are collected here so the panel never needs the game
                // runtime. The race table keeps its label in `raceType`, not `name`. Race labels
                // are cached for the session; the table is asked once per race id.
                for (const auto& pet : model->pets) {
                    if (pet.element > 0 && !pet.elementName.empty() && !model->elementNames.count(pet.element))
                        model->elementNames[pet.element] = pet.elementName;
                    if (pet.raceName.empty()) continue;
                    for (const auto& piece : SplitRace(pet.raceName)) {
                        int id{};
                        try { id = std::stoi(piece); } catch (...) { id = 0; }
                        if (id <= 0 || model->raceNames.count(id)) continue;
                        const auto cached = c.raceNames.find(id);
                        if (cached != c.raceNames.end()) { model->raceNames[id] = cached->second; continue; }
                        std::string label = "#" + std::to_string(id);
                        try {
                            auto* row = a.Table("TDPetRaceTable", id);
                            if (row) {
                                auto* value = a.Get(row, "raceType");
                                if (!value) label = a.Name(row);
                                else if (a.Type(value) == "System.String") label = a.Text(value);
                                else { auto* inner = a.Get(value, "value"); label = inner ? a.Text(inner) : a.Name(row); }
                            }
                        } catch (...) {}
                        c.raceNames[id] = label;
                        model->raceNames[id] = label;
                    }
                }
                // Totals the filter menus show as "(N)", computed once per scan instead of
                // walking the kibo list once per option on every frame.
                for (const auto& pet : model->pets) {
                    ++model->elementCount[pet.element];
                    ++model->petCount[pet.petId];
                    ++model->stageCount[pet.rank];
                    ++model->raceCount[pet.raceName];
                    if (pet.lv > 0) ++model->bandCount[static_cast<std::size_t>(std::min(3, (pet.lv - 1) / 10))];
                    if (pet.petId > 0 && !pet.name.empty()) model->petNames.emplace(pet.petId, pet.name);
                    for (const int lid : pet.laborIds) ++model->laborCount[lid];
                    for (const auto& [lid, grade] : pet.laborGrade) {
                        const auto found = model->laborMax.find(lid);
                        if (found == model->laborMax.end() || grade > found->second) model->laborMax[lid] = grade;
                    }
                }
            }
        }
        // One protocol request moves a kibo into a box. The game builds and sends the request
        // itself through PetManager.ReqSetPetBox, so the field layout is whatever this build uses
        // and the response is routed by the game too.
        // The stored boxId is displayBox * 100 + slot, both 1-based; the slot must come from the
        // caller, because a batch of moves shares one snapshot and counting inside would send
        // every kibo of the batch to the same slot.
        auto readBoxSlots = [&](int boxDisp) -> std::set<int> {
            std::set<int> out;
            try {
                auto* storeP = PetStore(a);
                auto* bd = storeP ? a.Get(storeP, "petBoxDict") : nullptr;
                if (!bd) return out;
                auto* inner = a.Call(bd, "get_Item", {a.Box<std::uint32_t>(static_cast<std::uint32_t>(boxDisp - 1))});
                if (!inner) return out;
                // The slot keys are 0-based; the game shows slot number key + 1.
                for (std::uint32_t key{}; key < 30; ++key) {
                    try {
                        auto* v = a.Call(inner, "get_Item", {a.Box<std::uint32_t>(key)});
                        const auto g = v ? a.r.Value<std::uint64_t>(v) : std::uint64_t{};
                        if (g != 0) out.insert(static_cast<int>(key) + 1);
                    } catch (...) {}
                }
            } catch (...) {}
            return out;
        };
        auto sendSet = [&](std::uint64_t guid, int box, int slot) -> bool {
            // PetManager hangs off AzurWorld as a static `petMgr` backing field.
            auto* manager = a.Static("Lens.Gameplay.Modules.Azur.AzurWorld", "petMgr");
            if (!manager) {
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView("Kibo Organize: AzurWorld.petMgr unavailable"));
                return false;
            }
            const int boxId = box * 100 + slot;
            a.Call(manager, "ReqSetPetBox", {a.Box<std::uint64_t>(guid), a.Box<std::uint32_t>(static_cast<std::uint32_t>(boxId)), nullptr});
            return true;
        };

        // The plan builder. Every candidate takes the first free slot of the next target box.
        // The moment a target box has no free slot left, that kibo and every candidate behind it
        // are reported as "no slot, stays put": the run stops assigning instead of scattering the
        // leftovers over whatever target happens to still have room. Nothing is sent from here.
        auto buildPlan = [&](const std::vector<int>& tos,
                const std::set<std::uint64_t>* only,
                std::vector<std::pair<std::uint64_t, std::pair<int, int>>>& plan) {
            std::string placed, stuck;
            std::map<int, std::set<int>> occupied;
            std::size_t turn{};
            int blocked{};
            bool full{};
            for (const PetInfo* petPtr : SortedPets(*model, settings)) {
                const auto& pet = *petPtr;
                if (only && !only->count(pet.guid)) continue;
                if (tos.empty()) break;
                const int to = tos[turn % tos.size()];
                if (pet.box == to) continue;
                if (!full) {
                    if (!occupied.count(to)) occupied[to] = readBoxSlots(to);
                    int slot{};
                    for (int s{1}; s <= 30; ++s) if (!occupied[to].count(s)) { slot = s; break; }
                    if (slot) {
                        ++turn;
                        occupied[to].insert(slot);
                        plan.push_back({pet.guid, {to, slot}});
                        const std::string nameText = pet.name, toText = std::to_string(to), slotText = std::to_string(slot);
                        const std::string_view args[]{nameText, toText, slotText};
                        placed += c.text.Format("org.plan.placed", "{0} -> Home {1} / Slot {2}", args) + "\n";
                        continue;
                    }
                    // Thirty slots is the fixed box capacity, so an empty result here means the box
                    // really is full; from this kibo on nothing else gets a target.
                    full = true;
                }
                ++blocked;
                const std::string nameText = pet.name, toText = std::to_string(to);
                const std::string_view args[]{nameText, toText};
                stuck += c.text.Format("org.plan.full", "{0} -> Home {1} is full, no slot (stays put)", args) + "\n";
            }
            std::string text;
            if (blocked > 0) {
                const std::string blockedText = std::to_string(blocked);
                const std::string_view args[]{blockedText};
                text = c.text.Format("org.plan.blocked", "Not enough room in the target homes: {0} kibo have no slot and will stay put", args) + "\n";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    StringView("Kibo Organize: target box full, " + blockedText + " kibo stay put"));
            }
            text += placed;
            text += stuck;
            if (text.empty()) text = c.text.Text("org.plan.empty", "No kibo to move");
            { std::lock_guard pl(c.planLock); c.planText = text; }
        };
        // Everything below needs a live scene: with no PetStore to read, a plan cannot be built
        // and the queue pauses instead of firing requests that keep failing.
        if (scene > 0) {
        // Clearing throws away the plan on screen and whatever is still queued, so a run built
        // against a stale box layout cannot start by itself.
        if (c.pendingClearPlan.exchange(0) > 0) {
            { std::lock_guard ql(c.queueLock); c.moveQueue.clear(); c.moveIndex = 0; c.moveNext = 0; c.moveTotalQueued = 0; }
            { std::lock_guard pl(c.planLock); c.planText.clear(); }
            c.moveTotal.store(0); c.moveSent.store(0); c.moveFailed.store(0);
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView("Kibo Organize: plan cleared"));
        }
        // Preview: run the plan builder over the ticked kibo and show the list, send nothing.
        if (c.pendingPreview.exchange(0) > 0) {
            std::set<std::uint64_t> targets;
            { std::lock_guard lock(c.selectedLock); targets = c.selected; }
            std::vector<std::pair<std::uint64_t, std::pair<int, int>>> plan;
            buildPlan(settings.boxTos, &targets, plan);
        }
        // Move only the kibo the player ticked on the filter page.
        if (c.pendingSelectedMove.exchange(0) > 0) {
            std::set<std::uint64_t> targets;
            { std::lock_guard lock(c.selectedLock); targets = c.selected; }
            std::vector<std::pair<std::uint64_t, std::pair<int, int>>> plan;
            buildPlan(settings.boxTos, &targets, plan);
            const int queued = static_cast<int>(plan.size());
            { std::lock_guard ql(c.queueLock); c.moveQueue = std::move(plan); c.moveIndex = 0; c.moveNext = 0; c.moveTotalQueued = queued; }
            c.moveTotal.store(queued); c.moveSent.store(0); c.moveFailed.store(0);
            { std::lock_guard lock(c.selectedLock); c.selected.clear(); }
        }
        // The queue paces the moves: one per tick window, separated by the configured delay, so a
        // batch of thirty does not reach the server as thirty messages in one frame. The entry is
        // taken under the lock, sent outside it, and the counters are updated under the lock again.
        {
            std::uint64_t guid{};
            int targetBox{}, targetSlot{};
            int totalQueued{};
            bool due{};
            {
                std::lock_guard ql(c.queueLock);
                if (c.moveIndex < c.moveQueue.size() && GetTickCount64() >= c.moveNext) {
                    const auto& entry = c.moveQueue[c.moveIndex];
                    guid = entry.first; targetBox = entry.second.first; targetSlot = entry.second.second;
                    totalQueued = c.moveTotalQueued;
                    due = true;
                }
            }
            if (due) {
                bool ok{};
                try { ok = sendSet(guid, targetBox, targetSlot); } catch (const std::exception& e) {
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                        StringView(std::string("queued move failed: ") + e.what()));
                } catch (...) {}
                c.moveTotal.store(totalQueued);
                c.moveSent.store(c.moveSent.load() + (ok ? 1 : 0));
                if (!ok) c.moveFailed.store(c.moveFailed.load() + 1);
                const double delay = std::clamp(settings.moveDelay, 0.0, 10.0);
                std::lock_guard ql(c.queueLock);
                ++c.moveIndex;
                c.moveNext = GetTickCount64() + static_cast<ULONGLONG>(delay * 1000.0);
                if (c.moveIndex >= c.moveQueue.size()) {
                    const std::string line = "organize queue done: total=" + std::to_string(c.moveTotalQueued)
                        + " sent=" + std::to_string(c.moveSent.load()) + " failed=" + std::to_string(c.moveFailed.load());
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(line));
                    c.moveQueue.clear(); c.moveIndex = 0;
                }
            }
        }
        }
        c.model.store(std::move(model));
        return Ok();
    } catch (const std::exception&) {
        // Before the world is prepared the classes this reads are not loaded yet; that is
        // normal and must not fill the log.
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
}
void DrawBoxPage(Context& c, const CabbirdUiServiceV1* ui, const Model* model) {
    if (ui->text) {
        const int boxes = model ? static_cast<int>(model->boxes.size()) : 0;
        int total{};
        if (model) for (const auto& row : model->boxes) total += row.count;
        const std::string boxesText = std::to_string(boxes), totalKiboText = std::to_string(total);
        const std::string_view args[]{boxesText, totalKiboText};
        ui->text(ui->user, StringView(c.text.Format("box.summary", "{0} homes hold {1} kibo", args)));
    }
    if (!model || !ui->begin_table || !ui->table_next_row || !ui->table_next_column || !ui->end_table) return;
    if (!ui->begin_table(ui->user, StringView("kibo-organize-boxes"), 2, 0, 0, 0)) return;
    struct EndTable final { const CabbirdUiServiceV1* ui; ~EndTable() { static_cast<void>(ui->end_table(ui->user)); } } table{ui};
    ui->table_next_row(ui->user);
    for (const auto& label : {c.text.Text("table.box", "Home"), c.text.Text("table.count", "Kibo")}) {
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(label));
    }
    const auto limit = std::min<std::size_t>(model->boxes.size(), 60);
    for (std::size_t index{}; index < limit; ++index) {
        const auto& row = model->boxes[index];
        ui->table_next_row(ui->user);
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(row.name));
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(std::to_string(row.count)));
    }
}
// One filter dropdown: a button that unfolds a paged list of switches, with its own select-all
// and deselect buttons. Values and labels are parallel arrays; T is int or string.
template <typename T>
void DrawSection(Context& c, const CabbirdUiServiceV1* ui, const char* id, const std::string& title,
    const std::vector<T>& values, const std::vector<std::string>& labels, std::vector<T>& chosen) {
    const bool expanded = c.openSections.count(id) > 0;
    if (ui->button) {
        const std::string label = title + (expanded ? "  [-]" : "  [+]") + "###sec-" + id;
        if (ui->button(ui->user, StringView(label), 0, 0)) {
            if (expanded) c.openSections.erase(id);
            else { c.openSections.clear(); c.openSections.insert(id); }
        }
    }
    if (!expanded) return;
    constexpr int kPageSize = 8;
    const std::string base = std::string("###") + id;
    // Both picks are plain buttons: the checkbox control is a self-drawn switch that owns the
    // whole row, so a button placed after it never got laid out where it could be seen.
    if (ui->button) {
        const std::string allLabel = c.text.Text("org.all", "Select all") + base + "-all";
        const std::string noneLabel = c.text.Text("org.select-none", "Deselect") + base + "-none";
        if (ui->button(ui->user, StringView(allLabel), 0, 0)) chosen = values;
        if (ui->same_line) ui->same_line(ui->user, 0, 8);
        if (ui->button(ui->user, StringView(noneLabel), 0, 0)) chosen.clear();
    }
    const int pages = std::max(1, static_cast<int>((values.size() + kPageSize - 1) / kPageSize));
    int& page = c.sectionPage[id];
    if (page >= pages) page = pages - 1;
    const int first = page * kPageSize;
    for (int index = first; index < first + kPageSize && index < static_cast<int>(values.size()) && index < static_cast<int>(labels.size()); ++index) {
        const auto position = static_cast<std::size_t>(index);
        int checked = std::find(chosen.begin(), chosen.end(), values[position]) != chosen.end() ? 1 : 0;
        if (ui->checkbox && ui->checkbox(ui->user, StringView(labels[position] + base + "-" + std::to_string(index)), &checked)) {
            if (checked) chosen.push_back(values[position]);
            else chosen.erase(std::remove(chosen.begin(), chosen.end(), values[position]), chosen.end());
        }
    }
    if (pages > 1 && ui->button) {
        if (ui->button(ui->user, StringView(std::string("<##pg-") + id), 0, 0) && page > 0) --page;
        if (ui->same_line) ui->same_line(ui->user, 0, 8);
        if (ui->button(ui->user, StringView(std::string(">##pg-") + id), 0, 0) && page < pages - 1) ++page;
        if (ui->text) ui->text(ui->user, StringView(std::to_string(page + 1) + "/" + std::to_string(pages)));
    }
}
// The plan list is multi-line text; the UI text call renders one line at a time.

void DrawPlanLines(Context& c, const CabbirdUiServiceV1* ui) {
    if (!ui->text) return;
    std::lock_guard pl(c.planLock);
    if (c.planText.empty()) return;
    std::size_t start{};
    int lines{};
    while (start <= c.planText.size() && lines < 30) {
        const auto cut = c.planText.find('\n', start);
        const auto line = c.planText.substr(start, cut == std::string::npos ? std::string::npos : cut - start);
        if (!line.empty()) { ui->text(ui->user, StringView(line)); ++lines; }
        if (cut == std::string::npos) break;
        start = cut + 1;
    }
    if (lines >= 30) ui->text(ui->user, StringView("..."));
}

void DrawOrganizePage(Context& c, const CabbirdUiServiceV1* ui, const Model* model, Settings& settings) {
    if (!model || model->pets.empty()) {
        if (ui->text) ui->text(ui->user, StringView(c.text.Text("org.no-pets", "The kibo cannot be read yet")));
        return;
    }
    const auto inSet = [](const std::vector<int>& set, int value) {
        return std::find(set.begin(), set.end(), value) != set.end();
    };
    const auto boxName = [&](int id) -> std::string {
        for (const auto& box : model->boxes) if (box.id == id) return box.name;
        return c.text.Text("box.fallback", "Home") + std::to_string(id);
    };
    const auto boxCount = [&](int id) -> int {
        for (const auto& box : model->boxes) if (box.id == id) return box.count;
        return 0;
    };
    const std::string bands[]{"1-10", "11-20", "21-30", "31+"};
    const auto elemName = [&](int id) -> std::string {
        const auto found = model->elementNames.find(id);
        return found == model->elementNames.end() ? "#" + std::to_string(id) : found->second;
    };
    // A race key is the raw list joined with '+', and each part names a row of the race table.
    const auto raceText = [&](const std::string& key) -> std::string {
        if (key.empty()) return {};
        std::string shown;
        for (const auto& piece : SplitRace(key)) {
            int id{};
            try { id = std::stoi(piece); } catch (...) { id = 0; }
            const auto found = model->raceNames.find(id);
            if (!shown.empty()) shown += "\xC2\xB7";
            shown += found == model->raceNames.end() ? "#" + piece : found->second;
        }
        return shown;
    };
    const auto stageName = [&](int id) -> std::string {
        switch (id) {
        case 1: return c.text.Text("stage.baby", "Baby");
        case 2: return c.text.Text("stage.growing", "Growing");
        case 3: return c.text.Text("stage.mature", "Mature");
        case 4: return c.text.Text("stage.perfect", "Perfect");
        default: return "#" + std::to_string(id);
        }
    };
    const auto petName = [&](int id) -> std::string {
        const auto found = model->petNames.find(id);
        return found == model->petNames.end() ? "#" + std::to_string(id) : found->second;
    };
    // A filter is a button that unfolds a child area holding one checkbox per value, because
    // this UI has no combo control. Several values can be ticked at once.
    const auto toggleInt = [&](std::vector<int>& chosen, int value) {
        if (inSet(chosen, value)) chosen.erase(std::remove(chosen.begin(), chosen.end(), value), chosen.end());
        else chosen.push_back(value);
    };
  std::vector<int> boxIds;
    for (const auto& box : model->boxes) boxIds.push_back(box.id);
    std::vector<int> elementIds, petOptions, stageOptions;
    std::vector<std::string> raceOptions;
    {
        std::set<int> elements, pets, stages;
        std::set<std::string> races;
        for (const auto& pet : model->pets) {
            if (PassesFilters(pet, settings, 1) && pet.element > 0) elements.insert(pet.element);
            if (PassesFilters(pet, settings, 2) && pet.petId > 0) pets.insert(pet.petId);
            if (PassesFilters(pet, settings, 3) && !pet.raceName.empty()) races.insert(pet.raceName);
            if (PassesFilters(pet, settings, 5) && pet.rank > 0) stages.insert(pet.rank);
        }
        elementIds.assign(elements.begin(), elements.end());
        petOptions.assign(pets.begin(), pets.end());
        raceOptions.assign(races.begin(), races.end());
        stageOptions.assign(stages.begin(), stages.end());
    }
    const auto tag = [](const std::string& label, int n) { return label + " (" + std::to_string(n) + ")"; };
    const auto lookup = [](const auto& counts, const auto& key) {
        const auto found = counts.find(key);
        return found == counts.end() ? 0 : found->second;
    };
    const auto countBand = [&](int band) { return model->bandCount[static_cast<std::size_t>(band)]; };
    const auto countBox = [&](int id) { return boxCount(id); };
    const auto countElement = [&](int id) { return lookup(model->elementCount, id); };
    const auto countPet = [&](int id) { return lookup(model->petCount, id); };
    const auto countStage = [&](int id) { return lookup(model->stageCount, id); };
    const auto countRace = [&](const std::string& key) { return lookup(model->raceCount, key); };
    std::vector<std::string> boxLabels;
    for (const int id : boxIds) boxLabels.push_back(tag(boxName(id), countBox(id)));
    DrawSection(c, ui, "src", c.text.Text("org.srcbox", "Source home") + (settings.srcBoxes.empty() ? "" : " (" + std::to_string(settings.srcBoxes.size()) + ")"),
        boxIds, boxLabels, settings.srcBoxes);
    if (ui->same_line) ui->same_line(ui->user, 0, 8);
    std::vector<std::string> elementLabels;
    for (const int id : elementIds) elementLabels.push_back(tag(elemName(id), countElement(id)));
    DrawSection(c, ui, "el", c.text.Text("table.element", "Element") + (settings.filterElements.empty() ? "" : " (" + std::to_string(settings.filterElements.size()) + ")"),
        elementIds, elementLabels, settings.filterElements);
    if (ui->same_line) ui->same_line(ui->user, 0, 8);
    std::vector<std::string> petLabels;
    for (const int id : petOptions) petLabels.push_back(tag(petName(id), countPet(id)));
    DrawSection(c, ui, "pet", c.text.Text("table.species", "Species") + (settings.filterPets.empty() ? "" : " (" + std::to_string(settings.filterPets.size()) + ")"),
        petOptions, petLabels, settings.filterPets);
    if (ui->same_line) ui->same_line(ui->user, 0, 8);
    std::vector<std::string> raceLabels;
    for (const auto& key : raceOptions) {
        std::string shown;
        for (const auto& piece : SplitRace(key)) {
            int id{};
            try { id = std::stoi(piece); } catch (...) { id = 0; }
            const auto found = model->raceNames.find(id);
            if (!shown.empty()) shown += "\xC2\xB7";
            shown += found == model->raceNames.end() ? "#" + piece : found->second;
        }
        raceLabels.push_back(tag(shown, countRace(key)));
    }
    DrawSection(c, ui, "race", c.text.Text("table.race", "Race") + (settings.filterRaceKeys.empty() ? "" : " (" + std::to_string(settings.filterRaceKeys.size()) + ")"),
        raceOptions, raceLabels, settings.filterRaceKeys);
    if (ui->same_line) ui->same_line(ui->user, 0, 8);
    std::vector<std::string> stageLabels;
    for (const int id : stageOptions) stageLabels.push_back(tag(stageName(id), countStage(id)));
    DrawSection(c, ui, "stage", c.text.Text("table.stage", "Stage") + (settings.filterRanks.empty() ? "" : " (" + std::to_string(settings.filterRanks.size()) + ")"),
        stageOptions, stageLabels, settings.filterRanks);
    if (ui->same_line) ui->same_line(ui->user, 0, 8);
    const std::vector<int> laborValues{1, 2, 3, 4, 5, 6, 7, 9, 11};
    std::vector<int> laborOptions;
    std::vector<std::string> laborLabels;
    for (const int id : laborValues) {
        laborOptions.push_back(id);
        laborLabels.push_back(tag(LaborName(c.text, id), lookup(model->laborCount, id)));
    }
    DrawSection(c, ui, "labor", c.text.Text("table.labor", "Labor") + (settings.filterLabors.empty() ? "" : " (" + std::to_string(settings.filterLabors.size()) + ")"),
        laborOptions, laborLabels, settings.filterLabors);
    if (ui->same_line) ui->same_line(ui->user, 0, 8);
    const std::vector<int> lvValues{0, 1, 2, 3};
    const std::vector<std::string> lvLabels{tag(bands[0], countBand(0)), tag(bands[1], countBand(1)), tag(bands[2], countBand(2)), tag(bands[3], countBand(3))};
    DrawSection(c, ui, "lv", c.text.Text("sort.lv", "Level") + (settings.lvBands.empty() ? "" : " (" + std::to_string(settings.lvBands.size()) + ")"),
        lvValues, lvLabels, settings.lvBands);    if (ui->same_line) ui->same_line(ui->user, 0, 16);
    const std::string fields[]{c.text.Text("sort.name", "Name"), c.text.Text("table.element", "Element"),
        c.text.Text("table.race", "Race"), c.text.Text("sort.lv", "Level"), c.text.Text("table.stage", "Stage"),
        c.text.Text("table.box", "Home"), c.text.Text("table.id", "No.")};
    // The saved setting may be older than this list; clamp before indexing it.
    if (settings.sortField < 0 || settings.sortField >= static_cast<int>(std::size(fields))) settings.sortField = 0;
    if (ui->button) {
        const std::string fieldLabel = c.text.Text("sort.by", "Sort") + ": " + fields[settings.sortField] + "##org-sort";
        if (ui->button(ui->user, StringView(fieldLabel), 0, 0)) settings.sortField = (settings.sortField + 1) % 7;
        if (ui->same_line) ui->same_line(ui->user, 0, 6);
        const std::string dirLabel = (settings.sortAsc ? c.text.Text("sort.asc", "Ascending") : c.text.Text("sort.desc", "Descending")) + "##org-dir";
        if (ui->button(ui->user, StringView(dirLabel), 0, 0)) settings.sortAsc = settings.sortAsc ? 0 : 1;
    if (ui->same_line) ui->same_line(ui->user, 0, 8);
    {
        std::vector<std::string> sortLaborLabels;
        for (const int id : laborValues) {
            const auto found = model->laborMax.find(id);
            sortLaborLabels.push_back(tag(LaborName(c.text, id), found == model->laborMax.end() ? 0 : found->second));
        }
        DrawSection(c, ui, "sortlabor", c.text.Text("sort.labor", "Labor sort") + (settings.sortLabors.empty() ? "" : " (" + std::to_string(settings.sortLabors.size()) + ")"),
            laborValues, sortLaborLabels, settings.sortLabors);
    }
    }
    const auto list = SortedPets(*model, settings);
    if (ui->text) {
        const std::string hitCount = std::to_string(list.size());
        const std::string_view args[]{hitCount};
        ui->text(ui->user, StringView(c.text.Format("org.hit", "{0} matched", args)));
    }
    if (ui->button) {
        if (ui->button(ui->user, StringView(c.text.Text("org.select-all", "Select all") + "##org-all"), 0, 0)) {
            std::lock_guard lock(c.selectedLock);
            c.selected.clear();
            for (const auto* pet : list) c.selected.insert(pet->guid);
        }
        if (ui->same_line) ui->same_line(ui->user, 0, 8);
        if (ui->button(ui->user, StringView(c.text.Text("org.select-none", "Deselect") + "##org-none"), 0, 0)) {
            std::lock_guard lock(c.selectedLock);
            c.selected.clear();
        }
    }

    // The list can hold hundreds of rows and seven columns; a fixed-height child gives it its
    // own vertical scrollbar, and stretch-prop shares the width between the columns.
    if (ui->begin_child && ui->end_child) {
        // BeginChild must be paired with EndChild even when it returns 0 (clipped): the call
        // still pushes a window on the UI stack. Pairing it inside the condition was what left
        // the stack unbalanced (the "unbalanced UI stack: local.kibo-organize" errors).
        static_cast<void>(ui->begin_child(ui->user, StringView("filter-scroll"), 0, 0, 0));
        struct EndScroll final { const CabbirdUiServiceV1* ui; ~EndScroll() { static_cast<void>(ui->end_child(ui->user)); } } scroll{ui};
    if (ui->begin_table && ui->table_next_row && ui->table_next_column && ui->end_table &&
        ui->begin_table(ui->user, StringView("kibo-organize-filter"), 10, 2u, 0, 0)) {
        struct EndTable final { const CabbirdUiServiceV1* ui; ~EndTable() { static_cast<void>(ui->end_table(ui->user)); } } table{ui};
        ui->table_next_row(ui->user);
        for (const auto& label : {std::string{}, c.text.Text("table.id", "No."), c.text.Text("table.name", "Name"),
                 c.text.Text("table.element", "Element"), c.text.Text("table.race", "Race"), c.text.Text("sort.lv", "Level"),
                 c.text.Text("table.stage", "Stage"), c.text.Text("table.labor", "Labor"), c.text.Text("table.talent", "Talent"), c.text.Text("table.box", "Home")}) {
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(label));
        }
        const auto limit = std::min<std::size_t>(list.size(), 3000);
        for (std::size_t index{}; index < limit; ++index) {
            const auto* pet = list[index];
            ui->table_next_row(ui->user);
            ui->table_next_column(ui->user);
            if (ui->checkbox_square || ui->checkbox) {
                bool chosen{};
                { std::lock_guard lock(c.selectedLock); chosen = c.selected.count(pet->guid) > 0; }
                int checked = chosen ? 1 : 0;
                const std::string id = "##sel" + std::to_string(index);
                const auto checkbox = ui->checkbox_square ? ui->checkbox_square : ui->checkbox;
                if (checkbox(ui->user, StringView(id), &checked)) {
                    std::lock_guard lock(c.selectedLock);
                    if (checked) c.selected.insert(pet->guid); else c.selected.erase(pet->guid);
                }
            }
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(std::to_string(pet->petId)));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(pet->name));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(pet->elementName));
            {
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(raceText(pet->raceName)));
            }
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(std::to_string(pet->lv)));
            {
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(stageName(pet->rank)));
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(pet->laborText.empty() ? std::string("-") : pet->laborText));
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(pet->talentText.empty() ? std::string("-") : pet->talentText));
            }
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(boxName(pet->box)));
        }
    }
    }
    if (ui->button && ui->text) {
        std::vector<int> filterBoxIds;
        std::vector<std::string> filterBoxLabels;
        for (const auto& box : model->boxes) { filterBoxIds.push_back(box.id); filterBoxLabels.push_back(tag(box.name, countBox(box.id))); }
        DrawSection(c, ui, "fmoveto", c.text.Text("org.to", "Target home") + (settings.boxTos.empty() ? "" : " (" + std::to_string(settings.boxTos.size()) + ")"),
            filterBoxIds, filterBoxLabels, settings.boxTos);
        if (ui->same_line) ui->same_line(ui->user, 0, 12);
        int selectedCount{};
        { std::lock_guard lock(c.selectedLock); selectedCount = static_cast<int>(c.selected.size()); }
        const std::string selectedText = std::to_string(selectedCount);
        const std::string_view args[]{selectedText};
        ui->text(ui->user, StringView(c.text.Format("org.selected", "{0} selected", args)));
        { float delayValue = static_cast<float>(settings.moveDelay);
          if (ui->slider_float && ui->slider_float(ui->user, StringView(c.text.Text("org.delay", "Delay between moves (s)")), &delayValue, 0.f, 10.f)) settings.moveDelay = delayValue; }
        if (ui->button(ui->user, StringView(c.text.Text("org.preview", "Preview plan") + "##org-prev-sel"), 0, 0) && selectedCount > 0) c.pendingPreview.store(1);
        if (ui->same_line) ui->same_line(ui->user, 0, 8);
        if (ui->button(ui->user, StringView(c.text.Text("org.move-selected", "Move selected") + "##org-move-sel"), 0, 0) && selectedCount > 0)
            c.pendingSelectedMove.store(1);
        if (ui->same_line) ui->same_line(ui->user, 0, 8);
        if (ui->button(ui->user, StringView(c.text.Text("org.clear", "Clear plan") + "##org-clear-f"), 0, 0)) c.pendingClearPlan.store(1);
        const int total = c.moveTotal.load(), sent = c.moveSent.load(), failed = c.moveFailed.load();
        if (total > 0) {
            const std::string sentText = std::to_string(sent), totalText = std::to_string(total), failedText = std::to_string(failed);
            const std::string_view progress[]{sentText, totalText, failedText};
            ui->text(ui->user, StringView(c.text.Format("org.progress", "sent {0}/{1}, failed {2}", progress)));

        }
        DrawPlanLines(c, ui);
    }
}

void DrawPanel(Context& c, const CabbirdUiServiceV1* ui, const Model* model, Settings& settings) {
    const auto before = settings;
    if (ui->begin_tab_bar && ui->end_tab_bar && ui->begin_tab_item && ui->end_tab_item &&
        ui->begin_tab_bar(ui->user, StringView("kibo-organize.tabs"), 0)) {
        struct EndBar final { const CabbirdUiServiceV1* ui; ~EndBar() { static_cast<void>(ui->end_tab_bar(ui->user)); } } bar{ui};
        const auto tab = [&](std::string label, const char* id, auto&& draw) {
            label += "###" + std::string(id);
            if (ui->begin_tab_item(ui->user, StringView(label), nullptr, 0, 1)) {
                struct EndItem final { const CabbirdUiServiceV1* ui; ~EndItem() { static_cast<void>(ui->end_tab_item(ui->user)); } } item{ui};
                draw();
            }
        };
        tab(c.text.Text("tab.organize", "Organize"), "kibo-organize.org", [&] { DrawOrganizePage(c, ui, model, settings); });
        tab(c.text.Text("tab.box", "Homes"), "kibo-organize.box", [&] { DrawBoxPage(c, ui, model); });
    }
    if (before != settings) {
        { std::lock_guard lock(c.settingsMutex); c.settings = settings; }
        c.config.Queue(Json(settings));
    }
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    static_cast<void>(c.config.Stop());
    return Ok();
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>();
        c->text = cabbird::sdk::Localizer(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        const auto* ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        const auto extended = sdk::Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        c->il2cpp2 = extended && extended->struct_size >= sizeof(*extended.get()) ? extended.get() : nullptr;
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->core || c->core->struct_size < sizeof(*c->core) || !c->core->log ||
            !ui || ui->struct_size < sizeof(*ui) || !ui->checkbox || !ui->slider_float ||
            !c->windows || c->windows->struct_size < sizeof(*c->windows) || !c->windows->register_window ||
            !c->windows->release_window || !c->windows->begin || !c->windows->end ||
            !c->il2cpp2 || !c->il2cpp2->with_runtime_v2 ||
            !c->lifecycle || c->lifecycle->struct_size < sizeof(*c->lifecycle) ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto status = c->config.Bind(host, kSettingsId, Schema());
        if (!Succeeded(status)) return status;
        if (const auto saved = c->config.Read()) {
            bool restored{};
            try {
                const auto settings = saved->get<Settings>();
                if (Valid(settings)) { c->settings = settings; restored = true; }
            } catch (...) {}
            if (!restored) c->core->log(c->core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                StringView(c->text.Text("log.settings", "Kibo Organize: saved settings are invalid; defaults retained.")));
        }
        const auto cleanup = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("kibo-organize-main");
        const auto title = c.text.Text("window.title", "Kibo Organize");
        spec.title = StringView(title);
        spec.initial_width = 1360; spec.initial_height = 660;
        spec.minimum_width = 820; spec.minimum_height = 360; spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(status)) return status;
        c.nextScan = 0;
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            c.cleanup = {};
        }
        // A save queue with nothing left to write is not a reason to fail the stop: the host
        // quarantines a plugin whose stop returns an error.
        static_cast<void>(c.config.Stop());
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            c.window = {};
        }
        // Drop queued work, pending flags and session caches so the next start begins clean.
        {
            std::lock_guard ql(c.queueLock);
            c.moveQueue.clear(); c.moveIndex = 0; c.moveNext = 0; c.moveTotalQueued = 0;
        }
        { std::lock_guard pl(c.planLock); c.planText.clear(); }
        { std::lock_guard sl(c.selectedLock); c.selected.clear(); }
        c.pendingClearPlan.store(0); c.pendingPreview.store(0); c.pendingSelectedMove.store(0);
        c.moveTotal.store(0); c.moveSent.store(0); c.moveFailed.store(0);
        c.petTemplates.clear(); c.talentNames.clear(); c.raceNames.clear();
        c.cache = native::Cache{};
        c.openSections.clear(); c.sectionPage.clear();
        c.model.store(nullptr);
        c.uiSeenAt.store(0);
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept {
    try { delete static_cast<Context*>(raw); } catch (...) {}
}
void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        const auto now = GetTickCount64();
        if (now < c.nextScan) return;
        // A scan is only worth doing while the panel is visible or something is pending/queued;
        // with the panel closed and the queue idle this plugin costs nothing.
        bool busy = c.pendingPreview.load() || c.pendingSelectedMove.load() || c.pendingClearPlan.load();
        if (!busy) {
            std::lock_guard ql(c.queueLock);
            busy = c.moveIndex < c.moveQueue.size();
        }
        const auto seen = c.uiSeenAt.load();
        if (!busy && (seen == 0 || now - seen > 1500)) return;
        c.nextScan = now + 500;
        static_cast<void>(c.il2cpp2->with_runtime_v2(c.il2cpp2->user, Tick, &c));
    } catch (...) {}
}
void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!ui || !c.windows) return;
        const auto model = c.model.load();
        int32_t visible{};
        const auto status = c.windows->begin(c.windows->user, c.window, 0, &visible);
        if (!Succeeded(status)) return;
        struct End final { Context& c; ~End() { static_cast<void>(c.windows->end(c.windows->user, c.window)); } } end{c};
        if (!visible) return;
        c.uiSeenAt.store(GetTickCount64());
        Settings draft;
        { std::lock_guard lock(c.settingsMutex); draft = c.settings; }
        DrawPanel(c, ui, model.get(), draft);
    } catch (...) {}
}
} // namespace
CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d) || d->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    d->id = StringView(kId);
    d->name = StringView("Kibo Organize");
    d->author = StringView("sixkn");
    d->version = StringView("1.0.0");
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
