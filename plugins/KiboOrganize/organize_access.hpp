#pragma once
#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/plugin_support/xlua_values.hpp"
#include "cabbird/plugin_support/automation.hpp"
#include <charconv>
#include <optional>

namespace kiboorganize {
namespace native = cabbird::plugins::native;
using Object = native::Object;
using Class = native::ClassInfo;
using Method = native::MethodInfo;
using cabbird::plugins::Json;
using cabbird::plugins::automation::Vec3;
using cabbird::plugins::automation::Require;

// The C++ owner reads existing game values. No source text is loaded, generated
// or executed; tables/functions here are supplied by the running game itself
class Access final {
public:
    explicit Access(native::Runtime& runtime) : r(runtime) {}
    native::Runtime& r;
    cabbird::plugins::xlua::Values& Lua() { if (!values_) values_.emplace(r); return *values_; }
    bool IsTable(Object* value) const { return Type(value) == "XLua.LuaTable"; }
    Object* Global(std::string_view name) { return Lua().GetGlobal(name); }
    Object* String(std::string_view text) { return r.String(text); }
    template<class T> Object* Box(T value) { return r.Box<T>(value); }
    std::string Type(Object* value) const { return r.TypeName(value); }
    Object* Get(Object* value, std::string_view name) {
        if (!value) return nullptr;
        if (IsTable(value)) return Lua().Get(value, name);
        auto* cls = r.Api().v1.il2cpp_object_get_class(value);
        const auto getter = "get_" + std::string(name);
        if (const auto* method = r.TryMethod(cls, getter, "@ref")) return r.Invoke(method, value);
        if (const auto* method = r.TryMethod(cls, getter, "@value")) return r.Invoke(method, value);
        if (auto* field = r.TryField(cls, name, "@ref")) return r.Read<Object*>(value, field);
        if (auto* field = r.TryField(cls, name, "@value")) return r.FieldBox(value, field);
        return nullptr;
    }
    Object* Get(Object* value, int key) {
        if (!value) return nullptr;
        if (IsTable(value)) return Lua().Get(value, Box<std::int32_t>(key));
        return Call(value, "get_Item", {Box<std::int32_t>(key)});
    }
    Object* Static(std::string_view type, std::string_view name) {
        auto* cls = r.Class(type);
        const auto getter = "get_" + std::string(name);
        if (const auto* method = r.TryMethod(cls, getter, "@ref", {}, true)) return r.Invoke(method);
        if (const auto* method = r.TryMethod(cls, getter, "@value", {}, true)) return r.Invoke(method);
        if (auto* field = r.TryField(cls, name, "@ref", true)) return r.Static<Object*>(field);
        if (auto* field = r.TryField(cls, name, "@value", true)) return r.FieldBox(nullptr, field);
        return nullptr;
    }
    Object* Call(Object* owner, std::string_view name, std::initializer_list<Object*> arguments = {}) {
        Require(owner != nullptr, "Game operation owner is unavailable: " + std::string(name));
        if (IsTable(owner)) {
            auto* function = Lua().Get(owner, name);
            Require(function != nullptr, "Existing game function is unavailable: " + std::string(name));
            std::vector<Object*> values{owner};
            values.insert(values.end(), arguments.begin(), arguments.end());
            const auto result = Lua().Call(function, values);
            return result.empty() ? nullptr : result.front();
        }
        return Invoke(r.Api().v1.il2cpp_object_get_class(owner), owner, name, arguments, false);
    }
    Object* StaticCall(std::string_view type, std::string_view name, std::initializer_list<Object*> arguments = {}) {
        return Invoke(r.Class(type), nullptr, name, arguments, true);
    }
    std::vector<Object*> Function(Object* function, std::initializer_list<Object*> arguments = {}) {
        Require(function != nullptr, "Game callback is unavailable");
        if (Type(function) == "XLua.LuaFunction") return Lua().Call(function, arguments);
        Require(r.Is(function, r.Class("System.Delegate")), "Game callback type is incompatible");
        auto* result = Call(function, "Invoke", arguments);
        return result ? std::vector<Object*>{result} : std::vector<Object*>{};
    }
    void Set(Object* owner, std::string_view name, Object* value) {
        Require(owner != nullptr, "Game value owner is unavailable");
        if (IsTable(owner)) { Lua().Set(owner, name, value); return; }
        auto* cls = r.Api().v1.il2cpp_object_get_class(owner);
        if (auto* field = r.TryField(cls, name, "@ref")) { r.SetRef(owner, field, value); return; }
        if (r.TryField(cls, name, "System.Boolean")) { r.Set<bool>(owner, name, "System.Boolean", Boolean(value)); return; }
        Call(owner, "set_" + std::string(name), {value});
    }
    std::vector<Object*> Items(Object* value) {
        if (!value) return {};
        if (!IsTable(value)) return r.Items(value);
        std::vector<Object*> result;
        for (auto* key : Lua().Keys(value)) result.push_back(Lua().Get(value, key));
        return result;
    }
    std::vector<int> Ints(Object* value) {
        if (!value) return {};
        if (Type(value) == "System.String") {
            std::vector<int> out; const auto text = Text(value);
            for (std::size_t i{}; i < text.size();) {
                if (text[i] < '0' || text[i] > '9') { ++i; continue; }
                int number{}; const auto parsed = std::from_chars(text.data() + i, text.data() + text.size(), number);
                Require(parsed.ec == std::errc{}, "Game integer list is invalid");
                out.push_back(number); i = static_cast<std::size_t>(parsed.ptr - text.data());
            }
            return out;
        }
        if (!IsTable(value) && r.Api().il2cpp_class_is_valuetype(r.Api().v1.il2cpp_object_get_class(value))) return {Int(value)};
        std::vector<int> out; for (auto* item : Items(value)) out.push_back(Int(item)); return out;
    }
    double Number(Object* value, double fallback = 0) {
        if (!value) return fallback;
        auto* cls = r.Api().v1.il2cpp_object_get_class(value);
        if (r.Api().il2cpp_class_is_enum(cls)) {
            Require(r.Matches(r.Api().v1.il2cpp_class_get_type(cls), "@enum32"), "Game enum is not Int32");
            return r.Value<std::int32_t>(value, Type(value));
        }
        const auto type = Type(value);
        if (type == "System.Double") return r.Value<double>(value);
        if (type == "System.Single") return r.Value<float>(value);
        if (type == "System.Int32") return r.Value<std::int32_t>(value);
        if (type == "System.UInt32") return r.Value<std::uint32_t>(value);
        if (type == "System.Int64") return static_cast<double>(r.Value<std::int64_t>(value));
        if (type == "System.UInt64") return static_cast<double>(r.Value<std::uint64_t>(value));
        throw std::runtime_error("Game value is not numeric");
    }
    int Int(Object* value, int fallback = 0) {
        const auto number = Number(value, fallback);
        Require(std::isfinite(number) && std::floor(number) == number && number >= INT32_MIN && number <= INT32_MAX,
            "Game value is not an Int32");
        return static_cast<int>(number);
    }
    bool Boolean(Object* value, bool fallback = false) { return value ? r.Value<bool>(value) : fallback; }
    bool False(Object* value) { return value && (Type(value) == "System.Boolean" ? !Boolean(value) : Number(value) == 0); }
    std::string Text(Object* value, std::string_view fallback = {}) {
        if (!value) return std::string(fallback);
        Require(Type(value) == "System.String", "Game value is not a string");
        const auto text = r.View().ReadString(value); Require(text.has_value(), "Game string is unavailable"); return *text;
    }
    Vec3 Position(Object* value) {
        Require(value != nullptr, "Game position is unavailable");
        if (Type(value) == "UnityEngine.Vector3") return r.Value<Vec3>(value, "UnityEngine.Vector3");
        const Vec3 result{static_cast<float>(Number(Get(value, "x"))), static_cast<float>(Number(Get(value, "y"))), static_cast<float>(Number(Get(value, "z")))};
        Require(std::isfinite(result.x) && std::isfinite(result.y) && std::isfinite(result.z), "Game position is not finite"); return result;
    }
    Object* World() { return Static("Lens.Gameplay.Modules.Azur.AzurWorld", "Instance"); }
    Object* Service() { return Static("Lens.Gameplay.Modules.Azur.AzurWorld", "service"); }
    Object* Map() { return Get(Service(), "map"); }
    int Scene() { return Int(Get(World(), "CurWorldId")); }
    std::string Name(Object* row) {
        auto* value = Get(row, "name");
        if (!value) return {};
        if (Type(value) == "System.String") return Text(value);
        return Text(Get(value, "value"));
    }
    Object* Table(std::string_view table, int id, bool errors = false) {
        return StaticCall("Azur.Gameplay.Table." + std::string(table), "GetData", {Box<std::int32_t>(id), Box<bool>(errors)});
    }
private:
    std::optional<cabbird::plugins::xlua::Values> values_;
    bool Compatible(const native::TypeInfo* parameter, Object* value) {
        const auto& api = r.Api();
        if (api.il2cpp_type_is_byref(parameter)) return false;
        auto* expected = api.il2cpp_class_from_type(parameter);
        if (!expected) return false;
        if (!value) return !api.il2cpp_class_is_valuetype(expected);
        auto* actual = api.v1.il2cpp_object_get_class(value);
        if (!api.il2cpp_class_is_valuetype(expected)) return api.v1.il2cpp_class_is_assignable_from(expected, actual);
        if (actual == expected) return true;
        const auto type = r.TypeName(parameter), incoming = Type(value);
        if (api.il2cpp_class_is_enum(expected)) return r.Matches(parameter, "@enum32") && incoming == "System.Int32";
        return (type == "System.Int32" || type == "System.UInt32" || type == "System.Single" || type == "System.Double") &&
            (incoming == "System.Int32" || incoming == "System.UInt32" || incoming == "System.Single" || incoming == "System.Double");
    }
    Object* Invoke(Class* cls, Object* owner, std::string_view name, std::initializer_list<Object*> arguments, bool stat) {
        const auto& api = r.Api();
        const Method* selected{};
        for (auto* current = cls; current && !selected; current = api.v1.il2cpp_class_get_parent(current)) {
            void* iterator{};
            while (const auto* method = api.v1.il2cpp_class_get_methods(current, &iterator)) {
                const char* actual = api.v1.il2cpp_method_get_name(method);
                if (!actual || name != actual || api.v1.il2cpp_method_get_param_count(method) != arguments.size()) continue;
                std::uint32_t implementation{};
                if (bool(api.v1.il2cpp_method_get_flags(method, &implementation) & 0x10U) != stat) continue;
                bool match = true; unsigned i{};
                for (auto* value : arguments) if (!Compatible(api.v1.il2cpp_method_get_param(method, i++), value)) { match = false; break; }
                if (!match) continue;
                Require(!selected, "Game method is ambiguous: " + std::string(name)); selected = method;
            }
        }
        Require(selected != nullptr, "Game method shape is unavailable: " + std::string(name));
        std::vector<void*> marshalled; unsigned i{};
        for (auto* value : arguments) {
            const auto* parameter = api.v1.il2cpp_method_get_param(selected, i++);
            auto* expected = api.il2cpp_class_from_type(parameter);
            if (!api.il2cpp_class_is_valuetype(expected)) { marshalled.push_back(value); continue; }
            const auto type = r.TypeName(parameter);
            if (Type(value) != type && !api.il2cpp_class_is_enum(expected)) {
                const auto number = Number(value);
                if (type == "System.Int32") value = Box<std::int32_t>(Int(value));
                else if (type == "System.UInt32") {
                    Require(std::isfinite(number) && number >= 0 && number <= UINT32_MAX && std::floor(number) == number, "Game argument is not UInt32");
                    value = Box<std::uint32_t>(static_cast<std::uint32_t>(number));
                } else if (type == "System.Single") value = Box<float>(static_cast<float>(number));
                else if (type == "System.Double") value = Box<double>(number);
            }
            std::uint32_t alignment{}; const auto size = api.il2cpp_class_value_size(expected, &alignment);
            Require(size > 0, "Game argument value shape is unavailable");
            marshalled.push_back(r.Payload(value, static_cast<std::size_t>(size)));
        }
        try { return r.Invoke(selected, owner, std::span<void* const>(marshalled.data(), marshalled.size())); }
        catch (const std::exception& error) { throw std::runtime_error("Game method invocation failed: " + std::string(name) + ": " + error.what()); }
    }
};
} // namespace kiboorganize
