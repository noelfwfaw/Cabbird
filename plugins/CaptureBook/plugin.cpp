#include "cabbird/plugin_support/world_hud.hpp"

namespace {
using namespace cabbird::plugins;
using namespace cabbird::plugins::world_hud;

constexpr auto kEnemyRow = "Azur.Gameplay.Table.TDEnemy";
constexpr auto kPetRow = "Azur.Gameplay.Table.TDPet";
constexpr auto kEnemyUnit = "Lens.Gameplay.Modules.Azur.EnemyUnit";
constexpr auto kGroupUnit = "Lens.Gameplay.Modules.Azur.EnemyGroupUnit";
constexpr auto kEnemyState = "Lens.Gameplay.Modules.Azur.EEnemyUnitStateType";
constexpr auto kStore = "Lens.Gameplay.UI.PetStore";
constexpr auto kStoreManager = "Lens.Gameplay.UI.StoreManager";
constexpr auto kGroupSync = "Azur.Gameplay.World.Service.Map.EnemyGroupSync";
constexpr auto kRandomSync = "Azur.Gameplay.World.Service.Map.RandomEnemyGroupSync";

struct Pet {
    std::string name;
    std::string icon;
};

// Failed lookups are shared by the members of one group, but can become
// available once the game finishes loading a table or a portrait.
struct Catalog {
    std::unordered_map<std::int32_t, std::int32_t> species;
    std::unordered_map<std::int32_t, Pet> pets;

    void EndScan() {
        std::erase_if(species, [](const auto& item) { return item.second < 0; });
        std::erase_if(pets, [](const auto& item) { return item.second.icon.empty(); });
    }
};

struct Progress {
    std::int32_t have{}, limit{};
    bool Incomplete() const { return limit > 0 && have >= 0 && have < limit; }
};

class CaptureBook final {
public:
    static constexpr auto pluginId = "cabbird.capture-book";
    static constexpr auto title = "Capture Book";
    static constexpr auto version = "1.0.3";
    static constexpr std::array kinds{"FixedEnemies", "RandomEnemies", "AffixBoss", "ChestEnemies"};
    static constexpr auto interval = std::chrono::milliseconds(1200);
    static constexpr float defaultRange = 1500, maxRange = 6000;
    static constexpr bool uniqueSpecies = true;

    static std::string Title(const cabbird::sdk::Localizer& text) { return text.Text("window.title", "Capture Book"); }
    static std::string RangeLabel(const cabbird::sdk::Localizer& text) { return text.Text("range.label", "Range (m)"); }
    static std::string IconLabel(const cabbird::sdk::Localizer& text) { return text.Text("icons.label", "Show Kibo portraits"); }
    static std::string DebugLabel(const cabbird::sdk::Localizer& text) { return text.Text("debug.label", "Log scan results"); }
    static std::uint32_t Color(const Mark&) { return 0xfff0ffdbu; }
    static std::string NearestLabel(const cabbird::sdk::Localizer& text) {
        return text.Text("scan.nearest", "Only mark the nearest 8 species");
    }
    static std::string Summary(const cabbird::sdk::Localizer& text, const Display& display) {
        std::string result = Format(text, "scan.visible", "Marked: {0} / Incomplete species in range: {1}",
            {std::to_string(display.rows.size()), std::to_string(display.inRange)});
        for (std::size_t i{}; i < std::min<std::size_t>(5, display.rows.size()); ++i)
            result += "\n" + display.rows[i].caption;
        return result;
    }
    static std::string Caption(const cabbird::sdk::Localizer& text, const Mark& mark, double distance) {
        const auto have = std::to_string(mark.have), limit = std::to_string(mark.limit);
        const auto metres = Number(std::floor(distance + 0.5), 0);
        if (mark.estimated)
            return Format(text, "mark.estimated", "{0} {1}/{2} · ~{3}m", {mark.name, have, limit, metres});
        return Format(text, "mark.live", "{0} {1}/{2} · {3}m", {mark.name, have, limit, metres});
    }

