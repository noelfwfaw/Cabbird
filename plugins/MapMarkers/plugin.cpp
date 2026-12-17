// MapMarkers -- 显示大地图上的标记，并按种类筛选。
//
// Derived from the Cabbird RarityScan plugin (AGPL-3.0-only, CabbirdAP/Cabbird).
// The plugin reads the map's own node lists and shows what is on them. On the
// request of the player it changes the state of the game as well: it moves the
// player to a marker, asks the game to take the player to another map and
// answers the question of the game for it, takes the player to the kibo eggs
// and the daily chests and asks the game to pick them up and open them, and
// puts the map of the game into the Lua of the game as a global for the time of
// a pickup.
//
// The map keeps its markers in separate lists, one per kind. Which list holds
// which kind is found by reading the lists themselves, so the list can be
// matched to the name the player sees on the map.

#include "cabbird/sdk/plugin.h"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/plugin_support/native_reply.hpp"
#include "cabbird/plugin_support/xlua_values.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/platform.h"
#include "cabbird/sdk/services/ui.h"
#include "cabbird/sdk/services/ui_resources.h"
#include "cabbird/sdk/services/unity.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <utility>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace {
using namespace cabbird::sdk;
using Json = nlohmann::json;
using Object = CabbirdIl2CppObjectV1;
using Class = CabbirdIl2CppClassV1;
using Method = CabbirdMethodInfoV1;
using Field = CabbirdFieldInfoV1;
using Runtime = il2cpp::Context;

struct Vector3 {
    float x{}, y{}, z{};
};

// The name of a big map, by the number the game uses.
//
// The name is a message of the plugin, so the game running in English falls
// back to the English name of the map.
std::string MapName(const cabbird::sdk::Localizer& text, std::int32_t mapId) {
    switch (mapId) {
        case 100: return std::string(text.Text("map.sprout", "Sprout Valley"));
        case 101: return std::string(text.Text("map.flis", "Flis City"));
        case 200: return std::string(text.Text("map.halo", "Halo Village"));
        default: return "";
    }
}

// The kinds of marker the map holds.
//
// The game names every marker with a number, and the number is on the marker
// itself. The names below are the ones the player reads on the map.
struct Kind {
    // The key of the message that names the kind.
    const char* name;
    // The English name of the kind, used when the game runs in English.
    const char* label;
    // The number the game gives the kind.
    std::int32_t type;
};

// The kind the game counts the kibo eggs by.
constexpr std::int32_t kEggKind = 31;

// The kind the viewpoints are put under.
//
// A viewpoint is not a node of the big map, so it has no kind of its own, and
// it is given one of its own.
constexpr std::int32_t kPhotoKind = 1001;

// The kind the chests are put under.
constexpr std::int32_t kChestKind = 1002;

// The kinds of the nodes of the map.
//
// The game gives every node of the map a kind of its own, and the kinds the
// player asked for are these.  The number is the number the game gives the
// kind.
const Kind kKinds[] = {
    {"explore", "Puzzle solve", 23},
    {"challenge", "Exploration challenge", 22},
    {"wumi", "Wild pet", 25},
    {"starlaw", "Star law", 90},
    {"starvein", "Star vein", 2},
    {"build", "Bonus building", 9},
    {"elite", "Elite enemy", 26},
    {"photo", "Photo spot", kPhotoKind},
    {"chest", "Chest", kChestKind},
    {"egg", "Kibo egg", kEggKind},
};

// The kinds the dictionary of the nodes of the map is keyed by.
//
// The kind zero holds nothing and the kind one holds every node, so the
// kinds of the dictionary are read from the second one to the last one, and
// every node is read once.
constexpr std::int32_t kSievingFirst = 2;
// How many nodes of the map one Game frame reads before it gives the frame
// back. The map of the game holds thousands of nodes, and reading all of them
// in one callback stalls the game.
constexpr std::int32_t kNodeBudget = 64;
// How many markers one Game frame asks the world about before it gives the
// frame back.
constexpr std::int32_t kMarkerBudget = 32;
constexpr std::int32_t kSievingLast = 48;

// The kinds the player asked for. They come first, in this order.
constexpr std::int32_t kWanted[] = {
    23,  // 奇波解密
    22,  // 探索挑战
    25,  // 乌咪
    90,  // 星律
    2,   // 星脉激活
    9,   // 建造增效设施
    26,  // 强敌挑战
    kPhotoKind,  // 拍照点
    kChestKind,   // 宝箱
    kEggKind,    // 奇波蛋
};

// The world ids of the big maps. The map manager takes one of these as its
// map id.
constexpr std::int32_t kWorldIds[] = {100, 101, 200};

// ---------------------------------------------------------------------------
// Small helpers over the game's objects
// ---------------------------------------------------------------------------

inline bool Invoke(const Runtime& runtime, const Method* method, Object* object, void** args, Object*& result) {
    return runtime.Invoke(method, object, args, &result);
}

template <class T>
bool Value(const Runtime& runtime, const Method* method, Object* object, void** args, T& value) {
    Object* result{};
    if (!Invoke(runtime, method, object, args, result) || !result) return false;
    const auto* storage = runtime.Functions().il2cpp_object_unbox(result);
    if (!storage) return false;
    std::memcpy(&value, storage, sizeof(value));
    return true;
}

// A member method of an object, by its name and its parameters.
const Method* Member(const Runtime& runtime, Object* object, const char* name,
    std::initializer_list<const char*> parameters, std::string_view result = {}) {
    if (!object) return nullptr;
    const auto* method = runtime.FindMethodBySignature(
        const_cast<Class*>(runtime.Functions().il2cpp_object_get_class(object)), name, parameters);
    if (!method) return nullptr;
    if (!result.empty() && runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(method)) != result)
        return nullptr;
    std::uint32_t implementation{};
    return (runtime.Functions().il2cpp_method_get_flags(method, &implementation) & 0x10u) == 0 ? method : nullptr;
}

// A method of an object, by its name and its parameters.
//
// The kind of the answer is not asked for, because a list of lists says its
// kind in a way that is hard to spell out.
const Method* MethodOf(const Runtime& runtime, Object* object, const char* name,
    std::initializer_list<const char*> parameters) {
    if (!object) return nullptr;
    return runtime.FindMethodBySignature(
        const_cast<Class*>(runtime.Functions().il2cpp_object_get_class(object)), name, parameters);
}

// A method of a class, by its name and its parameters.
const Method* Static(const Runtime& runtime, Class* klass, const char* name,
    std::initializer_list<const char*> parameters, std::string_view result = {}) {
    if (!klass) return nullptr;
    const auto* method = runtime.FindMethodBySignature(klass, name, parameters);
    if (!method) return nullptr;
    if (!result.empty() && runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(method)) != result)
        return nullptr;
    std::uint32_t implementation{};
    return (runtime.Functions().il2cpp_method_get_flags(method, &implementation) & 0x10u) ? method : nullptr;
}

// A value type's method: the receiver is the data behind the boxed object.
inline bool StructInvoke(const Runtime& runtime, const Method* method, Object* boxed, Object*& output) {
    auto* receiver = boxed ? runtime.Functions().il2cpp_object_unbox(boxed) : nullptr;
    return receiver && Invoke(runtime, method, reinterpret_cast<Object*>(receiver), nullptr, output);
}

template <class T>
bool StructValue(const Runtime& runtime, const Method* method, Object* boxed, T& output) {
    auto* receiver = boxed ? runtime.Functions().il2cpp_object_unbox(boxed) : nullptr;
    return receiver && Value(runtime, method, reinterpret_cast<Object*>(receiver), nullptr, output);
}

// A field of an object, read into a value.
bool ReadInt(const Runtime& runtime, Object* object, const char* name, std::int32_t& out) {
    if (!object) return false;
    auto* field = runtime.FindField(runtime.Functions().il2cpp_object_get_class(object), name);
    if (!field) return false;
    if (runtime.TypeName(runtime.Functions().il2cpp_field_get_type(field)) != "System.Int32") return false;
    if (runtime.Functions().il2cpp_field_get_flags(field) & 0x10u) return false;
    runtime.Functions().il2cpp_field_get_value(object, field, &out);
    return true;
}

bool ReadBool(const Runtime& runtime, Object* object, const char* name, bool& out) {
    if (!object) return false;
    auto* field = runtime.FindField(runtime.Functions().il2cpp_object_get_class(object), name);
    if (!field) return false;
    if (runtime.TypeName(runtime.Functions().il2cpp_field_get_type(field)) != "System.Boolean") return false;
    if (runtime.Functions().il2cpp_field_get_flags(field) & 0x10u) return false;
    runtime.Functions().il2cpp_field_get_value(object, field, &out);
    return true;
}

bool ReadInt64(const Runtime& runtime, Object* object, const char* name, std::int64_t& out) {
    if (!object) return false;
    auto* field = runtime.FindField(runtime.Functions().il2cpp_object_get_class(object), name);
    if (!field) return false;
    if (runtime.TypeName(runtime.Functions().il2cpp_field_get_type(field)) != "System.Int64") return false;
    if (runtime.Functions().il2cpp_field_get_flags(field) & 0x10u) return false;
    runtime.Functions().il2cpp_field_get_value(object, field, &out);
    return true;
}

bool ReadVector(const Runtime& runtime, Object* object, const char* name, Vector3& out) {
    if (!object) return false;
    auto* field = runtime.FindField(runtime.Functions().il2cpp_object_get_class(object), name);
    if (!field) return false;
    if (runtime.TypeName(runtime.Functions().il2cpp_field_get_type(field)) != "UnityEngine.Vector3") return false;
    if (runtime.Functions().il2cpp_field_get_flags(field) & 0x10u) return false;
    runtime.Functions().il2cpp_field_get_value(object, field, &out);
    return true;
}

bool ReadText(const Runtime& runtime, Object* object, const char* name, std::string& out) {
    if (!object) return false;
    auto* field = runtime.FindField(runtime.Functions().il2cpp_object_get_class(object), name);
    if (!field) return false;
    if (runtime.TypeName(runtime.Functions().il2cpp_field_get_type(field)) != "System.String") return false;
    if (runtime.Functions().il2cpp_field_get_flags(field) & 0x10u) return false;
    Object* text{};
    runtime.Functions().il2cpp_field_get_value(object, field, &text);
    if (!text) return false;
    const auto value = runtime.ReadString(text, 256);
    if (!value) return false;
    out = *value;
    return true;
}

// A rooted handle, so the object survives while it is used.
class Root final {
public:
    Root(const Runtime& runtime, Object* object)
        : api_(runtime.Functions()), handle_(object ? api_.il2cpp_gchandle_new(object, false) : nullptr) {}
    ~Root() { if (handle_) api_.il2cpp_gchandle_free(handle_); }
    Root(const Root&) = delete;
    Root& operator=(const Root&) = delete;
    Object* get() const {
        if (!handle_) return nullptr;
        return api_.il2cpp_gchandle_get_target(handle_);
    }
private:
    const CabbirdIl2CppApiV1& api_;
    CabbirdIl2CppGCHandleV1 handle_{};
};

// The object a handle keeps, and the way a page of the game is kept rooted.
// Both are defined with the other readers of the pages.
Object* Target(const Runtime& runtime, CabbirdIl2CppGCHandleV1 handle);
void KeepPage(const Runtime& runtime, Object* page, CabbirdIl2CppGCHandleV1& handle);

// Walk a dictionary whose key is an int, and hand every pair to the visitor.
template <class Fn>
bool ForEachIntDictionary(const Runtime& runtime, Object* dictionary, Fn&& visit) {
    if (!dictionary) return false;
    const auto* enumerator = Member(runtime, dictionary, "GetEnumerator", {});
    if (!enumerator) return false;
    Object* enumeratorObject{};
    if (!Invoke(runtime, enumerator, dictionary, nullptr, enumeratorObject) || !enumeratorObject) return false;
    Root root(runtime, enumeratorObject);
    const auto* moveNext = Member(runtime, root.get(), "MoveNext", {}, "System.Boolean");
    const auto* current = Member(runtime, root.get(), "get_Current", {});
    if (!moveNext || !current) return false;
    const auto& api = runtime.Functions();
    for (std::uint32_t guard = 0; guard < 200000; ++guard) {
        bool more{};
        if (!StructValue(runtime, moveNext, root.get(), more) || !more) break;
        Object* pair{};
        if (!StructInvoke(runtime, current, root.get(), pair) || !pair) break;
        auto* pairClass = const_cast<Class*>(api.il2cpp_object_get_class(pair));
        auto* keyField = pairClass ? runtime.FindField(pairClass, "key") : nullptr;
        auto* valueField = pairClass ? runtime.FindField(pairClass, "value") : nullptr;
        if (!keyField || !valueField) break;
        auto* unboxed = reinterpret_cast<Object*>(api.il2cpp_object_unbox(pair));
        (void)unboxed;
        std::int32_t key{};
        // The pair is a boxed value type, so its fields are read through the
        // box itself.
        api.il2cpp_field_get_value(pair, keyField, &key);
        Object* value{};
        api.il2cpp_field_get_value(pair, valueField, &value);
        if (!visit(key, value)) break;
    }
    return true;
}
// Walk a dictionary whose key is an int, and hand every pair to the visitor.

// ---------------------------------------------------------------------------
// The map's markers
// ---------------------------------------------------------------------------

// One marker on the map.
// A goal of the game: one thing the player can do in one area.
struct Marker {
    std::int32_t kind{};        // which list it came from
    std::int32_t mapId{};       // the map it stands on
    std::int32_t id{};
    // The kind of the object of the world the marker stands for.  Only the
    // chests have one; the others are not objects of the world.
    std::int32_t objectType{};
    // Whether the marker is a chest of the day.  A chest of the day is asked
    // for by the number of the world, never by the place the player stands at.
    bool daily{};
    // The number of the thing that gave the chest its place.  The game tells
    // the server this number when the chest is opened, so that the server
    // knows where the chest stands.
    std::int32_t spawnerId{};
    // The number that tells this marker from the others.  The game gives the
    // same number to the markers of two different maps, so the number of a
    // marker is given by the plugin itself.
    std::int32_t uid{};
    std::int32_t param{};
    std::int32_t sceneId{};
    std::int32_t worldMapId{};
    // The kind of play the marker stands for.  A challenge of the map is a
    // play of the game.
    std::int32_t expandId{};
    std::int32_t type{};
    Vector3 position{};
    bool hasPosition{};
    // The place of the marker on the screen, as the map draws it. The map
    // puts its markers in a canvas, so the icon itself knows where it is.
    float screenX{}, screenY{};
    bool unlocked{};
    bool shown{};
    std::string name;
    std::string desc;
    // The name of the map the marker stands in, as the game writes it.
    std::string areaName;
    // The area of the map the marker stands in.
    std::string area;
    // The class of the node in the game.
    std::string nodeClass;
    // The number the game uses for the area the marker stands in.
    std::int32_t markId{};
    // The number the game counts the area the marker stands in by.
    std::int32_t areaId{};
    // The area the marker stands in, as the game counts it.
    std::int32_t cityId{};
    // The number the server knows the marker by.
    std::int32_t entityId{};
    // The number of the place the marker stands in, as the game names it.
    std::int32_t spawnMapId{};
    std::int32_t bossType{};
    std::int32_t mapNodeId{};
    bool hideNode{};
    // The picture of the icon, which the game changes for a finished goal.
    std::string sprite;
    // Whether the goal is done, as the game counts it.
    bool complete{};
    bool hasProgress{};
    std::string icon;
};

// The step the run of the eggs is at.
enum class PickupStep {
    // The run is not going.
    Idle,
    // The player is on the way to the egg.
    Moving,
    // The game was asked to pick the egg up.
    Picking,
    // The answer of the game is read.
    Checking,
};

// One kibo egg of the world.
//
// The eggs are not goals of the map: they are objects of the world, and the
// game counts them in a list of its own.  They are read apart from the goals
// and they are shown in a list of their own, but they are switched on and off
// with the same kind list, because the player thinks of them as one thing.
struct Egg {
    // The number the game knows the egg by.
    std::int32_t id{};
    // The number of the object of the egg, when the egg is an object of the
    // world.  A place where an egg can be has no object of its own.
    std::int32_t objectId{};
    // The map the egg stands in.
    std::int32_t mapId{};
    // The name of the map the egg stands in.
    std::string mapName;
    Vector3 position{};
    bool hasPosition{};
    // Whether the object of the world is finished already.
    bool complete{};
    // Whether the egg is in the world at the moment.
    bool active{};
    // Whether the egg is an object the game can be asked to pick up.  A place
    // where an egg can be is not an object yet.
    bool pickable{};
    // The kind of object the game makes at the place: a kibo egg, or one of
    // the daily chests.  Zero when the kind was not asked for.
    std::int32_t objectType{};
    // Whether this is a place where a daily chest of the game can appear.  The
    // daily chests stand at places the way the eggs do: a few places of a group
    // are picked every day, and the others stand empty.
    bool daily{};
};
// for it.

// One thing the player can pick up.
//
// The eggs and the chests are both objects of the world, and both are taken
// the same way: the player stands at the place of the object and the game is
// asked to take it.  So the run that takes them is one run, and it walks a
// list of these.
struct Pickup {
    // The number the game knows the object by.
    std::int32_t objectId{};
    // The kind of the object of the world.
    std::int32_t objectType{};
    // The number of the thing that gave the object its place.
    std::int32_t spawnerId{};
    // The map the object stands in.
    std::int32_t mapId{};
    // The place the object stands at.
    Vector3 position{};
    // Whether the object is an egg.  An egg can vanish from the world, and
    // the run leaves such an egg alone; a chest stands in its place until it
    // is opened.
    bool isEgg{};
    // Whether the object is a daily chest.  A daily chest is asked for by the
    // number of the world, never by the place the player stands at, and its
    // answer is read from the server alone.
    bool isDaily{};
    // The number of the place a daily chest can appear at.  The chest is not
    // an object until the player is near the place, so the run walks the
    // place first and learns the number of the object there.
    std::int32_t placeId{};
};

// The fields of one marker.
//
// The frame is plain data, so the guard around it may not build anything
// that needs unwinding.
struct NodeFrame {
    const Runtime* runtime;
    Object* node;
    Marker* marker;
    // The map the player is standing in.  The game asks about a point of the
    // map differently when the point is in the map the player is in.
    std::int32_t worldId;
};
std::string ReadSprite(const Runtime& runtime, Object* node) {
    const auto& api = runtime.Functions();
    auto* imageField = runtime.FindField(api.il2cpp_object_get_class(node), "imgNode");
    Object* image{};
    if (!imageField) return {};
    api.il2cpp_field_get_value(node, imageField, &image);
    if (!image) return {};
    // The sprite of the image.
    const auto* getSprite = runtime.FindMethodBySignature(api.il2cpp_object_get_class(image),
        "get_sprite", {});
    Object* sprite{};
    if (!getSprite || !Invoke(runtime, getSprite, image, nullptr, sprite) || !sprite) return {};
    // The name of the sprite.
    const auto* getName = runtime.FindMethodBySignature(api.il2cpp_object_get_class(sprite),
        "get_name", {});
    Object* name{};
    if (!getName || !Invoke(runtime, getName, sprite, nullptr, name) || !name) return {};
    const auto value = runtime.ReadString(name, 256);
    return value ? *value : std::string{};
}
// Whether the game shows the marker as done.
//
// The map keeps a picture for the goals that are finished, and it is shown
// when the goal is done. That is the truth about the goal.
bool ReadDone(const Runtime& runtime, Object* node) {
    const auto& api = runtime.Functions();
    auto* doneField = runtime.FindField(api.il2cpp_object_get_class(node), "isDoneGo");
    Object* done{};
    if (!doneField) return false;
    api.il2cpp_field_get_value(node, doneField, &done);
    if (!done) return false;
    // Whether the picture is shown.
    const auto* isActive = runtime.FindMethodBySignature(api.il2cpp_object_get_class(done),
        "get_activeSelf", {});
    bool active{};
    if (!isActive || !Value(runtime, isActive, done, nullptr, active)) return false;
    return active;
}
// Whether the game says the point of the map is finished.
bool NodeComplete(const Runtime& runtime, Object* row, std::int32_t worldMapId,
    bool currentScene);

void ReadNodeFields(void* raw) {
    const auto& frame = *static_cast<const NodeFrame*>(raw);
    const auto& runtime = *frame.runtime;
    auto& marker = *frame.marker;
    Object* node = frame.node;
    ReadInt(runtime, node, "id", marker.id);
    ReadInt(runtime, node, "param", marker.param);
    ReadInt(runtime, node, "sceneId", marker.sceneId);
    ReadInt(runtime, node, "worldMapId", marker.worldMapId);
    ReadInt(runtime, node, "filterMarkId", marker.markId);
    ReadInt(runtime, node, "m_worldMapId", marker.spawnMapId);
    ReadInt(runtime, node, "_mapNodeID", marker.mapNodeId);
    {
        const auto& api = runtime.Functions();
        marker.nodeClass = runtime.TypeName(api.il2cpp_class_get_type(api.il2cpp_object_get_class(node)));
    }
    ReadInt(runtime, node, "cityId", marker.cityId);
    ReadInt(runtime, node, "entityId", marker.entityId);
    ReadInt(runtime, node, "bossType", marker.bossType);
    ReadInt(runtime, node, "_mapNodeID", marker.mapNodeId);
    ReadBool(runtime, node, "hideNode", marker.hideNode);
    marker.sprite = ReadSprite(runtime, node);
    // The game knows which goals are finished.
    if (ReadDone(runtime, node)) {
        marker.complete = true;
        marker.hasProgress = true;
    }
    // The game keeps the flag of a finished goal on the node itself.  It is
    // the truth about the goal, and it is there whether the node is drawn on
    // the map or not.
    {
        bool conditionDone{};
        if (ReadBool(runtime, node, "isCompletedCondition", conditionDone)) {
            marker.hasProgress = true;
            if (conditionDone) marker.complete = true;
        }
    }
    ReadInt(runtime, node, "type", marker.type);
    ReadBool(runtime, node, "isUnlock", marker.unlocked);
    ReadBool(runtime, node, "isShow", marker.shown);
    ReadText(runtime, node, "name", marker.name);
    ReadText(runtime, node, "desc", marker.desc);
    ReadText(runtime, node, "mapAreaName", marker.areaName);
    ReadText(runtime, node, "iconPath", marker.icon);
    // The place of a node of the map is the place the node knows.  The row of
    // the table of the map holds another thing of the world for some of the
    // numbers, so it is not read here.
    if (ReadVector(runtime, node, "configPos", marker.position)) marker.hasPosition = true;
    // The area the marker stands in, as the table of the map counts it.  The
    // goals of the game are counted by area, so this is what tells which
    // goals cover the marker.
    {
        auto* tableClass = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldmapTable");
        const auto* getData = tableClass
            ? runtime.FindMethod(tableClass, "GetData", 2) : nullptr;
        if (getData) {
            std::int32_t objectId = marker.id;
            std::int32_t city = marker.sceneId;
            void* arguments[]{&objectId, &city};
            Object* row{};
            if (Invoke(runtime, getData, nullptr, arguments, row) && row) {
                auto* rowClass = runtime.Functions().il2cpp_object_get_class(row);
                // The kind of play the row points at.  A challenge of the map
                // is a play, and the account keeps the plays it has finished.
                {
                    const auto* getExpand = runtime.FindMethodBySignature(rowClass,
                        "get_expandId", {});
                    std::int32_t expand{};
                    if (getExpand && StructValue(runtime, getExpand, row, expand))
                        marker.expandId = expand;
                }
                const auto* getAreas = runtime.FindMethodBySignature(rowClass, "get_worldAreaIds", {});
                Object* list{};
                if (getAreas && StructInvoke(runtime, getAreas, row, list) && list) {
                    Root listRoot(runtime, list);
                    const auto* countMethod = Member(runtime, listRoot.get(), "get_Count", {},
                        "System.Int32");
                    const auto* item = Member(runtime, listRoot.get(), "get_Item",
                        {"System.Int32"}, "System.Int32");
                    std::int32_t count{};
                    if (countMethod && item &&
                        Value(runtime, countMethod, listRoot.get(), nullptr, count) && count > 0) {
                        std::int32_t at = 0;
                        void* element[]{&at};
                        std::int32_t area{};
                        if (Value(runtime, item, listRoot.get(), element, area))
                            marker.areaId = area;
                    }
                }
                // The game says whether the point is finished.  It asks the
                // same question when it draws the trace of the player.
                if (NodeComplete(runtime, row, marker.id, frame.worldId != 0 &&
                        marker.sceneId == frame.worldId)) {
                    marker.complete = true;
                    marker.hasProgress = true;
                }
            }
        }
    }
}

// Whether the game says the point of the map is finished.
//
// The game asks this itself when it draws the trace of the player on the
// map, so the answer is the truth about the point.  Game domain only.
bool NodeComplete(const Runtime& runtime, Object* row, std::int32_t worldMapId,
    bool currentScene) {
    auto* klass = runtime.FindClassAnyImage("Lens.Gameplay.UI", "ModuleMainMiniMap");
    if (!klass || !row) return false;
    const auto* method = runtime.FindMethodBySignature(klass, "IsTraceWorldMapNodeComplete",
        {"Azur.Gameplay.Table.TDWorldmap", "System.Int32", "System.Boolean"});
    if (!method) return false;
    // The row is a value type, so it is given as its own data.
    auto* data = reinterpret_cast<void*>(runtime.Functions().il2cpp_object_unbox(row));
    std::int32_t id = worldMapId;
    std::uint8_t current = currentScene ? 1 : 0;
    void* arguments[]{data, &id, &current};
    bool complete{};
    return Value(runtime, method, nullptr, arguments, complete) && complete;
}

