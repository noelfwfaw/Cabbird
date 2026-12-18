#pragma once
#include "exploration_access.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

namespace exploration {
struct Handle {
    CabbirdIl2CppGCHandleV1 value{};
    Object* Get(native::Runtime& r) const { return value ? r.Api().v1.il2cpp_gchandle_get_target(value) : nullptr; }
    void Reset(native::Runtime& r, Object* object = nullptr) {
        auto next = object ? r.Api().v1.il2cpp_gchandle_new(object, false) : nullptr;
        Require(!object || next, "Exploration managed identity could not be retained");
        if (value) r.Api().v1.il2cpp_gchandle_free(value);
        value = next;
    }
};
struct Target {
    int id{}, world{}, group{}, spawner{}, area{}, eggTier{}, eggElement{};
    Vec3 position{};
    std::string kind, name, source;
    bool complete{}, active{}, known{true}, spot{}, rare{};
    int playable{};
    int pet{};   // kibo species id, for the live monster; lets starlink entries borrow a position
    // A wild group can mix species, so every kibo it can stand for is kept, not just the
    // first one that resolves: a starlink entry for the second species would find no match.
    std::vector<int> pets;
};
inline double Distance(Vec3 a, Vec3 b) {
    const double x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return x * x + y * y + z * z;
}
inline bool Finite(Vec3 point) { return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z); }
// One enemy row can name its kibo through GetBasePetId or through the petId member, and a
// variant species only answers to one of them. Both are probed without throwing, so a missing
// or throwing member never cuts the fallback chain short, and callers get one consistent id.
inline int EnemyPetId(Access& a, Object* enemy) {
    if (!enemy) return 0;
    const auto type = a.Type(enemy);
    if (const auto* method = a.r.TryMethod(type, "GetBasePetId", "@value")) {
        try { const int pet = a.Int(a.r.Invoke(method, enemy)); if (pet > 0) return pet; } catch (...) {}
    }
    if (const auto* method = a.r.TryMethod(type, "get_petId", "@value")) {
        try { const int pet = a.Int(a.r.Invoke(method, enemy)); if (pet > 0) return pet; } catch (...) {}
    }
    if (auto* field = a.r.TryField(type, "petId", "@value")) {
        try { const int pet = a.Int(a.r.FieldBox(enemy, field)); if (pet > 0) return pet; } catch (...) {}
    }
    return 0;
}
// The kibo species a live monster stands for. Starlink entries name a kibo id and carry no
// position of their own, so the live monster is what gives the entry a place on the map.
inline int MonsterPet(Access& a, Object* data) {
    try {
        if (auto* enemy = a.Get(data, "config")) {
            const int pet = EnemyPetId(a, enemy);
            if (pet > 0) return pet;
        }
        const int config = a.Int(a.Call(data, "get_configId"));
        if (config > 0) {
            if (auto* enemy = a.Table("TDEnemyTable", config)) {
                const int pet = EnemyPetId(a, enemy);
                if (pet > 0) return pet;
            }
            if (auto* pack = a.Table("TDEnemyPackTable", config)) {
                const int enemyId = a.Int(a.Call(pack, "get_enemyId"));
                if (enemyId > 0) if (auto* enemy = a.Table("TDEnemyTable", enemyId)) {
                    const int pet = EnemyPetId(a, enemy);
                    if (pet > 0) return pet;
                }
            }
        }
    } catch (...) {}
    return 0;
}
inline Json TargetJson(const Target& t) {
    return {{"id", t.id}, {"teleport_id", t.id > 0 ? Json(t.id) : Json(nullptr)}, {"name", t.name}, {"kind", t.kind},
        {"group", t.group}, {"known", t.known}, {"completed", t.complete}, {"active", t.active}, {"source", t.source},
        {"area_id", t.area}, {"egg_tier", t.eggTier}, {"egg_element", t.eggElement}, {"rare", t.rare}, {"pet", t.pet},
        {"pets", t.pets},
        {"x", t.position.x}, {"y", t.position.y}, {"z", t.position.z}};
}
// The kibo a wild enemy group stands for: the map row already carries the enemy group id
// (expandId), and the group table lists every enemy in it, so the group can stand for more
// than one species. The starlink guide uses the list to place wild kibo across the whole map
// instead of only the ones loaded around the player.
inline std::vector<int> EnemyGroupPets(Access& a, int group) {
    std::vector<int> out;
    if (group <= 0) return out;
    try {
        auto* groupRow = a.Table("TDWorldEnemyGroupTable", group);
        if (!groupRow) return out;
        for (auto* boxed : a.Items(a.Call(groupRow, "GetEnemyList"))) {
            const int enemyId = a.Int(boxed);
            if (enemyId <= 0) continue;
            auto* enemy = a.Table("TDEnemyTable", enemyId);
            if (!enemy) {
                if (auto* pack = a.Table("TDEnemyPackTable", enemyId)) {
                    const int linked = a.Int(a.Call(pack, "get_enemyId"));
                    if (linked > 0) enemy = a.Table("TDEnemyTable", linked);
                }
            }
            if (!enemy) continue;
            const int pet = EnemyPetId(a, enemy);
            if (pet > 0 && std::find(out.begin(), out.end(), pet) == out.end()) out.push_back(pet);
        }
    } catch (...) {}
    return out;
}
inline bool Position(Access& a, int scene, int id, Vec3& position, int* spawner = nullptr, int* playable = nullptr,
                     int* expand = nullptr) {
    auto* row = a.StaticCall("Azur.Gameplay.Table.TDWorldmapTable", "GetData", {a.Box<std::int32_t>(id), a.Box<std::int32_t>(scene)});
    Object* point{}; int spawn{}; int expanded{};
    if (row && a.Int(a.Get(row, "id")) == id && a.Int(a.Get(row, "cityId")) == scene) {
        point = a.Get(row, "Position"); spawn = a.Int(a.Get(row, "spawnerId"));
        expanded = a.Int(a.Get(row, "expandId"));
        if (playable) *playable = expanded;
        if (expand) *expand = expanded;
    } else {
        auto* dynamic = a.Call(a.Map(), "GetDynamicData", {a.Box<std::int32_t>(id)});
        if (dynamic && a.Int(a.Get(dynamic, "worldMapId")) == id && a.Int(a.Get(dynamic, "mapId")) == scene) {
            point = a.Get(dynamic, "pos"); spawn = a.Int(a.Get(dynamic, "spawnerId"));
        }
    }
    if (!point) return false;
    position = a.Position(point);
    if (spawner) *spawner = spawn;
    return Finite(position);
}
inline bool Complete(Access& a, int id) { return a.Boolean(a.Call(a.Map(), "IsObjectComplete", {a.Box<std::int32_t>(id)})); }
inline bool Active(Access& a, int id) { return a.Boolean(a.Call(a.Map(), "IsObjectActive", {a.Box<std::int32_t>(id)})); }
inline std::optional<int> ObjectType(Access& a, std::string_view name) {
    constexpr auto type = "Lens.Gameplay.Modules.Azur.EWorldObjectType";
    if (!a.r.TryField(type, name, type, true)) return {};
    return a.r.Enum(type, name);
}
inline std::vector<Object*> WorldFilterMarks(Access& a, int scene) {
    auto* rows = a.r.Invoke(a.r.Method("Azur.Gameplay.Table.TDWorldFilterMarkTable", "GetListDataBySceneId",
        "System.Collections.Generic.List<Azur.Gameplay.Table.TDWorldFilterMark>", {"System.Int32"}, true), nullptr, {&scene});
    return a.Items(rows);
}
inline std::map<int, bool> TransferUnlocks(Access& a, int scene, std::map<int, std::string>* names = nullptr) {
    // Use the current native map catalogue/store rather than the older game
    // template functions that can be absent from L_GameTpl / L_SceneStore.
    auto* manager = a.Static("Lens.Gameplay.Modules.Azur.AzurWorld", "MapMgr");
    Require(manager, "Map manager is not prepared");
    auto* store = a.r.Invoke(a.r.Method("Azur.Gameplay.MapManager.MapManager", "GetMapStore", "Lens.Gameplay.UI.MapStore"), manager);
    Require(store, "Waypoint store is not prepared");
    constexpr auto filter = "Azur.Gameplay.MapManager.mapSievingType";
    const int transfer = a.r.Enum(filter, "transfer");
    // Simple nodes use a separate filter, but share the same position ID and unlock store.
    const auto secondary = a.r.TryField(filter, "subTransfer", filter, true)
        ? std::optional<int>{a.r.Enum(filter, "subTransfer")} : std::nullopt;
    std::map<int, std::optional<int>> positions;
    for (auto* row : WorldFilterMarks(a, scene)) {
        if (a.Int(a.Get(row, "worldId")) != scene) continue;
        const int kind = a.Int(a.Get(row, "markType"));
        if (kind != transfer && kind != secondary) continue;
        const int id = a.Int(a.Get(row, "worldmapId")), position = a.Int(a.Get(row, "posId"));
        if (id <= 0) continue;
        if (names) (*names)[id] = a.Name(row);
        if (const auto found = positions.find(id); found != positions.end() && found->second != position) found->second.reset();
        else if (position > 0) positions.emplace(id, position);
        else positions[id] = {};
    }
    auto* unlocks = a.r.Ref(store, "m_unlockBorthPoint", "System.Collections.Generic.HashSet<System.Int32>");
    Require(unlocks, "Waypoint unlock cache is not prepared");
    const bool synced = a.Int(a.Get(unlocks, "Count")) > 0;
    const auto* isUnlocked = a.r.Method("Lens.Gameplay.UI.MapStore", "IsTransPointUnlock", "System.Boolean", {"System.Int32"});
    std::map<int, bool> result;
    for (const auto& [id, position] : positions) if (position) {
        auto point = static_cast<std::int32_t>(*position);
        const bool unlocked = a.r.Value<bool>(a.r.Invoke(isUnlocked, store, {&point}));
        if (unlocked || synced) result[id] = unlocked;
    }
    return result;
}

