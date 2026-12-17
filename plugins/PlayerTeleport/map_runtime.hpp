// Metadata access ported from LA-Sakuya/Cabbird AzurPlugins (AGPL-3.0-only).
#pragma once
// Metadata-verified IL2CPP access shared by the Azur plugins. Everything here runs inside
// CabbirdIl2CppServiceV2::with_runtime_v2 (Game domain) and reports failures by
// throwing ManagedError, which callers catch at the callback boundary.
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/plugin_support/lua.hpp"
#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <optional>
#include <cstddef>

#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

namespace player_teleport {

using Runtime = cabbird::sdk::il2cpp::Context;
using Class = CabbirdIl2CppClassV1;
using Method = CabbirdMethodInfoV1;
using Object = CabbirdIl2CppObjectV1;
using Field = CabbirdFieldInfoV1;

// Unity value layouts (engine ABI, not game data).
struct Vec2 { float x{}, y{}; };
struct Vec3 { float x{}, y{}, z{}; };
struct Matrix4 { float columns[16]{}; };
static_assert(sizeof(Vec2) == 8 && sizeof(Vec3) == 12 && sizeof(Matrix4) == 64);
struct GroundOptions {
    bool knownHeight{true}, requireCollision{true}, immediate{true};
    float searchHeight{200};
    std::int32_t collisionMask{};
};

class ManagedError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
[[noreturn]] inline void Fail(std::string message) { throw ManagedError(std::move(message)); }
inline void Require(bool condition, std::string_view message) {
    if (!condition) Fail(std::string(message));
}

// The host's original export set is required by with_runtime. These appended
// reflection exports may still be absent and must be checked before shape lookup.
inline bool MetadataApiAvailable(const CabbirdIl2CppApiV1& api) noexcept {
    return api.struct_size >= sizeof(api) && api.api_version == 1 &&
        api.il2cpp_class_get_methods && api.il2cpp_method_get_name && api.il2cpp_method_get_param_count &&
        api.il2cpp_field_get_flags && api.il2cpp_field_static_get_value &&
        api.il2cpp_method_get_return_type && api.il2cpp_method_get_flags;
}
inline bool MetadataApiAvailable(const CabbirdIl2CppApiV2* api) noexcept {
    return api && api->struct_size >= offsetof(CabbirdIl2CppApiV2,il2cpp_type_is_byref) + sizeof(api->il2cpp_type_is_byref) &&
        api->api_version == 2 && MetadataApiAvailable(api->v1) && api->il2cpp_class_from_type &&
        api->il2cpp_class_is_valuetype && api->il2cpp_type_is_byref && api->il2cpp_class_value_size &&
        api->il2cpp_class_instance_size && api->il2cpp_field_get_offset;
}

class Managed final {
public:
    Managed(const Runtime& runtime, const CabbirdIl2CppApiV2& extended)
        : runtime_(runtime), api_(runtime.Functions()), extended_(extended) {}
    const Runtime& Context() const noexcept { return runtime_; }
    const CabbirdIl2CppApiV1& Api() const noexcept { return api_; }
    const CabbirdIl2CppApiV2& Api2() const noexcept { return extended_; }

    // The class with this full name; fails closed when two images define it.
    Class* FindClass(std::string_view namespaze, std::string_view name) const;
    Class* RequireClass(std::string_view namespaze, std::string_view name) const;
    // Exact shape: storage (static/instance), return type and every parameter type. The nearest
    // declaring class wins and two matching overloads there fail closed.
    const Method* FindMethod(Class* klass, std::string_view name, std::initializer_list<std::string_view> parameters,
                             std::string_view return_type, bool is_static = false) const;
    const Method* RequireMethod(Class* klass, std::string_view name,
                                std::initializer_list<std::string_view> parameters, std::string_view return_type,
                                bool is_static = false) const;
    Field* FindField(Class* klass, std::string_view name, std::string_view type) const;
    Field* RequireField(Class* klass, std::string_view name, std::string_view type) const;
    // A static reference field identified by name and the static flag (Cabbird's p_instance rule).
    Field* RequireStaticReference(Class* klass, std::string_view name) const;