// One node, under the guard that keeps a fault in the game's memory from
// taking the game down. A node that faults is left out.
bool ReadNodeGuarded(const Runtime& runtime, Object* node, Marker& marker,
    std::int32_t worldId) noexcept {
    NodeFrame frame{&runtime, node, &marker, worldId};
    __try {
        ReadNodeFields(&frame);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The kinds the player can switch on and off.
struct KindState {
    bool enabled{true};
    std::uint32_t count{};
};

struct Settings {
    // Which kinds are shown.
    std::map<std::int32_t, int> enabled;
    std::uint32_t page{};
    // Whether only the map the player is in is listed.
    bool currentMapOnly{false};
    // Whether the goals that are finished are left out.
    bool hideDone{true};
    bool valid() const { return page <= 1000000; }
    Json to_json() const {
        Json kinds = Json::object();
        for (const auto& [id, on] : enabled) kinds[std::to_string(id)] = on;
        return {{"kinds", std::move(kinds)}, {"page", page}, {"currentMapOnly", currentMapOnly},
            {"hideDone", hideDone}};
    }
    static Settings from_json(const Json& j) {
        Settings s;
        s.page = j.value("page", 0u);
        s.currentMapOnly = j.value("currentMapOnly", false);
        s.hideDone = j.value("hideDone", true);
        if (const auto found = j.find("kinds"); found != j.end() && found->is_object())
            for (const auto& entry : found->items())
                if (entry.value().is_number_integer())
                    s.enabled[std::stoi(entry.key())] = entry.value().get<int>();
        return s;
    }
};

constexpr auto kConfig = "settings";
constexpr auto kSchema = R"({"type":"object","required":["kinds"],"additionalProperties":false,"properties":{"kinds":{"type":"object"},"page":{"type":"integer","minimum":0,"maximum":1000000},"currentMapOnly":{"type":"boolean"},"hideDone":{"type":"boolean"}}})";

enum class Phase { Stopped, Binding, Scanning, Ready, Unavailable };
enum class Command { None, Scan, Walk };

// The result of one step of the work.
enum class Walk { Progress, Retry, Fatal };

// ---------------------------------------------------------------------------
// Context
// ---------------------------------------------------------------------------

struct TracedTarget {
    std::string name;
    double position[3]{};
    std::int32_t nodeType{};
    std::int32_t worldMapId{};
    std::int32_t sceneId{};
    bool hasPosition{};
    // Where the target came from, so the list can show it.
    const char* source{};
};

struct Model {
    Phase phase{Phase::Stopped};
    std::string failure;
    std::vector<Marker> markers;
    // The kibo eggs of the world.
    std::vector<Egg> eggs;
    std::map<std::int32_t, KindState> kinds;
    // The targets the player traces in the game.
    std::vector<TracedTarget> traced;
    std::uint32_t total{};
};

// The things in the bag of the player.
struct Bag {
    // How many things the bag holds.
    std::int32_t total{-1};
    // How many kinds of things there are.
    std::int32_t kinds{-1};
};

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdConfigServiceV1* config{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    // The V2 table of the same service. The pickup asks the game for a chest
    // with the native reply inbox, and that inbox binds a managed delegate
    // through the V2 table.
    const CabbirdIl2CppServiceV2* il2cppV2{};
    // The answer of the server to the interaction of a chest or an egg.
    cabbird::plugins::native::ReplyInbox pickupReply;
    std::int32_t pickupReplyObjectId{};
    bool pickupButtonOpened_{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityPlayerTeleportServiceV1* teleport{};
    // The service that restores the state of the game before the plugin stops.
    // The plugin puts things into the Lua of the game, and they are taken out
    // again on the game thread when the plugin stops.
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 cleanup{};
    Localizer text;
    ConfigSaveQueue saves;
    // The settings are changed by the window, which is drawn on the render
    // thread, and read by the scan on the game thread. The mutex keeps the
    // map of the kinds whole while one side walks it and the other changes
    // it: the game thread works on a copy, and the render thread changes the
    // settings and queues the save under the same lock.
    std::mutex settingsMutex_;
    Settings settings;
    Phase phase_{Phase::Stopped};
    std::string detail_;
    std::atomic<std::int32_t> command{static_cast<std::int32_t>(Command::None)};
    std::atomic_bool publishRequested{false};
    // A place the player asks to be moved to. The window hands it over as one,
    // so that a place asked for meanwhile is never mixed into it.
    struct ManualMove {
        // The marker of the list, or -1 for a place that is none.
        std::int32_t uid{-1};
        // The map the place stands in, or zero when it is not known. The map
        // the player is in is asked of the game when the place is asked for.
        std::int32_t map{};
        std::array<double, 3> position{};
    };
    std::mutex manualMutex_;
    std::optional<ManualMove> manualMove_;
    // A marker of another map. The game takes the player there, because the
    // coordinates of another map do not mean anything here.
    std::atomic_bool crossMapRequested{false};
    std::atomic_bool crossMapBusy{false};
    // The way to the marker of another map, step by step. Game thread only.
    struct CrossMove {
        ManualMove to;
        double started{};
        // The big map was asked for the transfer, and its question answered.
        bool asked{};
        double answeredAt{};
        // The game was asked to load the map on its own.
        bool worldAsked{};
        // Since when the map is there, and the moves made in it.
        double readyAt{};
        double movedAt{};
        std::int32_t moves{};
    } crossMove_;
    // The player is put at the place of the marker, by the next update.
    bool crossMapMove_{};
    // The pages the wait for the question of the big map said last.
    std::string crossMapPages_;
    std::atomic<std::shared_ptr<const Model>> model{std::make_shared<Model>()};
    std::vector<Marker> markers_;
    // The progress of every goal of the game: how many of its parts are
    // done and whether it is finished.
    std::map<std::int32_t, std::pair<std::int32_t, bool>> progress_;
    // The node of every goal, by the number of the goal.
    std::map<std::int32_t, std::int32_t> goalNode_;
    // Whether a node is finished, by the number of the node.
    std::map<std::int32_t, bool> nodeDone_;
    // Every place where an egg of the game can appear, of every map.
    std::vector<Egg> allEggPlaces_;
    // Every place where a daily chest of the game can appear, of every map.
    std::vector<Egg> allDailyChestPlaces_;
    // The daily chests: every place, with what the server says of it.
    std::vector<Egg> dailyChests_;
    // The plays the account has finished.
    std::set<std::uint32_t> finishedPlays_;
    // The goals that count by area and by kind: the kind of the points they
    // cover, the area they cover, and whether they are done.
    std::vector<std::tuple<std::int32_t, std::int32_t, bool>> goalKinds_;
    // The pet of every goal.
    std::map<std::int32_t, std::int32_t> goalPet_;
    // The table of the goals is read once, because it never changes.
    bool goalsRead_{};
    // The page of the big map that the game shows at the moment. The node of
    // the map knows a page too, but that one is only a holder and its panels
    // are not built, so the game refuses to work with it.
    //
    // The page is an object of the game that outlives the callback that found
    // it. A bare pointer does not keep an object alive across a collection, so
    // the page is rooted by a GC handle instead. The handle belongs to the
    // context: it is released when another page takes its place, and Stop
    // gives it back through the il2cpp service.
    CabbirdIl2CppGCHandleV1 pageBigMapHandle_{};
    // The last state of the panel of the game, as it was told in the log.
    std::string panelState_;
    // The state of every kind of the map: whether it is shown and how many
    // of its markers there are.
    std::map<std::int32_t, KindState> kinds_;
    // The targets the player traces in the game.
    std::vector<TracedTarget> traced_;
    // The kibo eggs of the world.
    std::vector<Egg> eggs_;
    // The places where the eggs can appear.
    std::vector<Egg> places_;
    // The places that were already added, by their number.
    std::set<std::int32_t> seen_places_;
    // The places of every group of places where an egg can be, by the number
    // of the group.  The groups are found once and kept: the game does not
    // tell them while there is no egg in them.
    std::map<std::int32_t, std::vector<Egg>> groupPlaces_;
    // Whether the windows that were in the way were closed already.
    bool popupsClosed_{false};
    // The areas in which the eggs appear.
    std::vector<Egg> areas_;
    // The things the run walks.  The run is built in the game domain, because
    // the eggs and the chests are read there.
    std::vector<Pickup> pickupQueue_;
    // The run that picks the things up.  The run is driven in the game domain,
    // and the move of the player is handed to the render domain, because the
    // teleport service is a write that the host applies on a game tick.
    std::atomic_bool pickupRunRequested{false};
    std::atomic_bool pickupRunActive{false};
    // Whether the run walks every egg, or only the one that was named.
    std::atomic_bool pickupRunAll{false};
    // Whether the run walks the chests instead of the eggs.

    // Whether the run walks the daily chests.
    // Whether the run walks the chests of the day.  A chest of the day is
    // asked for by the number of the world, and the answer is read from the
    // server alone.
    std::atomic_bool pickupRunDaily{false};
    // The number of the object the run walks when it walks only one.
    std::atomic<std::int32_t> pickupRunSingle{0};
    std::atomic<std::int32_t> pickupRunIndex{0};
    std::atomic<std::int32_t> pickupRunPicked{0};
    std::atomic<std::int32_t> pickupRunSkipped{0};
    // How many things the run walks.
    std::atomic<std::int32_t> pickupRunTotal{0};
    // The step the run is at.
    PickupStep pickupStep_{PickupStep::Idle};
    // The clock of the current step.
    double pickupTimer_{};
    // Whether the move of the current thing was already asked for.
    bool pickupMoveAsked_{};
    // Whether the change of the map was already asked for.
    bool pickupMapAsked_{};
    // Whether the current thing was already asked to be picked up.
    bool pickupPickedAsked_{};
    // Whether the game loaded another map for the current thing.
    bool pickupMapChanged_{};
    // How many times the game was asked to take the current thing.
    std::int32_t pickupTries_{};
    // Whether the thing was already taken before the game was asked to take it.
    bool pickupWasComplete_{};
    // Whether the game was asked for the daily chest of the run and has not
    // answered yet.
    bool pickupDailyAsked_{};
    // How many times the game was asked for the daily chest of the run.
    std::int32_t pickupDailyAsks_{};
    // When the run began to wait for the daily chest to be made at its place,
    // and when it looked at the place last.  Zero when the run does not wait.
    double pickupDailySince_{};
    double pickupDailyLook_{};
    // Until when the run keeps looking for the way to open the daily chest of
    // the run.  Zero when the run does not look yet.
    double pickupDailyDeadline_{};
    // Whether the map service lists the chests of the map the run is in.
    // When it does, it lists all of them, and a place with no chest listed
    // has no chest.
    bool pickupDailyListKnown_{};
    // The things in the bag of the player, counted before the game was asked
    // to take the object, so that the reward of a chest can be seen.
    Bag pickupBag_{};
    // When the player was put at the thing the last time.
    double pickupHoldTimer_{};
    // The place the player is asked to go to.
    std::atomic_bool pickupTeleportRequest{false};
    std::atomic<std::array<double, 3>> pickupTeleportPosition{{0.0, 0.0, 0.0}};
    // Whether the traced targets are read again.
    std::atomic<bool> tracedRequested{false};
    // The map the player is in is written by the scan and read by the window.
    std::atomic<std::int32_t> worldId_{0};
    // How long until the game is asked again which map the player is in.
    double worldPoll_{0.0};
    std::uint32_t mapId_{};
    // The lists whose system was not ready.
    bool mapNodeReadFailed_{};
    // The area every marker stands in, by the number the game uses.
    std::map<std::int32_t, std::int32_t> markerArea_;
    // Where the scan was when it faulted. A plain buffer, because the guard
    // around the scan may not build anything that needs unwinding.
    char step_[64]{};
    // How many frames until the map is read again. The map moves while the
    // player pans it, so the places of the markers are read again and again.
    int rescanIn_{};
    // How many frames until the map is read again after the game was not
    // ready.  The plugin often starts before the world of the game is there.
    int retryIn_{};
    // Scan progresses through bounded groups of work across Game updates.
    std::uint32_t scanStage_{};
    std::size_t scanMapIndex_{};
    std::vector<std::int32_t> scanMapIds_;
    std::set<std::tuple<std::int32_t, std::int32_t, std::int32_t>> scanSeenNodes_;
    // Where the walk of the nodes of the current map stands.
    std::int32_t nodeCursorKind_{};
    std::int32_t nodeCursorIndex_{};
    // Where the walk of the completion of the markers stands.
    std::size_t scanCompleteIndex_{};
    CabbirdGenerationHandleV1 window{};
};

// The stages of the scan.
//
// The scan of the map is split into bounded groups of work, because one Game
// callback may not walk the whole map. Every stage either finishes at once or
// keeps its cursor in the context and goes on at the next frame.
enum class ScanStage : std::uint32_t {
    // No scan is running.
    Idle,
    // The maps are listed and the state of the scan before is given back.
    Begin,
    // The nodes of the maps are read, a bounded number per frame.
    Nodes,
    // The viewpoints of the map are read.
    Viewpoints,
    // The places where the eggs can appear are read.
    EggGroups,
    // The chests of the map are read.
    Chests,
    // The markers are cleaned up and their progress is read.
    Progress,
    // The world is asked which goals are done, a bounded number per frame.
    Done,
    // The eggs of the world are read.
    Eggs,
};

// Gives the scan back to its beginning.
//
// A scan that is cut short by a refresh or by the plugin stopping must not
// leave a cursor behind: the next scan would go on from a place that does not
// belong to it.
void ResetScanCursors(Context& c) {
    c.scanStage_ = static_cast<std::uint32_t>(ScanStage::Idle);
    c.scanMapIndex_ = 0;
    c.scanMapIds_.clear();
    c.scanSeenNodes_.clear();
    c.nodeCursorKind_ = kSievingFirst;
    c.nodeCursorIndex_ = 0;
    c.scanCompleteIndex_ = 0;
    c.retryIn_ = 0;
}

// The settings as they are, for the game thread to work on a copy.
Settings Snapshot(Context& c) {
    std::scoped_lock lock(c.settingsMutex_);
    return c.settings;
}

// A change to the settings, made by the window. The change and the saving
// of it happen under the lock, so the worker is given the settings as they
// are after the change and nothing in between.
template <class Fn>
void Change(Context& c, Fn&& change) {
    std::scoped_lock lock(c.settingsMutex_);
    change(c.settings);
    c.saves.Queue(c.settings.to_json().dump());
}

bool Succeeded(const CabbirdStatusV1& status) {
    return status.code == CABBIRD_STATUS_V1_OK;
}

CabbirdStatusV1 Ok() { return {CABBIRD_STATUS_V1_OK, 0, {nullptr, 0}}; }
CabbirdStatusV1 Status(std::uint32_t code) { return {code, 0, {nullptr, 0}}; }

// ---------------------------------------------------------------------------
// Reading the map
// ---------------------------------------------------------------------------

// The map manager of the game. It holds the lists of the markers.
Object* MapManager(const Runtime& runtime, Context&) {
    const auto* worldClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getMapMgr = worldClass
        ? runtime.FindMethodBySignature(const_cast<Class*>(worldClass), "get_MapMgr", {}) : nullptr;
    Object* manager{};
    if (getMapMgr && Invoke(runtime, getMapMgr, nullptr, nullptr, manager) && manager) return manager;
    // The old name of the manager.
    auto* managerClass = runtime.FindClassAnyImage("Azur.Gameplay.MapManager", "MapManager");
    const auto* getInstance = managerClass
        ? runtime.FindMethodBySignature(const_cast<Class*>(managerClass), "get_Instance", {}) : nullptr;
    if (getInstance && Invoke(runtime, getInstance, nullptr, nullptr, manager) && manager) return manager;
    return nullptr;
}

// The map ids the game knows.
//
// The map manager takes a map id, and the game decides what those are, so
// they are asked for instead of guessed. The mark dictionary of the map store
// is keyed by them, and the world the player is in is always one of them.
// Find the ids the map answers for.
//
// The manager takes an id, and the map holds three of them: the three big
// maps of the game. The ids were found by asking the map, so they are used
// as they are.
std::vector<std::int32_t> MapIds(const Runtime&, Context&, Object*) {
    return {100, 101, 200};
}

// ---------------------------------------------------------------------------
// The kibo eggs of the world
// ---------------------------------------------------------------------------

// The kind the game counts the kibo eggs by.
constexpr std::int32_t kEggObjectType = kEggKind;

// The kinds the game counts the daily chests by.  The daily chests are put
// back at places the way the eggs are, and every group of places makes one
// kind of object.  A group that makes one of these is a group of daily chests.
constexpr const std::int32_t kDailyChestObjectTypes[] = {30, 32, 33, 34, 35};

// The mimic.  A place of the daily chests can make a mimic instead of a
// chest: it is a fight, not a chest, and the run leaves it alone.
constexpr std::int32_t kMimicObjectType = 52;

// The kinds the run looks for at the place of a daily chest.
constexpr const std::int32_t kDailyLookTypes[] = {30, 32, 33, 34, 35, kMimicObjectType};

// How long the run waits at the place of a daily chest for the chest to be
// made.  The game makes the chest only when the player is near the place,
// and the server speaks of the place only then too, so a place that is far
// away looks empty whether a chest is there or not.
constexpr double kDailySpawnWait = 10.0;
// How often the place is looked at while the run waits.
constexpr double kDailySpawnPoll = 0.4;

constexpr bool IsDailyChestObject(std::int32_t type) {
    for (const auto known : kDailyChestObjectTypes)
        if (known == type) return true;
    return false;
}

// How long the run waits before it reads the answer of the game.
constexpr double kPickupAnswerWait = 2.5;
// How long the run waits for the player to arrive at the egg.
constexpr double kPickupArriveWait = 6.0;
// How long the run waits for the map to change.
constexpr double kPickupMapWait = 30.0;
// How long the run waits for the object of the egg to be loaded.
constexpr double kEggPickupWait = 15.0;
// How many times the game is asked to take the same egg before the run gives
// up on it.
constexpr std::int32_t kPickupTries = 3;
// How many times the answer of the server is waited for.
constexpr std::int32_t kPickupAnswers = 6;
// How long the run keeps looking for the way to open the same daily chest
// after the player is at its place.  The chest is made only when the player is
// near its place, and the game lists the way to open it some ten seconds
// after the player is put there, and lists other things the chest offers
// before it.
constexpr double kDailyOpenWait = 45.0;
// How often the run looks again while the way to open the chest is not there.
constexpr double kDailyLookAgain = 1.0;
// How long the answer of the server is waited for after the chest was asked
// for, before the chest is asked for again the way the player would press the
// key again.
constexpr double kDailyAnswerWait = 3.0;
// How many times the same daily chest is asked for before the run gives up on
// it.  A chest the server says is opened is never asked for again.
constexpr std::int32_t kDailyAsks = 5;
// The actions of the game that open a chest.  A chest can offer other things
// to talk to before the game lists the way to open it: a guide, a voice to
// find.  Those are never asked for, whatever the chest they belong to.  The
// first one carries the callback that opens the chest; the others are asked
// the way the key of the player asks them.  The actions that name a chest of a
// fight or of a dungeon are left alone: they are not a chest of the day.
constexpr const char* kDailyOpenActions[] = {
    "DefaultWorldInteractAction",
    "DirectSendMessageAction",
    "SetWorldObjComplete",
    "RandomChestAction",
};

// Whether an action of the game opens a daily chest.
bool IsDailyOpenAction(const std::string& shortName) {
    for (const auto* name : kDailyOpenActions)
        if (shortName == name) return true;
    return false;
}

// The map service of the game.
//
// The world of the game holds a service for the scene, and the service holds
// the objects of the world.  The eggs are objects of the world.
Object* MapService(const Runtime& runtime) {
    auto* worldClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getService = worldClass ? Static(runtime, worldClass, "get_service", {}) : nullptr;
    Object* service{};
    if (!getService || !Invoke(runtime, getService, nullptr, nullptr, service) || !service)
        return nullptr;
    const auto& api = runtime.Functions();
    auto* serviceClass = api.il2cpp_object_get_class(service);
    auto* field = runtime.FindField(serviceClass, "map");
    if (!field) return nullptr;
    Object* map{};
    api.il2cpp_field_get_value(service, field, &map);
    return map;
}

// The numbers of a list of the game.
//
// The map service hands out the eggs as a list of numbers, and the list is
// read through the two entries the game itself uses.
template <class Fn>
bool ForEachIntList(const Runtime& runtime, Object* list, Fn&& visit) {
    if (!list) return false;
    const auto* countMethod = Member(runtime, list, "get_Count", {}, "System.Int32");
    const auto* itemMethod = Member(runtime, list, "get_Item", {"System.Int32"}, "System.Int32");
    if (!countMethod || !itemMethod) return false;
    std::int32_t count{};
    if (!Value(runtime, countMethod, list, nullptr, count)) return false;
    if (count < 0 || count > 4096) return false;
    for (std::int32_t index = 0; index < count; ++index) {
        std::int32_t element = index;
        void* arguments[]{&element};
        std::int32_t value{};
        if (!Value(runtime, itemMethod, list, arguments, value)) continue;
        if (!visit(value)) break;
    }
    return true;
}

// The numbers of a sequence of the game.
//
// A sequence of the game is not a list: it has no count and no place, so it is
// walked through the enumerator that every collection of the game has.
template <class Fn>
bool ForEachIntSequence(const Runtime& runtime, Object* sequence, Fn&& visit) {
    if (!sequence) return false;
    const auto& api = runtime.Functions();
    const auto* get_enumerator = Member(runtime, sequence, "GetEnumerator", {});
    if (!get_enumerator) return false;
    Object* enumerator{};
    if (!Invoke(runtime, get_enumerator, sequence, nullptr, enumerator) || !enumerator)
        return false;
    auto* enumerator_class = api.il2cpp_object_get_class(enumerator);
    if (!enumerator_class) return false;
    const auto* move_next = runtime.FindMethodBySignature(enumerator_class, "MoveNext", {});
    const auto* get_current = runtime.FindMethodBySignature(enumerator_class, "get_Current", {});
    if (!move_next || !get_current) return false;
    Root root(runtime, enumerator);
    for (std::uint32_t guard = 0; guard < 4096; ++guard) {
        bool more{};
        if (!StructValue(runtime, move_next, root.get(), more) || !more) break;
        std::int32_t value{};
        if (!StructValue(runtime, get_current, root.get(), value)) break;
        if (!visit(value)) break;
    }
    return true;
}

// The eggs of one map.
//
// The map service knows the objects of the world by their kind, and the eggs
// are one kind of them.  The list holds the numbers the game knows them by.
bool EggIdsOfCity(const Runtime& runtime, Object* map, std::int32_t cityId,
    std::vector<std::int32_t>& out) {
    const auto& api = runtime.Functions();
    auto* mapClass = api.il2cpp_object_get_class(map);
    const auto* method = runtime.FindMethod(mapClass, "GetObjectsIdByType", 2);
    if (!method) return false;
    std::int32_t city = cityId;
    std::int32_t type = kEggObjectType;
    void* arguments[]{&city, &type};
    Object* list{};
    if (!Invoke(runtime, method, map, arguments, list) || !list) return false;
    return ForEachIntList(runtime, list, [&](std::int32_t id) {
        out.push_back(id);
        return true;
    });
}

template <class Fn>
bool ForEachIntObjectDictionary(const Runtime& runtime, Object* dictionary, Fn&& visit);

// The areas of the kibo eggs.
//
// The game keeps every area in which eggs appear, and every area knows where
// it is, how many eggs it holds and how long they last.  An area is where an
// egg appears, so the areas are what the player wants to see.  Game domain
// only.
void ReadKiboAreas(const Runtime& runtime, Context& c);

// Every place of one group of places of the eggs.
std::int32_t ReadCandidateGroup(const Runtime& runtime, std::int32_t known, std::vector<Egg>& out);

// The place of a candidate of the eggs.
bool EggCandidatePosition(const Runtime& runtime, std::int32_t id, std::int32_t& group,
    std::int32_t& scene, Vector3& out);

// The place and the group of a dynamic object.
bool EggDynamicData(const Runtime& runtime, Object* map, std::int32_t id, Vector3& place,
    std::int32_t& refresh, std::int32_t& city);

// Says once what the game did not have.
void Note(Context& c, std::string_view text) {
    if (c.core && c.core->log) {
        const std::string detail = "MapMarkers: " + std::string(text);
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE, StringView(detail));
    }
}

// What the server says about an object of the world.
bool ServerState(const Runtime& runtime, Object* map, std::int32_t id,
    bool& complete, bool& active);

// A list of three numbers, read out of a value type's method.
//
// The receiver is the data behind the boxed object.
bool ReadFloatVector(const Runtime& runtime, const Method* method, Object* boxed, Vector3& out) {
    Object* list{};
    if (!StructInvoke(runtime, method, boxed, list) || !list) return false;
    Root listRoot(runtime, list);
    const auto* countMethod = Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32");
    const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"}, "System.Single");
    if (!countMethod || !item) return false;
    std::int32_t count{};
    if (!Value(runtime, countMethod, listRoot.get(), nullptr, count) || count < 3) return false;
    float numbers[3]{};
    for (std::int32_t index = 0; index < 3; ++index) {
        std::int32_t at = index;
        void* element[]{&at};
        if (!Value(runtime, item, listRoot.get(), element, numbers[index])) return false;
    }
    out = Vector3{numbers[0], numbers[1], numbers[2]};
    return true;
}

// The table of the game.
//
// The game keeps one table of its own for every kind of data, and the table
// is asked for once.  Game domain only.
Object* TableInstance(const Runtime& runtime, Class* tableClass) {
    if (!tableClass) return nullptr;
    const auto& api = runtime.Functions();
    Object* table{};
    auto* field = runtime.FindField(tableClass, "s_Instance");
    if (field) api.il2cpp_field_static_get_value(field, &table);
    if (table) return table;
    const auto* getInstance = Static(runtime, tableClass, "GetInstance", {"System.Boolean"});
    if (!getInstance) return nullptr;
    bool noForce = false;
    void* arguments[]{&noForce};
    if (!Invoke(runtime, getInstance, nullptr, arguments, table)) return nullptr;
    return table;
}

// The numbers of the rows of a table of the game.
//
// The rows of a table are numbered, and the table gives every one of them.
// Only the number is asked for, because the number is enough to ask the table
// for the row itself.  Game domain only.
bool TableKeys(const Runtime& runtime, Object* table, std::vector<std::int32_t>& out) {
    if (!table) return false;
    const auto* enumerator = Member(runtime, table, "GetEnumerator", {});
    if (!enumerator) return false;
    Object* enumeratorObject{};
    if (!Invoke(runtime, enumerator, table, nullptr, enumeratorObject) || !enumeratorObject)
        return false;
    Root root(runtime, enumeratorObject);
    const auto* moveNext = Member(runtime, root.get(), "MoveNext", {}, "System.Boolean");
    const auto* current = Member(runtime, root.get(), "get_Current", {});
    if (!moveNext || !current) return false;
    const auto& api = runtime.Functions();
    for (std::uint32_t guard = 0; guard < 200000; ++guard) {
        bool more{};
        if (!StructValue(runtime, moveNext, root.get(), more) || !more) break;
        Object* pair{};
        if (!StructInvoke(runtime, current, root.get(), pair) || !pair) break;
        auto* pairClass = const_cast<Class*>(api.il2cpp_object_get_class(pair));
        auto* keyField = pairClass ? runtime.FindField(pairClass, "key") : nullptr;
        if (!keyField) break;
        std::int32_t key{};
        api.il2cpp_field_get_value(pair, keyField, &key);
        out.push_back(key);
    }
    return true;
}

// The pairs of a dictionary of numbers.
//
// Both the number of the pair and its value are plain numbers, so they are
// read as they are.  Game domain only.
template <class Fn>
bool ForEachIntIntDictionary(const Runtime& runtime, Object* dictionary, Fn&& visit) {
    if (!dictionary) return false;
    const auto* enumerator = Member(runtime, dictionary, "GetEnumerator", {});
    if (!enumerator) return false;
    Object* enumeratorObject{};
    if (!Invoke(runtime, enumerator, dictionary, nullptr, enumeratorObject) || !enumeratorObject)
        return false;
    Root root(runtime, enumeratorObject);
    const auto* moveNext = Member(runtime, root.get(), "MoveNext", {}, "System.Boolean");
    const auto* current = Member(runtime, root.get(), "get_Current", {});
    if (!moveNext || !current) return false;
    const auto& api = runtime.Functions();
    for (std::uint32_t guard = 0; guard < 200000; ++guard) {
        bool more{};
        if (!StructValue(runtime, moveNext, root.get(), more) || !more) break;
        Object* pair{};
        if (!StructInvoke(runtime, current, root.get(), pair) || !pair) break;
        auto* pairClass = const_cast<Class*>(api.il2cpp_object_get_class(pair));
        auto* keyField = pairClass ? runtime.FindField(pairClass, "key") : nullptr;
        auto* valueField = pairClass ? runtime.FindField(pairClass, "value") : nullptr;
        if (!keyField || !valueField) break;
        std::int32_t key{};
        std::int32_t value{};
        api.il2cpp_field_get_value(pair, keyField, &key);
        api.il2cpp_field_get_value(pair, valueField, &value);
        if (!visit(key, value)) break;
    }
    return true;
}

// The kind of object a spawner of the world holds.
//
// The game tells every spawner of the world what it holds, and the kind of
// the object says what the spawner puts in the world.  Game domain only.
bool SpawnerObjectType(const Runtime& runtime, std::int32_t spawnerId, std::int32_t& type) {
    auto* tableClass = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldSpawnerTable");
    if (!tableClass) return false;
    const auto* getData = runtime.FindMethod(tableClass, "GetData", 1);
    if (!getData) return false;
    std::int32_t key = spawnerId;
    void* arguments[]{&key};
    Object* row{};
    if (!Invoke(runtime, getData, nullptr, arguments, row) || !row) return false;
    const auto rowClass = runtime.Functions().il2cpp_object_get_class(row);
    // The row of a number that is not in the table is empty.
    const auto* getId = runtime.FindMethodBySignature(rowClass, "get_id", {});
    std::int32_t id{};
    if (!getId || !StructValue(runtime, getId, row, id) || !id) return false;
    const auto* getType = runtime.FindMethodBySignature(rowClass, "get_objectType", {});
    if (!getType || !StructValue(runtime, getType, row, type) || !type) return false;
    return true;
}

// The spawner of an object of the map.
//
// The table of the map says which spawner an object of the map belongs to.
// Game domain only.
bool ObjectSpawner(const Runtime& runtime, std::int32_t id, std::int32_t cityId,
    std::int32_t& spawner) {
    auto* tableClass = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldmapTable");
    if (!tableClass) return false;
    const auto* getData = runtime.FindMethod(tableClass, "GetData", 2);
    if (!getData) return false;
    std::int32_t objectId = id;
    std::int32_t city = cityId;
    void* arguments[]{&objectId, &city};
    Object* row{};
    if (!Invoke(runtime, getData, nullptr, arguments, row) || !row) return false;
    const auto* getSpawner = runtime.FindMethodBySignature(
        runtime.Functions().il2cpp_object_get_class(row), "get_spawnerId", {});
    if (!getSpawner) return false;
    return StructValue(runtime, getSpawner, row, spawner);
}

// The kind of object an action of the game makes.
//
// An action names the spawners it uses, and every spawner says what it
// holds.  The answer is the kind of the first spawner that makes a kibo egg
// or a daily chest, and zero when the action makes something else.  Game
// domain only.
std::int32_t GroupObjectType(const Runtime& runtime, std::int32_t actionId) {
    auto* tableClass = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldRebornActionTable");
    if (!tableClass) return false;
    const auto* getData = runtime.FindMethod(tableClass, "GetData", 1);
    if (!getData) return false;
    std::int32_t key = actionId;
    void* arguments[]{&key};
    Object* row{};
    if (!Invoke(runtime, getData, nullptr, arguments, row) || !row) return false;
    const auto* getActions = runtime.FindMethodBySignature(
        runtime.Functions().il2cpp_object_get_class(row), "get_actionList", {});
    Object* list{};
    if (!getActions || !StructInvoke(runtime, getActions, row, list) || !list) return false;
    Root listRoot(runtime, list);
    const auto* countMethod = Member(runtime, listRoot.get(), "get_Count", {},
        "System.Int32");
    const auto* item = MethodOf(runtime, listRoot.get(), "get_Item", {"System.Int32"});
    std::int32_t count{};
    if (!countMethod || !item ||
        !Value(runtime, countMethod, listRoot.get(), nullptr, count)) return false;
    for (std::int32_t index = 0; index < count; ++index) {
        std::int32_t at = index;
        void* element[]{&at};
        Object* numbers{};
        if (!Invoke(runtime, item, listRoot.get(), element, numbers) || !numbers) continue;
        Root numbersRoot(runtime, numbers);
        const auto* innerCount = Member(runtime, numbersRoot.get(), "get_Count", {},
            "System.Int32");
        const auto* innerItem = MethodOf(runtime, numbersRoot.get(), "get_Item", {"System.Int32"});
        std::int32_t inner{};
        if (!innerCount || !innerItem ||
            !Value(runtime, innerCount, numbersRoot.get(), nullptr, inner)) continue;
        for (std::int32_t number = 0; number < inner; ++number) {
            std::int32_t atNumber = number;
            void* numberArgs[]{&atNumber};
            std::int32_t value{};
            if (!Value(runtime, innerItem, numbersRoot.get(), numberArgs, value)) continue;
            std::int32_t type{};
            if (SpawnerObjectType(runtime, value, type) &&
                (type == kEggObjectType || IsDailyChestObject(type))) return type;
        }
    }
    return 0;
}

// The kind of object a group of places makes.
//
// The rule of the group names the actions of the group, one for every level
// of the world, and an action names the spawners it uses, and every spawner
// says what it holds.  The kind of the last action that makes an egg or a
// daily chest is the kind of the group.  Game domain only.
std::int32_t RuleObjectType(const Runtime& runtime, Object* rule) {
    if (!rule) return 0;
    Root ruleRoot(runtime, rule);
    std::int32_t kind = 0;
    ForEachIntIntDictionary(runtime, ruleRoot.get(),
        [&](std::int32_t, std::int32_t action) {
            const auto found = GroupObjectType(runtime, action);
            if (found) kind = found;
            return kind == 0;
        });
    return kind;
}

// The places where the eggs of the game can appear.
//
// The game keeps the places of every map in its table of the places.  Every
// place belongs to a group, and the rule of the group names the action of
// the group, and an action names the spawners it uses, and every spawner
// says what it holds.  The groups whose spawners hold eggs are the places
// where an egg can appear.  Game domain only.
void ReadEggGroups(const Runtime& runtime, Context& c) {
    auto* placeTable = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldRebornPosTable");
    if (!placeTable) return;
    const auto& api = runtime.Functions();
    Object* table = TableInstance(runtime, placeTable);
    if (!table) return;
    Root tableRoot(runtime, table);
    std::vector<std::int32_t> keys;
    if (!TableKeys(runtime, tableRoot.get(), keys)) return;
    const auto* getData = runtime.FindMethod(placeTable, "GetData", 1);
    if (!getData) return;
    // The kind of object every group makes.
    std::map<std::int32_t, std::int32_t> kinds;
    // How many places every group of the daily chests has.
    std::map<std::int32_t, std::size_t> dailyGroups;
    c.allDailyChestPlaces_.clear();
    std::size_t found = 0;
    for (const auto key : keys) {
        std::int32_t id = key;
        void* arguments[]{&id};
        Object* row{};
        if (!Invoke(runtime, getData, nullptr, arguments, row) || !row) continue;
        const auto rowClass = api.il2cpp_object_get_class(row);
        const auto* getGroup = runtime.FindMethodBySignature(rowClass, "get_groupId", {});
        const auto* getScene = runtime.FindMethodBySignature(rowClass, "get_sceneId", {});
        const auto* getPosition = runtime.FindMethodBySignature(rowClass, "get_position", {});
        if (!getGroup || !getScene || !getPosition) continue;
        std::int32_t group{};
        std::int32_t scene{};
        StructValue(runtime, getGroup, row, group);
        StructValue(runtime, getScene, row, scene);
        Vector3 place{};
        if (!ReadFloatVector(runtime, getPosition, row, place)) continue;
        ++found;
        // The rule of the group names the action of the group, and the action
        // says what the group makes: a kibo egg, a daily chest, or something
        // the player is not looking for.
        if (!kinds.count(group)) {
            const auto* getRule = runtime.FindMethodBySignature(rowClass,
                "get_worldDiffRule", {});
            Object* rule{};
            if (getRule) StructInvoke(runtime, getRule, row, rule);
            kinds[group] = RuleObjectType(runtime, rule);
        }
        if (!kinds[group]) continue;
        Egg point;
        point.id = id;
        // This is a spawn-point table key, not an instantiated world-object ID.
        // The live object ID is filled only from the current map object list.
        point.objectId = 0;
        point.mapId = scene;
        point.position = place;
        point.hasPosition = true;
        point.active = false;
        point.objectType = kinds[group];
        // The place is in a group that holds eggs, or one that holds the
        // daily chests.
        if (kinds[group] == kEggObjectType) {
            c.allEggPlaces_.push_back(std::move(point));
        } else {
            point.daily = true;
            ++dailyGroups[group];
            c.allDailyChestPlaces_.push_back(std::move(point));
        }
    }
    Note(c, "the game has " + std::to_string(found) +
        " places where objects can appear, " +
        std::to_string(c.allEggPlaces_.size()) + " of them places of eggs and " +
        std::to_string(c.allDailyChestPlaces_.size()) + " of them places of daily chests");
    for (const auto& [group, places] : dailyGroups)
        Note(c, "the group " + std::to_string(group) + " of the daily chests has " +
            std::to_string(places) + " places");
}

// The objects the game put back at a place, by the kind of the object.
//
// The map service of the game knows which objects of one kind stand at a
// place the game keeps, as opposed to the objects that are written in the
// table of the map.  The eggs are asked for this way, and the daily chests
// are asked for the same way.  Game domain only.
bool ServerPosition(const Runtime& runtime, Object* map, std::int32_t id, Vector3& out);
bool ObjectComplete(const Runtime& runtime, Object* map, std::int32_t id);

bool ObjectsFromRebornPos(const Runtime& runtime, Object* map, std::int32_t type,
    std::vector<std::int32_t>& out) {
    const auto& api = runtime.Functions();
    auto* mapClass = api.il2cpp_object_get_class(map);
    const auto* method = runtime.FindMethod(mapClass, "GetObjectsIdByTypeFromRebornPos", 1);
    if (!method) return false;
    std::int32_t kind = type;
    void* arguments[]{&kind};
    Object* list{};
    if (!Invoke(runtime, method, map, arguments, list) || !list) return false;
    return ForEachIntList(runtime, list, [&](std::int32_t id) {
        out.push_back(id);
        return true;
    });
}

// The daily chests of the world.
//
// The daily chests do not stand still: every day the game picks a few places
// out of every group of places and puts a chest in them.  What stands at a
// place is read two ways, and both are said out loud, because the game has
// not been asked this way before.
//
// The server is asked about every place: it keeps the answer about every
// object of the world, and it says whether the object stands there and
// whether it is opened already.  And the map service is asked which objects
// of the chest kinds it put back at a place: every one of them stands at a
// place the game keeps, and the game says at which one.  Game domain only.
void ReadDailyChests(const Runtime& runtime, Context& c);

// Says what the game made at the places, of the kinds a daily chest can be.
// Where the player stands.
bool PlayerPlace(Context& c, Vector3& out);
std::int32_t CurrentWorldId(const Runtime& runtime);

// How far a daily chest can stand from the place of the table it belongs to.
constexpr double kDailyPlaceRadius = 5.0;

// A daily chest or a mimic the map service lists.
struct DailyObject {
    // The number of the object.
    std::int32_t id{};
    std::int32_t type{};
    Vector3 position{};
    std::int32_t mapId{};
    // The place of the table the object stands at, or zero when it stands
    // nowhere near one.
    std::int32_t placeId{};
};

// The daily chests and the mimics the map service lists.
//
// A daily chest is not in the table of the map: the game makes it at a place
// it keeps, and it says of the object where it stands and in which map, but
// not at which place.  Its place is the place of the table that is where the
// chest stands.  Game domain only.
std::vector<DailyObject> ListedDailyObjects(const Runtime& runtime, Context& c, Object* map) {
    std::vector<DailyObject> objects;
    if (!map) return objects;
    for (const auto type : kDailyLookTypes) {
        std::vector<std::int32_t> ids;
        if (!ObjectsFromRebornPos(runtime, map, type, ids)) continue;
        for (const auto id : ids) {
            Vector3 place{};
            std::int32_t refresh{};
            std::int32_t world{};
            if (!EggDynamicData(runtime, map, id, place, refresh, world)) continue;
            if (!world) world = CurrentWorldId(runtime);
            DailyObject object;
            object.id = id;
            object.type = type;
            object.position = place;
            object.mapId = world;
            double best = kDailyPlaceRadius * kDailyPlaceRadius;
            for (const auto& candidate : c.allDailyChestPlaces_) {
                if (!candidate.hasPosition || (world && candidate.mapId != world)) continue;
                const double dx = candidate.position.x - place.x;
                const double dy = candidate.position.y - place.y;
                const double dz = candidate.position.z - place.z;
                const double distance = dx * dx + dy * dy + dz * dz;
                if (distance > best) continue;
                best = distance;
                object.placeId = candidate.id;
            }
            objects.push_back(object);
        }
    }
    return objects;
}

void ReadDailyChests(const Runtime& runtime, Context& c) {
    c.dailyChests_.clear();
    Object* map = MapService(runtime);
    // The chests the map service lists, by the place they stand at.  The map
    // service lists every chest of the round once it lists any of them.
    std::map<std::int32_t, Egg> live;
    std::vector<Egg> strays;
    std::string numbers;
    std::size_t listed = 0, mimics = 0, unplaced = 0;
    if (map) {
        for (const auto& object : ListedDailyObjects(runtime, c, map)) {
            Egg egg;
            egg.id = object.placeId ? object.placeId : object.id;
            egg.objectId = object.id;
            egg.mapId = object.mapId;
            egg.position = object.position;
            egg.hasPosition = true;
            egg.active = true;
            egg.daily = true;
            egg.objectType = object.type;
            if (object.type == kMimicObjectType) {
                ++mimics;
                if (object.placeId) live[egg.id] = egg;
                continue;
            }
            ++listed;
            if (!numbers.empty()) numbers += ",";
            numbers += std::to_string(object.id);
            if (object.placeId) live[egg.id] = egg;
            else {
                ++unplaced;
                strays.push_back(egg);
            }
        }
    }
    Note(c, "the map service lists " + std::to_string(listed) + " daily chests of this round" +
        (listed ? std::string(", the objects ") + (unplaced ? " (" + std::to_string(unplaced) +
            " of them not at a place of the table)" : "") + ": " + numbers : std::string()) +
        ", and " + std::to_string(mimics) + " mimics");
    std::size_t opened = 0, standing = 0, pickable = 0;
    // What the server says of the chest, and whether it can be asked for.  The
    // server knows a daily chest by the number of its object, not by the
    // number of its place.
    const auto keep = [&](Egg& point) {
        if (map && point.objectId) {
            bool serverComplete{};
            bool serverActive{};
            if (ServerState(runtime, map, point.objectId, serverComplete, serverActive)) {
                point.complete = serverComplete;
                point.active = serverActive;
            } else {
                point.complete = ObjectComplete(runtime, map, point.objectId);
            }
        } else {
            // Nothing stands at the place as far as the game says.  The place
            // is not asked of the server: its number is the number of
            // something else to the server.
            point.complete = false;
            point.active = false;
        }
        // A chest can be asked for when it stands there, it is not a mimic,
        // and it is not opened already.
        point.pickable = point.objectId != 0 && point.objectType != kMimicObjectType &&
            point.active && !point.complete;
        if (point.active) ++standing;
        if (point.complete) ++opened;
        if (point.pickable) ++pickable;
        c.dailyChests_.push_back(std::move(point));
    };
    for (const auto& place : c.allDailyChestPlaces_) {
        Egg point = place;
        point.daily = true;
        const auto found = live.find(place.id);
        if (found != live.end()) point = found->second;
        keep(point);
    }
    for (auto& object : strays) keep(object);
    // The map the player is in comes first, because its chests are listed.
    const auto world = CurrentWorldId(runtime);
    std::sort(c.dailyChests_.begin(), c.dailyChests_.end(), [world](const Egg& left, const Egg& right) {
        const bool leftOther = left.mapId != world;
        const bool rightOther = right.mapId != world;
        if (leftOther != rightOther) return rightOther;
        if (left.mapId != right.mapId) return left.mapId < right.mapId;
        return left.id < right.id;
    });
    Note(c, "the daily chests: the game has " + std::to_string(c.dailyChests_.size()) +
        " places, " + std::to_string(standing) + " chests and mimics stand in the world, " +
        std::to_string(opened) + " are opened, and " + std::to_string(pickable) +
        " chests can be asked for");
    // What the game made at the places is said out loud, so that a chest the
    // run does not find is seen.
}

// The place an object of the map stands in.
bool WorldMapPosition(const Runtime& runtime, std::int32_t id, std::int32_t cityId, Vector3& out);
bool ObjectComplete(const Runtime& runtime, Object* map, std::int32_t id);
Object* MapTableRow(const Runtime& runtime, std::int32_t id, std::int32_t cityId);

// The place an object of the world stands at.
//
// The server keeps the place of every object of the world.  The answer is
// silent, because the world has many objects and most of them are not the
// ones the player is looking for.  Game domain only.
bool ServerPosition(const Runtime& runtime, Object* map, std::int32_t id, Vector3& out) {
    const auto& api = runtime.Functions();
    auto* mapClass = api.il2cpp_object_get_class(map);
    const auto* method = runtime.FindMethod(mapClass, "GetServerData", 1);
    if (!method) return false;
    void* arguments[]{&id};
    Object* data{};
    if (!Invoke(runtime, method, map, arguments, data) || !data) return false;
    auto* dataClass = api.il2cpp_object_get_class(data);
    auto* hasField = runtime.FindField(dataClass, "hasBornPositionSet");
    auto* positionField = runtime.FindField(dataClass, "bornPosition");
    if (!hasField || !positionField) return false;
    bool has{};
    if (!ReadBool(runtime, data, "hasBornPositionSet", has) || !has) return false;
    const auto* getPosition = runtime.FindMethodBySignature(dataClass, "get_bornPosition", {});
    if (!getPosition) return false;
    return StructValue(runtime, getPosition, data, out);
}

// The place where an object of the world is created.
//
// The table of the map holds the place of every object, but the object is
// created somewhere else: a chest stands in the place the game made for it,
// and the game is the one who knows it.  Game domain only.
bool WorldCreatePosition(const Runtime& runtime, std::int32_t id, Vector3& out) {
    auto* world = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getter = Static(runtime, world, "get_MapMgr", {}, "Azur.Gameplay.World.WorldMapMgr");
    Object* manager{};
    if (!getter || !Invoke(runtime, getter, nullptr, nullptr, manager) || !manager) return false;
    const auto* method = runtime.FindMethod(
        const_cast<Class*>(runtime.Functions().il2cpp_object_get_class(manager)),
        "GetWorldMapCreatePos", 2);
    if (!method) return false;
    std::int32_t value = id;
    float numbers[3]{};
    void* arguments[]{&value, numbers};
    Object* result{};
    if (!Invoke(runtime, method, manager, arguments, result) || !result) return false;
    const auto* storage = runtime.Functions().il2cpp_object_unbox(result);
    if (!storage) return false;
    bool known{};
    std::memcpy(&known, storage, sizeof(known));
    if (!known) return false;
    out = Vector3{numbers[0], numbers[1], numbers[2]};
    return true;
}

// The text of a string of the game.
//
// A managed string of the game is UTF-16, so its characters are turned into
// UTF-8: a character outside the basic plane takes two code units, and a
// character that is read as a single byte would be cut in half.
std::string ManagedString(const Runtime& runtime, Object* object) {
    if (!object) return {};
    const auto& api = runtime.Functions();
    const auto size = api.il2cpp_string_length(object);
    const auto* chars = api.il2cpp_string_chars(object);
    if (!chars || size <= 0 || size > 512) return {};
    std::string out;
    out.reserve(static_cast<std::size_t>(size));
    for (std::int32_t index = 0; index < size; ++index) {
        std::uint32_t code = static_cast<std::uint16_t>(chars[index]);
        if (code >= 0xD800 && code <= 0xDBFF) {
            if (index + 1 < size) {
                const auto low = static_cast<std::uint16_t>(chars[index + 1]);
                if (low >= 0xDC00 && low <= 0xDFFF) {
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    ++index;
                } else {
                    code = 0xFFFD;
                }
            } else {
                code = 0xFFFD;
            }
        } else if (code >= 0xDC00 && code <= 0xDFFF) {
            code = 0xFFFD;
        }
        if (code < 0x80) {
            out.push_back(static_cast<char>(code));
        } else if (code < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else if (code < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (code >> 18)));
            out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        }
    }
    return out;
}

// What the game says about an object of the world.
//
// The game knows why an object is not there, and it says so.  Game domain
// only.
std::string ObjectDebugInfo(const Runtime& runtime, Object* map, std::int32_t id) {
    if (!map) return {};
    const auto* method = runtime.FindMethod(
        const_cast<Class*>(runtime.Functions().il2cpp_object_get_class(map)),
        "GetObjectActiveDebugInfo", 1);
    if (!method) return {};
    void* arguments[]{&id};
    Object* result{};
    if (!Invoke(runtime, method, map, arguments, result) || !result) return {};
    return ManagedString(runtime, result);
}

// The name of the kind of a chest.  The game names the chests by what they
// are made of.
const char* ChestKindKey(std::int32_t type) {
    switch (type) {
        case 32: return "chest.wood";
        case 33: return "chest.silver";
        case 34: return "chest.iron";
        case 35: return "chest.gold";
        default: return "chest.plain";
    }
}

const char* ChestKindFallback(std::int32_t type) {
    switch (type) {
        case 32: return "Wooden chest";
        case 33: return "Silver chest";
        case 34: return "Iron chest";
        case 35: return "Gold chest";
        default: return "Chest";
    }
}

// The chests of the map.
//
// A chest of the day is not an object of the world until the player is near
// the place it can appear at, and the map service lists it by the number of
// the world.  The chests of the map are the ones it lists now; the places they
// can appear at are walked by the run, and the chest is found there.
//
// The name of a chest is the name of the kind of it: the game names the chests
// by what they are made of.  Game domain only.
void ReadChests(const Runtime& runtime, Context& c) {
    // The chests of the day are read here and not in the phase that reads the
    // places they can appear at, for the chests of the map are built from
    // them.
    ReadDailyChests(runtime, c);
    std::uint32_t known = 0;
    std::uint32_t opened = 0;
    std::uint32_t standing = 0;
    for (const auto& chest : c.dailyChests_) {
        // Only the chests that can really be opened now are listed: a place
        // where no chest stands this round, a chest whose object is not in the
        // world, and a chest that is opened already are all left out, so the
        // list is the list of chests the player can open, and a chest leaves
        // the list the moment it is opened.
        if (!chest.pickable) continue;
        ++known;
        if (chest.complete) ++opened;
        if (chest.active) ++standing;
        Marker marker;
        marker.kind = kChestKind;
        marker.id = chest.objectId;
        marker.objectType = chest.objectType;
        marker.mapId = chest.mapId;
        marker.sceneId = chest.mapId;
        marker.position = chest.position;
        marker.hasPosition = chest.hasPosition;
        marker.daily = true;
        marker.name = std::string(c.text.Text(ChestKindKey(chest.objectType),
                                               ChestKindFallback(chest.objectType)));
        if (chest.complete) {
            marker.complete = true;
            marker.hasProgress = true;
        }
        c.markers_.push_back(std::move(marker));
    }
    Note(c, "the chests of the day: " + std::to_string(known) + " stand in the world, " +
        std::to_string(opened) + " are opened, " + std::to_string(standing) +
        " can be asked for");
}

// The places where an egg of the map can appear.
//
// The eggs of the map do not stand still: the game picks a few places out of
// a list and puts an egg in them, and the list is kept beside the objects of
// the world.
bool EggPlaces(const Runtime& runtime, Object* map, std::vector<std::int32_t>& out) {
    const auto& api = runtime.Functions();
    auto* mapClass = api.il2cpp_object_get_class(map);
    const auto* method = runtime.FindMethod(mapClass, "GetObjectsIdByTypeFromRebornPos", 1);
    if (!method) return false;
    std::int32_t type = kEggObjectType;
    void* arguments[]{&type};
    Object* list{};
    if (!Invoke(runtime, method, map, arguments, list) || !list) return false;
    return ForEachIntList(runtime, list, [&](std::int32_t id) {
        out.push_back(id);
        return true;
    });
}

template <class Fn>
bool ForEachIntObjectDictionary(const Runtime& runtime, Object* dictionary, Fn&& visit);

// The areas of the kibo eggs.
//
// The game keeps every area in which eggs appear, and every area knows where
// it is, how many eggs it holds and how long they last.  An area is where an
// egg appears, so the areas are what the player wants to see.  Game domain
// only.
// The place an egg stands in.
//
// The game keeps the place of every object of the world in its table of the
// map, and the table is split into one file per map.
// The row of the map that tells where an object of the world stands.
Object* MapTableRow(const Runtime& runtime, std::int32_t id, std::int32_t cityId) {
    auto* tableClass = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldmapTable");
    if (!tableClass) return nullptr;
    const auto* getData = runtime.FindMethod(tableClass, "GetData", 2);
    if (!getData) return nullptr;
    std::int32_t objectId = id;
    std::int32_t city = cityId;
    void* arguments[]{&objectId, &city};
    Object* row{};
    if (!Invoke(runtime, getData, nullptr, arguments, row) || !row) return nullptr;
    return row;
}

bool WorldMapPosition(const Runtime& runtime, std::int32_t id, std::int32_t cityId, Vector3& out) {
    auto* tableClass = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldmapTable");
    if (!tableClass) return false;
    const auto* getData = runtime.FindMethod(tableClass, "GetData", 2);
    if (!getData) return false;
    std::int32_t objectId = id;
    std::int32_t city = cityId;
    void* arguments[]{&objectId, &city};
    Object* row{};
    if (!Invoke(runtime, getData, nullptr, arguments, row) || !row) return false;
    const auto& api = runtime.Functions();
    auto* rowClass = api.il2cpp_object_get_class(row);
    const auto* getPosition = runtime.FindMethodBySignature(rowClass, "get_Position", {});
    if (!getPosition) return false;
    return StructValue(runtime, getPosition, row, out);
}

// Whether the object of the world is finished already.
//
// The game answers this for every object of the world, and the answer is what
// the game itself shows on the map.
bool ObjectComplete(const Runtime& runtime, Object* map, std::int32_t id) {
    const auto& api = runtime.Functions();
    auto* mapClass = api.il2cpp_object_get_class(map);
    const auto* method = runtime.FindMethod(mapClass, "IsObjectComplete", 1);
    bool complete{};
    if (!method) return false;
    void* arguments[]{&id};
    return Value(runtime, method, map, arguments, complete) && complete;
}

// Whether the egg is in the world at the moment.
bool ObjectActive(const Runtime& runtime, Object* map, std::int32_t id) {
    const auto& api = runtime.Functions();
    auto* mapClass = api.il2cpp_object_get_class(map);
    const auto* method = runtime.FindMethod(mapClass, "IsObjectActive", 1);
    bool active{};
    if (!method) return false;
    void* arguments[]{&id};
    return Value(runtime, method, map, arguments, active) && active;
}

// The place a dynamic object stands in.
//
// An egg that appears out of a place the game keeps is not in the table of the
// map: the server tells the game where it is, and the game keeps that place
// beside the data of the object.  Game domain only.
bool EggServerPosition(const Runtime& runtime, Context& c, Object* map, std::int32_t id,
    Vector3& out) {
    const auto& api = runtime.Functions();
    auto* mapClass = api.il2cpp_object_get_class(map);
    const auto* method = runtime.FindMethod(mapClass, "GetServerData", 1);
    if (!method) {
        Note(c, "the game has no data of the objects of the world");
        return false;
    }
    void* arguments[]{&id};
    Object* data{};
    if (!Invoke(runtime, method, map, arguments, data) || !data) {
        Note(c, "the game has no data of the object " + std::to_string(id));
        return false;
    }
    auto* dataClass = api.il2cpp_object_get_class(data);
    auto* has_field = runtime.FindField(dataClass, "hasBornPositionSet");
    auto* position_field = runtime.FindField(dataClass, "bornPosition");
    if (!has_field || !position_field) {
        Note(c, "the data of the object " + std::to_string(id) + " does not hold a place");
        return false;
    }
    bool has{};
    ReadBool(runtime, data, "hasBornPositionSet", has);
    if (!has) {
        Note(c, "the data of the object " + std::to_string(id) + " does not know where it is");
        return false;
    }
    const auto* get_position = runtime.FindMethodBySignature(dataClass, "get_bornPosition", {});
    if (!get_position) return false;
    return StructValue(runtime, get_position, data, out);
}

// What the server says about an object of the world.
//
// The game keeps the answer of the server about every object of the world.
// That answer is the truth about the object: the trainer of the eggs reads it
// when it wants to know whether an egg was taken.  Game domain only.
bool ServerState(const Runtime& runtime, Object* map, std::int32_t id,
    bool& complete, bool& active) {
    const auto& api = runtime.Functions();
    auto* mapClass = api.il2cpp_object_get_class(map);
    const auto* method = runtime.FindMethod(mapClass, "GetServerData", 1);
    if (!method) return false;
    void* arguments[]{&id};
    Object* data{};
    if (!Invoke(runtime, method, map, arguments, data) || !data) return false;
    // The flags of the object, read as the booleans they are.
    return ReadBool(runtime, data, "complete", complete) && ReadBool(runtime, data, "active", active);
}

// Whether the object was taken.
//
// The world of the game and the server do not always agree at once: the world
// tells the truth about the objects that are around the player, and the server
// tells the truth about every object of the map.  An object that either of them
// says is taken was taken.
bool ObjectTaken(const Runtime& runtime, Object* map, std::int32_t id, bool& active) {
    const bool world = ObjectComplete(runtime, map, id);
    bool serverComplete{};
    bool serverActive{};
    const bool known = ServerState(runtime, map, id, serverComplete, serverActive);
    active = known ? serverActive : ObjectActive(runtime, map, id);
    return world || (known && serverComplete);
}

// The kind of interaction that picks an egg up.
constexpr std::int32_t kEggInteractType = 12;

// The reason of the interaction that the game uses for a button.
constexpr std::int32_t kButtonClickReason = 1;

// How near the game keeps the place of the egg and the place of the
// interaction that picks it up.
constexpr double kEggPickupRange = 40.0;

// The distance between two places.
double Distance(const Vector3& left, const Vector3& right) {
    const double dx = static_cast<double>(left.x) - static_cast<double>(right.x);
    const double dy = static_cast<double>(left.y) - static_cast<double>(right.y);
    const double dz = static_cast<double>(left.z) - static_cast<double>(right.z);
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// The entity of the player.
//
// The game keeps the player as an entity, and the game moves that entity when
// the player is moved.  The way the game moves it is the way the game keeps
// its own state right: the entity knows where it is, and the game does not
// have to correct it afterwards.  Game domain only.
Object* HeroEntity(const Runtime& runtime) {
    auto* manager = runtime.FindClassAnyImage("Lens.Gameplay.Modules.BigWorld", "EntityManager");
    const auto* getHero = manager
        ? Static(runtime, manager, "get_ControllingHeroEntity", {}) : nullptr;
    if (!getHero) return nullptr;
    Object* handle{};
    if (!Invoke(runtime, getHero, nullptr, nullptr, handle) || !handle) return nullptr;
    auto* handleClass = runtime.Functions().il2cpp_object_get_class(handle);
    const auto* getEntity = runtime.FindMethodBySignature(handleClass, "get_entity", {});
    if (!getEntity) return nullptr;
    Object* entity{};
    if (!Invoke(runtime, getEntity, handle, nullptr, entity) || !entity) return nullptr;
    return entity;
}

// The place next to a thing, so that the player stands next to it instead of
// inside it.
constexpr Vector3 kBeside{1.2f, 0.6f, 1.2f};

// The player is put at a place.
//
// The entity of the player is put there, the way the game puts it there, and
// the main control of the player is put there as well, because the game looks
// at the main control when it asks whether the player is near a thing.
//
// The place is a little to the side of the egg, so the player stands next to
// the egg instead of inside it.  Game domain only.
bool PutPlayerAt(const Runtime& runtime, const Vector3& where) {
    const auto& api = runtime.Functions();
    Object* entity = HeroEntity(runtime);
    if (!entity) return false;
    auto* entityClass = api.il2cpp_object_get_class(entity);
    const auto* setPosition = runtime.FindMethodBySignature(
        entityClass, "SetPosition", {"UnityEngine.Vector3", "System.Boolean"});
    if (!setPosition) return false;
    // The place next to the egg, the way the trainer of the eggs puts it.
    Vector3 dest{where.x + kBeside.x, where.y + kBeside.y, where.z + kBeside.z};
    std::uint8_t yes = 1;
    void* arguments[]{&dest, &yes};
    Object* result{};
    Object* exception{};
    if (!runtime.Invoke(setPosition, entity, arguments, &result, &exception)) return false;
    // The player is turned to the thing.  The game asks the player which
    // thing it can talk to, and it looks at the way the player faces.
    {
        const auto* setEuler = runtime.FindMethodBySignature(entityClass, "SetEuler", {"UnityEngine.Vector3"});
        if (setEuler) {
            const float yaw = std::atan2(-kBeside.x, -kBeside.z) * 180.0f / 3.14159265f;
            Vector3 euler{0.0f, yaw, 0.0f};
            void* turn[]{&euler};
            Object* turned{};
            Object* failure{};
            runtime.Invoke(setEuler, entity, turn, &turned, &failure);
        }
    }
    // The main control of the player is a second entity, and it is put there
    // as well.
    auto* worldClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getPlayerMgr = worldClass
        ? Static(runtime, worldClass, "get_playerMgr", {}) : nullptr;
    Object* playerMgr{};
    if (!getPlayerMgr || !Invoke(runtime, getPlayerMgr, nullptr, nullptr, playerMgr) || !playerMgr)
        return true;
    const auto* getData = runtime.FindMethodBySignature(
        const_cast<Class*>(api.il2cpp_object_get_class(playerMgr)), "get_myPlayerData", {});
    if (!getData) return true;
    Object* data{};
    if (!Invoke(runtime, getData, playerMgr, nullptr, data) || !data) return true;
    const auto* getControl = runtime.FindMethodBySignature(
        const_cast<Class*>(api.il2cpp_object_get_class(data)), "GetPlayerMainControl", {"System.Boolean"});
    if (!getControl) return true;
    std::uint8_t no = 0;
    void* controlArgs[]{&no};
    Object* control{};
    if (!Invoke(runtime, getControl, data, controlArgs, control) || !control) return true;
    auto* controlClass = api.il2cpp_object_get_class(control);
    const auto* isValid = runtime.FindMethodBySignature(controlClass, "IsValid", {});
    bool valid{};
    if (!isValid || !Value(runtime, isValid, control, nullptr, valid) || !valid) return true;
    const auto* getControlEntity = runtime.FindMethodBySignature(controlClass, "get_entity", {});
    if (!getControlEntity) return true;
    Object* controlEntity{};
    if (!Invoke(runtime, getControlEntity, control, nullptr, controlEntity) || !controlEntity)
        return true;
    auto* controlEntityClass = api.il2cpp_object_get_class(controlEntity);
    const auto* controlSet = runtime.FindMethodBySignature(
        controlEntityClass, "SetPosition", {"UnityEngine.Vector3", "System.Boolean"});
    if (!controlSet) return true;
    void* controlArgs2[]{&dest, &yes};
    Object* controlResult{};
    Object* controlException{};
    runtime.Invoke(controlSet, controlEntity, controlArgs2, &controlResult, &controlException);
    return true;
}

// The pages of the game that are open right now.
//
// The game keeps the pages it has open in groups, and every page knows the
// name of its own kind.  The names are said out loud, so that the pages that
// are in the way can be found by their name.  Game domain only.
// The name of a map.
//
// The game keeps the name of every map in its table of cities, and the name
// is a string of the game that holds the text of the language.  Game domain
// only.
std::string CityName(const Runtime& runtime, std::int32_t cityId) {
    auto* tableClass = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldCityTable");
    if (!tableClass) return {};
    const auto* getData = runtime.FindMethod(tableClass, "GetData", 1);
    if (!getData) return {};
    std::int32_t key = cityId;
    void* arguments[]{&key};
    Object* row{};
    if (!Invoke(runtime, getData, nullptr, arguments, row) || !row) return {};
    auto* rowClass = runtime.Functions().il2cpp_object_get_class(row);
    const auto* getCity = runtime.FindMethodBySignature(rowClass, "get_city", {});
    if (!getCity) return {};
    Object* text{};
    if (!StructInvoke(runtime, getCity, row, text) || !text) return {};
    auto* textClass = runtime.Functions().il2cpp_object_get_class(text);
    const auto* getValue = runtime.FindMethodBySignature(textClass, "get_value", {});
    if (!getValue) return {};
    Object* value{};
    if (!Invoke(runtime, getValue, text, nullptr, value) || !value) return {};
    const auto name = runtime.ReadString(value);
    return name ? *name : std::string{};
}

// The things in the bag of the player.
//
// The number of the things and the number of kinds of them are enough to say
// whether the reward of a chest arrived: the bag grows when it does.
// The things in the bag of the player.
//
// The number of the things and the number of kinds of them are enough to say
// whether the reward of a chest arrived: the bag grows when it does.
bool BagFingerprint(const Runtime& runtime, Bag& out) {
    out.total = -1;
    out.kinds = -1;
    // The bag of the player is a dictionary the game keeps, and the number of
    // the things in it is asked for the way the game asks for it, without the
    // Lua of the game.
    auto* worldClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    if (!worldClass) return false;
    const auto* getBag = Static(runtime, worldClass, "get_BagMgr", {},
        "Azur.Gameplay.PlayerModule.BagManager");
    Object* bag{};
    if (!getBag || !Invoke(runtime, getBag, nullptr, nullptr, bag) || !bag) return false;
    const auto* getAll = Member(runtime, bag, "getAllItem", {},
        "System.Collections.Generic.Dictionary<System.Int32,Azur.Gameplay.PlayerModule.BagManager.BagItemData>");
    if (!getAll) return false;
    Object* items{};
    if (!Invoke(runtime, getAll, bag, nullptr, items) || !items) return false;
    Root itemsRoot(runtime, items);
    std::int32_t total = 0;
    std::int32_t kinds = 0;
    const bool walked = ForEachIntObjectDictionary(runtime, itemsRoot.get(), [&](std::int32_t, Object* value) {
        if (!value) return true;
        std::int32_t count{};
        if (ReadInt(runtime, value, "itemNum", count) && count > 0) total += count;
        ++kinds;
        return true;
    });
    if (!walked) return false;
    out.total = total;
    out.kinds = kinds;
    return true;
}

// The answer of the server to the last request, and the reward it carried.
//
// The game puts the answer of the server aside, and it is read back through
// the table of the globals of the game.  The reward of the chest is in the
// message of the server, as a list of things with a number and a kind.

// The things the server gave for the object.
//
// The message of the server holds the reward as a list of things, and every
// thing has a number and a kind.  They are written down, so that the reward
// of the chest is known.  Game domain only.
std::string RewardText(const Runtime& runtime, Object* message) {
    if (!message) return {};
    const auto& api = runtime.Functions();
    auto* messageClass = api.il2cpp_object_get_class(message);
    const auto* getRewards = runtime.FindMethodBySignature(messageClass, "get_rewards", {});
    if (!getRewards) return {};
    Object* rewards{};
    if (!Invoke(runtime, getRewards, message, nullptr, rewards) || !rewards) return {};
    auto* rewardsClass = api.il2cpp_object_get_class(rewards);
    const auto* getList = runtime.FindMethodBySignature(rewardsClass, "get_rewards", {});
    if (!getList) return {};
    Object* list{};
    if (!Invoke(runtime, getList, rewards, nullptr, list) || !list) return {};
    auto* listClass = api.il2cpp_object_get_class(list);
    const auto* countMethod = runtime.FindMethodBySignature(listClass, "get_Count", {});
    const auto* itemMethod = runtime.FindMethodBySignature(listClass, "get_Item",
        {"System.Int32"});
    if (!countMethod || !itemMethod) return {};
    std::int32_t count{};
    if (!Value(runtime, countMethod, list, nullptr, count) || count <= 0) return {};
    std::string text;
    for (std::int32_t index = 0; index < count && index < 12; ++index) {
        std::int32_t at = index;
        void* arguments[]{&at};
        Object* item{};
        if (!Invoke(runtime, itemMethod, list, arguments, item) || !item) continue;
        // The numbers of a thing are properties of the protocol object, and
        // every one of them is a number without a sign. The getter is asked
        // for by the kind it answers with, so nothing else is read.
        const auto read = [&](const char* getter) -> std::uint32_t {
            const auto* method = Member(runtime, item, getter, {}, "System.UInt32");
            std::uint32_t value{};
            if (method) Value(runtime, method, item, nullptr, value);
            return value;
        };
        const auto number = read("get_itemid");
        const auto kind = read("get_itemtype");
        const auto amount = read("get_itemnum");
        if (!text.empty()) text += ", ";
        text += "thing " + std::to_string(number) + " of the kind " + std::to_string(kind) +
            " times " + std::to_string(amount);
    }
    return text;
}

// The answer of the server to the last request.
//
// The game is asked to take an object of the world, and the answer of the
// server is put into the reply inbox by the game, so that it can be read
// afterwards. The answer is a number: zero when the server was pleased, and a
// number that says what was wrong when it was not. A reply that has not come
// yet is told apart from a refusal by the code -999.
bool ReadPickupCode(cabbird::plugins::native::Runtime& native, Context& c,
    std::int32_t& code, std::string& detail) {
    code = -999;
    detail.clear();
    const auto reply = c.pickupReply.Poll(native);
    if (!reply) return true;                 // the server has not answered yet
    if (reply->code != 0) {                  // the server refused the request
        code = reply->code;
        return true;
    }
    code = 0;
    Object* payload = reply->payload;
    if (!payload) return true;
    // The message of the server can be a protocol object or the value table the
    // game left for its own Lua. Only the reward is read from it, for the
    // log; its absence does not change the success of the request.
    std::optional<cabbird::plugins::xlua::Values> values;
    if (native.TypeName(payload) == "XLua.LuaTable") values.emplace(native);
    auto* tables = values ? &*values : nullptr;
    const auto append = [&](std::string text) {
        if (!detail.empty()) detail += ", ";
        detail += std::move(text);
    };
    const auto property = [&](Object* object, std::string_view name, std::string_view type) -> Object* {
        if (!object) return nullptr;
        if (tables && tables->IsTable(object)) return tables->Get(object, name);
        auto* cls = native.Api().v1.il2cpp_object_get_class(object);
        if (const auto* method = native.TryMethod(cls, "get_" + std::string(name), type))
            return native.Invoke(method, object);
        if (auto* field = native.TryField(cls, name, type)) return native.Read<Object*>(object, field);
        return nullptr;
    };
    const auto list = [&](Object* object) -> std::vector<Object*> {
        if (!object) return {};
        if (!tables || !tables->IsTable(object)) return native.Items(object);
        std::vector<Object*> items;
        const auto count = tables->Length(object);
        for (std::int32_t index = 1; index <= count; ++index)
            items.push_back(tables->Get(object, tables->Box(index)));
        return items;
    };
    try {
        auto* rewards = property(payload, "rewards", "@ref");
        for (auto* item : list(property(rewards, "rewards", "@ref"))) {
            std::uint64_t count{}, id{}, type{};
            if (tables && tables->IsTable(item)) {
                count = tables->Integer(tables->Get(item, "itemNum"));
                id = tables->Integer(tables->Get(item, "itemId"));
                type = tables->Integer(tables->Get(item, "itemType"));
            } else if (item && native.TypeName(item) == "Protocal.Cs.CommonItem") {
                const auto read = [&](const char* name) {
                    return native.Value<std::uint32_t>(native.Invoke(native.Method(
                        "Protocal.Cs.CommonItem", name, "System.UInt32"), item));
                };
                count = read("get_itemnum"); id = read("get_itemid"); type = read("get_itemtype");
            }
            if (count) append("item " + std::to_string(id) + " type " + std::to_string(type) +
                " x " + std::to_string(count));
        }
        for (auto* item : list(property(payload, "dropIds", "@ref"))) {
            // The entries of dropIds are plain numbers, so the number is read
            // from the entry itself and never asked of the table reader.
            const auto id = native.Value<std::uint32_t>(item);
            if (id) append("drop " + std::to_string(id));
        }
    } catch (...) {}
    return true;
}

// What the server knows about an object of the world.
//
// The server says whether the object is there, whether it is finished, when
// it was last touched and what state it is in.  Game domain only.
std::string ServerStateText(const Runtime& runtime, Object* map, std::int32_t id) {
    if (!map) return {};
    auto* mapClass = runtime.Functions().il2cpp_object_get_class(map);
    const auto* getData = runtime.FindMethod(mapClass, "GetServerData", 1);
    if (!getData) return {};
    void* arguments[]{&id};
    Object* data{};
    if (!Invoke(runtime, getData, map, arguments, data) || !data) return "the server knows nothing of it";
    const auto& api = runtime.Functions();
    auto* dataClass = api.il2cpp_object_get_class(data);
    bool active = false;
    bool complete = false;
    std::int64_t lastTime = 0;
    ReadBool(runtime, data, "active", active);
    ReadBool(runtime, data, "complete", complete);
    ReadInt64(runtime, data, "lastInteractTime", lastTime);
    std::string state;
    auto* stateField = runtime.FindField(dataClass, "stateData");
    if (stateField) {
        Object* value{};
        api.il2cpp_field_get_value(data, stateField, &value);
        if (value) state = ManagedString(runtime, value);
    }
    return "the server says it is " + std::string(active ? "there" : "not there") +
        ", it is " + std::string(complete ? "finished" : "not finished") +
        ", it was last touched at " + std::to_string(lastTime) +
        ", its state is " + (state.empty() ? std::string("nothing") : state);
}

// What the map table says about how an object of the world is talked to.
//
// The row of the map carries the interaction of the object: the options of
// it, written out as the game writes them, and the list of the numbers of
// the interactions.  Game domain only.
std::string InteractOptionsText(const Runtime& runtime, std::int32_t id, std::int32_t city) {
    Object* row = MapTableRow(runtime, id, city);
    if (!row) return "the map knows no row of it";
    const auto& api = runtime.Functions();
    auto* rowClass = api.il2cpp_object_get_class(row);
    std::string text;
    const auto* getOptions = runtime.FindMethodBySignature(rowClass, "get_interactOptions", {});
    if (getOptions) {
        Object* value{};
        if (Invoke(runtime, getOptions, row, nullptr, value) && value) {
            const auto size = api.il2cpp_string_length(value);
            if (size > 0 && size < 200) {
                const auto options = ManagedString(runtime, value);
                if (!options.empty()) text += "the options are " + options;
            }
        }
    }
    const auto* getList = runtime.FindMethodBySignature(rowClass, "get_GetInteractList", {});
    if (getList) {
        Object* list{};
        if (Invoke(runtime, getList, row, nullptr, list) && list) {
            auto* listClass = api.il2cpp_object_get_class(list);
            const auto* countMethod = runtime.FindMethodBySignature(listClass, "get_Count", {});
            const auto* item = runtime.FindMethodBySignature(listClass, "get_Item", {"System.Int32"});
            std::int32_t count{};
            if (countMethod && item && Value(runtime, countMethod, list, nullptr, count) && count > 0) {
                text += ", the numbers of the interactions are ";
                for (std::int32_t index = 0; index < count && index < 6; ++index) {
                    std::int32_t at = index;
                    void* arguments[]{&at};
                    Object* element{};
                    if (!Invoke(runtime, item, list, arguments, element) || !element) break;
                    const auto* storage = api.il2cpp_object_unbox(element);
                    if (!storage) break;
                    std::int32_t number{};
                    std::memcpy(&number, storage, sizeof(number));
                    if (index) text += ", ";
                    text += std::to_string(number);
                }
            }
        }
    }
    return text.empty() ? std::string("the map says nothing about it") : text;
}

// The game is asked to take an object of the world.
//
// A chest of the world is not a thing the player talks to: it is an object of
// the world, and the game asks the server to open it with the map service.
// The game asks it from its own Lua, so the game is asked from its own Lua
// too, the way the game asks it.
//
// The Lua says how far it came: the first number is the step it reached.  The
// second number is a mark that tells the two kinds of number of the game
// apart, and the third is what the Lua said when it failed.
// The game is asked to take an object of the world.
//
// A chest of the world is not a thing the player talks to: it is an object of
// the world, and the game asks the server to open it with the map service. The
// answer of the server comes later, into the reply inbox, and it is read by
// ReadPickupCode. This asks the game the same way the game asks it for itself.
bool StartPickupNative(cabbird::plugins::native::Runtime& native, Context& c,
    std::int32_t id, std::int32_t spawnerId, const Vector3& where, std::int32_t sceneId,
    bool withPlace) {
    try {
        auto* world = native.Invoke(native.Method("Lens.Gameplay.Modules.Azur.AzurWorld",
            "get_Instance", "Lens.Gameplay.Modules.Azur.AzurWorld", {}, true));
        if (!world || native.Value<std::int32_t>(native.Invoke(native.Method(
                "Lens.Gameplay.Modules.Azur.AzurWorld", "get_CurWorldId", "System.Int32"), world)) != sceneId)
            return false;
        auto* service = native.Invoke(native.Method("Lens.Gameplay.Modules.Azur.AzurWorld",
            "get_service", "Azur.Gameplay.World.Service.SceneService", {}, true));
        auto* map = service ? native.Ref(service, "map", "Azur.Gameplay.World.Service.Map.MapService") : nullptr;
        if (!map || id <= 0) return false;
        // MapService dispatches WorldObjStore's world-object interaction packet.
        // Its recycling policy is client metadata, not the C++ GC handle count.
        const auto protocol = native.Enum("Protocal.ProtoID.CSProtoIDType", "CSProtoWorldObjInteract");
        cabbird::plugins::native::RequireUnpooledReply(native, protocol);
        c.pickupReply.Reset(native);
        c.pickupReply.Create(native);
        c.pickupReplyObjectId = id;
        auto* callback = c.pickupReply.Callback(native);
        auto normal = native.Enum("Protocal.Cs.WorldObjInteractType", "InteractNormal");
        std::int32_t zero{};
        std::uint32_t zeroUnsigned{};
        bool off{};
        auto objectId = id, spawner = spawnerId;
        if (withPlace) {
            auto* position = native.New("UnityEngine.Vector3", false);
            native.Set(position, native.Field("UnityEngine.Vector3", "x", "System.Single"), where.x);
            native.Set(position, native.Field("UnityEngine.Vector3", "y", "System.Single"), where.y);
            native.Set(position, native.Field("UnityEngine.Vector3", "z", "System.Single"), where.z);
            native.Invoke(native.Method("Azur.Gameplay.World.Service.Map.MapService", "TryInteractObjectAtPosition",
                "System.Void", {"System.Int32", "System.Int32", "UnityEngine.Vector3",
                "Azur.Gameplay.Core.Net.OnNetMsgCallback", "Protocal.Cs.ExtWorldContext", "System.Int32",
                "System.Boolean", "Protocal.Cs.WorldObjInteractType", "System.Boolean", "System.Int32",
                "System.Int32", "System.UInt32", "System.UInt32"}), map,
                {&objectId, &spawner, native.Payload(position, sizeof(Vector3)), callback, nullptr, &zero,
                &off, &normal, &off, &zero, &zero, &zeroUnsigned, &zeroUnsigned});
        } else {
            native.Invoke(native.Method("Azur.Gameplay.World.Service.Map.MapService", "TryInteractObject",
                "System.Void", {"System.Int32", "System.Int32", "System.Boolean", "Protocal.Cs.WorldObjInteractType",
                "System.Boolean", "Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Int32", "System.Int32",
                "Protocal.Cs.ExtWorldContext", "System.UInt32", "System.UInt32"}), map,
                {&objectId, &zero, &off, &normal, &off, callback, &zero, &zero, nullptr, &zeroUnsigned, &zeroUnsigned});
        }
        return true;
    } catch (...) { return false; }
}

// The chest that stands near the player.
//
// The game keeps every object the player can interact with in one list, and
// it tells what a thing is by the action it gives it.  The chest that stands
// near the player is in that list.
//
// The game is asked to open it the way the game opens it when the player
// presses the key, so the reward of the chest is the reward the player would
// get by hand.  The game checks several things before it opens a chest, and
// those checks are asked about here, so that the reason a chest did not open
// is known.  Game domain only.
//
// The answer says what happened: the game was asked, there was no chest near
// the player, or the game refused to open it.
enum class ChestPress {
    Pressed,
    NotNearThePlayer,
    Refused,
    Unavailable,
};

// The place a point of the world is at.
bool ReadPoint(const Runtime& runtime, const Method* method, Object* object, Vector3& out) {
    Object* result{};
    if (!Invoke(runtime, method, object, nullptr, result) || !result) return false;
    const auto* storage = runtime.Functions().il2cpp_object_unbox(result);
    if (!storage) return false;
    std::memcpy(&out, storage, sizeof(Vector3));
    return true;
}

// The name of the class of an object.
std::string ClassName(const Runtime& runtime, Object* object) {
    if (!object) return {};
    const auto& api = runtime.Functions();
    return runtime.TypeName(api.il2cpp_class_get_type(api.il2cpp_object_get_class(object)));
}

// Whether a name ends with another name.
bool EndsWith(const std::string& text, const char* ending) {
    const auto size = std::strlen(ending);
    return text.size() >= size && text.compare(text.size() - size, size, ending) == 0;
}

// The models of the chests.
//
// The game names the models of the things it puts in the world, and the name
// of the model says what the thing is.  The names of the chests are known, so
// a thing whose model carries one of these names is a chest, whatever the
// class of its action says.  Game domain only.
bool IsChestModel(const std::string& model) {
    for (const char* name : {"Gold_Chest", "Sacred_Chest", "Wooden_Chest"}) {
        if (model == name) return true;
    }
    return false;
}

// The name of the model of a thing.
//
// The game names the models of the things, and the model of a chest says so.
std::string ModelName(const Runtime& runtime, Object* object) {
    if (!object) return {};
    const auto& api = runtime.Functions();
    const auto* host = Member(runtime, object, "get_Host", {},
        "Azur.Gameplay.World.WorldInteract.WorldInteractHost");
    Object* hostObject{};
    if (!host || !Invoke(runtime, host, object, nullptr, hostObject) || !hostObject) return {};
    auto* goField = api.il2cpp_class_get_field_from_name(api.il2cpp_object_get_class(hostObject), "m_Go");
    if (!goField) return {};
    Object* model{};
    api.il2cpp_field_get_value(hostObject, goField, &model);
    if (!model) return {};
    const auto* getName = api.il2cpp_class_get_method_from_name(api.il2cpp_object_get_class(model), "get_name", 0);
    if (!getName) return {};
    Object* exception{};
    Object* text = api.il2cpp_runtime_invoke(getName, model, nullptr, &exception);
    if (!text || exception) return {};
    const auto size = api.il2cpp_string_length(text);
    if (size <= 0 || size > 128) return {};
    return ManagedString(runtime, text);
}

// What the game knows about the player right now.
//
// The game asks the player two things before it opens a chest: what the
// player is doing, and whether the player is in a fight.  Game domain only.
struct PlayerState {
    std::int32_t status{};
    bool battle{};
};

PlayerState ReadPlayerState(const Runtime& runtime) {
    PlayerState state;
    auto* invoker = runtime.FindClassAnyImage("Azur.Gameplay.World.WorldInteract",
        "WorldInteractActionInvoker");
    const auto* getStatus = invoker ? Static(runtime, invoker, "GetPlayerStatus", {}) : nullptr;
    if (getStatus) {
        Object* boxed{};
        if (Invoke(runtime, getStatus, nullptr, nullptr, boxed) && boxed) {
            const auto* storage = runtime.Functions().il2cpp_object_unbox(boxed);
            if (storage) std::memcpy(&state.status, storage, sizeof(state.status));
        }
    }
    auto* manager = runtime.FindClassAnyImage("Lens.Gameplay.Modules.BigWorld", "EntityManager");
    const auto* getControl = manager ? Static(runtime, manager, "get_ControllingEntity", {}) : nullptr;
    Object* handle{};
    if (getControl && Invoke(runtime, getControl, nullptr, nullptr, handle) && handle) {
        const auto* storage = runtime.Functions().il2cpp_object_unbox(handle);
        auto* battleMgr = runtime.FindClassAnyImage("Lens.Gameplay.Modules.BigWorld", "BattleManager");
        const auto* inBattle = battleMgr ? Static(runtime, battleMgr, "IsInBattle",
            {"Lens.Gameplay.Modules.BigWorld.EntityHandle"}, "System.Boolean") : nullptr;
        if (inBattle && storage) {
            void* arguments[]{const_cast<void*>(storage)};
            Object* result{};
            if (Invoke(runtime, inBattle, nullptr, arguments, result) && result) {
                const auto* value = runtime.Functions().il2cpp_object_unbox(result);
                if (value) std::memcpy(&state.battle, value, sizeof(state.battle));
            }
        }
    }
    return state;
}

// The reason the game gives when the player presses the button of an
// interaction.
//
// The reason is an enum of the game, and the game names the one the button
// gives.  The enum is asked for by its name, so that the number is the one
// the game itself uses.
std::int32_t ButtonReason(const Runtime& runtime, const Method* click) {
    if (!click) return 0;
    const auto& api = runtime.Functions();
    if (!api.il2cpp_type_get_object || !api.il2cpp_method_get_param) return 0;
    const auto* type = api.il2cpp_type_get_object(api.il2cpp_method_get_param(click, 0));
    if (!type) return 0;
    auto* enumClass = runtime.FindClassAnyImage("System", "Enum");
    const auto* parse = Static(runtime, enumClass, "Parse", {"System.Type", "System.String"}, "System.Object");
    if (!parse) return 0;
    auto* text = api.il2cpp_string_new("BtnClick");
    if (!text) return 0;
    Root root(runtime, text);
    void* arguments[]{const_cast<Object*>(type), root.get()};
    Object* result{};
    if (!Invoke(runtime, parse, nullptr, arguments, result) || !result) return 0;
    const auto* storage = api.il2cpp_object_unbox(result);
    if (!storage) return 0;
    std::int32_t reason{};
    std::memcpy(&reason, storage, sizeof(reason));
    return reason;
}

ChestPress PressChestButton(const Runtime& runtime, Context& c, const Vector3& player,
    std::int32_t& sid) {
    sid = 0;
    auto* world = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getter = Static(runtime, world, "get_InteractMgr", {},
        "Azur.Gameplay.World.WorldInteract.WorldInteractManager");
    Object* manager{};
    if (!getter || !Invoke(runtime, getter, nullptr, nullptr, manager) || !manager)
        return ChestPress::Unavailable;
    auto* field = runtime.FindField(runtime.Functions().il2cpp_object_get_class(manager),
        "m_AllWorldInteracts");
    Object* dictionary{};
    if (!field) return ChestPress::Unavailable;
    runtime.Functions().il2cpp_field_get_value(manager, field, &dictionary);
    if (!dictionary) return ChestPress::Unavailable;
    bool found = false;
    Object* candidate = nullptr;
    std::map<const Class*, const Method*> positionMethods;
    std::map<const Class*, const Method*> sidMethods;
    std::map<const Class*, const Method*> actionMethods;
    std::string chosen;
    std::string chosenModel;
    ForEachIntObjectDictionary(runtime, dictionary, [&](std::int32_t, Object* object) -> bool {
        // The thing must be one the game lets the player talk to.
        bool enabled = false;
        const auto* isEnabled = Member(runtime, object, "get_IsEnabled", {}, "System.Boolean");
        if (!isEnabled || !Value(runtime, isEnabled, object, nullptr, enabled) || !enabled) return true;
        // The action of the thing, which says what it is.
        Object* action{};
        const auto* objectClass = runtime.Functions().il2cpp_object_get_class(object);
        const auto* getAction = actionMethods.count(objectClass) ? actionMethods[objectClass] : nullptr;
        if (!getAction) {
            getAction = Member(runtime, object, "GetAction", {},
                "Azur.Gameplay.World.WorldInteract.WorldInteractActionBase");
            if (getAction) actionMethods.emplace(objectClass, getAction);
        }
        if (!getAction || !Invoke(runtime, getAction, object, nullptr, action) || !action) return true;
        const auto name = ClassName(runtime, action);
        // A chest that answers with a page of rewards is left to the player.
        for (const char* page : {"RandomChestAction", "DungeonChestAction", "WorldBossChestAction",
                                 "SuYaDungeonChestAction"}) {
            if (EndsWith(name, page)) return true;
        }
        // The model of the thing says what it is.  The game names the models
        // of the chests, and the name of the model is the truth about the
        // thing, whatever the class of its action says.
        const auto model = ModelName(runtime, object);
        // The game gives the chest of the world the action of a chest
        // interaction, and that is the one the chest is opened with.
        const bool chest = IsChestModel(model) || name.find("ChestTipsAction") != std::string::npos ||
            EndsWith(name, "ChestAction") || EndsWith(name, "ChestEnemyAction");
        if (!chest) return true;
        // The default action is used by every thing that has nothing of its
        // own, so it only counts when the game says there is an interaction.
        if (name.find("DefaultWorldInteractAction") != std::string::npos) {
            bool hasInteraction = false;
            const auto* has = Member(runtime, object, "get_HasInteractionAction", {}, "System.Boolean");
            if (!has || !Value(runtime, has, object, nullptr, hasInteraction) || !hasInteraction)
                return true;
        }
        // The chest stands near the player.
        Vector3 point{};
        const auto* position = positionMethods.count(objectClass) ? positionMethods[objectClass] : nullptr;
        if (!position) {
            position = runtime.FindMethod(const_cast<Class*>(objectClass), "GetWorldPosition", 0);
            if (position) positionMethods.emplace(objectClass, position);
        }
        if (!position || !ReadPoint(runtime, position, object, point)) return true;
        const float dx = point.x - player.x;
        const float dy = point.y - player.y;
        const float dz = point.z - player.z;
        if (dx * dx + dy * dy + dz * dz > 25.0f) return true;
        std::int32_t number{};
        const auto* sidMethod = sidMethods.count(objectClass) ? sidMethods[objectClass] : nullptr;
        if (!sidMethod) {
            sidMethod = Member(runtime, object, "GetSID", {}, "System.Int32");
            if (sidMethod) sidMethods.emplace(objectClass, sidMethod);
        }
        if (!sidMethod || !Value(runtime, sidMethod, object, nullptr, number)) return true;
        sid = number;
        candidate = object;
        chosen = name;
        chosenModel = model;
        found = true;
        return false;
    });
    if (!found || !candidate) {
        // What the game has is written down, so that the reason there is no
        // chest is known: how many things the game can talk to there are,
        // and which of them are the nearest.
        int total = 0;
        int near10 = 0;
        int near50 = 0;
        float best = 1.0e30f;
        std::string nearest;
        ForEachIntObjectDictionary(runtime, dictionary, [&](std::int32_t, Object* object) -> bool {
            ++total;
            Object* action{};
            const auto* getAction = Member(runtime, object, "GetAction", {},
                "Azur.Gameplay.World.WorldInteract.WorldInteractActionBase");
            if (getAction) Invoke(runtime, getAction, object, nullptr, action);
            const auto name = ClassName(runtime, action);
            const auto model = ModelName(runtime, object);
            Vector3 point{};
            const auto* position = runtime.FindMethod(
                const_cast<Class*>(runtime.Functions().il2cpp_object_get_class(object)),
                "GetWorldPosition", 0);
            if (!position || !ReadPoint(runtime, position, object, point)) return true;
            const float dx = point.x - player.x;
            const float dy = point.y - player.y;
            const float dz = point.z - player.z;
            const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (distance < 10.0f) ++near10;
            if (distance < 50.0f) ++near50;
            if (distance >= best) return true;
            best = distance;
            nearest = name.substr(name.rfind('.') + 1) + "/" + model + " at " +
                std::to_string(static_cast<int>(distance)) + " meters";
            return true;
        });
        if (c.core && c.core->log) {
            const std::string detail = "MapMarkers: the game knows " + std::to_string(total) +
                " things it can talk to, " + std::to_string(near10) + " of them are within ten " +
                "meters of the player and " + std::to_string(near50) +
                " are within fifty, the nearest is " +
                (nearest.empty() ? std::string("none at all") : nearest) +
                ", the player stands at " + std::to_string(player.x) + ", " +
                std::to_string(player.y) + ", " + std::to_string(player.z);
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE, StringView(detail));
        }
        return ChestPress::NotNearThePlayer;
    }
    // What the game thinks of the thing, and what it asks before it opens it.
    {
        Object* hostObject{};
        const auto* host = Member(runtime, candidate, "get_Host", {},
            "Azur.Gameplay.World.WorldInteract.WorldInteractHost");
        bool hostValid = false;
        if (host && Invoke(runtime, host, candidate, nullptr, hostObject) && hostObject) {
            const auto* isValid = Member(runtime, hostObject, "IsHostValid", {}, "System.Boolean");
            if (isValid) Value(runtime, isValid, hostObject, nullptr, hostValid);
        }
        Object* data{};
        const auto* getData = Member(runtime, candidate, "get_Data", {},
            "Azur.Gameplay.World.WorldInteract.WorldInteractData");
        if (getData) Invoke(runtime, getData, candidate, nullptr, data);
        Object* action{};
        const auto* getAction = Member(runtime, candidate, "GetAction", {},
            "Azur.Gameplay.World.WorldInteract.WorldInteractActionBase");
        if (getAction) Invoke(runtime, getAction, candidate, nullptr, action);
        const auto state = ReadPlayerState(runtime);
        bool canTrigger = false;
        if (action && data) {
            const auto* method = Member(runtime, action, "CanTrigger",
                {"System.Boolean", "Azur.Gameplay.World.WorldInteract.WorldInteractData"}, "System.Boolean");
            bool inRange = true;
            void* arguments[]{&inRange, data};
            if (method) Value(runtime, method, action, arguments, canTrigger);
        }
        bool battleValid = false;
        {
            const auto* method = Member(runtime, candidate, "IsBattleStatusValid",
                {"System.Boolean"}, "System.Boolean");
            void* arguments[]{const_cast<bool*>(&state.battle)};
            if (method) Value(runtime, method, candidate, arguments, battleValid);
        }
        bool invokable = false;
        {
            const auto* method = Member(runtime, candidate, "IsActionInvokerInvokable",
                {"Azur.Gameplay.World.WorldInteract.PlayerInteractStatus"}, "System.Boolean");
            void* arguments[]{const_cast<std::int32_t*>(&state.status)};
            if (method) Value(runtime, method, candidate, arguments, invokable);
        }
        if (c.core && c.core->log) {
            const std::string detail = "MapMarkers: the chest near the player is a " + chosen +
                ", the model is " + (chosenModel.empty() ? std::string("(none)") : chosenModel) +
                ", the sid is " + std::to_string(sid) +
                ", the host is " + (hostValid ? "good" : "not good") +
                ", the action can be triggered: " + (canTrigger ? "yes" : "no") +
                ", the game is not in a battle: " + (battleValid ? "yes" : "no") +
                ", the game can be invoked: " + (invokable ? "yes" : "no") +
                ", the player is in a fight: " + (state.battle ? "yes" : "no");
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE, StringView(detail));
        }
    }
    // The button of the game is given the interaction itself, with the reason
    // the player gives when the key is pressed.
    const auto* click = Member(runtime, candidate, "TriggerInteractEvt",
        {"Azur.Gameplay.World.WorldInteract.WorldInteractActionInvoker.InteractReason"}, "System.Void");
    if (!click) return ChestPress::Unavailable;
    const auto reason = ButtonReason(runtime, click);
    void* arguments[]{const_cast<std::int32_t*>(&reason)};
    Object* result{};
    if (!Invoke(runtime, click, candidate, arguments, result)) return ChestPress::Unavailable;
    return ChestPress::Pressed;
}

