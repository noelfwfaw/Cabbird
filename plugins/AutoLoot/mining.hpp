#pragma once

#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/plugin_support/xlua_values.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>

namespace auto_loot {
namespace n = cabbird::plugins::native;
namespace x = cabbird::plugins::xlua;

class Mining final {
    using Object = n::Object;
    using Runtime = n::Runtime;
    static constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
    static constexpr auto kService = "Azur.Gameplay.World.Service.SceneService";
    static constexpr auto kMap = "Azur.Gameplay.World.Service.Map.MapService";
    static constexpr auto kInteraction = "Azur.Gameplay.World.WorldInteract.WorldInteractObject";
    static constexpr auto kHost = "Azur.Gameplay.World.WorldInteract.WorldInteractHost";
    static constexpr auto kEntity = "Lens.Gameplay.Modules.BigWorld.WorldEntity";
    static constexpr auto kInteractType = "Protocal.Cs.WorldObjInteractType";

    struct Node { std::int32_t id{}; std::array<float, 3> position{}; int tool{}, steps{1}; };
    struct Metadata { std::array<float, 3> position{}; int tool{}, steps{1}; };
    struct Pending { Node node; int tool{}, config{}, steps{1}; std::uint64_t startedAt{}, sentAt{}, nextAt{}; };
    struct State { bool complete{}, present{}; std::uint32_t step{}, hp{}; };