    void OnSceneChange() { progress_.clear(); catalog_.EndScan(); current_ = last_ = {}; }
    void OnScanComplete() { progress_.clear(); catalog_.EndScan(); last_ = std::exchange(current_, {}); }
    std::string Statistics() const {
        return " resolved=" + std::to_string(last_.resolved) + " live_groups=" + std::to_string(last_.live);
    }

    void Read(Runtime& r, const Scene& scene, std::vector<Mark>& pending, std::int32_t id, std::int32_t kind) {
        auto* unit = Unit(r, scene, id);
        if (unit) ++current_.resolved;
        if (unit && r.TypeName(unit) == "Azur.Gameplay.Units.World.WorldEnemyGroup" &&
            Get<bool>(r, unit, "get_LogicActive") && ReadLoaded(r, pending, unit)) {
            ++current_.live;
            return;
        }
        ReadEstimated(r, scene, pending, id, kind);
    }

private:
    struct ScanCounts { int resolved{}, live{}; } current_, last_;

    bool ReadLoaded(Runtime& r, std::vector<Mark>& pending, Object* unit) {
        auto* group = Ref(r, unit, "get_Group", kGroupUnit);
        if (!group) return false;
        auto* members = Ref(r, group, "GetEnemyUnitList", "System.Collections.Generic.List<Lens.Gameplay.Modules.Azur.EnemyUnit>");
        if (!members) return false;
        const auto loaded = r.Enum(kEnemyState, "Loaded");
        const auto finding = r.Enum(kEnemyState, "FindPoint");
        const auto loading = r.Enum(kEnemyState, "Loading");
        const auto center = Get<Point>(r, group, "get_GroupCenter", kVector);
        const auto count = Get<std::int32_t>(r, members, "get_Count");
        native::Require(count >= 0 && count <= 1024, "Capture Book enemy group exceeds its limit");
        for (std::int32_t i{}; i < count; ++i) {
            auto* enemy = Ref(r, members, "get_Item", kEnemyUnit, {kInt}, {&i});
            if (!enemy) continue;
            const auto state = Get<std::int32_t>(r, enemy, "get_StateType", kEnemyState);
            if (state != finding && state != loading && (state != loaded || !Get<bool>(r, enemy, "IsAlive")))
                continue;
            const auto point = state == loaded ? Get<Point>(r, enemy, "GetPosition", kVector) : center;
            Append(r, pending, Get<std::int32_t>(r, enemy, "GetConfigId"), point, state != loaded);
        }
        return true;
    }

    void ReadEstimated(Runtime& r, const Scene& scene, std::vector<Mark>& pending, std::int32_t id, std::int32_t kind) {
        const bool fixed = kind == r.Enum(kObjectKind, "FixedEnemies");
        if (!fixed && kind != r.Enum(kObjectKind, "RandomEnemies")) return;
        auto* server = ActiveServerRecord(r, scene, id);
        if (!server) return;
        auto* sync = r.Ref(server, "_syncData", "Azur.Gameplay.World.Service.Map.SyncData");
        const auto* expected = fixed ? kGroupSync : kRandomSync;
        if (!sync || r.TypeName(sync) != expected) return;
        auto* map = MapRow(r, scene, id);
        if (!map) return;
        std::int32_t groupId{};
        if (fixed) {
            groupId = Get<std::int32_t>(r, map, "get_expandId");
        } else {
            auto* results = Ref(r, sync, "get_RandomResults", "System.Collections.Generic.Dictionary<System.UInt32,System.Int32>");
            for (auto* value : r.Items(results, 64)) {
                const auto variant = r.Value<std::int32_t>(value);
                if (variant <= 0 || (groupId && groupId != variant)) return;
                groupId = variant;
            }
        }
        if (groupId <= 0) return;
        auto* group = TableRow(r, "Azur.Gameplay.Table.TDWorldEnemyGroupTable", "Azur.Gameplay.Table.TDWorldEnemyGroup", groupId);
        if (!group || Get<std::int32_t>(r, group, "get_id") != groupId) return;
        auto* enemies = Ref(r, group, "get_enemyList", kIds);
        auto* slots = Ref(r, sync, "get_VisibleEnemies", kIds);
        if (!enemies || !slots) return;
        const auto point = r.Read<bool>(server, "hasBornPositionSet", kBool)
            ? r.Read<Point>(server, "bornPosition", kVector) : Get<Point>(r, map, "get_Position", kVector);
        const auto size = Get<std::int32_t>(r, enemies, "get_Count");
        const auto count = Get<std::int32_t>(r, slots, "get_Count");
        native::Require(size >= 0 && size <= 1024 && count >= 0 && count <= 1024,
            "Capture Book enemy slots exceed their limit");
        for (std::int32_t i{}; i < count; ++i) {
            auto slot = Get<std::int32_t>(r, slots, "get_Item", kInt, {kInt}, {&i});
            if (slot >= 0 && slot < size)
                Append(r, pending, Get<std::int32_t>(r, enemies, "get_Item", kInt, {kInt}, {&slot}), point, true);
        }
    }