// The game is asked to load another map.
//
// The game keeps one map loaded at a time, and the maps share one set of
// coordinates, so an egg of another map is reached by asking the game to load
// that map first.  The game asks the server, and the server moves the player.
// The place where the player arrives in that map, by the number of the place.
//
// The game keeps a place of its own for every place the player can be sent
// to, and the game asks the server to move the player there.  The game does
// the moving in the way it does it for itself: the map is loaded, and the
// player is put down when the map is there.  Game domain only.
bool SwitchMap(const Runtime& runtime, std::int32_t city, std::int32_t pointId = 0) {
    auto* worldClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getProxy = worldClass
        ? Static(runtime, worldClass, "get_proxyCenter", {}) : nullptr;
    Object* proxy{};
    if (!getProxy || !Invoke(runtime, getProxy, nullptr, nullptr, proxy) || !proxy) return false;
    if (pointId == 0) {
        // The place where the player arrives in that map.
        auto* table = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldBorthposTable");
        const auto* query = table ? runtime.FindMethod(table, "QueryCityBirthPos", 2) : nullptr;
        if (query) {
            std::int32_t cityValue = city;
            void* arguments[]{&cityValue, &pointId};
            Object* result{};
            Invoke(runtime, query, nullptr, arguments, result);
        }
        if (pointId == 0) return false;
    }
    const auto& api = runtime.Functions();
    auto* proxyClass = api.il2cpp_object_get_class(proxy);
    const auto* request = runtime.FindMethod(proxyClass, "RequestTransfer", 8);
    if (!request) return false;
    std::int32_t cityArgument = city;
    std::int32_t pointArgument = pointId;
    std::int32_t loading = 0;
    std::uint8_t no = 0;
    std::int32_t zero = 0;
    void* arguments[]{&cityArgument, &pointArgument, &loading, &no, &no, &zero, &zero, nullptr};
    Object* result{};
    Object* exception{};
    return runtime.Invoke(request, proxy, arguments, &result, &exception);
}