    // Throws with the managed exception message on failure. `instance` is the object for reference
    // types and the unboxed payload for value types (see Unboxed()).
    Object* Call(const Method* method, void* instance = nullptr, std::initializer_list<void*> arguments = {}) const;
    void* Unboxed(Object* boxed) const;

    template <class T>
    T Value(Object* boxed, std::string_view type) const {
        Require(boxed != nullptr, "Managed value was null");
        Require(TypeOf(boxed) == type, "Managed value type mismatch: expected " + std::string(type));
        std::uint32_t alignment{};
        Require(extended_.il2cpp_class_value_size(api_.il2cpp_object_get_class(boxed), &alignment) == sizeof(T),
                "Managed value size mismatch: expected " + std::string(type));
        T value{};
        std::memcpy(&value, Unboxed(boxed), sizeof(T));
        return value;
    }
    template <class T>
    T Call(const Method* method, std::string_view type, void* instance = nullptr,
           std::initializer_list<void*> arguments = {}) const {
        return Value<T>(Call(method, instance, arguments), type);
    }
    template <class T>
    T Read(Object* self, Field* field) const {
        Require(self != nullptr && field != nullptr, "Managed field owner is unavailable");
        Require((api_.il2cpp_field_get_flags(field) & 0x10u) == 0, "Expected an instance field");
        const auto* type = api_.il2cpp_field_get_type(field);
        Require(type && !extended_.il2cpp_type_is_byref(type), "Managed field type is unavailable");
        auto* klass = extended_.il2cpp_class_from_type(type);
        Require(klass != nullptr, "Managed field class is unavailable");
        const bool value_type = extended_.il2cpp_class_is_valuetype(klass);
        std::uint32_t alignment{};
        const auto storage = value_type ? extended_.il2cpp_class_value_size(klass, &alignment) : sizeof(void*);
        Require(value_type != std::is_pointer_v<T> && storage == sizeof(T), "Managed field storage size mismatch");
        const auto offset = extended_.il2cpp_field_get_offset(field);
        const auto owner_size = extended_.il2cpp_class_instance_size(api_.il2cpp_object_get_class(self));
        Require(owner_size > 0 && offset <= static_cast<std::size_t>(owner_size) &&
            sizeof(T) <= static_cast<std::size_t>(owner_size) - offset, "Managed field exceeds its owner");
        T value{};
        api_.il2cpp_field_get_value(self, field, &value);
        return value;
    }

    Object* NewString(std::string_view text) const;
    std::string String(Object* value) const;
    std::string TypeOf(Object* value) const;
    bool DerivesFrom(Object* value, Class* base) const;

private:
    const Runtime& runtime_;
    const CabbirdIl2CppApiV1& api_;
    const CabbirdIl2CppApiV2& extended_;
};

}  // namespace player_teleport