class Targets final {
public:
    void Load(const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        Require(input.is_open(), "Egg candidate catalogue is missing");
        Json document; input >> document;
        Require(document.at("schemaVersion") == 1 && document.at("maps").is_array(), "Egg candidate catalogue format is incompatible");
        for (const auto& map : document["maps"]) {
            const int scene = map.at("scene").get<int>();
            for (const auto& row : map.at("points")) {
                Require(row.is_array() && row.size() == 5, "Egg candidate record is incompatible");
                Target target; target.id = 900000000 + row[0].get<int>(); target.world = scene; target.group = 4;
                target.position = {row[1].get<float>(), row[2].get<float>(), row[3].get<float>()};
                target.spawner = row[4].get<int>(); target.kind = "KiboEgg"; target.source = "candidate"; target.spot = target.active = true;
                Require(Finite(target.position), "Egg candidate coordinate is not finite"); candidates_[scene].push_back(std::move(target));
            }
        }
    }
    bool Ready() const noexcept { return ready_; }
    bool LastScanReady() const noexcept { return lastScanReady_; }
    bool Scanning() const noexcept { return map_.value != nullptr; }
    bool Owned() const noexcept { return map_.value || list_.value || eggIterator_.value; }
    int Scene() const noexcept { return scene_; }
    std::uint32_t Revision() const noexcept { return revision_; }
    const std::vector<Target>& Rows() const noexcept { return rows_; }
    const std::vector<Target>& RouteRows() const noexcept { return travelRows_; }
    void Refresh() noexcept { nextScan_ = 0; }
    void Reset(native::Runtime& r) {
        std::exception_ptr first;
        if (auto* iterator = eggIterator_.Get(r)) {
            try { Access a(r); a.Call(iterator, "Dispose"); } catch (...) { first = std::current_exception(); }
            // A failed Dispose retains the iterator for the next cleanup attempt
            if (!first) eggIterator_.Reset(r);
        }
        list_.Reset(r); map_.Reset(r); category_ = index_ = 0; building_.clear(); seen_.clear(); nextScan_ = 0;
        if (first) std::rethrow_exception(first);
    }
    void Step(Access& a) {
        const auto now = GetTickCount64(); const int scene = a.Scene(); auto* map = a.Map();
        Require(scene > 0 && map, "World map is not prepared");
        if (scene_ != scene) {
            Reset(a.r); rows_.clear(); travelRows_.clear(); remoteRows_.clear(); remoteKnown_ = ready_ = false;
            nextRemote_ = remoteSent_ = remoteFresh_ = arrivalStarted_ = 0; arrivalId_ = 0; scene_ = scene;
        }
        if (map_.value && map_.Get(a.r) != map) Reset(a.r);
        if (!map_.value) {
            if (now < nextScan_) return;
            unlocks_ = TransferUnlocks(a, scene);
            map_.Reset(a.r, map); buildingReady_ = true; RefreshRemote(a, false);
            if (!eggCatalogueReady_) {
                auto* table = a.StaticCall("Azur.Gameplay.Table.TDPetEggTable", "GetInstance", {a.Box<bool>(false)});
                Require(table, "Pet egg catalogue is not prepared"); eggIterator_.Reset(a.r, a.Call(table, "GetKeysEnumerator"));
            }
        }
        if (eggIterator_.value) { Eggs(a); return; }
        unsigned work{};
        while (category_ < std::size(kTypes) && work++ < 64) {
            const auto& spec = kTypes[category_];
            if (!list_.value) {
                const auto type = ObjectType(a, spec.name);
                if (!type) { ++category_; continue; }
                list_.Reset(a.r, a.Call(map, "GetObjectsIdByType", {a.Box<std::int32_t>(scene), a.Box<std::int32_t>(*type)}));
                index_ = 0;
                // An otherwise loaded scene can have no list for an unused object type.
                if (!list_.value) { ++category_; continue; }
            }
            auto* list = list_.Get(a.r);
            const int count = a.Int(a.Get(list, "Count"));
            if (index_ >= count) { list_.Reset(a.r); ++category_; continue; }
            const int id = a.Int(a.Get(list, index_++));
            if (id <= 0 || !seen_.insert(id).second) continue;
            Target target; target.id = id; target.world = scene; target.group = spec.group; target.kind = spec.name; target.source = "map";
            int group{};   // the enemy group of the map row, reused below instead of a second lookup
            if (!Position(a, scene, id, target.position, &target.spawner, target.kind == "Playable" ? &target.playable : nullptr,
                    spec.group == 5 ? &group : nullptr)) {
                buildingReady_ = false; continue;
            }
            target.name = target.spawner > 0 ? a.Name(a.Table("TDWorldSpawnerTable", target.spawner)) : std::string{};
            if (spec.group == 6) {
                const auto found = unlocks_.find(id); target.known = found != unlocks_.end();
                target.complete = target.known && found->second;
            } else target.complete = Complete(a, id);
            target.active = Active(a, id); target.spot = spec.group == 4;
            if (spec.group == 5) {
                target.pets = EnemyGroupPets(a, group);
                if (!target.pets.empty()) target.pet = target.pets.front();
            }
            EggInfo(a, target); building_.push_back(std::move(target));
        }
        if (category_ < std::size(kTypes)) return;
        while (category_ < std::size(kTypes) + std::size(kDynamic) && work++ < 64) {
            const char* name = kDynamic[category_ - std::size(kTypes)]; const auto type = ObjectType(a, name);
            if (!type) { ++category_; continue; }
            if (!list_.value) {
                list_.Reset(a.r, a.Call(map, "GetObjectsIdByTypeFromRebornPos", {a.Box<std::int32_t>(*type)})); index_ = 0;
                if (!list_.value) { ++category_; continue; }
            }
            auto* list = list_.Get(a.r); const int count = a.Int(a.Get(list, "Count"));
            if (index_ >= count) { list_.Reset(a.r); ++category_; continue; }
            const int id = a.Int(a.Get(list, index_++)); if (id <= 0 || !seen_.insert(id).second) continue;
            auto* manager = a.Static("Lens.Gameplay.Modules.Azur.AzurWorld", "WorldMapMgr"); if (!manager) continue;
            auto* cls = a.r.Api().v1.il2cpp_object_get_class(manager); Vec3 point{}; int wanted = id;
            if (!a.r.Value<bool>(a.r.Invoke(a.r.Method(cls, "GetWorldMapCreatePos", "System.Boolean", {"System.Int32", "UnityEngine.Vector3&"}), manager, {&wanted, &point})) || !Finite(point) || (point.x == 0 && point.y == 0 && point.z == 0)) continue;
            Target target; target.id = id; target.world = scene; target.group = std::string_view(name) == "KiboEgg" ? 4 : 1;
            target.kind = name; target.source = "dynamic"; target.position = point; target.spot = target.group == 4; target.active = true; target.complete = Complete(a, id);
            auto* data = a.Call(map, "GetDynamicData", {a.Box<std::int32_t>(id)});
            if (data && a.Int(a.Get(data, "worldMapId")) == id && a.Int(a.Get(data, "mapId")) == scene) target.spawner = a.Int(a.Get(data, "spawnerId"));
            if (target.spawner > 0) target.name = a.Name(a.Table("TDWorldSpawnerTable", target.spawner)); EggInfo(a, target); building_.push_back(std::move(target));
        }
        if (category_ != std::size(kTypes) + std::size(kDynamic)) return;
        ReadRemote(a);
        rows_.clear(); for (const auto& row : building_) if (row.source == "map") rows_.push_back(row);
        // Require real map rows. Remote egg candidates alone say nothing about scene readiness.
        lastScanReady_ = buildingReady_ && !rows_.empty();
        travelRows_ = std::move(building_); building_.clear(); ready_ = true; nextScan_ = now + 10000; if (++revision_ == 0) ++revision_;
        list_.Reset(a.r); map_.Reset(a.r); category_ = index_ = 0; seen_.clear();
    }
    std::vector<Target> Live(Access& a, bool monsters) {
        std::vector<Target> out;
        auto* list = a.StaticCall("Lens.Gameplay.Modules.BigWorld.EntityManager", monsters ? "GetAllMonsters" : "GetAllEntities");
        const auto eggType = ObjectType(a, "KiboEgg");
        std::set<int> chests; for (const char* name : {"Chest", "ChestWooden", "ChestSilver", "ChestIron", "ChestGold", "PuzzleChestItem", "ChestEnemies"})
            if (const auto type = ObjectType(a, name)) chests.insert(*type);
        for (auto* handle : a.Items(list)) {
            if (!a.Boolean(a.Call(handle, "IsValid"))) continue;
            auto* entity = a.Get(handle, "entity"); auto* data = a.Get(entity, "data"); if (!data) continue;
            if (a.Int(a.Get(data, "worldId")) != a.Scene()) continue;
            const int entityId = a.Int(a.Get(data, "entityId")); if (entityId <= 0) continue;
            Target target; target.id = -entityId; target.world = a.Scene(); target.active = target.known = true; target.source = "live";
            if (monsters) {
                if (a.Boolean(a.StaticCall("Lens.Gameplay.Modules.BigWorld.EntityManager", "IsEntityDead", {a.Box<std::int32_t>(entityId)}))) continue;
                target.group = 5; target.kind = "Monster";
                target.rare = a.Boolean(a.Get(data, "IsFlash")) || a.Int(a.Get(data, "ColorfulId")) > 0 || a.Int(a.Get(data, "SpecialTypeParam")) > 0;
                target.name = a.Text(a.Get(data, "configName"));
                target.pet = MonsterPet(a, data);
            } else {
                const int type = a.Int(a.Get(data, "worldType"));
                const int id = a.Int(a.Get(data, "worldMapId"));
                if (eggType && type == *eggType) { target.group = 4; target.kind = "KiboEgg"; }
                else if (chests.contains(type) && id > 0) { target.group = 1; target.kind = "Chest"; target.id = id; }
                else continue;
                if (id > 0 && Complete(a, id)) continue;
                target.spawner = a.Int(a.Get(data, "spawnerId"));
                if (target.spawner > 0) target.name = a.Name(a.Table("TDWorldSpawnerTable", target.spawner));
                EggInfo(a, target);
            }
            target.position = a.Position(a.Call(data, "GetPosition")); out.push_back(std::move(target));
        }
        return out;
    }
    std::vector<Target> FarmRows(Access& a) {
        ReadRemote(a);
        std::vector<Target> result;
        for (const auto& row : travelRows_) if (row.group != 4 || !remoteKnown_) result.push_back(row);
        if (remoteKnown_) result.insert(result.end(), remoteRows_.begin(), remoteRows_.end());
        auto extra = Live(a, false);
        std::set<int> ids; for (const auto& target : result) ids.insert(target.id);
        for (auto& target : extra) if (ids.insert(target.id).second) result.push_back(std::move(target));
        for (auto target : remoteKnown_ ? std::vector<Target>{} : candidates_[scene_]) if (ids.insert(target.id).second) {
            target.name = target.spawner > 0 ? a.Name(a.Table("TDWorldSpawnerTable", target.spawner)) : std::string{};
            EggInfo(a, target); result.push_back(std::move(target));
        }
        return result;
    }
    enum class Presence { Gone, Present, Waiting, Empty };
    Presence Present(Access& a, const Target& target) {
        if (target.world != a.Scene()) return Presence::Gone;
        if (target.id < 0) {
            auto* entity = a.StaticCall("Lens.Gameplay.Modules.BigWorld.EntityManager", "GetEntity", {a.Box<std::int32_t>(-target.id)});
            return entity && a.Boolean(a.Call(entity, "IsValid")) ? Presence::Present : Presence::Gone;
        }
        if (target.spot) {
            const auto now = GetTickCount64();
            if (arrivalId_ != target.id || now - arrivalStarted_ > 30000) { arrivalId_ = target.id; arrivalStarted_ = now; RefreshRemote(a, true); }
            if (spotId_ != target.id || now - spotSince_ > 30000) { spotId_ = target.id; spotSince_ = now; spotSeen_ = false; }
            for (const auto& egg : Live(a, false)) if (egg.group == 4 && Distance(egg.position, target.position) <= 36) { arrivalId_ = 0; spotSeen_ = true; return Presence::Present; }
            ReadRemote(a);
            if (remoteFresh_ >= arrivalStarted_) {
                arrivalId_ = 0;
                for (const auto& egg : remoteRows_) if (!egg.complete && Distance(egg.position, target.position) <= 36) return Presence::Present;
                return Presence::Gone;
            }
            // Without the server's egg list a candidate spot is only a place an egg may appear: give the egg
            // five seconds to load, then report an empty spot (or a cleared one if an egg was seen and is gone).
            if (now - spotSince_ >= 5000) return spotSeen_ ? Presence::Gone : Presence::Empty;
            return Presence::Waiting;
        }
        return !Complete(a, target.id) && Active(a, target.id) ? Presence::Present : Presence::Gone;
    }
    void RefreshRemote(Access& a, bool force) {
        const auto now = GetTickCount64(); if (!force && now < nextRemote_) return; nextRemote_ = now + 20000;
        auto* map = a.Map(); const auto type = ObjectType(a, "KiboEgg"); if (!map || !type) return;
        auto* cls = a.r.Api().v1.il2cpp_object_get_class(map);
        if (!a.r.TryMethod(cls, "GetRemoteDynamicObjectsIdByType", "System.Void", {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType", "System.Action<System.Collections.Generic.List<System.Int32>>"})) return;
        auto* callbacks = a.Get(map, "m_RemoteDynamicCallbacks");
        if (callbacks && a.Boolean(a.Call(callbacks, "ContainsKey", {a.Box<std::int32_t>(scene_)}))) {
            auto* pending = a.Call(callbacks, "get_Item", {a.Box<std::int32_t>(scene_)});
            if (pending && a.Int(a.Get(pending, "Count")) > 0) return;
            a.Call(callbacks, "Remove", {a.Box<std::int32_t>(scene_)});
        }
        for (const char* name : {"m_RemoteDynamicObjCache", "m_RemoteServerDataCache"}) if (auto* cache = a.Get(map, name)) a.Call(cache, "Remove", {a.Box<std::int32_t>(scene_)});
        a.Call(map, "GetRemoteDynamicObjectsIdByType", {a.Box<std::int32_t>(scene_), a.Box<std::int32_t>(*type), nullptr});
        remoteSent_ = now;
    }
private:
    struct Spec { const char* name; int group; };
    static constexpr Spec kTypes[]{
        {"ChestGold",1},{"ChestSilver",1},{"ChestIron",1},{"ChestWooden",1},{"Chest",1},{"PuzzleChestItem",1},{"ChestEnemies",1},
        {"Oculus",2},{"Wumi",2},{"GuideNavigator",2},{"PuzzleItem",2},{"RepairItem",2},{"PetPuzzleAttrItem",2},{"PetPuzzleTalkItem",2},{"Playable",2},
        {"Item",3},{"BreakableItem",3},{"PlayableBreakableItem",3},{"KiboEgg",4},{"AffixBoss",5},{"KiboArea",5},{"FixedEnemies",5},{"RandomEnemies",5},
        {"TransferPointSmall",6},{"TransferPointSecondary",6},{"STP",6},{"FishingPoint",7},{"WildBuffPoint",7},{"NestCoopPoint",7},
        {"SuYaDungeonEntry",0},{"DungeonTransfer",0},{"EMP",0},{"BounceItem",0},{"RepairVehicleItem",0},{"DungeonRewardPoint",0}};
    static constexpr const char* kDynamic[]{"KiboEgg", "Chest", "ChestWooden", "ChestSilver", "ChestIron", "ChestGold", "PuzzleChestItem", "ChestEnemies"};
    struct Egg { std::string name; int tier{}, element{}; };
    static int Tier(std::string_view name) {
        // Exact game-localized egg identifiers retained from the source catalogue
        for (const char* marker : {"\u95ea\u8000", "\u9583\u8000", "\u8f1d\u304f"}) if (name.find(marker) != name.npos) return 1;
        for (const char* marker : {"\u5947\u7279", "\u7279\u6b8a\u306a", "\u72ec\u7279\u306a"}) if (name.find(marker) != name.npos) return 2;
        return 0;
    }
    void Eggs(Access& a) {
        auto* iterator = eggIterator_.Get(a.r);
        for (unsigned work{}; work < 64; ++work) {
            if (!a.Boolean(a.Call(iterator, "MoveNext"))) {
                a.Call(iterator, "Dispose"); eggIterator_.Reset(a.r); eggCatalogueReady_ = true; return;
            }
            auto* row = a.Table("TDPetEggTable", a.Int(a.Get(iterator, "Current")));
            const int resource = a.Int(a.Get(row, "worldItemId")); if (resource <= 0) continue;
            Egg egg; egg.name = a.Name(row); egg.tier = Tier(egg.name); egg.element = a.Int(a.Get(row, "element"));
            const auto old = eggs_.find(resource);
            if (old == eggs_.end() || egg.tier > old->second.tier) eggs_[resource] = std::move(egg);
            else if (egg.tier == old->second.tier && egg.element != old->second.element) old->second.element = 0;
        }
    }
    void EggInfo(Access& a, Target& target) {
        if (target.group != 4) return;
        auto* spawner = target.spawner > 0 ? a.Table("TDWorldSpawnerTable", target.spawner) : nullptr;
        const auto egg = eggs_.find(a.Int(a.Get(spawner, "resourceId")));
        if (egg != eggs_.end()) { target.eggTier = egg->second.tier; target.eggElement = egg->second.element; if (!egg->second.name.empty()) target.name = egg->second.name; }
        else target.eggTier = Tier(target.name);
    }
    void ReadRemote(Access& a) {
        auto* map = a.Map(); const auto type = ObjectType(a, "KiboEgg"); if (!type) return;
        auto* ids = a.Call(map, "GetCachedRemoteDynamicObjectsIdByType", {a.Box<std::int32_t>(scene_), a.Box<std::int32_t>(*type)});
        const auto now = GetTickCount64();
        if (!ids || a.Int(a.Get(ids, "Count")) == 0) { if (!remoteSent_ || now - remoteSent_ >= 10000) remoteKnown_ = false; return; }
        std::vector<Target> result;
        for (auto* boxed : a.Items(ids)) {
            const int id = a.Int(boxed); if (id <= 0) continue;
            Target target; target.id = id; target.world = scene_; target.group = 4; target.kind = "KiboEgg"; target.source = "remote"; target.spot = true; target.active = true;
            auto* server = a.Call(map, "GetRemoteServerData", {a.Box<std::int32_t>(scene_), a.Box<std::int32_t>(id)});
            Object* point{}; if (server) {
                target.complete = a.Boolean(a.Get(server, "complete"));
                if (a.Boolean(a.Get(server, "hasBornPositionSet"))) point = a.Get(server, "bornPosition");
            }
            auto* data = a.Call(map, "GetRemoteDynamicData", {a.Box<std::int32_t>(scene_), a.Box<std::int32_t>(id)});
            if (data) target.spawner = a.Int(a.Get(data, "spawnerId"));
            bool located{}; if (point) { target.position = a.Position(point); located = Finite(target.position) && (target.position.x != 0 || target.position.y != 0 || target.position.z != 0); }
            if (!located) {
                const int position = a.Int(a.Call(map, "GetDynamicRefreshPosId", {a.Box<std::int32_t>(scene_), a.Box<std::int32_t>(id)}));
                for (const auto& candidate : candidates_[scene_]) if (candidate.id == 900000000 + position) { target.position = candidate.position; if (!target.spawner) target.spawner = candidate.spawner; located = true; break; }
            }
            if (!located) continue;
            if (target.spawner > 0) target.name = a.Name(a.Table("TDWorldSpawnerTable", target.spawner)); EggInfo(a, target); result.push_back(std::move(target));
        }
        remoteKnown_ = true; remoteRows_ = std::move(result);
        if (remoteSent_) { remoteSent_ = 0; remoteFresh_ = now; }
    }
    Handle map_, list_, eggIterator_;
    int scene_{}, index_{};
    std::size_t category_{};
    ULONGLONG nextScan_{};
    bool ready_{}, eggCatalogueReady_{}, buildingReady_{}, lastScanReady_{};
    std::vector<Target> rows_, building_, travelRows_, remoteRows_;
    ULONGLONG nextRemote_{}, remoteSent_{}, remoteFresh_{}, arrivalStarted_{};
    int arrivalId_{}, spotId_{}; ULONGLONG spotSince_{}; bool spotSeen_{};
    bool remoteKnown_{};
    std::uint32_t revision_{};
    std::set<int> seen_;
    std::map<int, bool> unlocks_;
    std::map<int, Egg> eggs_;
    std::map<int, std::vector<Target>> candidates_;
};
} // namespace exploration