// Whether the world of the game is ready.
//
// The game loads a map before the player can be put down in it, and the game
// says so.  Game domain only.
bool WorldReady(const Runtime& runtime) {
    auto* worldClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getProxy = worldClass
        ? Static(runtime, worldClass, "get_proxyCenter", {}) : nullptr;
    Object* proxy{};
    if (!getProxy || !Invoke(runtime, getProxy, nullptr, nullptr, proxy) || !proxy) return false;
    auto* proxyClass = runtime.Functions().il2cpp_object_get_class(proxy);
    const auto* started = runtime.FindMethodBySignature(proxyClass, "get_worldStarted", {});
    bool ready{};
    if (!started || !Value(runtime, started, proxy, nullptr, ready)) return false;
    return ready;
}

// The map the player is standing in.
// The map the player is standing in.
//
// The world of the game keeps the map it is in through the middle of the
// world, and the middle of the world is the one that knows.  Game domain
// only.
std::int32_t CurrentWorldId(const Runtime& runtime) {
    auto* worldClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getProxy = worldClass
        ? Static(runtime, worldClass, "get_proxyCenter", {}) : nullptr;
    Object* proxy{};
    if (!getProxy || !Invoke(runtime, getProxy, nullptr, nullptr, proxy) || !proxy) return 0;
    auto* proxyClass = runtime.Functions().il2cpp_object_get_class(proxy);
    const auto* getWorldId = runtime.FindMethodBySignature(proxyClass, "get_curWorldId", {});
    std::int32_t worldId{};
    if (!getWorldId || !Value(runtime, getWorldId, proxy, nullptr, worldId)) return 0;
    return worldId;
}

bool CanPickEgg(const Egg& egg, std::int32_t world) {
    return world > 0 && egg.mapId == world && egg.pickable && !egg.complete && egg.hasPosition;
}

void ReadEggs(const Runtime& runtime, Context& c) {
    std::vector<Egg> eggs;
    Object* map = MapService(runtime);
    if (!map) {
        c.eggs_.clear();
        return;
    }
    std::set<std::int32_t> seen;
    // The name of every map, asked of the game once.
    std::map<std::int32_t, std::string> names;
    const auto nameOf = [&](std::int32_t cityId) -> const std::string& {
        const auto found = names.find(cityId);
        if (found != names.end()) return found->second;
        return names.emplace(cityId, CityName(runtime, cityId)).first->second;
    };
    // The eggs that are in the world at the moment, of every map.
    for (const auto cityId : MapIds(runtime, c, nullptr)) {
        std::vector<std::int32_t> ids;
        if (!EggIdsOfCity(runtime, map, cityId, ids)) continue;
        for (const auto id : ids) {
            if (seen.contains(id)) continue;
            Egg egg;
            egg.id = id;
            egg.objectId = id;
            egg.mapId = cityId;
            egg.mapName = nameOf(cityId);
            // The place of an egg is in the table of the map.  When the egg is
            // not in that table, the server is the one that knows where it is.
            egg.hasPosition = WorldMapPosition(runtime, id, cityId, egg.position);
            if (!egg.hasPosition)
                egg.hasPosition = EggServerPosition(runtime, c, map, id, egg.position);
            // A live egg with the same id may supply the missing position below.
            if (!egg.hasPosition) continue;
            seen.insert(id);
            egg.complete = ObjectComplete(runtime, map, id);
            egg.active = ObjectActive(runtime, map, id);
            // The eggs of the map are objects the game can pick up.
            egg.pickable = true;
            eggs.push_back(egg);
        }
    }
    // The eggs of the world.  The place every one of them stands at is the
    // number of the place it was put back at.
    std::vector<Egg> live;
    std::map<std::int32_t, std::size_t> at;
    std::vector<std::int32_t> refreshes;
    // The eggs of the world that a place stands for.
    std::set<std::int32_t> merged;
// The places where an egg of the game can appear.  The game keeps them
    // beside the objects of the world, because the eggs are put back at them.
    {
        std::vector<std::int32_t> ids;
        if (EggPlaces(runtime, map, ids)) {
            std::size_t with_place = 0;
            // The groups of the places the eggs stand at.
            for (const auto id : ids) {
                Egg egg;
                egg.id = id;
                egg.objectId = id;
                egg.mapId = c.worldId_.load();
                egg.mapName = nameOf(c.worldId_.load());
                Vector3 place{};
                std::int32_t refresh{};
                std::int32_t world{};
                if (EggDynamicData(runtime, map, id, place, refresh, world)) {
                    egg.position = place;
                    egg.hasPosition = true;
                    if (world) egg.mapId = world;
                    // The place of the group this egg stands at.
                    if (refresh > 0) {
                        refreshes.push_back(refresh);
                        at.emplace(refresh, live.size());
                    }
                }
                if (!egg.hasPosition)
                    egg.hasPosition = EggServerPosition(runtime, c, map, id, egg.position);
                if (egg.hasPosition) ++with_place;
                // The eggs of the world are objects the game can pick up.
                egg.pickable = true;
                egg.complete = ObjectComplete(runtime, map, id);
                egg.active = ObjectActive(runtime, map, id);
                live.push_back(egg);
            }
            Note(c, "the game has " + std::to_string(ids.size()) + " eggs of the world, " +
                std::to_string(with_place) + " of them with a place");
            // What the server says about the eggs is said out loud, so that a
            // server that does not answer is seen at once.
            {
                std::size_t known = 0;
                std::size_t complete = 0;
                std::size_t active = 0;
                for (const auto& egg : live) {
                    bool isComplete{};
                    bool isActive{};
                    if (!ServerState(runtime, map, egg.objectId, isComplete, isActive)) continue;
                    ++known;
                    if (isComplete) ++complete;
                    if (isActive) ++active;
                }
                Note(c, "the server knows " + std::to_string(known) + " of them, " +
                    std::to_string(complete) + " taken and " + std::to_string(active) + " in the world");
            }
        }
    }
    // The places of every group the eggs stand at.  The group of a place is
    // the whole list of the places an egg can be at.
    //
    // The places of a group are kept once they are found.  The eggs are not
    // there all the time, and the game does not tell the places of the group
    // when there is no egg in it.
    {
        c.places_.clear();
        c.seen_places_.clear();
        std::set<std::int32_t> groups;
        for (const auto refresh : refreshes) {
                // The number of the group the place belongs to.
                std::int32_t group{}, scene{};
                Vector3 place{};
                if (!EggCandidatePosition(runtime, refresh, group, scene, place)) continue;
                if (!groups.insert(group).second) continue;
                // The places of the group are read once and kept: the eggs are
                // not there all the time, and the game tells the places of the
                // group only when there is an egg in it.
                auto& known = c.groupPlaces_[group];
                if (known.empty()) {
                    ReadCandidateGroup(runtime, refresh, known);
                    if (known.empty()) continue;
                    Note(c, "the group " + std::to_string(group) + " of the places has " +
                        std::to_string(known.size()) + " places");
                }
                for (const auto& spot : known) {
                    Egg point = spot;
                    point.mapName = nameOf(spot.mapId);
                    // When an egg of the world stands at this place, the place
                    // is that egg: the game can be asked to take it, and it
                    // stands where the game put it, not where the place is.
                    const auto found = at.find(spot.id);
                    if (found != at.end() && found->second < live.size()) {
                        const auto& egg = live[found->second];
                        point.objectId = egg.objectId;
                        point.pickable = true;
                        point.complete = egg.complete;
                        point.active = egg.active;
                        point.position = egg.position;
                        point.hasPosition = egg.hasPosition;
                        if (egg.mapId) point.mapId = egg.mapId;
                        point.mapName = egg.mapName;
                        merged.insert(egg.objectId);
                    }
                    if (!c.seen_places_.insert(spot.id).second) continue;
                    if (point.mapId && point.mapName.empty())
                        point.mapName = nameOf(point.mapId);
                    c.places_.push_back(point);
                }
            }
        // The eggs of the world that do not stand at a place that was read.
        // The others are the places above, and they are the same eggs.
        for (const auto& egg : live) {
            if (merged.count(egg.objectId)) continue;
            if (!seen.insert(egg.id).second) continue;
            eggs.push_back(egg);
        }
        // The groups that were found before and that the game did not tell
        // this time: there is no egg in them, but the places are still places
        // where an egg can be.
        for (const auto& entry : c.groupPlaces_) {
            if (groups.count(entry.first)) continue;
            for (const auto& place : entry.second) {
                if (!c.seen_places_.insert(place.id).second) continue;
                c.places_.push_back(place);
            }
        }
    }
    // The places of every map were read in the scan's egg-group stage.
    for (const auto& place : c.allEggPlaces_) {
        Egg point = place;
        point.mapName = nameOf(place.mapId);
        if (!c.seen_places_.insert(place.id).second) continue;
        c.places_.push_back(std::move(point));
    }
    for (const auto& place : c.places_) {
        if (!seen.insert(place.id).second) continue;
        eggs.push_back(place);
    }
    // The areas in which the eggs appear.
    c.areas_.clear();
    ReadKiboAreas(runtime, c);
    for (const auto& area : c.areas_) {
        Egg egg = area;
        egg.active = false;
        if (!seen.insert(area.id).second) continue;
        eggs.push_back(egg);
    }
    std::sort(eggs.begin(), eggs.end(), [](const Egg& left, const Egg& right) {
        if (left.mapId != right.mapId) return left.mapId < right.mapId;
        return left.id < right.id;
    });
    c.eggs_ = std::move(eggs);
    // The name of every map is said out loud, so that a map the game does not
    // name is seen at once.
    {
        std::string list;
        for (const auto& entry : names) {
            if (!list.empty()) list += ", ";
            list += std::to_string(entry.first) + "=" + entry.second;
        }
        Note(c, "the maps of the game: " + list);
    }
    if (c.core && c.core->log) {
        const std::string detail = "MapMarkers: read " + std::to_string(c.eggs_.size()) +
            " kibo eggs";
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE, StringView(detail));
    }
}

    // The viewpoints of the map.
//
// A viewpoint is not a node of the big map: it is a row of the table of the
// map, and the row points at a kind of play.  The kinds of play that are
// viewpoints are the ones the game calls a viewpoint.
//
// The kind of play the row points at is asked for, and the row is left out
// when the kind of play is not the one of a viewpoint.  Game domain only.
constexpr std::int32_t kViewpointPlayable = 22;

void ReadViewpoints(const Runtime& runtime, Context& c) {
    auto* mapTable = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldmapTable");
    auto* playTable = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDPlayableTable");
    if (!mapTable || !playTable) return;
    const auto* allData = Static(runtime, mapTable, "GetAllData",
        {"System.Int32"}, "System.Collections.Generic.List<Azur.Gameplay.Table.TDWorldmap>");
    const auto* getPlay = Static(runtime, playTable, "GetData", {"System.Int32"});
    if (!allData || !getPlay) return;
    // The kinds of play that are viewpoints are told apart once.
    std::map<std::int32_t, bool> viewpoints;
    const auto isViewpoint = [&](std::int32_t playable) -> bool {
        const auto found = viewpoints.find(playable);
        if (found != viewpoints.end()) return found->second;
        std::int32_t key = playable;
        void* arguments[]{&key};
        Object* row{};
        bool result = false;
        if (Invoke(runtime, getPlay, nullptr, arguments, row) && row) {
            auto* rowClass = runtime.Functions().il2cpp_object_get_class(row);
            const auto* getType = runtime.FindMethodBySignature(rowClass, "get_type", {});
            std::int32_t type{};
            if (getType && StructValue(runtime, getType, row, type))
                result = type == kViewpointPlayable;
        }
        viewpoints.emplace(playable, result);
        return result;
    };
    for (const auto city : MapIds(runtime, c, nullptr)) {
        std::int32_t cityValue = city;
        void* arguments[]{&cityValue};
        Object* list{};
        if (!Invoke(runtime, allData, nullptr, arguments, list) || !list) continue;
        Root listRoot(runtime, list);
        const auto* countMethod = Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32");
        const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"},
            "Azur.Gameplay.Table.TDWorldmap");
        if (!countMethod || !item) continue;
        std::int32_t count{};
        if (!Value(runtime, countMethod, listRoot.get(), nullptr, count) || count <= 0) continue;
        for (std::int32_t index = 0; index < count; ++index) {
            std::int32_t at = index;
            void* element[]{&at};
            Object* row{};
            if (!Invoke(runtime, item, listRoot.get(), element, row) || !row) continue;
            auto* rowClass = runtime.Functions().il2cpp_object_get_class(row);
            const auto* getId = runtime.FindMethodBySignature(rowClass, "get_id", {});
            const auto* getExpand = runtime.FindMethodBySignature(rowClass, "get_expandId", {});
            const auto* getPosition = runtime.FindMethodBySignature(rowClass, "get_Position", {});
            if (!getId || !getExpand || !getPosition) continue;
            std::int32_t id{};
            std::int32_t expand{};
            Vector3 place{};
            if (!StructValue(runtime, getId, row, id)) continue;
            if (!StructValue(runtime, getExpand, row, expand)) continue;
            if (!expand || !isViewpoint(expand)) continue;
            if (!StructValue(runtime, getPosition, row, place)) continue;
            // The name of a viewpoint is put together by the plugin: the name
            // of the kind, and the number of the play the row points at.  The
            // game gives a viewpoint no name of its own.
            const std::string expandText = std::to_string(expand);
            const std::array<std::string_view, 1> nameParts{expandText};
            const std::string name = c.text.Format("kind.photo_name", "Photo spot {0}", nameParts);
            Marker marker;
            marker.kind = kPhotoKind;
            marker.id = id;
            marker.worldMapId = id;
            marker.mapId = city;
            marker.sceneId = city;
            marker.position = place;
            marker.hasPosition = true;
            marker.name = name;
            c.markers_.push_back(std::move(marker));
        }
    }
}

// The run goes on to the next object.
// The result of asking the game for a daily chest.
enum class DailyOpen {
    // The game was asked, and the answer of the server is waited for.
    Asked,
    // The chest is not there yet, or the game is not ready: it is asked again.
    Wait,
    // The game does not have the chest at all where the player stands.
    Missing,
};

// Whether the host of an interaction is the object of the world.
//
// The game keeps every thing the player can talk to, and every one of them
// has a host.  The host knows the number of the object of the world it is.
// The number is asked for, and the chest is never chosen by the place the
// player stands at.  Game domain only.
bool HostIsObject(const Runtime& runtime, Object* host, std::int32_t objectId, std::int32_t& found) {
    found = 0;
    if (!host) return false;
    bool valid = false;
    const auto* isValid = Member(runtime, host, "IsHostValid", {}, "System.Boolean");
    if (!isValid || !Value(runtime, isValid, host, nullptr, valid) || !valid) return false;
    const auto& api = runtime.Functions();
    // The way of an entity: the host gives the entity, and the entity knows
    // its number.
    Object* entity{};
    const auto* getEntity = Member(runtime, host, "GetWorldEntity", {},
        "Lens.Gameplay.Modules.BigWorld.WorldEntity");
    if (getEntity && Invoke(runtime, getEntity, host, nullptr, entity) && entity) {
        const auto* guid = Member(runtime, entity, "GetWorldGuid", {}, "System.Int32");
        if (guid && Value(runtime, guid, entity, nullptr, found) && found > 0)
            return found == objectId;
    }
    // The other way: the model of the host belongs to a unit of the world,
    // and the unit knows its number.
    Object* model{};
    auto* modelField = api.il2cpp_class_get_field_from_name(api.il2cpp_object_get_class(host), "m_Go");
    if (!modelField) return false;
    api.il2cpp_field_get_value(host, modelField, &model);
    if (!model) return false;
    auto* instanceClass = runtime.FindClassAnyImage("Azur.Gameplay.Units.World", "WorldInstance");
    const auto* component = Member(runtime, model, "GetComponentInParent",
        {"System.Type", "System.Boolean"}, "UnityEngine.Component");
    auto* instanceType = instanceClass ? api.il2cpp_type_get_object(api.il2cpp_class_get_type(instanceClass)) : nullptr;
    if (!component || !instanceType) return false;
    bool inactive = true;
    void* componentArguments[]{instanceType, &inactive};
    Object* instance{};
    if (!Invoke(runtime, component, model, componentArguments, instance) || !instance) return false;
    std::uint64_t unitId{};
    const auto* getUnitId = Member(runtime, instance, "get_worldUnitID", {}, "System.UInt64");
    if (!getUnitId || !Value(runtime, getUnitId, instance, nullptr, unitId)) return false;
    auto* worldClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getUnits = Static(runtime, worldClass, "get_worldUnitMgr", {},
        "Azur.Gameplay.Units.WorldUnitMgr");
    Object* units{};
    if (!getUnits || !Invoke(runtime, getUnits, nullptr, nullptr, units) || !units) return false;
    const auto* getUnit = Member(runtime, units, "GetWorldUnit", {"System.UInt64"},
        "Azur.Gameplay.Units.World.WorldUnit");
    void* unitArguments[]{&unitId};
    Object* unit{};
    if (!getUnit || !Invoke(runtime, getUnit, units, unitArguments, unit) || !unit) return false;
    const auto* getMapId = Member(runtime, unit, "get_WorldMapId", {}, "System.Int32");
    if (!getMapId || !Value(runtime, getMapId, unit, nullptr, found) || found <= 0) return false;
    return found == objectId;
}