namespace player_teleport {
// Kibo 0x180004410 order: Assembly-CSharp first, then every other image. A tool or hot-update
// assembly may carry a second class with the same full name; ambiguity inside a tier fails closed.
inline Class* Managed::FindClass(std::string_view namespaze, std::string_view name) const {
    const std::string ns(namespaze), short_name(name);
    std::size_t count{};
    auto* domain = api_.il2cpp_domain_get();
    if (!domain) return nullptr;
    const auto** assemblies = api_.il2cpp_domain_get_assemblies(domain, &count);
    if (!assemblies || count > 4096) return nullptr;
    const auto gameplay = [&](CabbirdIl2CppImageV1* image) {
        const char* raw = api_.il2cpp_image_get_name(image);
        const std::string_view image_name = raw ? raw : "";
        return image_name == "Assembly-CSharp" || image_name == "Assembly-CSharp.dll";
    };
    for (int tier = 0; tier < 2; ++tier) {
        Class* match{};
        for (std::size_t i = 0; i < count; ++i) {
            auto* image = assemblies[i] ? api_.il2cpp_assembly_get_image(assemblies[i]) : nullptr;
            if (!image || gameplay(image) != (tier == 0)) continue;
            auto* klass = api_.il2cpp_class_from_name(image, ns.c_str(), short_name.c_str());
            if (!klass || klass == match) continue;
            if (match) return nullptr;
            match = klass;
        }
        if (match) return match;
    }
    return nullptr;
}

inline Class* Managed::RequireClass(std::string_view namespaze, std::string_view name) const {
    auto* klass = FindClass(namespaze, name);
    if (!klass) Fail("Missing or ambiguous class " + std::string(namespaze) + "." + std::string(name));
    return klass;
}

inline const Method* Managed::FindMethod(Class* klass, std::string_view name,
                                  std::initializer_list<std::string_view> parameters, std::string_view return_type,
                                  bool is_static) const {
    for (auto* current = klass; current; current = api_.il2cpp_class_get_parent(current)) {
        const Method* match{};
        bool ambiguous{};
        void* iterator{};
        while (const auto* method = api_.il2cpp_class_get_methods(current, &iterator)) {
            const char* candidate = api_.il2cpp_method_get_name(method);
            if (!candidate || name != candidate || api_.il2cpp_method_get_param_count(method) != parameters.size())
                continue;
            std::uint32_t implementation{};
            if (((api_.il2cpp_method_get_flags(method, &implementation) & 0x10u) != 0) != is_static) continue;
            if (runtime_.TypeName(api_.il2cpp_method_get_return_type(method)) != return_type) continue;
            std::uint32_t index{};
            bool matches = true;
            for (const auto expected : parameters) {
                if (runtime_.TypeName(api_.il2cpp_method_get_param(method, index++)) != expected) {
                    matches = false;
                    break;
                }
            }
            if (!matches) continue;
            if (match) ambiguous = true;
            match = method;
        }
        if (match) return ambiguous ? nullptr : match;
    }
    return nullptr;
}

inline const Method* Managed::RequireMethod(Class* klass, std::string_view name,
                                     std::initializer_list<std::string_view> parameters,
                                     std::string_view return_type, bool is_static) const {
    Require(klass != nullptr, "Method owner class is unavailable: " + std::string(name));
    const auto* method = FindMethod(klass, name, parameters, return_type, is_static);
    if (!method) Fail("Missing method signature " + std::string(name));
    return method;
}

inline Field* Managed::FindField(Class* klass, std::string_view name, std::string_view type) const {
    const std::string owned(name);
    auto* field = klass ? runtime_.FindField(klass, owned.c_str()) : nullptr;
    if (!field || (api_.il2cpp_field_get_flags(field) & 0x10u) != 0 ||
        runtime_.TypeName(api_.il2cpp_field_get_type(field)) != type) return nullptr;
    return field;
}

inline Field* Managed::RequireField(Class* klass, std::string_view name, std::string_view type) const {
    auto* field = FindField(klass, name, type);
    if (!field) Fail("Missing field " + std::string(name) + " : " + std::string(type));
    return field;
}

inline Field* Managed::RequireStaticReference(Class* klass, std::string_view name) const {
    const std::string owned(name);
    auto* field = klass ? runtime_.FindField(klass, owned.c_str()) : nullptr;
    if (!field || (api_.il2cpp_field_get_flags(field) & 0x10u) == 0)
        Fail("Missing static field " + std::string(name));
    return field;
}

inline Object* Managed::Call(const Method* method, void* instance, std::initializer_list<void*> arguments) const {
    Require(method != nullptr, "Managed method is unavailable");
    Object* result{};
    Object* exception{};
    void** argv = arguments.size() ? const_cast<void**>(arguments.begin()) : nullptr;
    if (!runtime_.Invoke(method, static_cast<Object*>(instance), argv, &result, &exception))
        Fail(exception ? cabbird::plugins::ExceptionMessage(runtime_, exception) : "Managed call faulted");
    return result;
}

inline void* Managed::Unboxed(Object* boxed) const {
    Require(boxed != nullptr, "Managed value was null");
    auto* raw = api_.il2cpp_object_unbox(boxed);
    Require(raw != nullptr, "Managed value could not be unboxed");
    return raw;
}

inline Object* Managed::NewString(std::string_view text) const {
    Require(text.find('\0') == std::string_view::npos, "Managed string contains NUL");
    const std::string owned(text);
    auto* value = api_.il2cpp_string_new(owned.c_str());
    Require(value != nullptr, "Managed string allocation failed");
    return value;
}

inline std::string Managed::String(Object* value) const {
    if (!value) return {};
    return runtime_.ReadString(value, 1u << 16).value_or(std::string{});
}

inline std::string Managed::TypeOf(Object* value) const {
    if (!value) return {};
    auto* klass = api_.il2cpp_object_get_class(value);
    return klass ? runtime_.TypeName(api_.il2cpp_class_get_type(klass)) : std::string{};
}

inline bool Managed::DerivesFrom(Object* value, Class* base) const {
    if (!value || !base) return false;
    auto* klass = api_.il2cpp_object_get_class(value);
    for (unsigned depth = 0; klass && depth < 256; ++depth, klass = api_.il2cpp_class_get_parent(klass))
        if (klass == base) return true;
    return false;
}


} // namespace player_teleport

