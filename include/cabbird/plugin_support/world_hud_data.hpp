// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include <chrono>
#include <optional>

namespace cabbird::plugins::world_hud {
using native::Object;
using native::Runtime;
using Clock = std::chrono::steady_clock;
constexpr auto kInt = "System.Int32";
constexpr auto kBool = "System.Boolean";
constexpr auto kString = "System.String";
constexpr auto kVector = "UnityEngine.Vector3";
constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
constexpr auto kObjectKind = "Lens.Gameplay.Modules.Azur.EWorldObjectType";
constexpr auto kIds = "System.Collections.Generic.List<System.Int32>";
constexpr auto kUnit = "Azur.Gameplay.Units.World.WorldUnit";
constexpr auto kObjectData = "Azur.Gameplay.World.Service.Map.ObjectServerData";
constexpr auto kMapRow = "Azur.Gameplay.Table.TDWorldmap";

struct Point { float x{}, y{}, z{}; };
static_assert(sizeof(Point) == 3 * sizeof(float));

template<class T> T Get(Runtime& r, Object* o, std::string_view name, std::string_view type = native::ScalarName<T>(),
                        std::initializer_list<std::string_view> signature = {}, std::initializer_list<void*> args = {}) {
    native::Require(o != nullptr, "World HUD object is unavailable");
    return r.Value<T>(r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(o), name, type, signature), o, args), type);
}

inline Object* Ref(Runtime& r, Object* o, std::string_view name, std::string_view type,
                   std::initializer_list<std::string_view> signature = {}, std::initializer_list<void*> args = {}) {
    native::Require(o != nullptr, "World HUD object is unavailable");
    return r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(o), name, type, signature), o, args);
}

inline Object* Static(Runtime& r, std::string_view owner, std::string_view name, std::string_view type,
                      std::initializer_list<std::string_view> signature = {}, std::initializer_list<void*> args = {}) {
    return r.Invoke(r.Method(owner, name, type, signature, true), nullptr, args);
}

inline Object* TableRow(Runtime& r, std::string_view table, std::string_view row, std::int32_t id) {
    bool printError{};
    const auto* getter = r.TryMethod(table, "GetData", row, {kInt}, true);
    if (getter) return r.Invoke(getter, nullptr, {&id});
    return Static(r, table, "GetData", row, {kInt, kBool}, {&id, &printError});
}

// The game's table reader may own the ID list, leaving m_DataOffset empty.
// GetKeysEnumerator covers both table storage formats.
inline std::vector<std::int32_t> TableIds(Runtime& r, std::string_view type) {
    bool optional{};
    auto* table = Static(r, type, "GetInstance", type, {kBool}, {&optional});
    if (!table) return {};
    auto* keys = Ref(r, table, "GetKeysEnumerator", "@value");
    native::Require(keys != nullptr, "World HUD table keys unavailable");
    auto* cls = r.Api().v1.il2cpp_object_get_class(keys);
    const auto* next = r.Method(cls, "MoveNext", kBool);
    const auto* current = r.Method(cls, "get_Current", kInt);
    const auto* dispose = r.Is(keys, r.Class("System.IDisposable"))
        ? r.Method("System.IDisposable", "Dispose", "System.Void") : nullptr;
    std::vector<std::int32_t> ids;
    try {
        while (r.Value<bool>(r.Invoke(next, keys))) {
            native::Require(ids.size() < 100000, "World HUD table exceeds its limit");
            ids.push_back(r.Value<std::int32_t>(r.Invoke(current, keys)));
        }
    } catch (...) {
        if (dispose) { try { r.Invoke(dispose, keys); } catch (...) {} }
        throw;
    }
    if (dispose) r.Invoke(dispose, keys);
    return ids;
}

inline std::string Name(Runtime& r, Object* row) {
    auto* name = Ref(r, row, "get_name", "Lens.Gameplay.Modules.BigWorld.Config.LangString");
    auto* value = name ? Ref(r, name, "get_value", kString) : nullptr;
    return value ? r.View().ReadString(value).value_or(std::string{}) : std::string{};
}

inline bool Valid(Point p) {
    const double position[]{p.x, p.y, p.z};
    return ValidVector(position);
}

inline double SquareDistance(Point p, const double origin[3]) {
    const double x = p.x - origin[0], y = p.y - origin[1], z = p.z - origin[2];
    return x*x + y*y + z*z;
}