// The game is asked for a daily chest.
//
// The chest is found among the things the game lets the player talk to by the
// number of the world, and nothing else: not by the place the player stands
// at, and not by the name of its action.  What is done then depends on the
// action the game gave the chest.
//
// The plain chest action carries no pickup of its own: the graph of the
// object binds a callback that is checked against a version, and that
// callback is what opens the chest.  Any other action is asked the way the
// key of the player asks it: the manager of the game takes the number of the
// interaction, and when it declines, the interaction is given the event the
// key sends.  Only an action that opens a chest is asked for: a chest can
// offer other things first, and those are left alone.  Every interaction
// that belongs to the object is said out loud, so that a chest the game names
// another way is seen at once.  Game domain only.
DailyOpen OpenDailyChest(const Runtime& runtime, std::int32_t objectId, std::string& detail) {
    detail.clear();
    auto* worldClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getter = Static(runtime, worldClass, "get_InteractMgr", {},
        "Azur.Gameplay.World.WorldInteract.WorldInteractManager");
    Object* manager{};
    if (!getter || !Invoke(runtime, getter, nullptr, nullptr, manager) || !manager) {
        detail = "the game has no manager of interactions";
        return DailyOpen::Missing;
    }
    const auto& api = runtime.Functions();
    auto* field = runtime.FindField(api.il2cpp_object_get_class(manager), "m_AllWorldInteracts");
    Object* dictionary{};
    if (field) api.il2cpp_field_get_value(manager, field, &dictionary);
    if (!dictionary) {
        detail = "the game has no list of things to talk to";
        return DailyOpen::Wait;
    }
    std::size_t total = 0, matches = 0;
    DailyOpen result = DailyOpen::Missing;
    std::string notes;
    ForEachIntObjectDictionary(runtime, dictionary, [&](std::int32_t key, Object* object) -> bool {
        ++total;
        Object* host{};
        const auto* getHost = Member(runtime, object, "get_Host", {},
            "Azur.Gameplay.World.WorldInteract.WorldInteractHost");
        std::int32_t found = 0;
        if (!getHost || !Invoke(runtime, getHost, object, nullptr, host) ||
            !HostIsObject(runtime, host, objectId, found)) return true;
        ++matches;
        Object* action{};
        const auto* getAction = Member(runtime, object, "GetAction", {},
            "Azur.Gameplay.World.WorldInteract.WorldInteractActionBase");
        if (getAction) Invoke(runtime, getAction, object, nullptr, action);
        const auto name = ClassName(runtime, action);
        const auto shortName = name.substr(name.rfind('.') + 1);
        bool enabled = false, canTrigger = false;
        const auto* isEnabled = Member(runtime, object, "get_IsEnabled", {}, "System.Boolean");
        const auto* can = Member(runtime, object, "get_CanTrigger", {}, "System.Boolean");
        if (isEnabled) Value(runtime, isEnabled, object, nullptr, enabled);
        if (can) Value(runtime, can, object, nullptr, canTrigger);
        std::int32_t sid = 0;
        const auto* getSid = Member(runtime, object, "GetSID", {}, "System.Int32");
        if (getSid) Value(runtime, getSid, object, nullptr, sid);
        notes += " [" + shortName + " key=" + std::to_string(key) + " model=" + ModelName(runtime, object) +
            " sid=" + std::to_string(sid) + " enabled=" + (enabled ? "1" : "0") +
            " canTrigger=" + (canTrigger ? "1" : "0") + "]";
        if (!action) return true;
        // A hint on the screen is not the chest.
        if (EndsWith(shortName, "ChestTipsAction")) return true;
        // The chest offers something else to talk to: a guide, a voice to
        // find, a fight.  The way to open it is not listed yet, and nothing
        // else of the chest is asked for.
        if (!IsDailyOpenAction(shortName)) {
            notes += " left alone";
            result = DailyOpen::Wait;
            return true;
        }
        if (shortName == kDailyOpenActions[0]) {
            bool bound = false;
            const auto* hasAction = Member(runtime, object, "get_HasInteractionAction", {}, "System.Boolean");
            if (!hasAction || !Value(runtime, hasAction, object, nullptr, bound) || !bound) {
                // The graph of the object did not bind its callback yet.
                result = DailyOpen::Wait;
                return false;
            }
            std::int32_t process = 0, version = 0;
            if (!ReadInt(runtime, action, "m_InteractAnimProcessID", process) ||
                !ReadInt(runtime, action, "m_InteractionActionVersion", version)) {
                result = DailyOpen::Missing;
                return false;
            }
            // The game is busy with the animation of this chest already.
            if (process != -1) {
                result = DailyOpen::Wait;
                return false;
            }
            const auto* invoke = Member(runtime, action, "InvokeInteractionAction", {"System.Int32"},
                "System.Void");
            void* invokeArguments[]{&version};
            Object* ignored{};
            if (!invoke || !Invoke(runtime, invoke, action, invokeArguments, ignored)) {
                result = DailyOpen::Wait;
                return false;
            }
            notes += " asked by the callback of the graph, version " + std::to_string(version);
            result = DailyOpen::Asked;
            return false;
        }
        // Another action that opens a chest: the manager of the game takes
        // the number of the interaction, the way it does when the key is
        // pressed.
        bool accepted = false;
        const auto* trigger = Member(runtime, manager, "TryTriggerButtonClick", {"System.Int32"},
            "System.Boolean");
        void* triggerArguments[]{&sid};
        if (enabled && trigger && Value(runtime, trigger, manager, triggerArguments, accepted) && accepted) {
            notes += " asked by the button of the manager";
            result = DailyOpen::Asked;
            return false;
        }
        // The manager declined: the interaction is given the event the key
        // of the player sends.
        const auto* click = Member(runtime, object, "TriggerInteractEvt",
            {"Azur.Gameplay.World.WorldInteract.WorldInteractActionInvoker.InteractReason"}, "System.Void");
        if (click) {
            const auto reason = ButtonReason(runtime, click);
            void* clickArguments[]{const_cast<std::int32_t*>(&reason)};
            Object* ignored{};
            if (reason && Invoke(runtime, click, object, clickArguments, ignored)) {
                notes += " asked by the event of the key";
                result = DailyOpen::Asked;
                return false;
            }
        }
        notes += " the game declined";
        result = DailyOpen::Wait;
        return false;
    });
    detail = "the game knows " + std::to_string(total) + " things to talk to, " +
        std::to_string(matches) + " of them are the object" + notes;
    return result;
}

// What stands at the place of a daily chest.
enum class DailyThere {
    // A chest of the day stands there, and its number is known.
    Chest,
    // A mimic stands there: it is a fight, not a chest.
    Mimic,
    // The server says the place is done for the day.
    Done,
    // The server says nothing stands at the place for this round.
    Empty,
    // Nothing is known yet: the chest may still be made.
    Wait,
};

// Makes the rest of the run walk the chests the map service lists, now that
// the player is in the map they stand in.
//
// The map service lists every chest of a map once it lists any of them.  When
// it lists the chests of this map, the places of the map that have no chest
// need not be walked, and the rest of the run is the chests it lists.  The
// item the run is on is kept, and it becomes the chest of its place when one
// stands there.  Says whether the map service lists the chests of the map.
// Game domain only.
bool RebuildDailyQueue(const Runtime& runtime, Context& c, std::int32_t world) {
    Object* map = MapService(runtime);
    if (!map) return false;
    std::vector<Pickup> items;
    std::set<std::int32_t> objects;
    for (const auto& object : ListedDailyObjects(runtime, c, map)) {
        if (object.mapId != world || object.type == kMimicObjectType) continue;
        bool complete{}, active{};
        const bool known = ServerState(runtime, map, object.id, complete, active);
        if (known && complete) continue;
        if (!objects.insert(object.id).second) continue;
        Pickup item;
        item.placeId = object.placeId;
        item.objectId = object.id;
        item.objectType = object.type;
        item.mapId = world;
        item.position = object.position;
        item.isDaily = true;
        items.push_back(item);
    }
    std::vector<Pickup> queue;
    std::set<std::pair<std::int32_t, std::int32_t>> queued;
    const auto index = c.pickupRunIndex.load();
    const Pickup* current = index >= 0 && static_cast<std::size_t>(index) < c.pickupQueue_.size()
        ? &c.pickupQueue_[static_cast<std::size_t>(index)] : nullptr;
    if (current && current->isDaily && current->mapId == world) {
        auto resolved = *current;
        if (resolved.objectId == 0) {
            for (const auto& item : items) {
                if (item.placeId == resolved.placeId) {
                    resolved = item;
                    break;
                }
            }
        }
        if (resolved.objectId != 0) {
            queue.push_back(std::move(resolved));
            queued.emplace(queue.back().mapId, queue.back().objectId);
        }
    }
    for (const auto& item : items) {
        if (queued.emplace(item.mapId, item.objectId).second) queue.push_back(item);
    }
    // Keep only the not-yet-walked entries for the other maps.
    for (auto late = index + 1; late >= 0 && static_cast<std::size_t>(late) < c.pickupQueue_.size(); ++late) {
        const auto& item = c.pickupQueue_[static_cast<std::size_t>(late)];
        if (item.mapId == world || !queued.emplace(item.mapId, item.objectId).second) continue;
        queue.push_back(item);
    }
    Note(c, "the map service lists " + std::to_string(items.size()) +
        " daily chests of the map " + std::to_string(world) +
        " that are not opened: the rest of the places of the map are not walked");
    c.pickupQueue_ = std::move(queue);
    c.pickupRunIndex.store(0);
    // The map lists no chest left to open, so the run has nothing to walk.
    if (c.pickupQueue_.empty()) {
        c.pickupRunActive.store(false);
        c.pickupStep_ = PickupStep::Idle;
    }
    c.pickupDailyListKnown_ = true;
    c.pickupRunTotal.store(static_cast<std::int32_t>(c.pickupQueue_.size()));
    return true;
}

// Looks what the game made of the place of a daily chest.
//
// The map service does not list the chests of a map at once: a map that was
// just entered looks empty.  So the player is put at the place, and the place
// is looked at again and again until a chest is listed where the place is or
// the map service lists the chests of the map and none is here.  The chest is
// found by where it stands, never by the place the player stands at alone.
// Game domain only.
DailyThere LookForDailyChest(const Runtime& runtime, Context& c, Object* map, Pickup& pickup,
    std::string& detail) {
    detail.clear();
    const auto world = CurrentWorldId(runtime);
    std::size_t made = 0;
    bool found = false;
    DailyObject live;
    for (const auto& object : ListedDailyObjects(runtime, c, map)) {
        ++made;
        if (object.mapId != world) continue;
        const double dx = object.position.x - pickup.position.x;
        const double dy = object.position.y - pickup.position.y;
        const double dz = object.position.z - pickup.position.z;
        if (dx * dx + dy * dy + dz * dz > kDailyPlaceRadius * kDailyPlaceRadius) continue;
        found = true;
        live = object;
    }
    // What the server says of the object.  The server knows a daily chest by
    // the number of its object, not by the number of its place.
    bool complete{}, active{};
    const bool known = found && ServerState(runtime, map, live.id, complete, active);
    const auto server = std::string(found ? "the server " : "") +
        (known ? std::string("knows the chest, it is ") + (active ? "there" : "not there") + ", " +
                (complete ? "opened" : "not opened")
            : std::string());
    if (found) {
        if (live.type == kMimicObjectType) {
            detail = "a mimic stands at the place, the object " + std::to_string(live.id) + ", " + server;
            return DailyThere::Mimic;
        }
        if (known && complete) {
            detail = "the chest of the place is opened already, the object " + std::to_string(live.id) +
                ", " + server;
            return DailyThere::Done;
        }
        pickup.objectId = live.id;
        pickup.objectType = live.type;
        pickup.position = live.position;
        detail = "a chest of the kind " + std::to_string(live.type) + " stands at the place, the object " +
            std::to_string(live.id) + ", " + server;
        return DailyThere::Chest;
    }
    if (c.pickupDailyListKnown_) {
        detail = "the map service lists the chests of the map, and none stands at the place";
        return DailyThere::Empty;
    }
    detail = "nothing stands at the place yet; the map service lists " + std::to_string(made) +
        " daily objects of the chest kinds";
    return DailyThere::Wait;
}

// Says what the game made at the places, of the kinds a daily chest can be.
//
// Every object is named with the place the game says it stands at and with
// what the server says of the object itself, as opposed to its place.  A
// chest the run does not find is seen this way.  Game domain only.

// The first target of a new run must not inherit retries or a map change
// from a run the player stopped early.
void ResetPickupStep(Context& c) {
    c.pickupStep_ = PickupStep::Moving;
    c.pickupMoveAsked_ = false;
    c.pickupMapAsked_ = false;
    c.pickupMapChanged_ = false;
    c.pickupPickedAsked_ = false;
    c.pickupDailyAsked_ = false;
    c.pickupDailySince_ = 0.0;
    c.pickupDailyLook_ = 0.0;
    c.pickupDailyDeadline_ = 0.0;
    c.pickupDailyAsks_ = 0;
    c.pickupTimer_ = 0.0;
    c.pickupTries_ = 0;
}

void NextPickup(Context& c) {
    c.pickupRunIndex.fetch_add(1);
    ResetPickupStep(c);
}

// Whether the player stands at the place.
//
// Where the player stands.
bool PlayerPlace(Context& c, Vector3& out);

// The player is asked to go to the object, and the game answers that on its
// own tick.  The place of the player is read to know that it happened.
bool PlayerAt(Context& c, const Vector3& place) {
    Vector3 where{};
    if (!PlayerPlace(c, where)) return false;
    return Distance(where, place) < 25.0;
}

// Where the player stands.
bool PlayerPlace(Context& c, Vector3& out) {
    if (!c.player || !c.player->snapshot) return false;
    CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
    if (!Succeeded(c.player->snapshot(c.player->user, &snapshot))) return false;
    out = Vector3{static_cast<float>(snapshot.position[0]),
                  static_cast<float>(snapshot.position[1]),
                  static_cast<float>(snapshot.position[2])};
    return true;
}

// The run that picks the things up.
//
// The run walks the things one after another: it takes the player to the
// object, asks the game to pick it up, and reads the answer of the game from
// the world.  When the object is gone, the run goes on to the next one.
void RunPickup(const Runtime& runtime, cabbird::plugins::native::Runtime& native, Context& c) {
    if (!c.pickupRunActive.load()) return;
    const auto now = static_cast<double>(GetTickCount64()) / 1000.0;
    const auto index = c.pickupRunIndex.load();
    if (index < 0 || static_cast<std::size_t>(index) >= c.pickupQueue_.size()) {
        c.pickupRunActive.store(false);
        c.pickupStep_ = PickupStep::Idle;
        // The chests that were opened do not stand in the world any more, so
        // the map is read again, once, when something was taken. A run that
        // found nothing to walk is not repeated.
        if (c.pickupRunPicked.load() > 0)
            c.command.store(static_cast<std::int32_t>(Command::Scan));
        return;
    }
    // The item is changed while it is walked: a daily chest learns the number
    // of its object and the place it stands at when the player is there.
    Pickup& pickup = c.pickupQueue_[static_cast<std::size_t>(index)];
    Object* map = MapService(runtime);
    if (!map) return;
    // Every step of the run is said out loud, so that a game that stops
    // moving says where it stopped.  A daily chest is named by its place,
    // because it has no object until the player is at the place.
    const auto say = [&](std::string_view text) {
        if (!c.core || !c.core->log) return;
        const std::string detail = "MapMarkers: the run of the pickups, the object " +
            std::to_string(pickup.isDaily ? pickup.placeId : pickup.objectId) + " of the kind " +
            std::to_string(pickup.objectType) + " (idx " + std::to_string(index) + "/" +
            std::to_string(c.pickupQueue_.size()) + ", map " + std::to_string(pickup.mapId) +
            ", step " + std::to_string((int)c.pickupStep_) + "): " + std::string(text);
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE, StringView(detail));
    };

    switch (static_cast<PickupStep>(c.pickupStep_)) {
        case PickupStep::Idle:
        case PickupStep::Moving: {
            const auto world = CurrentWorldId(runtime);
            if (!world) {
                // The game does not say which map it is in.  That happens
                // while the game is loading a map, so the run waits.
                if (now - c.pickupTimer_ > kPickupMapWait) {
                    c.pickupRunSkipped.fetch_add(1);
                    say("the game does not say which map the player is in");
                    NextPickup(c);
                }
                return;
            }
            if (pickup.mapId && pickup.mapId != world) {
                // The object is in another map.  The game is asked to load
                // that map, and the player is put at the object when the map
                // is there.
                if (!c.pickupMapAsked_) {
                    c.pickupMapAsked_ = true;
                    c.pickupMapChanged_ = true;
                    c.pickupTimer_ = now;
                    SwitchMap(runtime, pickup.mapId);
                    say("the game is asked to load the map " + std::to_string(pickup.mapId));
                    return;
                }
                if (now - c.pickupTimer_ > kPickupMapWait) {
                    // The map did not change.  The object is left for later.
                    c.pickupRunSkipped.fetch_add(1);
                    say("the map did not change");
                    NextPickup(c);
                    return;
                }
                return;
            }
            if (c.pickupMapChanged_) {
                // The map was just loaded.  The game needs a moment before
                // the player can be put down in it.
                if (!WorldReady(runtime)) {
                    if (now - c.pickupTimer_ > kPickupMapWait) {
                        c.pickupRunSkipped.fetch_add(1);
                        say("the map is not ready");
                        NextPickup(c);
                    }
                    return;
                }
                c.pickupMapChanged_ = false;
                c.pickupTimer_ = now;
                // A map just entered lists its daily chests from now on.  The
                // rest of the run is made anew of the chests it lists, and the
                // item is read again on the next step.
                // A run of one chest is that chest alone, so nothing is added.
                if (pickup.isDaily && c.pickupRunAll.load()) {
                    RebuildDailyQueue(runtime, c, world);
                    return;
                }
            }
            // The map is the one the player is in.  The player is put at the
            // object, the way the game puts the player down itself, and it is
            // put there again and again while the object is picked up: the
            // game looks at where the player is when it asks whether the
            // object can be taken.
            if (!c.pickupMoveAsked_) {
                c.pickupMoveAsked_ = true;
                c.pickupTimer_ = now;
                c.pickupHoldTimer_ = now;
                say("the player is asked to go there");
            }
            if (now - c.pickupHoldTimer_ >= 0.18) {
                c.pickupHoldTimer_ = now;
                PutPlayerAt(runtime, pickup.position);
            }
            // The player is at the object when the game says so.
            if (PlayerAt(c, pickup.position)) {
                // The game needs a moment before it will take the object.
                if (now - c.pickupTimer_ < 0.45) return;
                c.pickupStep_ = PickupStep::Picking;
                say("the player is there");
                return;
            }
            if (now - c.pickupTimer_ > kPickupArriveWait) {
                c.pickupStep_ = PickupStep::Picking;
                say("the player did not arrive in time");
            }
            return;
        }
        case PickupStep::Picking: {
            if (pickup.isDaily && !c.pickupDailyAsked_ && pickup.objectId == 0) {
                // The player is at the place of a daily chest, and the chest is
                // not made yet.  The player is kept at the place, because the
                // game makes the chest only while the player is near it, and
                // the place is looked at again and again.
                if (c.pickupDailySince_ == 0.0) {
                    c.pickupDailySince_ = now;
                    c.pickupDailyLook_ = now;
                    say("the player is at the place, the chest is waited for");
                }
                if (now - c.pickupHoldTimer_ >= 0.18) {
                    c.pickupHoldTimer_ = now;
                    PutPlayerAt(runtime, pickup.position);
                }
                if (now - c.pickupDailyLook_ < kDailySpawnPoll) return;
                c.pickupDailyLook_ = now;
                // The map service did not list the chests of the map when the
                // run began.  It may list them now that the player is in the
                // map, and then the places with no chest need not be walked.
                if (c.pickupRunAll.load() && !c.pickupDailyListKnown_ &&
                    RebuildDailyQueue(runtime, c, CurrentWorldId(runtime))) {
                    // The queue was made anew: the item is read again.
                    return;
                }
                std::string detail;
                const auto there = LookForDailyChest(runtime, c, map, pickup, detail);
                const auto waited = std::to_string(now - c.pickupDailySince_);
                if (there == DailyThere::Wait) {
                    if (now - c.pickupDailySince_ > kDailySpawnWait) {
                        c.pickupRunSkipped.fetch_add(1);
                        say("nothing was made at the place in " + waited + " s, " + detail);
                        NextPickup(c);
                    }
                    return;
                }
                if (there != DailyThere::Chest) {
                    // A mimic, a chest that is opened already, or a place
                    // with nothing this round: the place is left alone.
                    c.pickupRunSkipped.fetch_add(1);
                    say(detail + ", after " + waited + " s");
                    NextPickup(c);
                    return;
                }
                // The chest is there: it is asked for now.
                c.pickupTimer_ = now;
                say(detail + ", made after " + waited + " s");
            }
            if (c.pickupPickedAsked_) return;
            c.pickupPickedAsked_ = true;
            c.pickupTimer_ = now;
            // Whether the object is still there is said out loud before the
            // game is asked to take it: an object that was already taken is
            // not a pickup, and the run must not count it as one.
            bool wasActive{};
            c.pickupWasComplete_ = ObjectTaken(runtime, map, pickup.objectId, wasActive);
            if (pickup.isEgg && c.pickupWasComplete_) {
                c.pickupRunSkipped.fetch_add(1);
                say("the egg was already taken");
                NextPickup(c);
                return;
            }
            // A chest is opened the way the game opens it when the player
            // presses the key: the button of the game is pressed for it.
            // The game keeps every object the player can interact with in one
            // list, and the chest is found there by the number the world gives
            // it.
            std::int32_t sid = 0;
            ChestPress press = ChestPress::Unavailable;
            if (pickup.isEgg) {
                press = StartPickupNative(native, c, pickup.objectId, pickup.spawnerId,
                        pickup.position, pickup.mapId, false) ? ChestPress::Pressed : ChestPress::Refused;
            } else if (pickup.isDaily) {
                // A daily chest is asked for by its number.  Only the action
                // that opens the chest is asked for, and the map service of the
                // game is never asked, because that way takes the chest away
                // whether the server gives a reward or not.  The things in the
                // bag are counted before the first ask, so that the reward of
                // the chest can be seen.
                c.pickupDailyAsked_ = false;
                if (c.pickupDailyAsks_ == 0) BagFingerprint(runtime, c.pickupBag_);
                if (c.pickupDailyDeadline_ == 0.0) c.pickupDailyDeadline_ = now + kDailyOpenWait;
                std::string detail;
                const DailyOpen open = OpenDailyChest(runtime, pickup.objectId, detail);
                say(detail);
                if (open == DailyOpen::Asked) {
                    c.pickupDailyAsked_ = true;
                    ++c.pickupDailyAsks_;
                    c.pickupTries_ = 0;
                    press = ChestPress::Pressed;
                    say("the game was asked to open the chest, the " + std::to_string(c.pickupDailyAsks_) +
                        ". time, the answer of the server is waited for");
                } else if (open == DailyOpen::Wait) {
                    press = ChestPress::Refused;
                    say("the game is not ready for the chest yet, it is asked again");
                } else {
                    press = ChestPress::NotNearThePlayer;
                }
            } else {
                // The things in the bag are counted before the chest is
                // opened, so that the reward of the chest can be seen.
                c.pickupButtonOpened_ = false;
                BagFingerprint(runtime, c.pickupBag_);
                Vector3 player{};
                    {
                        CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
                        if (c.player && c.player->snapshot &&
                            Succeeded(c.player->snapshot(c.player->user, &snapshot))) {
                            player = Vector3{static_cast<float>(snapshot.position[0]),
                                static_cast<float>(snapshot.position[1]),
                                static_cast<float>(snapshot.position[2])};
                        } else {
                            player = pickup.position;
                        }
                    }
                    say("the chest before it was opened: " +
                        ServerStateText(runtime, map, pickup.objectId) + ", " +
                        InteractOptionsText(runtime, pickup.objectId, pickup.mapId));
                    // The chest is opened the way the game opens it when the
                    // player presses the key: the button of the game is
                    // pressed for the chest that stands near the player.
                    press = PressChestButton(runtime, c, player, sid);
                    if (press == ChestPress::Pressed) {
                        c.pickupButtonOpened_ = true;
                        say("the button of the game was pressed, the sid is " + std::to_string(sid));
                    } else {
                        // The other way the game opens a chest: the map
                        // service of the game is asked, the same way the game
                        // asks it for itself, with the native reply inbox.
                        if (StartPickupNative(native, c, pickup.objectId, pickup.spawnerId,
                                pickup.position, pickup.mapId, true)) {
                            press = ChestPress::Pressed;
                            say("the game was asked to open the chest through the map service");
                        } else {
                            say("the game did not open the chest through the map service");
                        }
                    }
            }
            switch (press) {
                case ChestPress::Pressed:
                    if (pickup.isEgg) say("the game was asked to pick the object up");
                    break;
                case ChestPress::NotNearThePlayer:
                    if (!pickup.isDaily)
                        say(std::string("there is no chest near the player, ") +
                            "the game says: " + ObjectDebugInfo(runtime, map, pickup.objectId));
                    else
                        say("the game does not have the chest where the player stands, the game says: " +
                            ObjectDebugInfo(runtime, map, pickup.objectId));
                    break;
                case ChestPress::Refused:
                    if (pickup.isEgg) say("the egg pickup could not be started");
                    else if (!pickup.isDaily) say("the game did not open the chest");
                    break;
                case ChestPress::Unavailable:
                    say("the button of the game is not there");
                    break;
            }
            c.pickupStep_ = PickupStep::Checking;
            return;
        }
        case PickupStep::Checking: {
            // The way to open a daily chest is looked for once a second while
            // it is not listed, and the answer of the server is waited for
            // longer once the chest was asked for.
            double wait = kPickupAnswerWait;
            if (pickup.isDaily) wait = c.pickupDailyAsked_ ? kDailyAnswerWait : kDailyLookAgain;
            if (now - c.pickupTimer_ < wait) return;
            // The game keeps the state of the objects of the world up to date
            // by the place of the player: the player is put at the object
            // again while the answer is waited for, so that the game tells
            // the truth about the object.
            if (now - c.pickupHoldTimer_ >= 0.18) {
                c.pickupHoldTimer_ = now;
                PutPlayerAt(runtime, pickup.position);
            }
            bool active{};
            const bool complete = ObjectTaken(runtime, map, pickup.objectId, active);
            const bool local = ObjectActive(runtime, map, pickup.objectId);
            // A chest is taken when the reward of it arrives: the bag of the
            // player grows.  The world takes the chest away as soon as the
            // game begins to open it, whether the server gave the reward or
            // not, so the bag is the truth about the reward.
            if (pickup.isDaily) {
                // The answer of the server is the truth about a daily chest:
                // it says the chest is opened, or it says nothing.  The bag
                // is counted beside it, so that the reward is seen.
                Bag after;
                BagFingerprint(runtime, after);
                const std::int32_t grew = after.total - c.pickupBag_.total;
                bool serverComplete{};
                bool serverActive{};
                // The server is asked by the number of the object alone: the
                // number of the place is the number of something else to it.
                const bool known = ServerState(runtime, map, pickup.objectId, serverComplete, serverActive);
                const auto bag = "the bag holds " + std::to_string(after.total) + " things of " +
                    std::to_string(after.kinds) + " kinds, it is " + std::to_string(grew) +
                    " more than before";
                if (known && serverComplete) {
                    if (c.pickupWasComplete_) {
                        // The chest was opened before this run asked for it.
                        c.pickupRunSkipped.fetch_add(1);
                        say("the chest was already opened before the run asked for it");
                    } else {
                        c.pickupRunPicked.fetch_add(1);
                        say("the server says the chest is opened, " + bag +
                            (grew > 0 ? "" : ", and the reward is not seen in the bag"));
                    }
                    NextPickup(c);
                    return;
                }
                if (!c.pickupDailyAsked_) {
                    // The game did not take the chest, or the way to open it
                    // is not listed yet.  It is asked again a moment later,
                    // and the run gives up when the game keeps saying no.
                    if (now < c.pickupDailyDeadline_) {
                        c.pickupTimer_ = now;
                        c.pickupStep_ = PickupStep::Picking;
                        c.pickupPickedAsked_ = false;
                        say(std::string("the game did not take the chest yet, the world says it is ") +
                            (local ? "there" : "not there") + ", the server says it is " +
                            (serverActive ? "there" : "not there") + ", the game is asked again");
                        return;
                    }
                    c.pickupRunSkipped.fetch_add(1);
                    say(std::string("the game did not take the chest, the world says it is ") +
                        (local ? "there" : "not there") + ", the server says it is " +
                        (serverActive ? "there" : "not there") + ", after " + std::to_string(kDailyOpenWait) +
                        " s");
                    NextPickup(c);
                    return;
                }
                // The game was asked, and the server has not answered yet.
                // The chest is not taken: it is waited for a moment, and when
                // the chest still stands and the server still says it is not
                // opened, the chest is asked for again, the way the player
                // presses the key again.
                if (local && c.pickupDailyAsks_ < kDailyAsks && now < c.pickupDailyDeadline_) {
                    c.pickupDailyAsked_ = false;
                    c.pickupStep_ = PickupStep::Picking;
                    c.pickupPickedAsked_ = false;
                    say("the server has not answered yet, " + bag + ", the chest still stands, it is asked again");
                    return;
                }
                if (++c.pickupTries_ < kPickupAnswers && now < c.pickupDailyDeadline_) {
                    c.pickupTimer_ = now;
                    say("the server has not answered yet, " + bag + ", the world says the chest is " +
                        (local ? "there" : "not there"));
                    return;
                }
                c.pickupRunSkipped.fetch_add(1);
                say("the server did not confirm the chest, the chest was asked for " +
                    std::to_string(c.pickupDailyAsks_) + " times, " + bag);
                NextPickup(c);
                return;
            }
            if (!pickup.isEgg) {
                // A chest opened with the in-world interaction button does not
                // use the native reply inbox. Its reward is the independent
                // success signal for that path.
                Bag after;
                BagFingerprint(runtime, after);
                const std::int32_t grew = after.total - c.pickupBag_.total;
                const bool nativeReply = !c.pickupButtonOpened_ &&
                    c.pickupReplyObjectId == pickup.objectId;
                if (grew > 0 || (!nativeReply && (complete || !local))) {
                    c.pickupRunPicked.fetch_add(1);
                    say(grew > 0 ? "the chest reward arrived, the bag grew by " + std::to_string(grew)
                        : "the chest interaction completed and the chest left the world");
                    NextPickup(c);
                    return;
                }
                // If the native map-service path was used, its reply inbox is
                // the authoritative answer for this request.
                std::int32_t answer = 0;
                std::string detail;
                const bool answered = nativeReply && ReadPickupCode(native, c, answer, detail);
                if (!nativeReply) {
                    c.pickupRunSkipped.fetch_add(1);
                    say("the chest interaction did not produce a reward or a world-state change");
                    NextPickup(c);
                    return;
                }
                if (answered && answer == 0) {
                    // The server was pleased, and the chest gave its reward.
                    c.pickupRunPicked.fetch_add(1);
                    say("the chest was opened, the server gave: " +
                        (detail.empty() ? std::string("nothing it says of") : detail) +
                        ", the bag holds " + std::to_string(after.total) + " things of " +
                        std::to_string(after.kinds) + " kinds, it is " + std::to_string(grew) +
                        " more than before");
                    NextPickup(c);
                    return;
                }
                if (answered && answer != -999 && answer != -998 &&
                    answer != std::numeric_limits<std::int32_t>::min()) {
                    // The server said no, and it says why.
                    c.pickupRunSkipped.fetch_add(1);
                    say("the server refused the chest with the code " + std::to_string(answer) +
                        ", it said: " + detail);
                    NextPickup(c);
                    return;
                }
                // The server has not answered yet.  The answer is waited for,
                // and the game is not asked again, because the game counts the
                // times a chest is asked for.
                if (++c.pickupTries_ < kPickupAnswers) {
                    c.pickupTimer_ = now;
                    say("the server has not answered yet, the bag holds " +
                        std::to_string(after.total) + " things, the answer is waited for");
                    return;
                }
                c.pickupRunSkipped.fetch_add(1);
                say("the server did not answer, the bag holds " + std::to_string(after.total) +
                    " things of " + std::to_string(after.kinds) + " kinds");
                NextPickup(c);
                return;
            }
            if (complete) {
                c.pickupRunPicked.fetch_add(1);
                say("the object is taken");
                NextPickup(c);
                return;
            }
            if (!active && pickup.isEgg) {
                // An egg can vanish from the world, and the run leaves such
                // an egg alone.  A chest stands in its place until it is
                // opened, so a chest that the server does not know is still
                // asked for.
                c.pickupRunSkipped.fetch_add(1);
                say("the egg is not in the world any more");
                NextPickup(c);
                return;
            }
            // The game did not take the object.  The game is asked again a
            // moment later, and the run gives up when the game keeps saying
            // no.
            if (++c.pickupTries_ < kPickupTries) {
                c.pickupTimer_ = now;
                c.pickupStep_ = PickupStep::Picking;
                c.pickupPickedAsked_ = false;
                say(std::string("the game did not take the object, the world says it is ") +
                    (local ? "there" : "not there") + ", the server says it is " +
                    (active ? "there" : "not there") + ", the game is asked again");
                return;
            }
            c.pickupRunSkipped.fetch_add(1);
            say(std::string("the game did not take the object, the world says it is ") +
                (local ? "there" : "not there") + ", the server says it is " +
                (active ? "there" : "not there"));
            NextPickup(c);
            return;
        }
    }
}