namespace player_teleport {

// Kibo world_map.cpp MapAction, using the SDK metadata invocation ABI.
class MapRuntime final {
public:
    void ValidateVector(const Managed& m, const char* name, std::size_t size,
                        std::initializer_list<const char*> fields) const {
        auto* klass = m.RequireClass("UnityEngine", name);
        std::uint32_t alignment{};
        Require(m.Api2().il2cpp_class_value_size(klass, &alignment) == size,
                "Unity value size mismatch");
        const auto header = m.Api2().il2cpp_class_instance_size(m.RequireClass("System", "Object"));
        std::size_t index{};
        for (const auto* field_name : fields) {
            auto* field = m.RequireField(klass, field_name, "System.Single");
            Require(m.Api2().il2cpp_field_get_offset(field) == header + sizeof(float) * index++,
                    "Unity value field order mismatch");
        }
    }

    std::int32_t CurrentWorld(const Managed& m) {
        if (!proxy_) {
            proxy_ = m.RequireMethod(m.RequireClass("Lens.Gameplay.Modules.Azur", "AzurWorld"),
                "get_proxyCenter", {}, "Azur.Gameplay.World.Proxy.ProxyManager", true);
            world_ = m.RequireMethod(m.RequireClass("Azur.Gameplay.World.Proxy", "ProxyManager"),
                "get_curWorldId", {}, "System.Int32");
        }
        auto* proxy = m.Call(proxy_);
        Require(proxy != nullptr, "World proxy is unavailable");
        return m.Call<std::int32_t>(world_, "System.Int32", proxy);
    }

    void BindMap(const Managed& m) {
        if (map_bound_) return;
        ValidateVector(m, "Vector2", sizeof(Vec2), {"x", "y"});
        ValidateVector(m, "Vector3", sizeof(Vec3), {"x", "y", "z"});
        ValidateVector(m, "Matrix4x4", sizeof(Matrix4),
            {"m00", "m10", "m20", "m30", "m01", "m11", "m21", "m31",
             "m02", "m12", "m22", "m32", "m03", "m13", "m23", "m33"});
        auto* ui = m.RequireClass("Azur.Gameplay.UI", "UIManager");
        shown_ = m.RequireMethod(ui, "IsPageShowed", {"System.String"}, "System.Boolean", true);
        page_ = m.RequireMethod(ui, "GetPage", {"System.String"}, "Azur.Gameplay.UI.Page", true);
        close_ = m.RequireMethod(ui, "Close",
            {"System.String", "Azur.Gameplay.UI.UIOptions", "System.Action", "System.Boolean"},
            "System.Void", true);
        page_class_ = m.RequireClass("Lens.Gameplay.UI", "PageBigMap");
        rect_ = m.RequireField(page_class_, "m_imgMap", "UnityEngine.RectTransform");
        data_ = m.RequireField(page_class_, "mapData", "Lens.Gameplay.UI.Map.MapBuilderData");
        auto* data = m.RequireClass("Lens.Gameplay.UI.Map", "MapBuilderData");
        scene_ = m.RequireField(data, "sceneId", "System.Int32");
        matrix_ = m.RequireField(data, "l2WMatrix", "UnityEngine.Matrix4x4");
        local_to_world_ = m.FindMethod(data, "LocalToWorld", {"UnityEngine.Vector3"}, "UnityEngine.Vector3");
        area_id_ = m.FindMethod(data, "get_areaId", {}, "System.Int32");
        if (auto* table = m.FindClass("Azur.Gameplay.Table", "TDWorldAreaTable"))
            area_data_ = m.FindMethod(table, "GetData", {"System.Int32", "System.Boolean"},
                "Azur.Gameplay.Table.TDWorldArea", true);
        if (auto* row = m.FindClass("Azur.Gameplay.Table", "TDWorldArea"))
            area_height_ = m.FindMethod(row, "get_height", {}, "System.Single");
        camera_ = m.RequireMethod(m.RequireClass("Lens.Framework.Managers", "CameraManager"),
            "get_uiCamera", {}, "UnityEngine.Camera", true);
        auto* screen = m.FindClass("UnityEngine", "Screen");
        width_ = screen ? m.FindMethod(screen, "get_width", {}, "System.Int32", true) : nullptr;
        height_ = screen ? m.FindMethod(screen, "get_height", {}, "System.Int32", true) : nullptr;
        screen_local_ = m.RequireMethod(m.RequireClass("UnityEngine", "RectTransformUtility"),
            "ScreenPointToLocalPointInRectangle",
            {"UnityEngine.RectTransform", "UnityEngine.Vector2", "UnityEngine.Camera", "UnityEngine.Vector2&"},
            "System.Boolean", true);
        map_bound_ = true;
    }