    static Object* Static(Runtime& r, const char* type, const char* name, const char* result) {
        return r.Invoke(r.Method(type, name, result, {}, true));
    }
    static n::ClassInfo* ClassOf(Runtime& r, Object* object) {
        return r.Api().v1.il2cpp_object_get_class(object);
    }
    template<class T> static T Property(Runtime& r, Object* object, const char* name, const char* type) {
        const auto getter = std::string("get_") + name;
        return r.Value<T>(r.Invoke(r.Method(ClassOf(r, object), getter, type), object), type);
    }
    static Object* Table(Runtime& r, const char* owner, const char* row, std::int32_t id) {
        return r.Invoke(r.Method(owner, "GetData", row, {"System.Int32"}, true), nullptr, {&id});
    }
    static Object* Map(Runtime& r) {
        auto* service = Static(r, kWorld, "get_service", kService);
        auto* map = service ? r.Ref(service, "map", kMap) : nullptr;
        if (!map || !Property<bool>(r, map, "IsScenePrepared", "System.Boolean")) return nullptr;
        return map;
    }
    State ServerState(Runtime& r, Object* map, std::int32_t id) {
        auto* data = r.Invoke(r.Method(kMap, "GetServerData",
            "Azur.Gameplay.World.Service.Map.ObjectServerData", {"System.Int32"}), map, {&id});
        if (!data) return {r.Value<bool>(r.Invoke(r.Method(kMap, "IsObjectComplete", "System.Boolean", {"System.Int32"}), map, {&id})), false, 0, 0};
        const bool complete = r.Read<bool>(data, "complete", "System.Boolean");
        auto* state = r.FieldBox(data, "stateData", "Azur.Gameplay.World.Service.Map.CommonState.StateData");
        if (!state) return {complete, false, 0, 0};
        return {complete, true, r.Read<std::uint32_t>(state, "step", "System.UInt32"),
            r.Read<std::uint32_t>(state, "curHp", "System.UInt32")};
    }
    std::optional<Metadata> Resource(Runtime& r, std::int32_t id, std::int32_t city) {
        if (id <= 0) return {};
        if (const auto found = metadata_.find(id); found != metadata_.end()) return found->second;
        auto* mapRow = r.Invoke(r.Method("Azur.Gameplay.Table.TDWorldmapTable", "GetData",
            "Azur.Gameplay.Table.TDWorldmap", {"System.Int32", "System.Int32"}, true), nullptr, {&id, &city});
        if (!mapRow || Property<std::int32_t>(r, mapRow, "id", "System.Int32") != id ||
            Property<std::int32_t>(r, mapRow, "cityId", "System.Int32") != city) return {};
        const auto spawnerId = Property<std::int32_t>(r, mapRow, "spawnerId", "System.Int32");
        auto* point = r.Invoke(r.Method("Azur.Gameplay.Table.TDWorldmap", "get_Position", "UnityEngine.Vector3"), mapRow);
        if (!point) return {};
        const std::array<float, 3> position{r.Read<float>(point, "x", "System.Single"),
            r.Read<float>(point, "y", "System.Single"), r.Read<float>(point, "z", "System.Single")};
        if (!std::all_of(position.begin(), position.end(), [](float value) { return std::isfinite(value); })) return {};
        auto* spawner = Table(r, "Azur.Gameplay.Table.TDWorldSpawnerTable", "Azur.Gameplay.Table.TDWorldSpawner", spawnerId);
        if (!spawner) return {};
        auto* item = Table(r, "Azur.Gameplay.Table.TDWorldItemTable", "Azur.Gameplay.Table.TDWorldItem",
            Property<std::int32_t>(r, spawner, "resourceId", "System.Int32"));
        if (!item) return {};
        auto* templ = Table(r, "Azur.Gameplay.Table.TDWorldBreakableTemplateTable", "Azur.Gameplay.Table.TDWorldBreakableTemplate",
            Property<std::int32_t>(r, item, "templateId", "System.Int32"));
        if (!templ) return {};
        int tool = Property<std::int32_t>(r, templ, "toolTypeID", "System.Int32");
        float steps = Property<float>(r, templ, "allStep", "System.Single");
        const auto overwriteId = Property<std::int32_t>(r, item, "overwriteId", "System.Int32");
        if (overwriteId > 0) {
            auto* overwrite = Table(r, "Azur.Gameplay.Table.TDWorldBreakableOverwriteTable",
                "Azur.Gameplay.Table.TDWorldBreakableOverwrite", overwriteId);
            if (overwrite) {
                const auto replacementTool = Property<std::int32_t>(r, overwrite, "toolTypeID", "System.Int32");
                const auto replacementSteps = Property<float>(r, overwrite, "allStep", "System.Single");
                if (replacementTool != 0) tool = replacementTool;
                if (replacementSteps > 0) steps = replacementSteps;
            }
        }
        if (!std::isfinite(steps) || tool < 0 || tool > 2) return {};
        Metadata result{position, tool, static_cast<int>(std::clamp(std::floor(steps), 1.f, 20.f))};
        metadata_.emplace(id, result);
        return result;
    }
    int BestTool(Runtime& r, int type) {
        if (type == 0) return 0;
        auto* store = Static(r, "Lens.Gameplay.UI.CollectionToolStore", "GetStore", "Lens.Gameplay.UI.CollectionToolStore");
        if (!store) return 0;
        return r.Value<std::int32_t>(r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(store),
            "GetBestToolConfigId", "System.Int32", {"System.Int32"}), store, {&type}));
    }
    void SendState(Runtime& r, const Node& node, int tool, int config, int steps) {
        if (!messageChecked_) {
            const auto activeMessage = static_cast<std::uint32_t>(r.Enum("Protocal.ProtoID.CSProtoIDType", "CSProtoWorldObjInteract"));
            n::Require(activeMessage == stateMessage_, "Mining state message does not match the active compatibility profile");
            messageChecked_ = true;
        }
        x::Values values(r);
        auto* sender = values.GetGlobal("L_Net");
        n::Require(sender != nullptr, "Game network sender is unavailable");
        auto* packet = values.NewTable();
        auto* objects = values.NewTable();
        auto* entry = values.NewTable();
        auto* object = values.NewTable();
        auto* state = values.NewTable();
        values.Set(state, "step", values.Box(steps));
        values.Set(state, "complete", values.Box(false));
        values.Set(state, "cur_hp", values.Box<std::int32_t>(0));
        values.Set(object, "obj_id", values.Box(node.id));
        values.Set(object, "state_data", state);
        values.Set(entry, "obj", object);
        auto* vector = r.Box(node.position, "UnityEngine.Vector3");
        auto* serverPosition = r.Invoke(r.Method("ProtoHelper", "ToServerPos", "Protocal.Cs.Position",
            {"UnityEngine.Vector3"}, true), nullptr, {r.Payload(vector)});
        n::Require(serverPosition != nullptr, "Server mining position is unavailable");
        auto* wirePosition = values.NewTable();
        for (const char* axis : {"x", "y", "z"})
            values.Set(wirePosition, axis, values.Box(Property<std::int32_t>(r, serverPosition, axis, "System.Int32")));
        values.Set(entry, "pos", wirePosition);
        values.Set(entry, "interact_type", values.Box(r.Enum(kInteractType, tool == 0 ? "InteractAttacked" : "InteractCollectTool")));
        values.Set(entry, "tool_type", values.Box(tool));
        values.Set(entry, "tool_cfg_id", values.Box(config));
        values.Set(objects, values.Box<std::int32_t>(1), entry);
        values.Set(packet, "objs", objects);
        auto* controls = values.NewTable();
        values.Set(controls, "isMask", values.Box(false));
        values.CallMethod(sender, "sendMessage", {values.Box(static_cast<std::int32_t>(stateMessage_)), packet, nullptr, nullptr, controls});
    }
    void Interact(Runtime& r, Object* map, const Pending& pending) {
        int id = pending.node.id;
        int kind = r.Enum(kInteractType, pending.tool == 0 ? "InteractAttacked" : "InteractCollectTool");
        int tool = pending.tool, config = pending.config, zero{};
        bool no{}; std::uint32_t zero32{};
        const auto* method = r.Method(kMap, "TryInteractObject", "System.Void", {
            "System.Int32", "System.Int32", "System.Boolean", kInteractType, "System.Boolean",
            "Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Int32", "System.Int32",
            "Protocal.Cs.ExtWorldContext", "System.UInt32", "System.UInt32"});
        r.Invoke(method, map, {&id, &zero, &no, &kind, &no, nullptr, &tool, &config, nullptr, &zero32, &zero32});
    }
    void Poll(Runtime& r, Object* map, std::uint64_t now) {
        for (auto it = pending_.begin(); it != pending_.end();) {
            auto& pending = it->second;
            if (now - pending.startedAt > 10000) {
                due_[it->first] = now + 12000;
                it = pending_.erase(it);
                continue;
            }
            if (pending.nextAt > now) { ++it; continue; }
            const auto state = ServerState(r, map, it->first);
            if (state.complete) { due_[it->first] = now + 60000; it = pending_.erase(it); continue; }
            if (state.present && state.step >= static_cast<std::uint32_t>(pending.steps) && state.hp == 0) {
                Interact(r, map, pending);
                due_[it->first] = now + 12000;
                it = pending_.erase(it);
                continue;
            }
            if (now - pending.sentAt > 1200) {
                SendState(r, pending.node, pending.tool, pending.config, pending.steps);
                pending.sentAt = now;
                pending.nextAt = now + 600;
            } else pending.nextAt = now + 250;
            ++it;
        }
    }