// Read one list of markers.
// Read the whole node set of the map.
//
// The manager holds the nodes of the map in one dictionary, and the key of a
// node is the kind of node it is. That is the same division the map itself
// shows, so the kinds here are the kinds the player sees.
//
// One call reads at most kNodeBudget nodes and then gives the frame back. The
// cursor in the context says where the next call goes on: a managed list may
// not be held across a frame, so the list is asked for again and the cursor
// walks over it. Returns true when every node of the map was read.
bool ReadNodes(const Runtime& runtime, Context& c, Object* manager, std::int32_t mapId,
    std::set<std::tuple<std::int32_t, std::int32_t, std::int32_t>>& seenNodes) {
    auto* managerClass = const_cast<Class*>(runtime.Functions().il2cpp_object_get_class(manager));
    const auto* getDic = managerClass
        ? runtime.FindMethodBySignature(managerClass, "GetMapNodeDic", {"System.Int32", "System.Boolean"}) : nullptr;
    if (!getDic) {
        c.detail_ = "the map nodes are unavailable";
        c.nodeCursorKind_ = kSievingFirst;
        c.nodeCursorIndex_ = 0;
        return true;
    }
    std::int32_t budget = kNodeBudget;
    // The list with every node is the one the game gives when it is asked for
    // the nodes that are not finished yet. The other list holds only the nodes
    // the game has loaded, so it is not read.
    {
        auto id = mapId;
        bool all = false;
        void* args[]{&id, &all};
        Object* dictionary{};
        if (!Invoke(runtime, getDic, manager, args, dictionary) || !dictionary) {
            c.nodeCursorKind_ = kSievingFirst;
            c.nodeCursorIndex_ = 0;
            return true;
        }
        Root dictionaryRoot(runtime, dictionary);
            // The dictionary is keyed by the kind of node. Its indexer is used
            // instead of its enumerator, because a key that is not in the
            // dictionary simply answers with nothing.
            const auto* getItem = Member(runtime, dictionaryRoot.get(), "get_Item",
                {"Azur.Gameplay.MapManager.mapSievingType"},
                "System.Collections.Generic.List<Lens.Gameplay.UI.MapNodeBase>");
            const auto* getItemInt = getItem ? nullptr : Member(runtime, dictionaryRoot.get(), "get_Item",
                {"System.Int32"}, "System.Collections.Generic.List<Lens.Gameplay.UI.MapNodeBase>");
            const auto* indexer = getItem ? getItem : getItemInt;
            std::snprintf(c.step_, sizeof(c.step_), "indexer:%s", indexer ? (getItem ? "enum" : "int") : "none");
            if (!indexer) {
                c.nodeCursorKind_ = kSievingFirst;
                c.nodeCursorIndex_ = 0;
                return true;
            }
            // The kind of node every kind of the dictionary holds.
            // The dictionary is keyed by the kind the game files the nodes
            // under, and every node carries the kind of node it is.  Every
            // kind of the dictionary is read, and the nodes are told apart by
            // the kind they carry, so that the list of the game is the list
            // here as well.
            for (std::int32_t sieving = kSievingFirst; sieving <= kSievingLast; ++sieving) {
                // The kinds before the cursor were walked by an earlier frame.
                if (sieving < c.nodeCursorKind_) continue;
                std::snprintf(c.step_, sizeof(c.step_), "kind %d", sieving);
                auto kind = sieving;
                void* keyArgs[]{&kind};
                Object* list{};
                if (!Invoke(runtime, indexer, dictionaryRoot.get(), keyArgs, list) || !list) {
                    // A kind the dictionary does not hold is skipped whole.
                    c.nodeCursorIndex_ = 0;
                    continue;
                }
                std::snprintf(c.step_, sizeof(c.step_), "count %d", sieving);
                Root listRoot(runtime, list);
                const auto* countMethod = Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32");
                std::int32_t count{};
                if (!countMethod || !Value(runtime, countMethod, listRoot.get(), nullptr, count) || count <= 0) {
                    c.nodeCursorIndex_ = 0;
                    continue;
                }
                const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"},
                    "Lens.Gameplay.UI.MapNodeBase");
                if (!item) {
                    c.nodeCursorIndex_ = 0;
                    continue;
                }
                // Every kind is read, so the markers of the map can be told
                // apart by their names and their icons. The walk goes on where
                // the frame before stopped, and it stops when the budget of
                // this frame is spent.
                for (std::int32_t index = c.nodeCursorIndex_; index < count; ++index) {
                    if (budget <= 0) {
                        c.nodeCursorKind_ = sieving;
                        c.nodeCursorIndex_ = index;
                        return false;
                    }
                    --budget;
                    std::snprintf(c.step_, sizeof(c.step_), "node %d", sieving);
                    Object* node{};
                    void* indexArgs[]{&index};
                    // The node is an object, so the call itself hands it over.
                    // A value would have to be unpacked, and an object must
                    // not be.
                    if (!Invoke(runtime, item, listRoot.get(), indexArgs, node) || !node) continue;
                    std::snprintf(c.step_, sizeof(c.step_), "fields %d", sieving);
                    Marker marker;
                    marker.mapId = mapId;
                    // One node, under the guard. A node that faults is left
                    // out, and the rest of the list is still read.
                    if (!ReadNodeGuarded(runtime, node, marker, c.worldId_.load())) continue;
                    // The game files a node under more than one kind, so the
                    // same node is read more than once.  It is kept once.
                    const auto identity = std::tuple<std::int32_t, std::int32_t, std::int32_t>{
                        mapId, marker.id, marker.type};
                    if (!seenNodes.insert(identity).second) continue;
                    // Some nodes of the map know the live page of the big
                    // map, and the page holds the panel of the explorations.
                    if (!c.pageBigMapHandle_) {
                        const auto& api = runtime.Functions();
                        for (const auto* fieldName : {"_pageBigMap", "m_pageBigMap",
                                 "pageBigMap", "page"}) {
                            auto* field = runtime.FindField(api.il2cpp_object_get_class(node),
                                fieldName);
                            if (!field) continue;
                            Object* held{};
                            api.il2cpp_field_get_value(node, field, &held);
                            if (!held) continue;
                            const auto name = runtime.TypeName(api.il2cpp_class_get_type(
                                api.il2cpp_object_get_class(held)));
                            if (name == "Lens.Gameplay.UI.PageBigMap") {
                                KeepPage(runtime, held, c.pageBigMapHandle_);
                                break;
                            }
                        }
                    }
                    // The marker is grouped by the kind of node it is: that is
                    // the kind the game gives the node itself.
                    marker.kind = marker.type;
                    c.markers_.push_back(std::move(marker));
                }
                c.nodeCursorIndex_ = 0;
            }
    }
    c.nodeCursorKind_ = kSievingFirst;
    c.nodeCursorIndex_ = 0;
    return true;
}

// The same, under the guard that keeps a fault in the game's memory from
// taking the game down. Says whether every node of the map was read.
bool ReadNodesGuarded(const Runtime& runtime, Context& c, Object* manager, std::int32_t mapId,
    std::set<std::tuple<std::int32_t, std::int32_t, std::int32_t>>& seenNodes) noexcept {
    __try {
        return ReadNodes(runtime, c, manager, mapId, seenNodes);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        c.mapNodeReadFailed_ = true;
        c.nodeCursorKind_ = kSievingFirst;
        c.nodeCursorIndex_ = 0;
        return true;
    }
}

// The object a handle keeps, or nothing.
Object* Target(const Runtime& runtime, CabbirdIl2CppGCHandleV1 handle) {
    return handle ? runtime.Functions().il2cpp_gchandle_get_target(handle) : nullptr;
}

// A page of the game is kept for the callbacks to come, so it is rooted.
// The handle of the page that was kept before is given back first, because
// a page that is not used any more must not be held.
void KeepPage(const Runtime& runtime, Object* page, CabbirdIl2CppGCHandleV1& handle) {
    const auto& api = runtime.Functions();
    if (handle) api.il2cpp_gchandle_free(handle);
    handle = page ? api.il2cpp_gchandle_new(page, false) : nullptr;
}

// Walk a dictionary whose key is an object, and hand every value to the
// visitor. The value is the object itself.
template <class Fn>
bool ForEachObjectValue(const Runtime& runtime, Object* dictionary, Fn&& visit) {
    if (!dictionary) return false;
    const auto* enumerator = Member(runtime, dictionary, "GetEnumerator", {});
    if (!enumerator) return false;
    Object* enumeratorObject{};
    if (!Invoke(runtime, enumerator, dictionary, nullptr, enumeratorObject) || !enumeratorObject) return false;
    Root root(runtime, enumeratorObject);
    const auto* moveNext = Member(runtime, root.get(), "MoveNext", {}, "System.Boolean");
    const auto* current = Member(runtime, root.get(), "get_Current", {});
    if (!moveNext || !current) return false;
    const auto& api = runtime.Functions();
    for (std::uint32_t guard = 0; guard < 200000; ++guard) {
        bool more{};
        if (!StructValue(runtime, moveNext, root.get(), more) || !more) break;
        Object* pair{};
        if (!StructInvoke(runtime, current, root.get(), pair) || !pair) break;
        auto* pairClass = const_cast<Class*>(api.il2cpp_object_get_class(pair));
        auto* valueField = pairClass ? runtime.FindField(pairClass, "value") : nullptr;
        if (!valueField) break;
        // The pair is a boxed value type, so its fields are read through the
        // box itself.
        Object* value{};
        api.il2cpp_field_get_value(pair, valueField, &value);
        if (!visit(value)) break;
    }
    return true;
}

// The exploration table of the game.
//
// Every exploration goal of the game is a row of this table. The row knows
// which area it stands in and which kind of goal it is.
// The panel of the game, which knows what is finished.
void ReadPanel(const Runtime& runtime, Context& c);
void ReadPanelData(const Runtime& runtime, Context& c, Object* data);

// Walk a dictionary whose key is a number and whose value is an object.
template <class Fn>
bool ForEachIntObjectDictionary(const Runtime& runtime, Object* dictionary, Fn&& visit) {
    if (!dictionary) return false;
    const auto* enumerator = Member(runtime, dictionary, "GetEnumerator", {});
    if (!enumerator) return false;
    Object* enumeratorObject{};
    if (!Invoke(runtime, enumerator, dictionary, nullptr, enumeratorObject) || !enumeratorObject)
        return false;
    Root root(runtime, enumeratorObject);
    const auto* moveNext = Member(runtime, root.get(), "MoveNext", {}, "System.Boolean");
    const auto* current = Member(runtime, root.get(), "get_Current", {});
    if (!moveNext || !current) return false;
    const auto& api = runtime.Functions();
    for (std::uint32_t guard = 0; guard < 100000; ++guard) {
        bool more{};
        if (!StructValue(runtime, moveNext, root.get(), more) || !more) break;
        Object* pair{};
        if (!StructInvoke(runtime, current, root.get(), pair) || !pair) break;
        auto* pairClass = const_cast<Class*>(api.il2cpp_object_get_class(pair));
        auto* keyField = pairClass ? runtime.FindField(pairClass, "key") : nullptr;
        auto* valueField = pairClass ? runtime.FindField(pairClass, "value") : nullptr;
        if (!keyField || !valueField) break;
        // The pair is a boxed value type, so its fields are read through the
        // box itself.
        std::int32_t key{};
        Object* value{};
        api.il2cpp_field_get_value(pair, keyField, &key);
        api.il2cpp_field_get_value(pair, valueField, &value);
        if (!visit(key, value)) break;
    }
    return true;
}

// The place of a candidate of the eggs.
//
// The eggs of the game do not stand still: the game keeps a group of places
// for every kind of thing it puts back, and the eggs are put back at the
// places of their group.  The place of every candidate of a group is in the
// table of the places, and the table knows the group a place belongs to.
//
// The table gives one row at a time, and the row that is asked for is the one
// with that number.  A number the table does not have gives an empty row.
bool EggCandidatePosition(const Runtime& runtime, std::int32_t id, std::int32_t& group,
    std::int32_t& scene, Vector3& out) {
    auto* tableClass = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDWorldRebornPosTable");
    if (!tableClass) return false;
    const auto* getData = runtime.FindMethod(tableClass, "GetData", 1);
    if (!getData) return false;
    std::int32_t key = id;
    void* arguments[]{&key};
    Object* row{};
    if (!Invoke(runtime, getData, nullptr, arguments, row) || !row) return false;
    const auto& api = runtime.Functions();
    auto* rowClass = api.il2cpp_object_get_class(row);
    std::int32_t offset{};
    if (!ReadInt(runtime, row, "rowOffset", offset) || !offset) return false;
    const auto* getGroup = runtime.FindMethodBySignature(rowClass, "get_groupId", {});
    const auto* getScene = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row), "get_sceneId", {});
    const auto* getPosition = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row), "get_position", {});
    if (!getGroup || !getScene || !getPosition) return false;
    StructValue(runtime, getGroup, row, group);
    StructValue(runtime, getScene, row, scene);
    Object* list{};
    if (!StructInvoke(runtime, getPosition, row, list) || !list) return false;
    // The place is three numbers.
    const auto* count = Member(runtime, list, "get_Count", {}, "System.Int32");
    const auto* item = Member(runtime, list, "get_Item", {"System.Int32"}, "System.Single");
    if (!count || !item) return false;
    std::int32_t numbers{};
    if (!Value(runtime, count, list, nullptr, numbers) || numbers < 3) return false;
    float place[3]{};
    for (std::int32_t index = 0; index < 3; ++index) {
        std::int32_t at = index;
        void* element[]{&at};
        if (!Value(runtime, item, list, element, place[index])) return false;
    }
    out = Vector3{place[0], place[1], place[2]};
    return true;
}

// Every place of one group of places.
//
// The places of a group are numbered one after the other, so the whole group
// is found by walking the numbers away from a place that is known until the
// table has no more of them.  The number of the group is the one the table
// gives for the place that is known.  Game domain only.
std::int32_t ReadCandidateGroup(const Runtime& runtime, std::int32_t known, std::vector<Egg>& out) {
    std::int32_t group{}, scene{};
    Vector3 place{};
    // The first place of the group.
    std::int32_t first = known;
    while (first > known - 512) {
        std::int32_t lower{}, lowerScene{};
        Vector3 lowerPlace{};
        if (!EggCandidatePosition(runtime, first - 1, lower, lowerScene, lowerPlace)) break;
        --first;
    }
    // The places of the group, from the first one to the last one.
    for (std::int32_t id = first; id < first + 512; ++id) {
        if (!EggCandidatePosition(runtime, id, group, scene, place)) break;
        Egg egg;
        egg.id = id;
        egg.mapId = scene;
        egg.position = place;
        egg.hasPosition = true;
        egg.active = false;
        out.push_back(egg);
    }
    return group;
}

// The place and the group of a dynamic object.
//
// The eggs that appear out of a place the game keeps are not in the table of
// the map: the game keeps them apart, and it knows where they are and which
// place of the group they stand at.  Game domain only.
bool EggDynamicData(const Runtime& runtime, Object* map, std::int32_t id, Vector3& place,
    std::int32_t& refresh, std::int32_t& city) {
    const auto& api = runtime.Functions();
    auto* mapClass = api.il2cpp_object_get_class(map);
    const auto* method = runtime.FindMethod(mapClass, "GetDynamicData", 1);
    if (!method) return false;
    void* arguments[]{&id};
    Object* data{};
    if (!Invoke(runtime, method, map, arguments, data) || !data) return false;
    // The data is a value type of the table of the map, boxed by the game.
    // Its fields are read through the checked readers, so a field that is
    // not the kind of value the plugin expects is not read at all.
    return ReadVector(runtime, data, "pos", place) &&
        ReadInt(runtime, data, "dynamicRefreshPosId", refresh) &&
        ReadInt(runtime, data, "mapId", city);
}

template <class Fn>
bool ForEachIntObjectDictionary(const Runtime& runtime, Object* dictionary, Fn&& visit);

// The areas of the kibo eggs.
//
// The game keeps every area in which eggs appear, and every area knows where
// it is, how many eggs it holds and how long they last.  An area is where an
// egg appears, so the areas are what the player wants to see.  Game domain
// only.
void ReadKiboAreas(const Runtime& runtime, Context& c) {
    const auto& api = runtime.Functions();
    // The manager of the areas is held by the world of the game.
    auto* world_class = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* get_manager = world_class
        ? Static(runtime, world_class, "get_KiboAreaManager", {}) : nullptr;
    Object* manager{};
    if (!get_manager || !Invoke(runtime, get_manager, nullptr, nullptr, manager) || !manager) {
        Note(c, "the manager of the kibo areas is not there");
        return;
    }
    auto* manager_of = api.il2cpp_object_get_class(manager);
    const auto* get_areas = runtime.FindMethod(manager_of, "GetKiboAreaDataBySceneId", 1);
    const auto* get_scenes = runtime.FindMethod(manager_of, "GetAllSceneIds", 0);
    if (!get_areas || !get_scenes) {
        Note(c, "the entries of the kibo areas are not there");
        return;
    }
    Object* scenes{};
    if (!Invoke(runtime, get_scenes, manager, nullptr, scenes) || !scenes) {
        Note(c, "the scenes of the kibo areas are not there");
        return;
    }
    // The scenes are a list of numbers, and the areas of every scene are a
    // dictionary of the areas of that scene.
    std::vector<std::int32_t> scene_ids;
    if (!ForEachIntSequence(runtime, scenes, [&](std::int32_t scene) {
            scene_ids.push_back(scene);
            return true;
        })) {
        Note(c, "the scenes of the kibo areas are not a list of numbers");
        return;
    }
    if (scene_ids.empty()) {
        // The game has no area of eggs at the moment.  The areas appear when
        // the player is in a world where eggs are.
        Note(c, "the game has no area of kibo eggs at the moment");
        return;
    }
    for (const auto scene : scene_ids) {
        std::int32_t scene_id = scene;
        void* arguments[]{&scene_id};
        Object* areas{};
        if (!Invoke(runtime, get_areas, manager, arguments, areas) || !areas) continue;
        ForEachIntObjectDictionary(runtime, areas, [&](std::int32_t area_id, Object* area) -> bool {
            if (!area) return true;
            auto* area_class = api.il2cpp_object_get_class(area);
            const auto* get_position = runtime.FindMethodBySignature(area_class, "get_WorldPosition", {});
            const auto* get_map = runtime.FindMethodBySignature(area_class, "get_WorldMapId", {});
            if (!get_position || !get_map) return true;
            Vector3 place{};
            std::int32_t map_id{};
            if (!StructValue(runtime, get_position, area, place)) return true;
            if (!StructValue(runtime, get_map, area, map_id)) return true;
            Egg egg;
            egg.id = area_id;
            egg.mapId = map_id;
            egg.position = place;
            egg.hasPosition = true;
            egg.active = true;
            c.areas_.push_back(egg);
            return true;
        });
    }
}

// The name of a kind of goal of the game.
//
// The kinds of the goals are the ones the game shows at the top of its panel.
// The goals of the game, from its own table.
void ReadExploreTable(const Runtime& runtime, Context& c);
// The targets the player traces in the game.
void ReadTracedTargets(const Runtime& runtime, Context& c);

// The playables the account has finished.
//
// The game keeps the plays the player has finished in its own store.  A
// challenge of the map is a play, so a challenge that is done is a play the
// store knows.  Game domain only.
void ReadFinishedPlayables(const Runtime& runtime, Context& c) {
    const auto& api = runtime.Functions();
    auto* managerClass = runtime.FindClassAnyImage("Lens.Gameplay.UI", "StoreManager");
    if (!managerClass) return;
    Object* manager{};
    for (const auto* name : {"get_Instance", "get_instance"}) {
        const auto* getInstance = runtime.FindMethodBySignature(managerClass, name, {});
        if (getInstance && Invoke(runtime, getInstance, nullptr, nullptr, manager) && manager) break;
    }
    if (!manager) return;
    auto* dictField = runtime.FindField(api.il2cpp_object_get_class(manager), "m_typeDict");
    Object* dictionary{};
    if (dictField) api.il2cpp_field_get_value(manager, dictField, &dictionary);
    if (!dictionary) return;
    Object* store{};
    ForEachObjectValue(runtime, dictionary, [&](Object* value) -> bool {
        if (!value) return true;
        const auto name = runtime.TypeName(api.il2cpp_class_get_type(
            api.il2cpp_object_get_class(value)));
        if (name == "Lens.Gameplay.UI.PlayableStore") {
            store = value;
            return false;
        }
        return true;
    });
    if (!store) {
        return;
    }
    auto* field = runtime.FindField(api.il2cpp_object_get_class(store), "m_FinishPlays");
    Object* plays{};
    if (field) api.il2cpp_field_get_value(store, field, &plays);
    if (!plays) {
        return;
    }
    ForEachIntDictionary(runtime, plays, [&](std::int32_t key, Object*) -> bool {
        c.finishedPlays_.insert(static_cast<std::uint32_t>(key));
        return true;
    });
}

// The progress of the account.
//
// The game receives the progress of the explorations from the server and
// keeps it in its own store. Every entry is one goal of the game, with the
// number of its parts that are done and whether it is finished.
void ReadProgress(const Runtime& runtime, Context& c) {
    const auto& api = runtime.Functions();
    // The store manager keeps the game's stores by type.
    auto* managerClass = runtime.FindClassAnyImage("Lens.Gameplay.UI", "StoreManager");
    if (!managerClass) return;
    Object* manager{};
    for (const auto* name : {"get_Instance", "get_instance"}) {
        const auto* getInstance = runtime.FindMethodBySignature(managerClass, name, {});
        if (getInstance && Invoke(runtime, getInstance, nullptr, nullptr, manager) && manager) break;
    }
    if (!manager) {
        for (const auto* fieldName : {"m_instance", "s_Instance", "Instance"}) {
            auto* field = runtime.FindField(managerClass, fieldName);
            if (!field) continue;
            api.il2cpp_field_static_get_value(field, &manager);
            if (manager) break;
        }
    }
    if (!manager) return;
    // The store of the explorations.
    Object* store{};
    {
        auto* dictField = runtime.FindField(api.il2cpp_object_get_class(manager), "m_typeDict");
        Object* dictionary{};
        if (dictField) api.il2cpp_field_get_value(manager, dictField, &dictionary);
        if (dictionary) {
            ForEachObjectValue(runtime, dictionary, [&](Object* value) -> bool {
                if (!value) return true;
                const auto name = runtime.TypeName(api.il2cpp_class_get_type(
                    api.il2cpp_object_get_class(value)));
                if (name == "Lens.Gameplay.UI.worldExplore.WorldExploreStore") {
                    store = value;
                    return false;
                }
                return true;
            });
        }
    }
    if (!store) {
        return;
    }
    // The goals of the account, with the number of parts that are done.
    auto* infoField = runtime.FindField(api.il2cpp_object_get_class(store), "m_missionInfo");
    Object* info{};
    if (infoField) api.il2cpp_field_get_value(store, infoField, &info);
    if (info) {
        std::uint32_t count = 0;
        ForEachIntObjectDictionary(runtime, info, [&](std::int32_t key, Object* value) -> bool {
            ++count;
            std::int32_t num{};
            bool complete{};
            if (value) {
                ReadInt(runtime, value, "explorationId", num);
                std::int32_t done{};
                ReadInt(runtime, value, "num", done);
                ReadBool(runtime, value, "complete", complete);
                c.progress_[key] = {done, complete};
            }
            return true;
        });
    }
    // The goals of the game, from its own table.
    ReadExploreTable(runtime, c);
    // The panel of the game, which knows every goal and its state.
    ReadPanel(runtime, c);
    // The targets the player traces in the game.
    ReadTracedTargets(runtime, c);
}

// The goals of the game, from its own table.
//
// The table holds a goal for every thing the player can do in every area.
// The progress of the account says how far the player has come with each of
// them.
void ReadExploreTable(const Runtime& runtime, Context& c) {
    const auto& api = runtime.Functions();
    auto* tableClass = runtime.FindClassAnyImage("Azur.Gameplay.Table", "TDExploreTable");
    if (!tableClass) return;
    Object* table{};
    {
        auto* field = runtime.FindField(tableClass, "s_Instance");
        if (field) api.il2cpp_field_static_get_value(field, &table);
    }
    if (!table) {
        const auto* get = runtime.FindMethodBySignature(tableClass, "GetInstance", {"System.Boolean"});
        bool force{};
        void* args[]{&force};
        if (get) Invoke(runtime, get, nullptr, args, table);
    }
    if (!table) return;
    auto* mapDataField = runtime.FindField(api.il2cpp_object_get_class(table), "mapData");
    Object* mapData{};
    if (mapDataField) api.il2cpp_field_get_value(table, mapDataField, &mapData);
    if (!mapData) return;
    const auto read = [&](Object* row, const char* getter) {
        auto* method = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row), getter, {});
        std::int32_t value{};
        if (!method) return value;
        StructValue(runtime, method, row, value);
        return value;
    };
    // The kinds of goals. Every kind has a picture, and the picture is the
    // one the map shows for that kind.
    {
        // The world map node of a goal. The game can tell it, and it is the
        // node that stands for the goal on the map.
        auto* helperClass = runtime.FindClassAnyImage("Lens.Gameplay.UI", "ModuleMapExplorationInfo");
        const auto* worldMapOf = helperClass ? runtime.FindMethodBySignature(helperClass,
            "TryGetExploreConditionWorldmapId",
            {"Azur.Gameplay.Table.TDExplore", "System.Int32&"}) : nullptr;
        const auto* petOf = helperClass ? runtime.FindMethodBySignature(helperClass,
            "TryGetExploreConditionPetId",
            {"Azur.Gameplay.Table.TDExplore", "System.Int32&"}) : nullptr;
        if (worldMapOf) {
            ForEachIntObjectDictionary(runtime, mapData, [&](std::int32_t, Object* list) -> bool {
                if (!list) return true;
                Root listRoot(runtime, list);
                const auto* countMethod = Member(runtime, listRoot.get(), "get_Count", {},
                    "System.Int32");
                std::int32_t count{};
                if (!countMethod || !Value(runtime, countMethod, listRoot.get(), nullptr, count))
                    return true;
                const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"},
                    "Azur.Gameplay.Table.TDExplore");
                if (!item) return true;
                for (std::int32_t index = 0; index < count; ++index) {
                    Object* row{};
                    void* rowArgs[]{&index};
                    if (!Invoke(runtime, item, listRoot.get(), rowArgs, row) || !row) continue;
                    std::int32_t id{};
                    StructValue(runtime, runtime.FindMethodBySignature(
                        api.il2cpp_object_get_class(row), "get_id", {}), row, id);
                    // The node of the goal. The game can name it in two ways,
                    // and the one that gives a number is the right one.
                    std::int32_t nodeId = 0;
                    {
                        auto* data = reinterpret_cast<void*>(api.il2cpp_object_unbox(row));
                        for (const auto* method : {worldMapOf, petOf}) {
                            if (!method) continue;
                            std::int32_t value{};
                            void* args[]{data, &value};
                            bool found{};
                            if (!Value(runtime, method, nullptr, args, found) || !found) continue;
                            if (value <= 1) continue;
                            nodeId = value;
                            break;
                        }
                    }
                    if (!nodeId) continue;
                    const auto found2 = c.progress_.find(id);
                    const bool done = found2 != c.progress_.end() && found2->second.second;
                    c.goalNode_[id] = nodeId;
                    c.nodeDone_[nodeId] = done;
                }
                return true;
            });
        }
        // The markers that are finished. The game names the node of every
        // goal, and the account says which goals are finished.
        for (auto& marker : c.markers_) {
            if (!marker.worldMapId) continue;
            const auto found = c.nodeDone_.find(marker.worldMapId);
            if (found == c.nodeDone_.end()) continue;
            marker.hasProgress = true;
            marker.complete = found->second;
        }
        // The goals that count by kind and by area.  Such a goal covers every
        // point of that kind in that area, so a goal that is done finishes all
        // of them.
        if (!c.goalKinds_.empty()) {
            for (auto& marker : c.markers_) {
                if (marker.complete || !marker.areaId) continue;
                for (const auto& goal : c.goalKinds_) {
                    if (std::get<0>(goal) != marker.kind) continue;
                    if (std::get<1>(goal) != marker.areaId) continue;
                    if (!std::get<2>(goal)) continue;
                    marker.hasProgress = true;
                    marker.complete = true;
                    break;
                }
            }
        }
    }
}

// The goals of an area, by the game's own table.
//
// The game keeps the goals of every area in its table, and it can hand out
// the goals of one map and one area.
// The progress of the explorations.
//
// The game keeps the progress of every exploration goal in its own store, and
// the store knows which goals are finished. The store is asked about every
// goal of the table of the game, so the goals that are finished are known by
// their own number.
// Read the data of the panel of the game.
//
// The panel holds every goal of the area the player is in, with the state of
// it. That is the truth about what is finished.
void ReadPanelData(const Runtime& runtime, Context& c, Object* data) {
    const auto& api = runtime.Functions();
    // The title of the area.
    std::string panelTitle;
    {
        const auto* titleGetter = runtime.FindMethodBySignature(api.il2cpp_object_get_class(data),
            "get_Title", {});
        Object* title{};
        if (titleGetter && Invoke(runtime, titleGetter, data, nullptr, title) && title) {
            const auto value = runtime.ReadString(title, 256);
            if (value) panelTitle = *value;
        }
    }
    // The goals of the panel are told in the log, so they can be seen without
    // the dump.
    const auto tell = [&](const std::string& text) {
        if (!c.core || !c.core->log) return;
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE, StringView(text));
    };
    tell("MapMarkers: the panel of the game is open: " + panelTitle);
    // The groups of goals: the four at the top and the sections below.
    const auto readGroup = [&](const char* fieldName) {
        auto* field = runtime.FindField(api.il2cpp_object_get_class(data), fieldName);
        Object* list{};
        if (!field) return;
        api.il2cpp_field_get_value(data, field, &list);
        if (!list) return;
        Root listRoot(runtime, list);
        const auto* countMethod = Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32");
        std::int32_t count{};
        if (!countMethod || !Value(runtime, countMethod, listRoot.get(), nullptr, count)) return;
        const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"},
            "Lens.Gameplay.UI.MapExplorationSummaryCellData");
        const auto* itemSection = item ? nullptr : Member(runtime, listRoot.get(), "get_Item",
            {"System.Int32"}, "Lens.Gameplay.UI.MapExplorationSectionCellData");
        const auto* getter = item ? item : itemSection;
        if (!getter) return;
        for (std::int32_t index = 0; index < count; ++index) {
            Object* group{};
            void* args[]{&index};
            if (!Invoke(runtime, getter, listRoot.get(), args, group) || !group) continue;
            const auto readText = [&](const char* name) {
                auto* textField = runtime.FindField(api.il2cpp_object_get_class(group), name);
                Object* text{};
                if (!textField) return std::string{};
                api.il2cpp_field_get_value(group, textField, &text);
                if (!text) return std::string{};
                const auto value = runtime.ReadString(text, 128);
                return value ? *value : std::string{};
            };
            const auto name = readText("Name");
            const auto title = readText("Title");
            std::int32_t current{}, total{};
            ReadInt(runtime, group, "Current", current);
            ReadInt(runtime, group, "Total", total);
            // The kind of the group is told, so the numbers can be read.
            tell("MapMarkers:   " + title + "  " +
                std::to_string(current) + "/" + std::to_string(total) +
                "  goals=" + std::to_string(name.size()));
        }
    };
    readGroup("SummaryItems");
    readGroup("SectionItems");
}

// The panel of the game.
//
// The game shows a panel with the progress of the exploration of the area the
// player is in. That panel holds every goal of the area with the state of it,
// so it is the truth about what is finished and what is not.
// Tell the state of the panel of the game.
//
// The state is told in the log, so it can be seen without the dump.
void PanelState(Context& c, const char* state) {
    if (state == c.panelState_) return;
    c.panelState_ = state;
    if (!c.core || !c.core->log) return;
    const std::string detail = "MapMarkers: the panel of the game is " + c.panelState_;
    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE, StringView(detail));
}

void ReadPanel(const Runtime& runtime, Context& c) {
    const auto& api = runtime.Functions();
    // The pages the game keeps. The big map is one of them.
    auto* managerClass = runtime.FindClassAnyImage("Azur.Gameplay.UI", "UIManager");
    if (!managerClass) {
        PanelState(c, "no ui manager");
        return;
    }
    Object* pool{};
    {
        auto* field = runtime.FindField(managerClass, "m_referencePool");
        if (!field) {
            PanelState(c, "no page pool");
            return;
        }
        api.il2cpp_field_static_get_value(field, &pool);
    }
    if (!pool) {
        PanelState(c, "no page pool value");
        return;
    }
    // The pages of the pool, and the fields of the big map.
    {
        std::vector<std::string> names;
        ForEachObjectValue(runtime, pool, [&](Object* value) -> bool {
            if (!value) return true;
            const auto name = runtime.TypeName(api.il2cpp_class_get_type(api.il2cpp_object_get_class(value)));
            if (names.size() < 40) names.push_back(name);
            // The page of the big map. The game keeps it in the pool of the
            // pages.
            if (name == "Lens.Gameplay.UI.PageBigMap") {
                if (!c.pageBigMapHandle_) KeepPage(runtime, value, c.pageBigMapHandle_);
            }
            // The modules of the page. One of them knows the live page of
            // the big map.
            Object* modules{};
            for (const auto* fieldName : {"<modules>k__BackingField", "modules"}) {
                auto* field = runtime.FindField(api.il2cpp_object_get_class(value), fieldName);
                if (!field) continue;
                api.il2cpp_field_get_value(value, field, &modules);
                if (modules) break;
            }
            if (!modules) return true;
            ForEachObjectValue(runtime, modules, [&](Object* module) -> bool {
                if (!module) return true;
                Object* page{};
                for (const auto* fieldName : {"pageBigMap", "<pageBigMap>k__BackingField"}) {
                    auto* field = runtime.FindField(api.il2cpp_object_get_class(module), fieldName);
                    if (!field) continue;
                    api.il2cpp_field_get_value(module, field, &page);
                    if (page) break;
                }
                if (!page) return true;
                const auto type = runtime.TypeName(api.il2cpp_class_get_type(
                    api.il2cpp_object_get_class(page)));
                if (type == "Lens.Gameplay.UI.PageBigMap") {
                    KeepPage(runtime, page, c.pageBigMapHandle_);
                    return false;
                }
                return true;
            });
            return true;
        });
        // The pages of the pool are told, so the search can be followed.
        {
            std::string list;
            for (const auto& entry : names) {
                if (!list.empty()) list += ", ";
                list += entry;
            }
            if (c.core && c.core->log) {
                const std::string detail = "MapMarkers: the pages of the game are " + list;
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE, StringView(detail));
            }
        }
        // The groups of the game. Every group holds the pages it shows.
        auto* groupField = runtime.FindField(managerClass, "m_groupMode");
        Object* groups{};
        if (groupField) api.il2cpp_field_static_get_value(groupField, &groups);
        if (!groups) {
            PanelState(c, "no groups");
            return;
        }
        // The live big map page. The game keeps it in a place that is not
        // open to the outside, so the game's own search is used.
        {
            Object* found = Target(runtime, c.pageBigMapHandle_);
            // The top page of every group of the game.
            for (std::int32_t group = 0; group < 4 && !found; ++group) {
                for (const auto* getter : {"GetShowedTopPage", "GetTopPage", "GetPreTopPage",
                         "GetRootPage"}) {
                    const auto* method = runtime.FindMethodBySignature(managerClass, getter,
                        {"Azur.Gameplay.EUIGroup"});
                    if (!method) continue;
                    void* args[]{&group};
                    Object* page{};
                    if (!Invoke(runtime, method, nullptr, args, page) || !page) continue;
                    const auto type = runtime.TypeName(api.il2cpp_class_get_type(
                        api.il2cpp_object_get_class(page)));
                    if (type == "Lens.Gameplay.UI.PageBigMap") {
                        found = page;
                        break;
                    }
                }
            }
            if (!found) {
                PanelState(c, "no live big map");
            } else {
                KeepPage(runtime, found, c.pageBigMapHandle_);
                // The module of the panel.
                Object* module{};
                auto* moduleField = runtime.FindField(api.il2cpp_object_get_class(found),
                    "moduleMapExplorationInfo");
                if (moduleField) api.il2cpp_field_get_value(found, moduleField, &module);
                if (!module) {
                    PanelState(c, "no module");
                } else {
                    Object* data{};
                    auto* dataField = runtime.FindField(api.il2cpp_object_get_class(module),
                        "m_pageData");
                    if (dataField) api.il2cpp_field_get_value(module, dataField, &data);
                    if (!data) {
                        PanelState(c, "no data");
                    } else {
                        PanelState(c, "found");
                        ReadPanelData(runtime, c, data);
                    }
                }
            }
        }
    }
}