    std::optional<Vec3> Cursor(const Managed& m, float& search_height) {
        BindMap(m);
        auto* name = m.NewString("pageBigMap"); // Game page identifier, not UI copy.
        if (!m.Call<bool>(shown_, "System.Boolean", nullptr, {name})) return std::nullopt;
        auto* page = m.Call(page_, nullptr, {name});
        Require(page && m.Api().il2cpp_object_get_class(page) == page_class_, "Map page class does not match");
        auto* data = m.Read<Object*>(page, data_);
        auto* rect = m.Read<Object*>(page, rect_);
        Require(data && rect, "Map page data is unavailable");
        const auto scene = m.Read<std::int32_t>(data, scene_);
        Require(scene > 0 && scene == CurrentWorld(m), "The open map belongs to a different world");
        HWND window = GetAncestor(GetForegroundWindow(), GA_ROOT);
        DWORD pid{};
        wchar_t window_class[32]{};
        GetWindowThreadProcessId(window, &pid);
        Require(window && pid == GetCurrentProcessId() && GetClassNameW(window, window_class, 32) &&
            std::wstring_view(window_class) == L"UnityWndClass", "The game window must be in the foreground");
        POINT point{};
        RECT client{};
        Require(GetCursorPos(&point) && ScreenToClient(window, &point) && GetClientRect(window, &client),
                "Cannot read the cursor position");
        const auto width = client.right - client.left, height = client.bottom - client.top;
        Require(width > 0 && height > 0 && point.x >= 0 && point.y >= 0 && point.x <= width && point.y <= height,
                "The cursor is outside the game window");
        auto sw = width, sh = height;
        if (width_ && height_) {
            try {
                sw = m.Call<std::int32_t>(width_, "System.Int32");
                sh = m.Call<std::int32_t>(height_, "System.Int32");
            } catch (const ManagedError&) { sw = width; sh = height; }
        }
        if (sw <= 0 || sh <= 0) { sw = width; sh = height; }
        Vec2 cursor{static_cast<float>(point.x) * sw / width, static_cast<float>(height - point.y) * sh / height};
        Object* camera{};
        try { camera = m.Call(camera_); } catch (const ManagedError&) {} // Overlay maps accept a null camera.
        Vec2 local{};
        Require(m.Call<bool>(screen_local_, "System.Boolean", nullptr, {rect, &cursor, camera, &local}),
                "Cannot project the cursor onto the map");
        Vec3 result{};
        bool projected{};
        if (local_to_world_) {
            Vec3 input{local.x, local.y, 0};
            try {
                result = m.Call<Vec3>(local_to_world_, "UnityEngine.Vector3", data, {&input});
                projected = Finite(result);
            } catch (const ManagedError&) {} // The original map path then uses the validated matrix.
        }
        if (!projected) {
            const auto matrix = m.Read<Matrix4>(data, matrix_);
            const auto* a = matrix.columns;
            result = {a[0] * local.x + a[8] * local.y + a[12], a[1] * local.x + a[9] * local.y + a[13],
                      a[2] * local.x + a[10] * local.y + a[14]};
        }
        Require(std::isfinite(result.x) && std::isfinite(result.y) && std::isfinite(result.z) &&
                std::abs(result.x) <= 50000 && std::abs(result.z) <= 50000, "Map destination is invalid");
        search_height = 200;
        if (area_id_ && area_data_ && area_height_) {
            try {
                auto area = m.Call<std::int32_t>(area_id_, "System.Int32", data);
                if (area > 0) {
                    bool print_error{};
                    if (auto* row = m.Call(area_data_, nullptr, {&area, &print_error})) {
                        const auto area_height = m.Call<float>(area_height_, "System.Single", row);
                        if (std::isfinite(area_height) && area_height > 1 && area_height < 2000) search_height = area_height;
                    }
                }
            } catch (const ManagedError&) {} // The original table/height failure uses the 200 m search.
        }
        return result;
    }