struct Scene {
    std::int32_t id{};
    Object* map{};
    Object* manager{};
    std::string_view hidden{"loading"};
    Object* units{};
};
inline Scene CurrentScene(Runtime& r) {
    auto* world = Static(r, kWorld, "get_Instance", kWorld);
    if (!world || !Get<bool>(r, world, "get_inGame")) return {0, nullptr, nullptr, "outside_game"};
    auto* proxy = Static(r, kWorld, "get_proxyCenter", "Azur.Gameplay.World.Proxy.ProxyManager");
    constexpr auto worldType = "Azur.Gameplay.World.Proxy.EWorldType";
    if (!proxy || !Get<bool>(r, proxy, "get_worldStarted")) return {0, nullptr, nullptr, "world_start"};
    if (Get<std::int32_t>(r, proxy, "get_curWorldType", worldType) != r.Enum(worldType, "World"))
        return {0, nullptr, nullptr, "outside_world"};
    auto* service = Static(r, kWorld, "get_service", "Azur.Gameplay.World.Service.SceneService");
    if (!service || !Get<bool>(r, service, "get_inScene")) return {0, nullptr, nullptr, "scene_start"};
    auto* map = r.Ref(service, "map", "Azur.Gameplay.World.Service.Map.MapService");
    if (!map || !Get<bool>(r, map, "get_IsScenePrepared")) return {0, nullptr, nullptr, "map_prepare"};
    constexpr auto maskType = "Lens.Gameplay.UI.BlackMask.BlackMaskManager";
    auto* mask = Static(r, maskType, "get_Instance", maskType);
    if (mask && Get<bool>(r, mask, "get_IsAnyShowing")) return {0, nullptr, nullptr, "black_mask"};
    constexpr auto group = "Azur.Gameplay.EUIGroup";
    auto stack = r.Enum(group, "Stack");
    auto* page = Static(r, "Azur.Gameplay.UI.UIManager", "GetShowedTopPage", "Azur.Gameplay.UI.Page", {group}, {&stack});
    if (!page || r.TypeName(page) != "Lens.Gameplay.UI.PageMainCity")
        return {0, nullptr, nullptr, "other_page"};
    auto* manager = Static(r, kWorld, "get_WorldMapMgr", "Azur.Gameplay.World.WorldMapMgr");
    return {Get<std::int32_t>(r, world, "get_CurWorldId"), map, manager};
}

inline Object* MapIds(Runtime& r, const Scene& scene, std::int32_t kind, bool dynamic) {
    return Ref(r, scene.map, dynamic ? "GetObjectsIdByTypeFromRebornPos" : "GetObjectsIdByType", kIds,
               {kObjectKind}, {&kind});
}

inline std::vector<std::int32_t> CopyIds(Runtime& r, Object* collection) {
    if (!collection) return {};
    auto count = Get<std::int32_t>(r, collection, "get_Count");
    if (count == 0) return {};
    native::Require(count > 0 && count <= 100000, "World ID collection size is invalid");
    auto* values = r.Array(r.Class(kInt), static_cast<std::size_t>(count));
    std::int32_t start{};
    Ref(r, collection, "CopyTo", "System.Void", {"System.Int32[]", kInt}, {values, &start});
    std::vector<std::int32_t> result(static_cast<std::size_t>(count));
    // Marshal.Copy validates the managed array and writes to this vector only.
    // This avoids two managed calls and a boxed integer for every ID.
    auto destination = reinterpret_cast<std::uintptr_t>(result.data());
    Static(r, "System.Runtime.InteropServices.Marshal", "Copy", "System.Void",
        {"System.Int32[]", kInt, "System.IntPtr", kInt}, {values, &start, &destination, &count});
    return result;
}

inline std::vector<std::int32_t> EggMapIds(Runtime& r, const Scene& scene, std::int32_t kind, bool reborn) {
    auto ids = CopyIds(r, MapIds(r, scene, kind, reborn));
    if (!reborn && ids.empty()) {
        auto world = scene.id;
        const auto* byWorld = r.TryMethod(r.Api().v1.il2cpp_object_get_class(scene.map),
                                          "GetObjectsIdByType", kIds, {kInt, kObjectKind});
        if (byWorld) ids = CopyIds(r, r.Invoke(byWorld, scene.map, {&world, &kind}));
    }
    return ids;
}

inline Object* Unit(Runtime& r, const Scene& scene, std::int32_t id) {
    if (scene.units) {
        if (!Get<bool>(r, scene.units, "ContainsKey", kBool, {kInt}, {&id})) return nullptr;
        return Ref(r, scene.units, "get_Item", kUnit, {kInt}, {&id});
    }
    return scene.manager ? Ref(r, scene.manager, "GetWorldMapUnit", kUnit, {kInt}, {&id}) : nullptr;
}