// The sprite of the icon of a marker.
//
// The map shows a goal that is finished with another picture, so the picture
// of the icon tells the finished ones from the rest.

// Which goals are finished.
//
// The map shows a goal that is finished with another picture, so within one
// kind the goals that stand out are the finished ones.
void MarkFinished(Context& c) {
    std::map<std::int32_t, std::map<std::string, std::uint32_t>> counts;
    std::map<std::int32_t, std::uint32_t> totals;
    for (const auto& marker : c.markers_) {
        ++counts[marker.kind][marker.icon];
        ++totals[marker.kind];
    }
    for (auto& marker : c.markers_) {
        const auto found = counts.find(marker.kind);
        if (found == counts.end() || found->second.size() < 2) continue;
        // The picture the kind shows by itself.
        std::string usual;
        std::uint32_t most = 0;
        for (const auto& [icon, number] : found->second) {
            if (number > most) { most = number; usual = icon; }
        }
        // Only when the kind shares one picture can the other one mean a
        // finished goal.
        if (most * 5 < totals[marker.kind] * 4) continue;
        if (marker.icon == usual) continue;
        marker.complete = true;
        marker.hasProgress = true;
    }
}

// The areas of a map.
//
// The map gives every marker the number of the area it stands in, and every
// area has a star vein node that names it. The numbers are used, so a marker
// is in the area the game says it is.
void AssignAreas(Context& c) {
    // The number of every area, by the name of its star vein node.
    std::map<std::int32_t, std::string> names;
    for (const auto& marker : c.markers_) {
        if (marker.kind != 2 || !marker.markId) continue;
        std::string name = marker.name;
        const auto dot = name.find("·");
        if (dot != std::string::npos) name = name.substr(0, dot);
        if (name.empty()) continue;
        names[marker.markId] = name;
    }
    for (auto& marker : c.markers_) {
        if (!marker.markId) continue;
        const auto found = names.find(marker.markId);
        if (found != names.end()) marker.area = found->second;
    }
}

// ---------------------------------------------------------------------------
// The targets the player traces in the game
// ---------------------------------------------------------------------------

// A target the player traces in the game.
//
// The game keeps its traced targets in several places, and each of them
// holds a place in the world. The plugin reads all of them, so a target can
// be reached no matter which kind of tracing the player used.

// The store of the map of the game.
Object* FindMapStore(const Runtime& runtime) {
    const auto& api = runtime.Functions();
    auto* managerClass = runtime.FindClassAnyImage("Lens.Gameplay.UI", "StoreManager");
    if (!managerClass) return nullptr;
    Object* manager{};
    for (const auto* name : {"get_Instance", "get_instance"}) {
        const auto* getInstance = runtime.FindMethodBySignature(managerClass, name, {});
        if (getInstance && Invoke(runtime, getInstance, nullptr, nullptr, manager) && manager) break;
    }
    if (!manager) {
        for (const auto* fieldName : {"m_instance", "s_Instance", "Instance"}) {
            auto* field = runtime.FindField(managerClass, fieldName);
            if (!field) continue;
            api.il2cpp_field_static_get_value(field, &manager);
            if (manager) break;
        }
    }
    if (!manager) return nullptr;
    auto* dictField = runtime.FindField(api.il2cpp_object_get_class(manager), "m_typeDict");
    Object* dictionary{};
    if (dictField) api.il2cpp_field_get_value(manager, dictField, &dictionary);
    if (!dictionary) return nullptr;
    Object* found{};
    ForEachObjectValue(runtime, dictionary, [&](Object* value) -> bool {
        if (!value) return true;
        const auto name = runtime.TypeName(api.il2cpp_class_get_type(
            api.il2cpp_object_get_class(value)));
        if (name == "Lens.Gameplay.UI.MapStore") {
            found = value;
            return false;
        }
        return true;
    });
    return found;
}

// Read the name of a traced target.
std::string ReadTargetName(const Runtime& runtime, Object* target) {
    const auto& api = runtime.Functions();
    auto* field = runtime.FindField(api.il2cpp_object_get_class(target), "name");
    Object* text{};
    if (!field) return {};
    api.il2cpp_field_get_value(target, field, &text);
    if (!text) return {};
    const auto value = runtime.ReadString(text, 128);
    return value ? *value : std::string{};
}

// Read a traced target of the map.
//
// The target is a node of the map that the player follows, and it knows
// where it stands.
void ReadNodeTarget(const Runtime& runtime, Object* target, const char* source,
    std::vector<TracedTarget>& out) {
    if (!target) return;
    TracedTarget result;
    result.source = source;
    result.name = ReadTargetName(runtime, target);
    // The place of the target.
    {
        Vector3 place{};
        if (ReadVector(runtime, target, "pos", place)) {
            result.position[0] = place.x;
            result.position[1] = place.y;
            result.position[2] = place.z;
            result.hasPosition = place.x != 0.0f || place.y != 0.0f || place.z != 0.0f;
        }
    }
    ReadInt(runtime, target, "nodeType", result.nodeType);
    ReadInt(runtime, target, "worldMapId", result.worldMapId);
    ReadInt(runtime, target, "sceneId", result.sceneId);
    out.push_back(std::move(result));
}

// Read every target the player traces in the game.
//
// The game keeps the targets in four places, and a target that is traced in
// one of them can be reached.
void ReadTracedTargets(const Runtime& runtime, Context& c) {
    c.traced_.clear();
    auto* store = FindMapStore(runtime);
    if (!store) {
        return;
    }
    const auto& api = runtime.Functions();
    // The one target the game follows at the moment.
    {
        auto* field = runtime.FindField(api.il2cpp_object_get_class(store), "curTargetInfo");
        Object* target{};
        if (field) api.il2cpp_field_get_value(store, field, &target);
        if (target) ReadNodeTarget(runtime, target, "current", c.traced_);
    }
    // The targets of the explorations.
    for (const auto* listField : {"exploreNodeTargetInfos", "battleExploreTraceInfos"}) {
        auto* field = runtime.FindField(api.il2cpp_object_get_class(store), listField);
        Object* list{};
        if (!field) continue;
        api.il2cpp_field_get_value(store, field, &list);
        if (!list) continue;
        Root listRoot(runtime, list);
        const auto* countMethod = Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32");
        std::int32_t count{};
        if (!countMethod || !Value(runtime, countMethod, listRoot.get(), nullptr, count)) continue;
        const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"},
            "Lens.Gameplay.UI.NodeTargetInfo");
        if (!item) continue;
        for (std::int32_t index = 0; index < count; ++index) {
            Object* target{};
            void* args[]{&index};
            if (!Invoke(runtime, item, listRoot.get(), args, target) || !target) continue;
            ReadNodeTarget(runtime, target, listField, c.traced_);
        }
    }
    // The marks of the map, which is where the traced tasks stand.
    {
        auto* field = runtime.FindField(api.il2cpp_object_get_class(store), "m_markInfoDic");
        Object* dictionary{};
        if (!field) return;
        api.il2cpp_field_get_value(store, field, &dictionary);
        if (!dictionary) return;
        // Every map of the marks.
        Root dictionaryRoot(runtime, dictionary);
        const auto* countMethod = Member(runtime, dictionaryRoot.get(), "get_Count", {},
            "System.Int32");
        std::int32_t count{};
        if (!countMethod || !Value(runtime, countMethod, dictionaryRoot.get(), nullptr, count))
            return;
        const auto* keys = Member(runtime, dictionaryRoot.get(), "get_Key",
            {"System.Int32"}, "System.Int32");
        const auto* values = Member(runtime, dictionaryRoot.get(), "get_Value",
            {"System.Int32"}, "System.Collections.Generic.Dictionary`2");
        if (!keys || !values) return;
        for (std::int32_t index = 0; index < count; ++index) {
            std::int32_t mapKey{};
            Object* mapValue{};
            void* keyArgs[]{&index};
            if (!Value(runtime, keys, dictionaryRoot.get(), keyArgs, mapKey)) continue;
            void* valueArgs[]{&mapKey};
            if (!Invoke(runtime, values, dictionaryRoot.get(), valueArgs, mapValue) || !mapValue)
                continue;
            // Every mark of that map.
            Root mapRoot(runtime, mapValue);
            const auto* markCountMethod = Member(runtime, mapRoot.get(), "get_Count", {},
                "System.Int32");
            std::int32_t markCount{};
            if (!markCountMethod ||
                !Value(runtime, markCountMethod, mapRoot.get(), nullptr, markCount)) continue;
            const auto* markKeys = Member(runtime, mapRoot.get(), "get_Key",
                {"System.Int32"}, "System.UInt32");
            const auto* markValues = Member(runtime, mapRoot.get(), "get_Value",
                {"System.Int32"}, "Lens.Gameplay.UI.MapPointItem");
            if (!markKeys || !markValues) continue;
            for (std::int32_t markIndex = 0; markIndex < markCount; ++markIndex) {
                std::uint32_t markKey{};
                Object* mark{};
                void* markArgs[]{&markIndex};
                if (!Value(runtime, markKeys, mapRoot.get(), markArgs, markKey)) continue;
                void* markValueArgs[]{&markKey};
                if (!Invoke(runtime, markValues, mapRoot.get(), markValueArgs, mark) || !mark)
                    continue;
                TracedTarget result;
                result.source = "mark";
                const auto markText = std::to_string(markKey);
                const std::array<std::string_view, 1> arguments{markText};
                result.name = c.text.Format("traced.mark", "Mark {0}", arguments);
                Vector3 place{};
                if (ReadVector(runtime, mark, "pos", place)) {
                    result.position[0] = place.x;
                    result.position[1] = place.y;
                    result.position[2] = place.z;
                    result.hasPosition = place.x != 0.0f || place.y != 0.0f || place.z != 0.0f;
                }
                ReadInt(runtime, mark, "mapId", result.worldMapId);
                c.traced_.push_back(std::move(result));
            }
        }
    }
}

// The map a traced target stands in, or zero when it does not say one of the
// maps the plugin knows.
std::int32_t TracedMap(const TracedTarget& target) {
    const bool mark = target.source && std::string_view(target.source) == "mark";
    const auto map = mark ? target.worldMapId : target.sceneId;
    return std::find(std::begin(kWorldIds), std::end(kWorldIds), map) != std::end(kWorldIds) ? map : 0;
}

// The name of the place a traced target came from.
//
// The game keeps its targets under names of its own, and those names are not
// shown: the list says where the target comes from in the words of the plugin.
std::string TracedSourceText(const Localizer& text, const char* source) {
    if (!source) return {};
    const std::string_view name(source);
    if (name == "current") return text.Text("traced.source.current", "Current trace");
    if (name == "exploreNodeTargetInfos") return text.Text("traced.source.explore", "Exploration");
    if (name == "battleExploreTraceInfos") return text.Text("traced.source.battle", "Battle exploration");
    if (name == "mark") return text.Text("traced.source.mark", "Map mark");
    return {};
}

// ---------------------------------------------------------------------------
// Model publishing
// ---------------------------------------------------------------------------

void Publish(Context& c) {
    // The settings are taken as they are at this moment. The scan and the
    // window run on two threads, and the settings are walked from here on.
    const auto settings = Snapshot(c);
    const auto worldId = c.worldId_.load();
    Model model;
    model.phase = c.phase_;
    model.failure = c.detail_;
    // Every marker is given a number of its own, so that the player can ask
    // for one of them and get that one.
    for (std::size_t index = 0; index < c.markers_.size(); ++index)
        c.markers_[index].uid = static_cast<std::int32_t>(index);
    model.traced = c.traced_;
    // The kinds the player has switched off are left out, and so are the
    // kinds that were not asked for.
    std::vector<Marker> kept;
    kept.reserve(c.markers_.size());
    // Only the goals the player has not finished yet.
    for (const auto& marker : c.markers_) {
        bool wanted = false;
        for (const auto index : kWanted) if (index == marker.kind) { wanted = true; break; }
        if (!wanted) continue;
        // Only the map the player is in.
        if (settings.currentMapOnly && worldId && marker.mapId != worldId) continue;
        // Only the goals that are not finished.
        if (settings.hideDone && marker.complete) continue;
        // Only the goals that are not finished yet.
        const auto found = settings.enabled.find(marker.kind);
        if (found != settings.enabled.end() && found->second == 0) continue;
        kept.push_back(marker);
    }
    model.total = static_cast<std::uint32_t>(kept.size());
    model.markers = std::move(kept);
    // The kinds and their counts.  The count is the number of the markers that
    // are really listed, so that the number beside the kind is the number of
    // the rows the player sees.
    std::map<std::int32_t, std::uint32_t> counts;
    for (const auto& marker : model.markers) ++counts[marker.kind];
    for (const auto& kind : kKinds) {
        KindState state;
        state.count = counts.count(kind.type) ? counts[kind.type] : 0;
        const auto found = settings.enabled.find(kind.type);
        state.enabled = found == settings.enabled.end() ? true : found->second != 0;
        model.kinds[kind.type] = state;
    }
    {
        std::vector<Egg> eggs;
        eggs.reserve(c.eggs_.size());
        for (const auto& egg : c.eggs_) {
            // Only the eggs that can really be picked up now are listed: an
            // egg whose object is not in the world right now, and an egg that
            // is taken already, are left out, so the list is the list of eggs
            // the player can pick up, the same list the run of the pickups
            // walks. An egg leaves the list the moment it is taken.
            if (!egg.pickable) continue;
            // Only the map the player is in.
            if (settings.currentMapOnly && worldId && egg.mapId != worldId) continue;
            // Only the eggs that are not taken yet.
            if (settings.hideDone && egg.complete) continue;
            // Only the eggs that are not taken yet.
            const auto found = settings.enabled.find(kEggKind);
            if (found != settings.enabled.end() && found->second == 0) continue;
            eggs.push_back(egg);
        }
        model.eggs = std::move(eggs);
    }
    // The eggs are a kind of their own. The number beside the kind is the
    // number of the eggs that are really listed, the same number the row of
    // the kind shows, so it falls as the eggs are taken.
    model.kinds[kEggKind].count = static_cast<std::uint32_t>(model.eggs.size());
    // The markers are listed by the kind they belong to, in the order the
    // player asked for.
    std::stable_sort(model.markers.begin(), model.markers.end(),
        [&](const Marker& left, const Marker& right) {
            // The map the player is in comes first.
            const auto place = [&](std::int32_t mapId) {
                return worldId && mapId == worldId ? 0 : 1;
            };
            const auto a = place(left.mapId);
            const auto b = place(right.mapId);
            if (a != b) return a < b;
            if (left.mapId != right.mapId) return left.mapId < right.mapId;
            if (left.area != right.area) return left.area < right.area;
            const auto kind = [](std::int32_t type) {
                for (std::size_t index = 0; index < std::size(kWanted); ++index)
                    if (kWanted[index] == type) return static_cast<std::int32_t>(index);
                return static_cast<std::int32_t>(std::size(kWanted));
            };
            const auto ka = kind(left.kind);
            const auto kb = kind(right.kind);
            if (ka != kb) return ka < kb;
            return left.id < right.id;
        });
    c.model.store(std::make_shared<const Model>(std::move(model)));
}
// ---------------------------------------------------------------------------
// The transfer to another map
// ---------------------------------------------------------------------------

void Say(Context& c, std::uint32_t level, const std::string& text) {
    if (!c.core || !c.core->log) return;
    const std::string detail = "MapMarkers: " + text;
    c.core->log(c.core->user, level, StringView(detail));
}

// The name of the type of an object, or nothing.
std::string NameOf(const Runtime& runtime, Object* object) {
    const auto& api = runtime.Functions();
    auto* klass = object ? api.il2cpp_object_get_class(object) : nullptr;
    return klass ? runtime.TypeName(api.il2cpp_class_get_type(klass)) : std::string{};
}

// The call that gives the page the game shows on top of a group of pages. It
// is looked up once for all the groups: a lookup goes through every image.
const Method* TopPageCall(const Runtime& runtime) {
    return Static(runtime, runtime.FindClassAnyImage("Azur.Gameplay.UI", "UIManager"),
        "GetShowedTopPage", {"Azur.Gameplay.EUIGroup"}, "Azur.Gameplay.UI.Page");
}

Object* TopPage(const Runtime& runtime, const Method* call, std::int32_t group) {
    Object* page{};
    void* arguments[]{&group};
    Invoke(runtime, call, nullptr, arguments, page);
    return page;
}

// The big map the game shows at the moment, or nothing.
Object* ShownBigMap(const Runtime& runtime) {
    const auto* call = TopPageCall(runtime);
    for (std::int32_t group = 0; group < 4; ++group) {
        Object* page = TopPage(runtime, call, group);
        if (NameOf(runtime, page) == "Lens.Gameplay.UI.PageBigMap") return page;
    }
    return nullptr;
}

// The node of the big map that stands for the marker.
//
// The nodes of the scan are the nodes of the table, and the big map works
// with the nodes it has loaded, so the node is asked for again here. A chest
// and a photo spot are no nodes of the map.
constexpr std::int32_t kBigMapNodeLimit = 5000;

Object* BigMapNode(const Runtime& runtime, Context& c, const Marker& marker) {
    if (marker.kind == kChestKind || marker.kind == kPhotoKind) return nullptr;
    Root manager(runtime, MapManager(runtime, c));
    Object* dictionary{};
    std::int32_t map = marker.mapId;
    bool loaded = true;
    void* arguments[]{&map, &loaded};
    if (!Invoke(runtime, Member(runtime, manager.get(), "GetMapNodeDic",
            {"System.Int32", "System.Boolean"}), manager.get(), arguments, dictionary) || !dictionary)
        return nullptr;
    Root dictionaryRoot(runtime, dictionary);
    constexpr const char* kList = "System.Collections.Generic.List<Lens.Gameplay.UI.MapNodeBase>";
    const char* keyType = "Azur.Gameplay.MapManager.mapSievingType";
    const auto* byKind = Member(runtime, dictionaryRoot.get(), "get_Item", {keyType}, kList);
    if (!byKind) byKind = Member(runtime, dictionaryRoot.get(), "get_Item", {keyType = "System.Int32"}, kList);
    if (!byKind) return nullptr;
    const auto* holds = Member(runtime, dictionaryRoot.get(), "ContainsKey", {keyType}, "System.Boolean");
    std::int32_t left = kBigMapNodeLimit;
    for (std::int32_t kind = kSievingFirst; kind <= kSievingLast; ++kind) {
        Object* list{};
        void* key[]{&kind};
        // A kind that is not there would be thrown at by the game.
        bool held{};
        if (holds && (!Value(runtime, holds, dictionaryRoot.get(), key, held) || !held)) continue;
        if (!Invoke(runtime, byKind, dictionaryRoot.get(), key, list) || !list) continue;
        Root listRoot(runtime, list);
        std::int32_t count{};
        if (!Value(runtime, Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32"),
                listRoot.get(), nullptr, count)) continue;
        const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"},
            "Lens.Gameplay.UI.MapNodeBase");
        if (!item) continue;
        for (std::int32_t index = 0; index < count; ++index) {
            if (--left < 0) return nullptr;
            Object* node{};
            void* at[]{&index};
            if (!Invoke(runtime, item, listRoot.get(), at, node) || !node) continue;
            std::int32_t id{}, type{};
            if (ReadInt(runtime, node, "id", id) && ReadInt(runtime, node, "type", type) &&
                id == marker.id && type == marker.type) return node;
        }
    }
    return nullptr;
}

// One step of the way of the big map to a marker. What the game says against
// it is told, so that a step that fails is not silent.
bool BigMapStep(const Runtime& runtime, Context& c, Object* page, const char* name,
    std::initializer_list<const char*> parameters, void** arguments) {
    const auto* method = Member(runtime, page, name, parameters, "System.Void");
    if (!method) {
        Say(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string("the step ") + name + " is not there");
        return false;
    }
    Object* ignored{};
    Object* exception{};
    if (runtime.Invoke(method, page, arguments, &ignored, &exception)) return true;
    std::string why = "a fault in the game";
    if (exception) {
        const auto& api = runtime.Functions();
        Root root(runtime, exception);
        why = runtime.TypeName(api.il2cpp_class_get_type(api.il2cpp_object_get_class(root.get())));
        for (const auto* getter : {"get_Message", "get_StackTrace"}) {
            Object* text{};
            if (!Invoke(runtime, Member(runtime, root.get(), getter, {}, "System.String"),
                    root.get(), nullptr, text) || !text) continue;
            if (const auto value = runtime.ReadString(text)) why += " | " + value->substr(0, 400);
        }
    }
    Say(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string("the step ") + name + " was refused: " + why);
    return false;
}

// The game takes the player to a marker that stands in another map.
//
// The big map of the game knows the way to its nodes, so it is asked when it
// is shown and holds the node. It asks the player before it sends the request
// to the server, and that question is answered by the wait. Says whether the
// big map was asked.
bool AskTheBigMap(const Runtime& runtime, Context& c, const Marker& marker) {
    Root page(runtime, ShownBigMap(runtime));
    if (!page.get()) {
        Say(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "the big map is not shown, the game loads the map itself");
        return false;
    }
    Root node(runtime, BigMapNode(runtime, c, marker));
    if (!node.get()) {
        Say(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
            "the big map does not hold the marker, the game loads the map itself");
        return false;
    }
    // An object is handed to the game as it is: only a value is handed over by
    // its address.
    constexpr const char* kNode = "Lens.Gameplay.UI.MapNodeBase";
    bool skipPan = false;
    void* select[]{node.get(), &skipPan};
    void* one[]{node.get()};
    if (!BigMapStep(runtime, c, page.get(), "SetCurStaticNode", {kNode, "System.Boolean"}, select)) return false;
    // The detail of the node is a window of the game, and the window is not
    // needed to take the player there.
    BigMapStep(runtime, c, page.get(), "ShowNodeDetail", {kNode}, one);
    // A step that fails may have asked the question already, so the question
    // is waited for either way.
    if (BigMapStep(runtime, c, page.get(), "TriggerMapNode", {kNode}, one) &&
        BigMapStep(runtime, c, page.get(), "TeleportNodeLogic", {}, nullptr))
        Say(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "the big map was asked to take the player to the map " +
            std::to_string(marker.mapId));
    return true;
}

// A field of an object that holds another object, when the field has the type
// that is expected of it.
Object* ReadReference(const Runtime& runtime, Object* object, const char* name, std::string_view type) {
    if (!object) return nullptr;
    const auto& api = runtime.Functions();
    auto* field = runtime.FindField(api.il2cpp_object_get_class(object), name);
    if (!field || (api.il2cpp_field_get_flags(field) & 0x10u)) return nullptr;
    if (runtime.TypeName(api.il2cpp_field_get_type(field)) != type) return nullptr;
    Object* result{};
    api.il2cpp_field_get_value(object, field, &result);
    return result;
}

// The question of the game is answered.
//
// The game asks the player before it sends the request to the server. Only a
// common tip that the big map itself opened is answered here: the callback of
// its button has to belong to the big map. Any other question, the cost of a
// purchase for one, is left for the player.
bool AnswerTheQuestion(const Runtime& runtime, Context& c) {
    constexpr const char* kTip = "Lens.Gameplay.UI.PageCommonTip";
    constexpr const char* kBigMap = "Lens.Gameplay.UI.PageBigMap";
    const auto* call = TopPageCall(runtime);
    std::string seen;
    for (std::int32_t group = 0; group < 4; ++group) {
        Root page(runtime, TopPage(runtime, call, group));
        if (!page.get()) continue;
        const auto name = NameOf(runtime, page.get());
        seen += " " + name;
        if (name != kTip) continue;
        Object* options{};
        if (!Invoke(runtime, Member(runtime, page.get(), "get_options", {}, "Azur.Gameplay.UI.UIOptions"),
                page.get(), nullptr, options) || !options) {
            seen += "(no options)";
            continue;
        }
        Root optionsRoot(runtime, options);
        Root callback(runtime, ReadReference(runtime, optionsRoot.get(), "confirmCallback", "System.Action"));
        Object* target{};
        if (!Invoke(runtime, Member(runtime, callback.get(), "get_Target", {}, "System.Object"),
                callback.get(), nullptr, target) || !target) {
            seen += "(no owner)";
            continue;
        }
        Root targetRoot(runtime, target);
        const auto owner = NameOf(runtime, targetRoot.get());
        if (owner != kBigMap && !ReadReference(runtime, targetRoot.get(), "<>4__this", kBigMap)) {
            seen += "(asked by " + owner + ")";
            continue;
        }
        Object* ignored{};
        if (!Invoke(runtime, Member(runtime, page.get(), "OnClick_Confirm", {}, "System.Void"),
                page.get(), nullptr, ignored)) {
            seen += "(the button was refused)";
            continue;
        }
        Say(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "the question of the big map was answered, it was asked by " + owner);
        return true;
    }
    // The pages are said once, and again when they change: this runs at every
    // frame of the wait.
    if (seen != c.crossMapPages_) {
        c.crossMapPages_ = seen;
        Say(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "no question of the big map is there to answer, the pages on top are" +
            (seen.empty() ? std::string(" none") : seen));
    }
    return false;
}

// How long the question of the big map is waited for, and how long the map is
// waited for after it was answered.
constexpr double kQuestionWait = 3.0;
constexpr double kAnsweredWait = 15.0;
// How long the whole way may take.
constexpr double kCrossMapWait = 60.0;

double Clock() { return static_cast<double>(GetTickCount64()) / 1000.0; }

// Whether the scene of the map can hold the player.
bool SceneReady(const Runtime& runtime) {
    if (!WorldReady(runtime)) return false;
    Root map(runtime, MapService(runtime));
    const auto* prepared = Member(runtime, map.get(), "get_IsScenePrepared", {}, "System.Boolean");
    bool ready{};
    return map.get() && (!prepared ||
        (Value(runtime, prepared, map.get(), nullptr, ready) && ready));
}

// The way to a marker of another map ends here, whatever step it is at.
void CancelCrossMap(Context& c) {
    c.crossMapRequested.store(false);
    c.crossMapBusy.store(false);
    c.crossMapMove_ = false;
    c.crossMapPages_.clear();
    c.crossMove_ = {};
}

void BeginCrossMap(const Runtime& runtime, Context& c) {
    c.crossMove_.started = Clock();
    for (const auto& entry : c.markers_) {
        if (entry.uid != c.crossMove_.to.uid || entry.mapId != c.crossMove_.to.map) continue;
        c.crossMove_.asked = AskTheBigMap(runtime, c, entry);
        break;
    }
}

// One step of the way to a marker of another map. The big map is given a
// moment, then the game is asked to load the map on its own, and the player is
// put at the marker when the map is there.
void TickCrossMap(const Runtime& runtime, Context& c) {
    auto& move = c.crossMove_;
    const auto now = Clock();
    const auto stop = [&](std::uint32_t level, const std::string& text) {
        c.crossMapBusy.store(false);
        c.crossMapMove_ = false;
        Say(c, level, text);
    };
    if (now - move.started > kCrossMapWait) {
        stop(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "the player did not arrive in the map " +
            std::to_string(move.to.map) + " in time");
        return;
    }
    const auto world = CurrentWorldId(runtime);
    if (world != move.to.map) {
        move.readyAt = 0.0;
        if (world <= 0 || move.worldAsked) return;
        if (move.asked && move.answeredAt == 0.0 && now - move.started < kQuestionWait) {
            if (AnswerTheQuestion(runtime, c)) move.answeredAt = now;
            return;
        }
        if (move.answeredAt != 0.0 && now - move.answeredAt < kAnsweredWait) return;
        move.worldAsked = true;
        if (!SwitchMap(runtime, move.to.map)) {
            stop(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "the game refused to load the map " +
                std::to_string(move.to.map));
            return;
        }
        Say(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "the game is asked to load the map " + std::to_string(move.to.map));
        return;
    }
    if (!SceneReady(runtime)) {
        move.readyAt = 0.0;
        return;
    }
    if (move.readyAt == 0.0) move.readyAt = now;
    if (now - move.readyAt < 1.0) return;
    if (move.moves > 0) {
        if (now - move.movedAt < 2.0) return;
        const Vector3 place{static_cast<float>(move.to.position[0]), static_cast<float>(move.to.position[1]),
            static_cast<float>(move.to.position[2])};
        if (PlayerAt(c, place)) {
            stop(CABBIRD_CORE_LOG_LEVEL_V1_INFO, "the player is at the marker of the map " +
                std::to_string(move.to.map));
            return;
        }
        if (move.moves >= 3) {
            stop(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "the player is in the map " + std::to_string(move.to.map) +
                " and did not come to the marker");
            return;
        }
    }
    ++move.moves;
    move.movedAt = now;
    c.crossMapMove_ = true;
}

// ---------------------------------------------------------------------------
// The scan
// ---------------------------------------------------------------------------

Walk Scan(const Runtime& runtime, Context& c) {
    Object* manager = MapManager(runtime, c);
    if (!manager) {
        // The game is not in the world yet.  This is not a fault: the plugin
        // reads the map again a moment later. The cursors are given back, so
        // the next try starts from the beginning.
        c.detail_ = "the game is not in the world yet";
        ResetScanCursors(c);
        return Walk::Retry;
    }
    if (c.scanStage_ == static_cast<std::uint32_t>(ScanStage::Idle)) {
        c.scanMapIds_ = MapIds(runtime, c, manager);
        c.scanMapIndex_ = 0;
        const auto worldId = CurrentWorldId(runtime);
        if (worldId > 0) c.worldId_.store(worldId);
        c.markers_.clear();
        c.kinds_.clear();
        c.scanSeenNodes_.clear();
        c.nodeCursorKind_ = kSievingFirst;
        c.nodeCursorIndex_ = 0;
        c.mapNodeReadFailed_ = false;
        c.scanStage_ = static_cast<std::uint32_t>(ScanStage::Nodes);
        c.detail_ = "reading map markers";
        return Walk::Progress;
    }
    if (c.scanStage_ == static_cast<std::uint32_t>(ScanStage::Nodes)) {
        if (c.scanMapIndex_ < c.scanMapIds_.size()) {
            const std::int32_t mapId = c.scanMapIds_[c.scanMapIndex_];
            c.mapNodeReadFailed_ = false;
            // One frame reads a bounded number of nodes; the map is left when
            // its walk says every node was read.
            if (!ReadNodesGuarded(runtime, c, manager, mapId, c.scanSeenNodes_)) {
                c.detail_ = "reading map markers";
                return Walk::Progress;
            }
            if (c.mapNodeReadFailed_) {
                char message[192]{};
                std::snprintf(message, sizeof(message),
                    "MapMarkers: a fault in the game's memory while the map was read: %s", c.step_);
                if (c.core && c.core->log)
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
            }
            ++c.scanMapIndex_;
            c.detail_ = "reading map markers";
            return Walk::Progress;
        }
        c.scanStage_ = static_cast<std::uint32_t>(ScanStage::Viewpoints);
        c.detail_ = "reading viewpoints";
        return Walk::Progress;
    }
    if (c.scanStage_ == static_cast<std::uint32_t>(ScanStage::Viewpoints)) {
        ReadViewpoints(runtime, c);
        c.scanStage_ = static_cast<std::uint32_t>(ScanStage::EggGroups);
        c.detail_ = "reading egg groups";
        return Walk::Progress;
    }
    if (c.scanStage_ == static_cast<std::uint32_t>(ScanStage::EggGroups)) {
        c.allEggPlaces_.clear();
        ReadEggGroups(runtime, c);
        c.scanStage_ = static_cast<std::uint32_t>(ScanStage::Chests);
        c.detail_ = "reading chests";
        return Walk::Progress;
    }
    if (c.scanStage_ == static_cast<std::uint32_t>(ScanStage::Chests)) {
        ReadChests(runtime, c);
        c.scanStage_ = static_cast<std::uint32_t>(ScanStage::Progress);
        c.detail_ = "reading progress";
        return Walk::Progress;
    }
    if (c.scanStage_ == static_cast<std::uint32_t>(ScanStage::Progress)) {
        // The markers of the game are read under more than one kind, and the
        // same marker is kept once. This pass is cheap: it walks the list in
        // memory and asks the game nothing.
        std::set<std::tuple<std::int32_t, std::int32_t, std::int32_t>> seen;
        std::vector<Marker> unique;
        unique.reserve(c.markers_.size());
        for (auto& marker : c.markers_) {
            if (!seen.emplace(marker.kind, marker.sceneId, marker.id).second) continue;
            ++c.kinds_[marker.kind].count;
            unique.push_back(std::move(marker));
        }
        c.markers_ = std::move(unique);
        AssignAreas(c);
        MarkFinished(c);
        ReadProgress(runtime, c);
        ReadFinishedPlayables(runtime, c);
        for (auto& marker : c.markers_) {
            if (marker.expandId && c.finishedPlays_.count(static_cast<std::uint32_t>(marker.expandId))) {
                marker.complete = true;
                marker.hasProgress = true;
            }
        }
        c.scanCompleteIndex_ = 0;
        c.scanStage_ = static_cast<std::uint32_t>(ScanStage::Done);
        c.detail_ = "asking the world which goals are done";
        return Walk::Progress;
    }
    if (c.scanStage_ == static_cast<std::uint32_t>(ScanStage::Done)) {
        // The world knows which goals of the map are finished. The game is
        // asked about every marker, so the walk is given a budget per frame.
        auto* map = MapService(runtime);
        std::int32_t budget = kMarkerBudget;
        for (; c.scanCompleteIndex_ < c.markers_.size() && budget > 0;
             ++c.scanCompleteIndex_, --budget) {
            auto& marker = c.markers_[c.scanCompleteIndex_];
            if (marker.complete || !map) continue;
            const auto done = [&](std::int32_t id) {
                if (!id) return false;
                if (ObjectComplete(runtime, map, id)) return true;
                bool complete{}, active{};
                return ServerState(runtime, map, id, complete, active) && complete;
            };
            if (done(marker.id) || (marker.worldMapId != marker.id && done(marker.worldMapId))) {
                marker.complete = true;
                marker.hasProgress = true;
            }
        }
        if (c.scanCompleteIndex_ < c.markers_.size()) return Walk::Progress;
        c.scanStage_ = static_cast<std::uint32_t>(ScanStage::Eggs);
        c.detail_ = "reading eggs";
        return Walk::Progress;
    }
    if (c.scanStage_ == static_cast<std::uint32_t>(ScanStage::Eggs)) {
        ReadEggs(runtime, c);
        c.scanStage_ = static_cast<std::uint32_t>(ScanStage::Idle);
        c.scanMapIndex_ = 0;
        c.scanMapIds_.clear();
        c.scanSeenNodes_.clear();
        c.scanCompleteIndex_ = 0;
        c.detail_.clear();
        if (c.core && c.core->log) {
            const std::string detail = "MapMarkers: read " + std::to_string(c.markers_.size()) + " markers";
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE, StringView(detail));
        }
    }
    return Walk::Progress;
}