    void CloseMap(const Managed& m) {
        BindMap(m);
        auto* name = m.NewString("pageBigMap");
        bool immediate = true;
        if (m.Call<bool>(shown_, "System.Boolean", nullptr, {name}))
            m.Call(close_, nullptr, {name, nullptr, nullptr, &immediate});
    }

    void BindGround(const Managed& m) {
        if (!ground_bound_) {
            ValidateVector(m, "Vector3", sizeof(Vec3), {"x", "y", "z"});
            auto* nav = m.RequireClass("Lens.Gameplay.Modules.BigWorld", "NavMeshManager");
            vertical_ = m.RequireMethod(nav, "VerticalSamplePositionNavmesh",
                {"UnityEngine.Vector3", "System.Single", "UnityEngine.Vector3&"}, "System.Boolean", true);
            sample_ = m.RequireMethod(nav, "SamplePosition",
                {"UnityEngine.Vector3", "UnityEngine.Vector3&", "System.Single", "System.Int32"},
                "System.Boolean", true);
            vertical_collision_ = m.RequireMethod(nav, "VerticalSamplePosition",
                {"UnityEngine.Vector3", "UnityEngine.Vector3&", "System.Int32", "System.Int32", "System.Single"},
                "System.Boolean", true);
            align_ = m.RequireMethod(nav, "AlignCollisionPosition",
                {"UnityEngine.Vector3", "System.Int32"}, "UnityEngine.Vector3", true);
            auto* scene = m.RequireClass("Lens.Gameplay.Managers.WorldScene", "WorldSceneManager");
            nearest_ = m.RequireMethod(scene, "FindNearestNavGroundPoint",
                {"UnityEngine.Vector3", "UnityEngine.Vector3&", "System.Single", "System.Single"},
                "System.Boolean", true);
            ground_height_ = m.RequireMethod(scene, "GetPositionHeightIgnoreWaterDepth",
                {"UnityEngine.Vector3"}, "System.Single", true);
            ground_bound_ = true;
        }
    }

    bool Ground(const Managed& m, Vec3 target, const GroundOptions& options, Vec3& result) {
        BindGround(m);
        Require(Finite(target) && std::abs(target.x) <= 50000 && std::abs(target.z) <= 50000,
                "Ground destination is invalid");
        Require(options.collisionMask > 0, "Ground collision mask is unavailable");
        const auto search = SearchHeight(options.searchHeight);
        bool found{};
        if (options.knownHeight) {
            found = Collision(m, target, target.y - 3.f, options.collisionMask, result);
            if (!found && !options.requireCollision) { result = target; found = true; }
        } else {
            float hint{};
            const bool hinted = HeightHint(m, target, hint);
            Vec3 surface = target;
            if (Surface(m, target, search, hinted, hint, surface)) {
                found = Collision(m, surface, surface.y - 2.4f, options.collisionMask, result);
                if (!found && !options.requireCollision) { result = surface; found = true; }
            } else if (hinted) {
                surface = {target.x, hint, target.z};
                found = Collision(m, surface, hint - 3.6f, options.collisionMask, result);
                if (!found && !options.requireCollision) { result = surface; found = true; }
            } else found = Collision(m, target, target.y - 60.f, options.collisionMask, result);
        }
        if (!found) return false;
        if (!options.requireCollision) {
            if (options.knownHeight) result = target;
            result.y += .55f;
        } else if (options.knownHeight) {
            target.y = std::abs(result.y - target.y) > 3.f || result.y < target.y - .5f
                ? target.y + .55f : result.y + .35f;
            result = target;
        } else result.y += options.immediate ? .45f : .55f;
        return true;
    }