    Object* Store(Runtime& r) {
        auto* manager = r.Static<Object*>(r.Field(kStoreManager, "p_instance", kStoreManager, true));
        if (!manager) return nullptr;
        auto* registry = r.Ref(manager, "m_typeDict", "System.Collections.Generic.Dictionary<System.Type,Lens.Gameplay.UI.BaseStore>");
        if (!registry) return nullptr;
        auto* key = r.SystemType(kStore);
        if (!Get<bool>(r, registry, "ContainsKey", kBool, {"System.Type"}, {key})) return nullptr;
        auto* pet = Ref(r, registry, "get_Item", "Lens.Gameplay.UI.BaseStore", {"System.Type"}, {key});
        return pet && r.TypeName(pet) == kStore ? pet : nullptr;
    }

    void Append(Runtime& r, std::vector<Mark>& pending, std::int32_t enemyId, Point p, bool estimated) {
        if (enemyId <= 0 || !Valid(p) || (p.x == 0 && p.y == 0 && p.z == 0)) return;
        auto enemy = catalog_.species.find(enemyId);
        if (enemy == catalog_.species.end()) {
            auto* row = TableRow(r, "Azur.Gameplay.Table.TDEnemyTable", kEnemyRow, enemyId);
            std::int32_t petId = -1;
            if (row && Get<std::int32_t>(r, row, "get_id") == enemyId) {
                if (!Get<bool>(r, row, "CanCatchPet")) petId = 0;
                else if (const auto id = Get<std::int32_t>(r, row, "GetBasePetId"); id > 0) petId = id;
            }
            enemy = catalog_.species.emplace(enemyId, petId).first;
        }
        auto petId = enemy->second;
        if (petId <= 0) return;
        auto have = progress_.find(petId);
        if (have == progress_.end()) {
            auto* store = Store(r);
            if (!store) return;
            auto* info = Ref(r, store, "GetPetCatalogInfo", "System.ValueTuple<System.Int32,System.Int32>", {kInt}, {&petId});
            if (!info) return;
            have = progress_.emplace(petId, Progress{r.Read<std::int32_t>(info, "Item1", kInt),
                r.Read<std::int32_t>(info, "Item2", kInt)}).first;
        }
        if (!have->second.Incomplete()) return;
        auto pet = catalog_.pets.find(petId);
        if (pet == catalog_.pets.end()) {
            auto* row = TableRow(r, "Azur.Gameplay.Table.TDPetTable", kPetRow, petId);
            if (!row || Get<std::int32_t>(r, row, "get_id") != petId) return;
            auto name = Name(r, row);
            if (name.empty()) return;
            pet = catalog_.pets.emplace(petId, Pet{std::move(name), IconPath(r, row, "get_petIcon", "UI/Icon/Pet/")}).first;
        }
        pending.push_back({petId, p, pet->second.name, have->second.have, have->second.limit, 0, estimated, false,
            pet->second.icon});
    }

    Catalog catalog_;
    std::unordered_map<std::int32_t, Progress> progress_;
};
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    return Plugin<CaptureBook>::Entry(descriptor);
}