// ---------------------------------------------------------------------------
// Plugin lifecycle
// ---------------------------------------------------------------------------

// The reply inbox of the pickup is reset inside the frame of the game.
CabbirdStatusV1 CABBIRD_CALL ResetReplyEntry(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        cabbird::plugins::native::Runtime native(*api);
        c.pickupReply.Reset(native);
        c.pickupReplyObjectId = 0;
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// The state of the game is given back before the plugin stops.
//
// The plugin leaves a reply inbox behind, which holds a managed delegate and a
// dictionary of the game. This runs on the game thread, inside the frame of
// the game, so the inbox is reset there and not in the stop of the plugin.
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.pickupRunActive.store(false);
        c.pickupRunRequested.store(false);
        c.pickupStep_ = PickupStep::Idle;
        c.pickupButtonOpened_ = false;
        if (!c.il2cppV2 || !c.il2cppV2->with_runtime_v2) return Ok();
        const auto cleared = c.il2cppV2->with_runtime_v2(c.il2cppV2->user, ResetReplyEntry, &c);
        if (!Succeeded(cleared) && c.core && c.core->log) {
            const std::string detail = "MapMarkers stop: the reply inbox was not reset, code " +
                std::to_string(cleared.code);
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
        }
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** out) {
    try {
        if (!host || !out) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
        auto c = std::make_unique<Context>(host);
        c->core = Host(host).Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        c->ui = Host(host).Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        c->windows = Host(host).Query<CabbirdWindowServiceV1>(CABBIRD_WINDOW_SERVICE_V1_ID).get();
        c->config = Host(host).Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID).get();
        c->il2cpp = Host(host).Query<CabbirdIl2CppServiceV1>(CABBIRD_IL2CPP_SERVICE_V1_ID).get();
        c->il2cppV2 = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID).get();
        c->player = Host(host).Query<CabbirdUnityPlayerServiceV1>(CABBIRD_UNITY_PLAYER_SERVICE_V1_ID).get();
        c->teleport = Host(host).Query<CabbirdUnityPlayerTeleportServiceV1>(
            CABBIRD_UNITY_PLAYER_TELEPORT_SERVICE_V1_ID).get();
        c->lifecycle = Host(host).Query<CabbirdGameLifecycleServiceV1>(
            CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_VERSION).get();
        {
            const char* missing = nullptr;
            if (!c->ui || !c->ui->text || !c->ui->button_enabled || !c->ui->checkbox ||
                !c->ui->same_line || !c->ui->begin_table || !c->ui->table_next_row ||
                !c->ui->table_next_column || !c->ui->end_table) missing = "ui";
            else if (!c->windows || !c->windows->register_window || !c->windows->release_window ||
                !c->windows->state || !c->windows->begin || !c->windows->end) missing = "windows";
            else if (!c->config || !c->config->register_schema || !c->config->read ||
                !c->config->write_atomic) missing = "config";
            else if (!c->il2cpp || !c->il2cpp->with_runtime || !c->il2cpp->release_handles) missing = "il2cpp-v1";
            else if (!c->il2cppV2 || !c->il2cppV2->with_runtime_v2) missing = "il2cpp-v2";
            else if (!c->player || !c->player->snapshot) missing = "player";
            else if (!c->teleport || !c->teleport->teleport) missing = "teleport";
            else if (!c->lifecycle || !c->lifecycle->register_stop_cleanup ||
                !c->lifecycle->unregister_stop_cleanup) missing = "lifecycle";
            if (missing) {
                if (c->core && c->core->log) {
                    const std::string detail = std::string("MapMarkers load: a service is unavailable: ") + missing;
                    c->core->log(c->core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
                }
                return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
            }
        }

        CabbirdGenerationHandleV1 schema{};
        const auto registered = c->config->register_schema(c->config->user, StringView(kConfig), 1,
            {reinterpret_cast<const std::uint8_t*>(kSchema), std::strlen(kSchema)}, &schema);
        if (!Succeeded(registered)) return registered;

        std::size_t size{};
        std::uint32_t version{};
        const auto reading = c->config->read(c->config->user, StringView(kConfig), &version, {}, &size);
        if ((Succeeded(reading) || reading.code == CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) && size && size <= 4096 && version == 1) {
            std::vector<std::uint8_t> bytes(size);
            if (Succeeded(c->config->read(c->config->user, StringView(kConfig), &version,
                    {bytes.data(), bytes.size()}, &size)) && version == 1 && size <= bytes.size()) {
                try {
                    const auto stored = Json::parse(bytes.begin(), bytes.begin() + size);
                    const auto settings = Settings::from_json(stored);
                    if (settings.valid()) c->settings = settings;
                } catch (...) {}
            }
        }
        c->saves.Bind(host, c->config, kConfig, 1);
        *out = c.release();
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Map Markers");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("map-markers");
        spec.title = StringView(title);
        spec.initial_width = 860;
        spec.initial_height = 480;
        spec.minimum_width = 100;
        spec.minimum_height = 100;
        spec.maximum_width = 8192;
        spec.maximum_height = 8192;
        spec.default_open = 1;
        const auto registered = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(registered)) return registered;
        // The cleanup is registered before anything is put into the game, so
        // that the game is given back what was put there when the plugin stops.
        const auto cleanup = c.lifecycle->register_stop_cleanup(c.lifecycle->user, Cleanup, &c, &c.cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        ResetScanCursors(c);
        c.phase_ = Phase::Binding;
        c.command.store(static_cast<std::int32_t>(Command::Scan));
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.command.store(static_cast<std::int32_t>(Command::None));
        c.phase_ = Phase::Stopped;
        // The run of the pickups is ended here, and what it still had to walk
        // is dropped, so that a start does not go on with a run of before.
        c.pickupRunActive.store(false);
        c.pickupRunRequested.store(false);
        c.pickupRunIndex.store(0);
        c.pickupRunTotal.store(0);
        c.pickupQueue_.clear();
        c.pickupStep_ = PickupStep::Idle;
        ResetScanCursors(c);
        // Cleanup normally resets the inbox in Game domain. Release is the
        // lifecycle fallback after callbacks have drained; report a failed
        // release instead of silently retaining managed handles.
        const bool replyReleased = c.pickupReply.Release(c.il2cppV2);
        if (!replyReleased && c.core && c.core->log) {
            const std::string detail = "MapMarkers stop: pickup reply handles could not be released";
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
        }
        c.pickupReplyObjectId = 0;
        CancelCrossMap(c);
        {
            std::scoped_lock lock(c.manualMutex_);
            c.manualMove_.reset();
        }
        c.worldPoll_ = 0.0;
        // The handle of the page is given back here, after the callbacks have
        // drained. It is the only thing of this plugin that can outlive its
        // generation, so a refused release is a failure.
        if (c.pageBigMapHandle_) {
            const auto released = c.il2cpp->release_handles(c.il2cpp->user, &c.pageBigMapHandle_, 1);
            if (!Succeeded(released)) {
                if (c.core && c.core->log) {
                    const std::string detail = "MapMarkers stop: il2cpp handle release refused, code " +
                        std::to_string(released.code);
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
                }
                return Status(CABBIRD_STATUS_V1_FAILED);
            }
            c.pageBigMapHandle_ = {};
        }
        // The cleanup of the game ran before this, on the game thread. Its
        // registration is given up here; the context stays alive until the
        // unload, which is what the service asks for.
        if (c.cleanup.id) {
            const auto cleanup = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (!Succeeded(cleanup) && cleanup.code != CABBIRD_STATUS_V1_NOT_FOUND &&
                cleanup.code != CABBIRD_STATUS_V1_UNAVAILABLE && c.core && c.core->log) {
                const std::string detail = "MapMarkers stop: stop cleanup unregister refused, code " +
                    std::to_string(cleanup.code);
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
            }
            c.cleanup = {};
        }
        // A reload tears services down around this call, so a refused settings
        // flush or window release is a teardown race, not a leak of the plugin.
        if (!c.saves.Flush() && c.core && c.core->log) {
            const std::string detail = "MapMarkers stop: settings flush refused";
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
        }
        if (c.window.id) {
            const auto released = c.windows->release_window(c.windows->user, c.window);
            if (!Succeeded(released) && released.code != CABBIRD_STATUS_V1_NOT_FOUND &&
                released.code != CABBIRD_STATUS_V1_UNAVAILABLE && c.core && c.core->log) {
                const std::string detail = "MapMarkers stop: window release refused, code " +
                    std::to_string(released.code);
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
            }
            c.window = {};
        }
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL RuntimeWork(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const Runtime runtime(api->v1);
        cabbird::plugins::native::Runtime native(*api);
        if (c.phase_ == Phase::Binding || c.phase_ == Phase::Scanning) {
            if (c.retryIn_ > 0) {
                // The game was not ready yet.  The map is read again soon.
                --c.retryIn_;
            } else {
            const auto walk = Scan(runtime, c);
            if (walk == Walk::Retry) {
                // The game is not in the world yet.  The plugin waits and
                // reads the map again, instead of giving up for good.
                c.phase_ = Phase::Binding;
                c.retryIn_ = 60;
            } else if (walk == Walk::Fatal) {
                c.phase_ = Phase::Unavailable;
                c.detail_ = "the map could not be read";
                if (c.core && c.core->log) {
                    const std::string detail = "MapMarkers: the map could not be read: " + c.detail_;
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
                }
            } else {
                c.phase_ = c.scanStage_ == static_cast<std::uint32_t>(ScanStage::Idle)
                    ? Phase::Ready : Phase::Scanning;
            }
            // The markers are only given to the window once the whole scan is
            // done: a half-read map would show markers that are not there and
            // the eggs of the scan before.
            if (c.phase_ != Phase::Scanning) Publish(c);
            }
        }
        // A marker of another map. The game takes the player there.
        if (c.crossMapRequested.exchange(false)) BeginCrossMap(runtime, c);
        if (c.crossMapBusy.load()) TickCrossMap(runtime, c);
        // The traced targets are read again, on their own.
        if (c.tracedRequested.exchange(false)) {
            ReadTracedTargets(runtime, c);
            Publish(c);
            if (c.core && c.core->log) {
                const std::string detail = "MapMarkers: " + std::to_string(c.traced_.size()) +
                    " traced targets were read";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
        }
        // The run of the pickups is built and driven here, because the eggs and
        // the chests are read in the game domain.
        if (c.pickupRunRequested.exchange(false)) {
            c.pickupQueue_.clear();
            if (c.pickupRunDaily.load()) {
                // The chests the map service lists are walked by where they
                // stand.  A map the map service said nothing of is walked
                // place by place instead, because the player has to be in a
                // map for the game to make its chests there.  The places the
                // server already says are done, and the places in a map the
                // game does not name, are left out.
                ReadDailyChests(runtime, c);
                const auto maps = MapIds(runtime, c, nullptr);
                // Whether the map service has told this round's chests. It is
                // told by the objects it lists, and a chest that is opened
                // already is still listed: the list is complete from the moment
                // any object of it is there. The places are then not walked one
                // by one, for the round has no chest at most of them.
                bool listed = false;
                for (const auto& chest : c.dailyChests_)
                    if (chest.objectId != 0) listed = true;
                c.pickupDailyListKnown_ = listed;
                std::size_t chests = 0, places = 0, done = 0, unnamed = 0;
                for (const auto& chest : c.dailyChests_) {
                    if (chest.complete) {
                        ++done;
                        continue;
                    }
                    // One chest of the marker was asked for, by the number of
                    // its object. The number of a place is another number, and
                    // it can be the same as the number of an object.
                    if (!c.pickupRunAll.load() && chest.objectId != c.pickupRunSingle.load()) continue;
                    if (!maps.empty() &&
                        std::find(maps.begin(), maps.end(), chest.mapId) == maps.end()) {
                        ++unnamed;
                        continue;
                    }
                    // The map service lists the chests of the round once it
                    // lists any of them, and a chest that is opened already is
                    // listed as well. A place it lists no chest for has none
                    // this round, so it is not walked.
                    if (listed && !chest.pickable) continue;
                    Pickup item;
                    item.placeId = chest.id;
                    item.objectId = chest.pickable ? chest.objectId : 0;
                    item.objectType = chest.objectType;
                    item.mapId = chest.mapId;
                    item.position = chest.position;
                    item.isEgg = false;
                    item.isDaily = true;
                    c.pickupQueue_.push_back(item);
                    if (chest.pickable) ++chests; else ++places;
                    if (!c.pickupRunAll.load()) break;
                }
                if (c.core && c.core->log) {
                    const std::string detail = "MapMarkers: the run of the daily chests walks " +
                        std::to_string(chests) + " chests the map service lists and " +
                        std::to_string(places) + " places, " + std::to_string(done) +
                        " are opened already, " + std::to_string(unnamed) +
                        " are in a map the game does not name";
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                }
            } else {
                const auto world = CurrentWorldId(runtime);
                const bool all = c.pickupRunAll.load();
                const auto wanted = c.pickupRunSingle.load();
                std::set<std::int32_t> objects;
                for (const auto& egg : c.eggs_) {
                    if (!all && egg.id != wanted) continue;
                    // Check the position before a duplicate can claim the object id.
                    if (!CanPickEgg(egg, world)) continue;
                    if (all && !objects.insert(egg.objectId).second) continue;
                    Pickup item;
                    item.objectId = egg.objectId;
                    item.mapId = egg.mapId;
                    item.position = egg.position;
                    item.isEgg = true;
                    c.pickupQueue_.push_back(item);
                    if (!all) break;
                }
            }
            c.pickupRunIndex.store(0);
            c.pickupRunTotal.store(static_cast<std::int32_t>(c.pickupQueue_.size()));
            ResetPickupStep(c);
            c.pickupRunActive.store(!c.pickupQueue_.empty());
            if (c.core && c.core->log) {
                std::string detail = "MapMarkers: the run of the pickups walks " +
                    std::to_string(c.pickupQueue_.size()) + " objects";
                if (c.pickupRunDaily.load() && c.pickupQueue_.empty())
                    detail = std::string("MapMarkers: the run of the daily chests has nothing to walk: ") +
                        "every place is opened already or in a map the game does not name, or the map was not scanned";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
        }
        if (c.pickupRunActive.load()) RunPickup(runtime, native, c);
        // A window of the game that is in the way is closed when the plugin
        // begins, so that the player is not stuck behind it.
        if (!c.popupsClosed_) {
            c.popupsClosed_ = true;
        }
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        // The markers on the map. They are drawn over the game, under the
        // windows of the plugins.
        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open) return;
        int visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct End { Context& c; ~End() { c.windows->end(c.windows->user, c.window); } } end{c};
        if (!visible) return;

        const auto model = c.model.load();

        // The refresh, by hand and by itself.
        {
            const auto refresh = c.text.Text("action.refresh", "Refresh");
            if (c.ui->button_enabled(c.ui->user, StringView(refresh), 0, 0, true)) {
                c.command.store(static_cast<std::int32_t>(Command::Scan));
            }
            // The traced targets are read again, so a target the player has
            // just traced shows up.
            const auto refreshTraced = c.text.Text("action.refresh_traced",
                "Refresh the traced targets");
            if (c.ui->button_enabled(c.ui->user, StringView(refreshTraced), 0, 0, true)) {
                c.tracedRequested.store(true);
            }
        }

        // The kinds, each with a switch.
        if (model) {
            for (const auto& kind : kKinds) {
                std::uint32_t count = 0;
                bool enabled = true;
                const auto found = model->kinds.find(kind.type);
                if (found != model->kinds.end()) {
                    count = found->second.count;
                    enabled = found->second.enabled;
                }
                // The name of the kind, and the number of its markers. The
                // number of the kind follows the name, and it is not part of
                // the identity of the switch: the identity is the number of
                // the kind alone, so two kinds with the same name still have
                // their own switch.
                const auto kindName = c.text.Text(std::string("kind.") + kind.name,
                    std::string(kind.label));
                const auto countText = std::to_string(count);
                const std::array<std::string_view, 2> arguments{kindName, countText};
                const auto label = c.text.Format("kind.label", "{0} ({1})", arguments) +
                    "##kind" + std::to_string(kind.type);
                int on = enabled ? 1 : 0;
                if (c.ui->checkbox(c.ui->user, StringView(label), &on)) {
                    const int value = on;
                    Change(c, [type = kind.type, value](Settings& settings) { settings.enabled[type] = value; });
                    c.publishRequested.store(true);
                }
            }
        }

        // Whether only the map the player is in is listed.
        {
            int on = Snapshot(c).currentMapOnly ? 1 : 0;
            if (c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.current_map",
                    "Only the map I am in")), &on)) {
                const int value = on;
                Change(c, [value](Settings& settings) { settings.currentMapOnly = value != 0; });
                c.publishRequested.store(true);
            }
        }

        // Whether the goals that are finished are left out.
        {
            int on = Snapshot(c).hideDone ? 1 : 0;
            if (c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.hide_done",
                    "Only what is not finished")), &on)) {
                const int value = on;
                Change(c, [value](Settings& settings) { settings.hideDone = value != 0; });
                c.publishRequested.store(true);
            }
        }

        // The targets the player traces in the game.
        //
        // The game keeps the traced targets in several places, and the plugin
        // lists all of them, so every traced target can be reached.
        if (model && !model->traced.empty()) {
            const auto cell = [&](std::string_view text) {
                c.ui->table_next_column(c.ui->user);
                if (c.ui->text_wrapped) c.ui->text_wrapped(c.ui->user, StringView(text));
                else c.ui->text(c.ui->user, StringView(text));
            };
            if (c.ui->begin_table(c.ui->user, StringView("map-markers-traced"), 4,
                    CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
                c.ui->table_next_row(c.ui->user);
                cell(c.text.Text("table.traced_name", "Traced target"));
                cell(c.text.Text("table.traced_source", "Kind"));
                cell(c.text.Text("table.position", "World coordinates"));
                cell(c.text.Text("table.action", "Action"));
                for (std::size_t index = 0; index < model->traced.size(); ++index) {
                    const auto& target = model->traced[index];
                    c.ui->table_next_row(c.ui->user);
                    cell(target.name.empty() ? std::string("-") : target.name);
                    cell(TracedSourceText(c.text, target.source));
                    cell(std::to_string(target.position[0]) + ", " +
                        std::to_string(target.position[1]) + ", " +
                        std::to_string(target.position[2]));
                    c.ui->table_next_column(c.ui->user);
                    const auto button = std::string(c.text.Text("action.teleport", "Teleport")) +
                        "##tracked" + std::to_string(index);
                    if (c.ui->button_enabled(c.ui->user, StringView(button), 0, 0,
                            target.hasPosition)) {
                        {
                            // A traced target is not a marker of the list.
                            std::scoped_lock lock(c.manualMutex_);
                            c.manualMove_ = {-1, TracedMap(target),
                                {target.position[0], target.position[1], target.position[2]}};
                        }
                        if (c.core && c.core->log) {
                            const std::string detail = "MapMarkers: a traced target of the map " +
                                std::to_string(TracedMap(target)) + " was asked for, the player is in the map " +
                                std::to_string(c.worldId_.load());
                            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE, StringView(detail));
                        }
                    }
                }
                c.ui->end_table(c.ui->user);
            }
        }

        // The markers, grouped by the map they stand in, and by the kind they
        // belong to. The map the player is in comes first.
        if (model && !model->markers.empty()) {
            std::string previous;
            std::string previousArea;
            std::int32_t previousMap = -1;
            const auto cell = [&](std::string_view text) {
                c.ui->table_next_column(c.ui->user);
                if (c.ui->text_wrapped) c.ui->text_wrapped(c.ui->user, StringView(text));
                else c.ui->text(c.ui->user, StringView(text));
            };
            if (c.ui->begin_table(c.ui->user, StringView("map-markers-results"), 3,
                    CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
                c.ui->table_next_row(c.ui->user);
                cell(c.text.Text("table.name", "Name"));
                cell(c.text.Text("table.position", "World coordinates"));
                cell(c.text.Text("table.action", "Action"));
                for (const auto& marker : model->markers) {
                    // The map and the area the marker stands in. They are the
                    // title of the rows that follow.
                    if (marker.mapId != previousMap || marker.area != previousArea) {
                        c.ui->table_next_row(c.ui->user);
                        const auto mapName = MapName(c.text, marker.mapId);
                        std::string title = mapName.empty() ? std::to_string(marker.mapId)
                            : mapName;
                        if (!marker.area.empty()) title += " · " + marker.area;
                        cell(std::string(title));
                        cell("");
                        cell("");
                        previousMap = marker.mapId;
                        previousArea = marker.area;
                        previous.clear();
                    }
                    const Kind* entry = nullptr;
                    for (const auto& candidate : kKinds)
                        if (candidate.type == marker.kind) { entry = &candidate; break; }
                    const auto label = entry ? c.text.Text(std::string("kind.") + entry->name,
                        std::string(entry->label)) : std::to_string(marker.kind);
                    if (label != previous) {
                        c.ui->table_next_row(c.ui->user);
                        cell(label);
                        cell("");
                        cell("");
                        previous = label;
                    }
                    c.ui->table_next_row(c.ui->user);
                    cell(marker.name.empty() ? marker.area : marker.name);
                    cell(std::to_string(marker.position.x) + ", " + std::to_string(marker.position.y) +
                        ", " + std::to_string(marker.position.z));
                    c.ui->table_next_column(c.ui->user);
                    if (marker.hasProgress && marker.complete) {
                        c.ui->text(c.ui->user, StringView(c.text.Text("state.done", "Done")));
                    } else {
                        const std::string button = std::string(c.text.Text("action.teleport", "Teleport")) +
                            "##teleport" + std::to_string(marker.uid) + "_" + std::to_string(marker.kind);
                        if (c.ui->button_enabled(c.ui->user, StringView(button), 0, 0, marker.hasPosition)) {
                            // Whether the marker stands in another map is
                            // decided when the player is moved.
                            std::scoped_lock lock(c.manualMutex_);
                            c.manualMove_ = {marker.uid, marker.mapId,
                                {marker.position.x, marker.position.y, marker.position.z}};
                        }
                        // A chest that opens itself can also be opened by the
                        // run, which takes the player to it and asks the game
                        // to open it.
                        if (marker.kind == kChestKind && IsDailyChestObject(marker.objectType) &&
                            !c.pickupRunActive.load()) {
                            c.ui->same_line(c.ui->user, 0.0f, 6.0f);
                            const std::string open = std::string(c.text.Text("action.open_chest", "Open")) +
                                "##open" + std::to_string(marker.uid) + "_" + std::to_string(marker.kind);
                            if (c.ui->button_enabled(c.ui->user, StringView(open), 0, 0, marker.hasPosition)) {
                                c.pickupRunPicked.store(0);
                                c.pickupRunSkipped.store(0);
                                c.pickupRunAll.store(false);
                                c.pickupRunDaily.store(marker.daily);
                                c.pickupRunSingle.store(marker.id);
                                c.pickupRunRequested.store(true);
                            }
                        }
                    }
                }
                c.ui->end_table(c.ui->user);
            }
        }

        // The chests of the world.
        if (model && !model->markers.empty()) {
            // The run that opens the chests, and the way to stop it.
            {
                const auto pick = c.text.Text("action.pick_chests", "Open every chest");
                if (c.ui->button_enabled(c.ui->user, StringView(pick), 0, 0,
                        !c.pickupRunActive.load())) {
                    c.pickupRunPicked.store(0);
                    c.pickupRunSkipped.store(0);
                    c.pickupRunAll.store(true);
                    c.pickupRunDaily.store(true);
                    c.pickupRunSingle.store(0);
                    c.pickupRunRequested.store(true);
                }
                if (c.pickupRunActive.load() && c.pickupRunDaily.load()) {
                    const auto stop = c.text.Text("action.stop_chests", "Stop");
                    if (c.ui->button_enabled(c.ui->user, StringView(stop), 0, 0, true)) {
                        c.pickupRunActive.store(false);
                        c.pickupRunRequested.store(false);
                    }
                    const std::string index = std::to_string(c.pickupRunIndex.load() + 1);
                    const std::string total = std::to_string(c.pickupRunTotal.load());
                    const std::string picked = std::to_string(c.pickupRunPicked.load());
                    const std::array<std::string_view, 3> arguments{index, total, picked};
                    const auto label = c.text.Format("state.picking_chests",
                        "Opening the chests {0}/{1}, {2} opened", arguments);
                    c.ui->text(c.ui->user, StringView(label));
                }
            }
        }

        // The kibo eggs of the world.
        if (model && !model->eggs.empty()) {
            const auto world = c.worldId_.load();
            // The run that picks the eggs up, and the way to stop it.
            {
                const auto pick = c.text.Text("action.pick_eggs", "Pick up every egg");
                const bool canPick = !c.pickupRunActive.load() &&
                    std::any_of(model->eggs.begin(), model->eggs.end(),
                        [world](const Egg& egg) { return CanPickEgg(egg, world); });
                if (c.ui->button_enabled(c.ui->user, StringView(pick), 0, 0, canPick)) {
                    c.pickupRunPicked.store(0);
                    c.pickupRunSkipped.store(0);
                    c.pickupRunAll.store(true);
                    c.pickupRunDaily.store(false);
                    c.pickupRunSingle.store(0);
                    c.pickupRunRequested.store(true);
                }
                if (c.pickupRunActive.load() && !c.pickupRunDaily.load()) {
                    const auto stop = c.text.Text("action.stop_eggs", "Stop");
                    if (c.ui->button_enabled(c.ui->user, StringView(stop), 0, 0, true)) {
                        c.pickupRunActive.store(false);
                        c.pickupRunRequested.store(false);
                    }
                    const std::string index = std::to_string(c.pickupRunIndex.load() + 1);
                    const std::string total = std::to_string(c.pickupRunTotal.load());
                    const std::string picked = std::to_string(c.pickupRunPicked.load());
                    const std::array<std::string_view, 3> arguments{index, total, picked};
                    const auto label = c.text.Format("state.picking",
                        "Picking up the eggs {0}/{1}, {2} taken", arguments);
                    c.ui->text(c.ui->user, StringView(label));
                }
            }
            // The eggs themselves.
            const auto cell = [&](std::string_view text) {
                c.ui->table_next_column(c.ui->user);
                if (c.ui->text_wrapped) c.ui->text_wrapped(c.ui->user, StringView(text));
                else c.ui->text(c.ui->user, StringView(text));
            };
            if (c.ui->begin_table(c.ui->user, StringView("map-markers-eggs"), 5,
                    CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
                c.ui->table_next_row(c.ui->user);
                cell(c.text.Text("table.egg", "Egg"));
                cell(c.text.Text("table.egg_state", "State"));
                cell(c.text.Text("table.egg_map", "Map"));
                cell(c.text.Text("table.position", "World coordinates"));
                cell(c.text.Text("table.action", "Action"));
                for (const auto& egg : model->eggs) {
                    c.ui->table_next_row(c.ui->user);
                    cell(std::to_string(egg.id));
                    cell(egg.complete ? c.text.Text("state.done", "Done") : c.text.Text("state.egg_live", "spawned now"));
                    cell(egg.mapName.empty() ? std::to_string(egg.mapId) : egg.mapName);
                    cell(egg.hasPosition ? std::to_string(egg.position.x) + ", " + std::to_string(egg.position.y) +
                        ", " + std::to_string(egg.position.z) : "-");
                    c.ui->table_next_column(c.ui->user);
                    const std::string button = std::string(c.text.Text("action.pick_egg",
                        "Pick up")) + "##egg" + std::to_string(egg.id);
                    if (c.ui->button_enabled(c.ui->user, StringView(button), 0, 0,
                            CanPickEgg(egg, world) && !c.pickupRunActive.load())) {
                        c.pickupRunPicked.store(0);
                        c.pickupRunSkipped.store(0);
                        c.pickupRunAll.store(false);
                        c.pickupRunDaily.store(false);
                        c.pickupRunSingle.store(egg.id);
                        c.pickupRunRequested.store(true);
                    }
                }
                c.ui->end_table(c.ui->user);
            }
        }
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL WorldWork(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        *static_cast<std::int32_t*>(raw) = CurrentWorldId(Runtime(api->v1));
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// Asks the game which map the player is in, or zero when the game does not say.
//
// The scan reads the map once, and the player can change the map after it. The
// list is made again when the map is another one.
std::int32_t RefreshWorld(Context& c) {
    std::int32_t world{};
    if (!Succeeded(c.il2cppV2->with_runtime_v2(c.il2cppV2->user, WorldWork, &world))) return 0;
    if (world > 0 && c.worldId_.exchange(world) != world && c.phase_ == Phase::Ready) Publish(c);
    return world;
}

// The player is moved to a place of the map the player is in. The host does it
// on a game tick, so it is asked for outside of the game domain.
void MovePlayer(Context& c, const std::array<double, 3>& position) {
    std::string failure;
    if (!c.teleport) failure = "the teleport is unavailable";
    else if (!c.player) failure = "the player is unavailable";
    else {
        CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
        const auto status = c.player->snapshot(c.player->user, &snapshot);
        if (!Succeeded(status)) failure = "the player could not be read";
        else {
            CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
            request.entity_id = snapshot.entity_id;
            request.position[0] = position[0];
            request.position[1] = position[1];
            request.position[2] = position[2];
            const auto moved = c.teleport->teleport(c.teleport->user, &request);
            if (!Succeeded(moved)) failure = "the move was refused, code " + std::to_string(moved.code);
        }
    }
    if (!failure.empty()) Say(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "the move failed: " + failure);
}

void CABBIRD_CALL Update(void* raw, double delta) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (c.publishRequested.exchange(false)) Publish(c);
        if (c.command.exchange(static_cast<std::int32_t>(Command::None)) ==
            static_cast<std::int32_t>(Command::Scan)) {
            // A scan that is already running is cut here, not at its next
            // stage. The replacement scan starts from clean cursors.
            ResetScanCursors(c);
            c.phase_ = Phase::Binding;
            c.markers_.clear();
            Publish(c);
        }
        if (c.phase_ == Phase::Ready && (c.worldPoll_ -= std::max(0.0, delta)) <= 0.0) {
            c.worldPoll_ = 1.0;
            static_cast<void>(RefreshWorld(c));
        }
        std::optional<Context::ManualMove> manual;
        {
            std::scoped_lock lock(c.manualMutex_);
            manual = std::exchange(c.manualMove_, std::nullopt);
        }
        if (manual) {
            // A marker of another map is reached by the game itself, because
            // the coordinates of the other map do not mean anything here. A
            // traced target has no marker to reach it by, and a place is not
            // used when the game does not say which map the player is in.
            const auto world = RefreshWorld(c);
            const auto map = manual->map;
            const bool other = map > 0 && map != world;
            // What is asked for now takes the place of what was asked before.
            CancelCrossMap(c);
            if (other && (world <= 0 || manual->uid < 0)) {
                if (c.core && c.core->log) {
                    const std::string detail = "MapMarkers: the player is not moved, the place is in the map " +
                        std::to_string(map) + " and the player is in the map " + std::to_string(world);
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
                }
            } else if (other) {
                c.crossMove_.to = *manual;
                c.crossMapRequested.store(true);
                c.crossMapBusy.store(true);
                if (c.core && c.core->log) {
                    const std::string detail = "MapMarkers: the player is taken to the marker " +
                        std::to_string(manual->uid) + " of another map";
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                }
            } else {
                // The player is moved to the marker. The place of the marker is
                // the place in the world, and the map shares one set of
                // coordinates, so it is the place the player has to go to.
                MovePlayer(c, manual->position);
            }
        }
        // A run of the pickups moves the player too, so it ends the way to a
        // marker of another map.
        if (c.pickupRunRequested.load()) CancelCrossMap(c);
        // The stopped state is left by the start alone: a frame that comes
        // after the stop must not begin a scan the player did not ask for.
        // The map is read when the player asks for it with the refresh
        // button, and once when the plugin starts. The traced targets are
        // read when the player asks for them.
        if (c.phase_ == Phase::Binding || c.phase_ == Phase::Scanning || c.tracedRequested.load() ||
            c.crossMapBusy.load() || c.crossMapRequested.load() ||
            c.pickupRunActive.load() || c.pickupRunRequested.load()) {
            const auto status = c.il2cppV2->with_runtime_v2(c.il2cppV2->user, RuntimeWork, &c);
            if (!Succeeded(status)) {
                c.phase_ = Phase::Unavailable;
                if (c.core && c.core->log) {
                    const std::string detail = "MapMarkers: the game's own code could not be reached, code " +
                        std::to_string(status.code);
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
                }
                // The window must not keep the state of the frame before while
                // the game cannot be read.
                Publish(c);
            }
        }
        if (std::exchange(c.crossMapMove_, false)) MovePlayer(c, c.crossMove_.to.position);
        // The run of the eggs asked for a move.  The teleport service is a
        // write that the host applies on a game tick, so it is asked for here
        // and not in the game domain.
        if (c.pickupTeleportRequest.exchange(false)) {
            if (!c.teleport || !c.teleport->teleport || !c.player || !c.player->snapshot) return;
            CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
            if (!Succeeded(c.player->snapshot(c.player->user, &snapshot))) return;
            const auto position = c.pickupTeleportPosition.load();
            CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
            request.entity_id = snapshot.entity_id;
            request.position[0] = position[0];
            request.position[1] = position[1];
            request.position[2] = position[2];
            static_cast<void>(c.teleport->teleport(c.teleport->user, &request));
        }
    } catch (...) {}
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try { delete static_cast<Context*>(raw); } catch (...) {}
}

const CabbirdPluginDescriptorV1 kDescriptor = {
    sizeof(CabbirdPluginDescriptorV1),
    CABBIRD_PLUGIN_API_V1_MAJOR,
    CABBIRD_PLUGIN_API_V1_MINOR,
    cabbird::sdk::StringView("carolbicsi.map-markers"),
    cabbird::sdk::StringView("Map Markers"),
    cabbird::sdk::StringView("Cabbird"),
    cabbird::sdk::StringView("1.4.1"),
    Load,
    Start,
    Stop,
    Unload,
    Update,
    Draw,
};

}  // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = kDescriptor;
    return {CABBIRD_STATUS_V1_OK, 0, {nullptr, 0}};
}