    Vec3 GroundHold(const Managed& m, Vec3 target, bool known_height, float search_height) {
        BindGround(m);
        if (known_height) { target.y += 1.2f; return target; }
        float hint{};
        const bool hinted = HeightHint(m, target, hint);
        Vec3 surface{};
        if (Surface(m, target, SearchHeight(search_height), hinted, hint, surface)) target.y = surface.y + 3.f;
        else target.y = hinted ? hint + 25.f : std::clamp(target.y + 40.f, 80.f, 180.f);
        return target;
    }

private:
    static bool Finite(Vec3 value) {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }
    static bool GroundValid(Vec3 result, Vec3 target, float max_horizontal_squared = 400.f) {
        const auto dx = result.x - target.x, dz = result.z - target.z;
        return Finite(result) && result.y > -500 && result.y < 2000 &&
            dx * dx + dz * dz < max_horizontal_squared;
    }
    static float SearchHeight(float value) {
        return std::isfinite(value) && value > 1 && value < 2000 ? value : 200.f;
    }
    bool HeightHint(const Managed& m, Vec3 target, float& result) {
        Vec3 origin{target.x, 0, target.z};
        result = m.Call<float>(ground_height_, "System.Single", nullptr, {&origin});
        return std::isfinite(result) && result > -500 && result < 2000;
    }
    bool Collision(const Managed& m, Vec3 from, float bottom, std::int32_t collision_mask, Vec3& output) {
        if (from.y - bottom <= .1f) return false;
        if (from.y - bottom <= 14.f) {
            for (float height = from.y; height > bottom; height -= 1.2f) {
                Vec3 probe{from.x, height, from.z};
                const auto result = m.Call<Vec3>(align_, "UnityEngine.Vector3", nullptr, {&probe, &collision_mask});
                if (GroundValid(result, from, 16.f) && result.y < height - .005f && result.y >= bottom) {
                    output = result;
                    return true;
                }
            }
        }
        std::int32_t area = -1;
        auto depth = std::clamp(static_cast<std::int32_t>(std::ceil(from.y - bottom)), 2, 120);
        float step = .5f;
        auto result = from;
        if (m.Call<bool>(vertical_collision_, "System.Boolean", nullptr, {&from, &result, &area, &depth, &step}) &&
            GroundValid(result, from, 16.f) && result.y >= bottom && result.y < from.y - .005f) {
            output = result;
            return true;
        }
        return false;
    }
    bool Surface(const Managed& m, Vec3 target, float search, bool hinted, float hint, Vec3& output) {
        Vec3 origin{target.x, 0, target.z}, result = target;
        if (m.Call<bool>(vertical_, "System.Boolean", nullptr, {&origin, &search, &result}) && GroundValid(result, target)) {
            output = result;
            return true;
        }
        origin = {target.x, hinted ? hint : target.y, target.z};
        result = origin;
        float radius = 18.f, precision = 1.5f;
        if (m.Call<bool>(nearest_, "System.Boolean", nullptr, {&origin, &result, &radius, &precision}) && GroundValid(result, target)) {
            output = result;
            return true;
        }
        std::int32_t areas = -1;
        result = origin;
        if (m.Call<bool>(sample_, "System.Boolean", nullptr, {&origin, &result, &search, &areas}) && GroundValid(result, target)) {
            output = result;
            return true;
        }
        return false;
    }

    bool map_bound_{}, ground_bound_{};
    Class* page_class_{};
    Field *rect_{}, *data_{}, *scene_{}, *matrix_{};
    const Method *proxy_{}, *world_{}, *shown_{}, *page_{}, *close_{}, *camera_{}, *width_{}, *height_{},
        *screen_local_{}, *local_to_world_{}, *area_id_{}, *area_data_{}, *area_height_{},
        *vertical_{}, *sample_{}, *vertical_collision_{}, *align_{}, *nearest_{}, *ground_height_{};
};

} // namespace player_teleport