// A possible spawn or a quest reward does not prove that an egg is on screen.
// Only return value data from a currently visible world unit.
struct VisibleEgg { Point position; std::int32_t spawner{}; };
inline std::optional<VisibleEgg> VisibleEggData(Runtime& r, Object* unit) {
    if (Get<bool>(r, unit, "IsDispose") || !Get<bool>(r, unit, "get_LogicActive") ||
        !Get<bool>(r, unit, "get_ViewActive")) return std::nullopt;
    const auto position = Get<Point>(r, unit, "get_logicPosition", kVector);
    if (!Valid(position)) return std::nullopt;
    return VisibleEgg{position, Get<std::int32_t>(r, unit, "get_SpawnerId")};
}
inline std::optional<VisibleEgg> ReadVisibleEgg(Runtime& r, const Scene& scene, std::int32_t id,
                                               std::int32_t eggKind) {
    auto* unit = Unit(r, scene, id);
    if (!unit || r.Read<std::int32_t>(unit, "ObjectType", kObjectKind) != eggKind) return std::nullopt;
    return VisibleEggData(r, unit);
}
inline Object* ActiveServerRecord(Runtime& r, const Scene& scene, std::int32_t id) {
    auto* server = Ref(r, scene.map, "GetServerData", kObjectData, {kInt}, {&id});
    return server && r.Read<bool>(server, "active", kBool) && !r.Read<bool>(server, "complete", kBool) ? server : nullptr;
}
inline Object* MapRow(Runtime& r, const Scene& scene, std::int32_t id) {
    auto world = scene.id;
    auto* row = Static(r, "Azur.Gameplay.Table.TDWorldmapTable", "GetData", kMapRow, {kInt, kInt}, {&id, &world});
    return row && Get<std::int32_t>(r, row, "get_id") == id ? row : nullptr;
}

// mapListed is membership in the current map's KiboEgg lists. Spawn tables,
// event rewards and the untyped list of loaded units do not prove membership.
struct WorldEgg { Point position; std::int32_t spawner{}; bool visible{}; };
inline std::optional<WorldEgg> ReadWorldEgg(Runtime& r, const Scene& scene, std::int32_t id,
                                            std::int32_t eggKind, bool mapListed) {
    auto* unit = Unit(r, scene, id);
    if (unit && r.Read<std::int32_t>(unit, "ObjectType", kObjectKind) != eggKind) return std::nullopt;
    if (!mapListed && !unit) return std::nullopt;
    auto* record = Ref(r, scene.map, "GetServerData", kObjectData, {kInt}, {&id});
    if (record && (r.Read<bool>(record, "complete", kBool) || !r.Read<bool>(record, "active", kBool)))
        return std::nullopt;
    if (unit) {
        if (const auto visible = VisibleEggData(r, unit)) {
            if (!record && Get<bool>(r, scene.map, "IsObjectComplete", kBool, {kInt}, {&id})) return std::nullopt;
            return WorldEgg{visible->position, visible->spawner, true};
        }
    }
    if (!mapListed || !record) return std::nullopt;

    WorldEgg egg{};
    constexpr auto dynamicType = "Azur.Gameplay.Table.WorldMapObjCfgData";
    if (auto* dynamic = Ref(r, scene.map, "GetDynamicData", dynamicType, {kInt}, {&id})) {
        if (r.Read<std::int32_t>(dynamic, "worldMapId", kInt) != id) return std::nullopt;
        const auto map = r.Read<std::int32_t>(dynamic, "mapId", kInt);
        if (map > 0 && map != scene.id) return std::nullopt;
        egg.spawner = r.Read<std::int32_t>(dynamic, "spawnerId", kInt);
        egg.position = r.Read<Point>(dynamic, "pos", kVector);
    } else if (auto* row = MapRow(r, scene, id)) {
        egg.spawner = Get<std::int32_t>(r, row, "get_spawnerId");
        egg.position = Get<Point>(r, row, "get_Position", kVector);
    }
    const auto placed = [](Point p) { return Valid(p) && (p.x != 0 || p.y != 0 || p.z != 0); };
    if (r.Read<bool>(record, "hasBornPositionSet", kBool)) {
        const auto born = r.Read<Point>(record, "bornPosition", kVector);
        if (placed(born)) egg.position = born;
    }
    if (!placed(egg.position) && scene.manager) {
        Point created{};
        if (Get<bool>(r, scene.manager, "GetWorldMapCreatePos", kBool,
                      {kInt, "UnityEngine.Vector3&"}, {&id, &created})) egg.position = created;
    }
    if (!placed(egg.position)) return std::nullopt;
    return egg;
}

struct Rect { float x{}, y{}, w{}, h{}; };
inline bool Overlap(const Rect& a, const Rect& b) {
    return a.x < b.x + b.w && a.x + a.w > b.x && a.y < b.y + b.h && a.y + a.h > b.y;
}

} // namespace cabbird::plugins::world_hud