public:
    void Configure(std::uint32_t stateMessage) {
        n::Require(stateMessage > 0, "Breakable state message is invalid");
        stateMessage_ = stateMessage;
    }
    void Reset() { pending_.clear(); due_.clear(); metadata_.clear(); scene_ = 0; }
    void Tick(const CabbirdIl2CppApiV2& api, bool enabled, std::uint64_t now) {
        Runtime r(api, &cache_);
        auto* world = Static(r, kWorld, "get_Instance", kWorld);
        if (!world) return;
        const auto city = Property<std::int32_t>(r, world, "CurWorldId", "System.Int32");
        if (city <= 0) { Reset(); return; }
        if (scene_ != city) { Reset(); scene_ = city; }
        if (!enabled) { pending_.clear(); return; }
        if (pending_.empty()) return;
        auto* map = Map(r);
        if (map) Poll(r, map, now);
    }
    bool Begin(const CabbirdIl2CppApiV2& api, Object* interaction, std::uint64_t now) {
        Runtime r(api, &cache_);
        auto* host = r.Invoke(r.Method(kInteraction, "get_Host", kHost), interaction);
        if (!host) return false;
        auto* entity = r.Invoke(r.Method(kHost, "GetWorldEntity", kEntity), host);
        if (!entity) return false;
        const auto id = r.Value<std::int32_t>(r.Invoke(r.Method(kEntity, "GetWorldGuid", "System.Int32"), entity));
        if (id <= 0 || pending_.contains(id)) return false;
        if (const auto found = due_.find(id); found != due_.end() && now < found->second) return false;
        auto* world = Static(r, kWorld, "get_Instance", kWorld);
        if (!world) return false;
        const auto city = Property<std::int32_t>(r, world, "CurWorldId", "System.Int32");
        const auto meta = Resource(r, id, city);
        if (!meta) return false;
        Pending pending;
        pending.node = {id, meta->position, meta->tool, meta->steps};
        pending.tool = meta->tool;
        pending.steps = meta->steps;
        pending.config = BestTool(r, pending.tool);
        if (pending.tool != 0 && pending.config <= 0) return false;
        auto* map = Map(r);
        if (!map) return false;
        if (pending.tool == 0) {
            pending.startedAt = pending.sentAt = now;
            Interact(r, map, pending);
            due_[id] = now + 12000;
            return true;
        }
        SendState(r, pending.node, pending.tool, pending.config, pending.steps);
        pending.startedAt = pending.sentAt = now;
        pending.nextAt = now + 350;
        pending_.emplace(id, pending);
        return true;
    }
private:
    n::Cache cache_;
    std::uint32_t stateMessage_{};
    std::int32_t scene_{};
    std::map<std::int32_t, Metadata> metadata_;
    std::map<std::int32_t, Pending> pending_;
    std::map<std::int32_t, std::uint64_t> due_;
    bool messageChecked_{};
};
} // namespace auto_loot
