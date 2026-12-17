#pragma once
#include "game_values.hpp"
#include "cabbird/plugin_support/native_reply.hpp"
#include "cabbird/sdk/services/unity.h"
#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace story_extension::tasks {
using Object = game::Object;
namespace n = game::n;
struct Vec3 { float x{}, y{}, z{}; };
struct Target { int task{}, node{}, index{}; };
struct Progress { bool finished{}, complete{}, found{}; int node{}; std::uint64_t condition{}; std::string text; };
struct Request { std::string method{"ReqDoTaskIndexStep"}; int event{}, argument{}, count{}, scene{}, object{}; };
// The HUD can merge several conditions into one progress counter. Keep the
// original info for its text, but select and wait on each actual index.
struct Objective { Object* info{}; int index{}; std::uint64_t condition{}; bool complete{}, optional{}; };
inline std::vector<Objective> Objectives(game::Values& v, Object* manager, int task, int node,
                                         const std::vector<Object*>& conditions) {
    std::vector<Objective> result;
    for (auto* info : v.Items(v.Call(manager, "GetNodeInfoParam", {v.Box(task), v.Box(node)}))) {
        result.push_back({info, v.Int(v.Get(info, "index")), v.Id(v.Get(info, "conditionInfoId")),
                          v.Bool(v.Get(info, "isComplate")), v.Bool(v.Get(info, "isUnneed"))});
    }
    if (result.empty() || conditions.size() <= result.size()) return result;
    for (std::size_t i{}; i < result.size(); ++i) {
        const auto row = result[i];
        if (!row.condition ||
            std::count_if(result.begin(), result.end(), [&](const auto& other) { return row.condition == other.condition; }) != 1) continue;
        // A single counter can also cover different condition IDs (e.g. a
        // patrol). Only broaden the group if it covers the entire node.
        const bool whole = result.size() == 1 && v.Bool(v.Get(row.info, "mergeTarget")) &&
            v.Int(v.Get(row.info, "mergeTargetCount")) == static_cast<int>(conditions.size());
        std::map<int, std::uint64_t> indices;
        for (auto* data : conditions) {
            const auto id = v.Id(v.Get(data, "conditionInfoId"));
            if (id && (whole || id == row.condition) && v.Bool(v.Get(data, "mergeTarget")))
                indices.emplace(v.Int(v.Get(data, "index")), id);
        }
        if (indices.size() < 2 || !indices.contains(row.index) || indices.at(row.index) != row.condition ||
            (whole && indices.size() != conditions.size())) continue;
        // The last interaction can start a story and retire the active node.
        // Keep its member indices while the HUD still reports a full counter.
        std::vector<Objective> members;
        if (row.complete) {
            const auto count = static_cast<int>(indices.size());
            if (!v.Bool(v.Get(row.info, "mergeTarget")) || v.Int(v.Get(row.info, "mergeTargetCount")) != count ||
                v.Int(v.Get(row.info, "mergeTargetFinish")) != count) continue;
            for (const auto& [index, id] : indices)
                members.push_back({row.info, index, id, true, row.optional});
        } else {
            // Use flags from a single active node. Never combine partial snapshots.
            for (auto* handle : v.Items(v.Path(manager, {"m_taskCore", "m_baseHandleList"}))) {
                if (!v.r.Is(handle, v.r.Class("Azur.Gameplay.Task.TaskDataHandler"))) continue;
                auto* active = v.Get(handle, "m_taskActiveDic");
                if (!active || !v.Bool(v.Call(active, "ContainsKey", {v.Box(task)}))) continue;
                for (auto* current : v.Items(v.Get(v.Index(active, v.Box(task)), "m_taskNodeList"))) {
                    if (v.Bool(v.Get(current, "isComplate")) || v.Int(v.Get(current, "taskId")) != task ||
                        !v.r.Is(current, v.r.Class("Azur.Gameplay.Task.TaskConditionNode")) ||
                        v.Int(v.Get(current, "nodeId")) != node) continue;
                    auto pending = indices;
                    members.clear();
                    for (auto* entity : v.Items(v.Get(current, "conditionEntities"))) {
                        auto* data = v.Get(entity, "m_taskContent");
                        if (!data) continue;
                        const int index = v.Int(v.Get(data, "index"));
                        const auto id = v.Id(v.Get(data, "conditionInfoId"));
                        const auto match = pending.find(index);
                        if (match == pending.end() || match->second != id) continue;
                        auto* complete = v.Get(entity, "m_isComplate");
                        if (!complete) continue;
                        members.push_back({row.info, index, id, v.Bool(complete), row.optional});
                        pending.erase(match);
                    }
                    if (pending.empty()) break;
                }
                break;
            }
        }
        if (members.size() != indices.size()) continue;
        std::sort(members.begin(), members.end(), [](auto& a, auto& b) { return a.index < b.index; });
        result[i] = members.front();
        result.insert(result.begin() + i + 1, members.begin() + 1, members.end());
        i += members.size() - 1;
    }
    return result;
}
class Actions final {
public:
    bool Pending() const noexcept { return active_; }
    int PendingId() const noexcept { return active_ ? target_.task : 0; }
    bool Owns(const CabbirdUnityPlayerSnapshotV1& player) const noexcept {
        return active_ && player.generation == epoch_ && player.entity_id == player_;
    }
    void Stop(n::Runtime& r) noexcept { active_ = false; inbox_.Reset(r); points_.clear(); transfer_ = 0; point_ = 0; moving_ = false; }
    bool Release(const CabbirdIl2CppServiceV2* service) noexcept { return inbox_.Release(service); }
    void Start(game::Values& v, const CabbirdUnityPlayerTeleportServiceV1* teleport, const CabbirdUnityPlayerSnapshotV1& player, std::uint64_t now) {
        if (active_) return;
        const auto epoch = player.generation; player_ = player.entity_id;
        Stop(v.r); target_ = Resolve(v); auto* manager = Manager(v); auto* node = Node(v, manager, target_.task, target_.node);
        auto conditions = v.Items(v.Get(node, "conditionList")); n::Require(!conditions.empty(), "Advance this node through dialogue or manually");
        try {
            if (!v.Items(v.Get(node, "beforActionList")).empty()) {
                auto* store = v.Store("Lens.Gameplay.UI.TaskStore");
                if (!v.Bool(v.Call(store, "GetTaskNodeBeforIsFinish", {v.Box(target_.task), v.Box(target_.node)}))) {
                    v.Call(store, "ReqTaskClientBeforeSave", {v.Box(target_.task), v.Box(target_.node), nullptr});
                }
            }
        } catch (...) {}
        struct Candidate { int index{}, rank{}; }; std::vector<Candidate> order;
        for (const auto& row : Objectives(v, manager, target_.task, target_.node, conditions))
            order.push_back({row.index, (row.complete ? 2 : 0) + (row.optional ? 1 : 0)});
        std::sort(order.begin(), order.end(), [](auto a, auto b) { return std::tie(a.rank, a.index) < std::tie(b.rank, b.index); });
        std::string reason = "Node targets are already complete";
        for (const auto candidate : order) {
            if (candidate.rank >= 2) continue; target_.index = candidate.index;
            const auto progress = Read(v, target_); if (progress.finished || progress.complete) continue;
            Object* condition{}; for (auto* item : conditions) if (v.Int(v.Get(item, "index")) == candidate.index) { condition = item; break; }
            if (!condition) continue;
            const auto type = ShortType(v, condition);
            if (type == "TaskCondGuidedAchievementsData" || serverSide_.contains(Key(target_))) {
                if (TransferText(progress.text)) {
                    points_ = TransferPoints(v); n::Require(!points_.empty(), "No known locked transfer points are available in this scene");
                    scene_ = World(v); epoch_ = epoch; active_ = true; started_ = now; transfer_ = 1;
                    Move(v, teleport, now); return;
                }
                reason = "Complete this server-authoritative target manually"; continue;
            }
            Request request;
            try { request = For(v, condition, type, target_.task); }
            catch (const std::exception& error) { reason = error.what(); continue; }
            if (progress.condition && progress.condition != v.Id(v.Get(condition, "conditionInfoId"))) { reason = "Task condition changed"; continue; }
            scene_ = World(v); epoch_ = epoch; started_ = now;
            inbox_.Create(v.r);
            try { Send(v, request, target_, inbox_.Callback(v.r)); }
            catch (...) { inbox_.Reset(v.r); throw; }
            active_ = true; return;
        }
        throw std::runtime_error(reason);
    }
    void Tick(game::Values& v, const CabbirdUnityPlayerTeleportServiceV1* teleport, std::uint64_t epoch, std::uint64_t now) {
        if (!active_) return;
        try {
            n::Require(epoch == epoch_ && World(v) == scene_, "Scene changed; task request stopped");
            n::Require(now - started_ < 30000, "Task state timed out; check the target in the game");
            const auto progress = Read(v, target_);
            if (progress.finished || progress.complete || progress.node != target_.node) { Stop(v.r); return; }
            if (transfer_) { TransferTick(v, teleport, now); return; }
            if (const auto reply = inbox_.Poll(v.r); reply && reply->code) {
                if (reply->code == v.r.Enum("Protocal.ErrCode.ErrCodeType", "ErrCodeNotClientAchievement")) { serverSide_.insert(Key(target_)); throw std::runtime_error("Complete this server-authoritative target manually"); }
                throw std::runtime_error("Server refused this task step");
            }
        } catch (...) { Stop(v.r); throw; }
    }
    std::array<double, 3> Position(game::Values& v) {
        const auto target = Resolve(v); auto* manager = Manager(v);
        std::vector<int> indices;
        // Navigation and advancement must agree about which point remains.
        std::vector<Object*> conditions;
        try { conditions = v.Items(v.Get(Node(v, manager, target.task, target.node), "conditionList")); }
        catch (const std::exception&) {} // A trace may be available before metadata has loaded.
        const auto rows = Objectives(v, manager, target.task, target.node, conditions);
        for (int pass{}; pass < 2; ++pass) for (const auto& row : rows) {
            if ((pass || !row.complete) && std::find(indices.begin(), indices.end(), row.index) == indices.end())
                indices.push_back(row.index);
        }
        if (std::find(indices.begin(), indices.end(), 0) == indices.end()) indices.push_back(0);
        const auto tracePosition = [&](Object* trace) -> std::optional<std::array<double, 3>> {
            if (!trace) return {};
            bool no{}; float x{}, y{}, z{};
            const auto* method = v.r.Method("Azur.Gameplay.Task.TraceInfoBase", "TryGetPositionLua", "System.Boolean", {"System.Boolean", "System.Single&", "System.Single&", "System.Single&"});
            if (!v.r.Value<bool>(v.r.Invoke(method, trace, {&no, &x, &y, &z}))) return {};
            return Valid({x, y, z});
        };
        for (int index : indices) {
            auto* trace = v.Call(manager, "GetTaskTraceInfo", {v.Box(target.task), v.Box(target.node), v.Box(index)}); const bool owned = !trace;
            if (!trace) trace = v.Call(manager, "GetTraceInfo", {v.Box(target.task), v.Box(target.node), v.Box(index)});
            std::optional<std::array<double, 3>> position;
            try { position = tracePosition(trace); }
            catch (...) { if (owned && trace) v.Call(manager, "ReleaseTraceInfo", {trace}); throw; }
            if (owned && trace) v.Call(manager, "ReleaseTraceInfo", {trace});
            if (position) return *position;
        }
        for (auto* trace : v.Items(v.Call(manager, "GetTaskTraceInfos", {v.Box(target.task)}))) if (auto point = tracePosition(trace)) return *point;
        auto* node = Node(v, manager, target.task, target.node); const int city = World(v);
        const auto fromId = [&](Object* id) -> std::optional<std::array<double, 3>> {
            const int object = v.Int(id); if (object <= 0) return {};
            auto* row = v.Static("Azur.Gameplay.Table.TDWorldmapTable", "GetData", {v.Box(object), v.Box(city)});
            return Vector(v, v.Get(row, "Position"));
        };
        const auto fromMap = [&](Object* map) { auto point = Vector(v, v.Get(map, "targetPos")); return point ? point : fromId(v.Get(map, "targetId")); };
        for (auto* condition : v.Items(v.Get(node, "conditionList"))) {
            if (auto point = fromMap(v.Get(condition, "mapData"))) return *point;
            for (auto* map : v.Items(v.Get(condition, "mapDatas"))) if (auto point = fromMap(map)) return *point;
            if (auto point = fromId(v.Get(condition, "worldMapId"))) return *point;
            if (auto point = fromId(v.Get(condition, "npcId"))) return *point;
        }
        throw std::runtime_error("Tracked task has no valid position in this scene");
    }

    void Rescue(game::Values& v, std::vector<std::string>* diagnostics = nullptr) {
        auto* manager = Manager(v); auto* store = v.Store("Lens.Gameplay.UI.TaskStore");
        Object* dungeon{};
        try { dungeon = v.Static(kWorld, "get_DungeonMgr"); } catch (...) {}
        auto* map = Map(v);
        std::vector<std::string> errors;
        bool global_recovered{};
        std::size_t task_steps_attempted{}, task_steps_succeeded{};
        const auto attempt = [&](bool& recovered, auto action) {
            try { action(); recovered = true; }
            catch (const std::exception& error) { errors.emplace_back(error.what()); }
        };
        const auto attempt_task = [&](auto action) {
            ++task_steps_attempted;
            try { action(); ++task_steps_succeeded; }
            catch (const std::exception& error) { errors.emplace_back(error.what()); }
        };
        attempt(global_recovered, [&] { RestoreTaskObjectVisibility(v, manager); });
        if (v.Has(manager, "ResetTaskObjectTrackingForRecovery", 0)) {
            attempt(global_recovered, [&] { v.Call(manager, "ResetTaskObjectTrackingForRecovery"); });
        }
        for (auto method : {"ForceTaskObjectReadyRefreshCheck", "ForceReconnectTaskCheck"}) {
            if (v.Has(manager, method, 2)) attempt(global_recovered, [&] { v.Call(manager, method, {v.Box(true), v.Box(true)}); });
        }
        if (v.Has(manager, "RestoreTaskExecutionAfterRecovery", 0)) {
            attempt(global_recovered, [&] { v.Call(manager, "RestoreTaskExecutionAfterRecovery"); });
        }
        if (v.Has(manager, "SetTaskToRefresh", 0)) {
            attempt(global_recovered, [&] { v.Call(manager, "SetTaskToRefresh"); });
        }
        if (dungeon) {
            if (v.Has(dungeon, "OnRefreshReconnect", 0)) attempt(global_recovered, [&] { v.Call(dungeon, "OnRefreshReconnect"); });
            if (v.Has(dungeon, "GetDungeonPlayingManager", 0)) {
                attempt(global_recovered, [&] {
                    if (auto* playing = v.Call(dungeon, "GetDungeonPlayingManager");
                        playing && v.Has(playing, "RefreshWorldMapEntity", 0)) {
                        v.Call(playing, "RefreshWorldMapEntity");
                    }
                });
            }
        }
        attempt(global_recovered, [&] {
            if (auto* playableMgr = v.Static(kWorld, "get_PlayableUnitMgr");
                playableMgr && v.Has(playableMgr, "RefreshWorldMapEntity", 0)) {
                v.Call(playableMgr, "RefreshWorldMapEntity");
            }
        });
        std::set<int> candidates; const int city = World(v);
        bool inDungeon = city > 1000;
        if (!inDungeon && dungeon) {
            try { inDungeon = v.Bool(v.Call(dungeon, "CheckIsDungeonScene")); } catch (...) {}
        }
        const auto add = [&](Object* value) { const int id = v.Int(value); if (id > 0 && !v.Bool(v.Call(manager, "IsFinishTask", {v.Box(id)})) && v.Int(v.Call(manager, "GetExcuteNode", {v.Box(id)})) > 0) candidates.insert(id); };
        if (dungeon) attempt(global_recovered, [&] { add(v.Call(dungeon, "GetCurrentDungeonTaskId")); });
        attempt(global_recovered, [&] { for (auto* trace : v.Items(v.Call(manager, "GetTaskTraceInfosBySceneId", {v.Box(city)}))) add(v.Get(trace, "taskId")); });
        if (inDungeon) attempt(global_recovered, [&] { for (auto* id : v.Items(v.Call(manager, "GetCurTaskIdsByType", {v.Box(v.r.Enum("Azur.Gameplay.Task.ETaskType", "Dungeon"))}))) add(id); });
        attempt(global_recovered, [&] { for (auto* id : v.Items(v.Call(manager, "GetShowTraceTaskHudList"))) add(id); });
        add(v.Call(manager, "GetTraceTaskId"));
        if (candidates.empty()) for (auto* id : v.Items(v.Call(manager, "GetTaskExecuteTaskId", {v.Box(false)}))) add(id);
        std::set<int> respawned;
        const auto try_respawn = [&](int object) {
            if (object > 0 && respawned.insert(object).second) {
                attempt_task([&] { Respawn(v, dungeon, map, city, object); });
            }
        };
        for (int task : candidates) {
            bool processed_dungeon_task{};
            try {
                const int nodeId = v.Int(v.Call(manager, "GetExcuteNode", {v.Box(task)}));
                auto* node = Node(v, manager, task, nodeId);
                auto conditions = v.Items(v.Get(node, "conditionList"));
                if (inDungeon && !conditions.empty() && std::all_of(conditions.begin(), conditions.end(), [&](Object* c) { return ShortType(v, c) == "TaskCondDungeonData"; })) {
                    continue;
                }
                if (!v.Items(v.Get(node, "beforActionList")).empty() && !v.Bool(v.Call(store, "GetTaskNodeBeforIsFinish", {v.Box(task), v.Box(nodeId)})))
                    attempt_task([&] { v.Call(store, "ReqTaskClientBeforeSave", {v.Box(task), v.Box(nodeId), nullptr}); });
                auto* indices = v.r.NewGeneric("System.Collections.Generic.List`1", {"System.Int32"});
                for (auto* condition : conditions) {
                    const int index = v.Int(v.Get(condition, "index")); v.Call(indices, "Add", {v.Box(index)});
                    if (auto* mapData = v.Get(condition, "mapData")) try_respawn(v.Int(v.Get(mapData, "targetId")));
                    for (auto* mapData : v.Items(v.Get(condition, "mapDatas"))) try_respawn(v.Int(v.Get(mapData, "targetId")));
                    for (auto key : {"npcId", "worldMapId", "createNpcId"}) {
                        const int object = v.Int(v.Get(condition, key));
                        if (object > 0) { try_respawn(object); break; }
                    }
                    Target target{task, nodeId, index}; const auto type = ShortType(v, condition);
                    if (type == "TaskCondGuidedAchievementsData" || serverSide_.contains(Key(target))) continue;
                    attempt_task([&] { const auto request = For(v, condition, type, task); Send(v, request, target, nullptr); });
                }
                if (!v.Items(v.Get(node, "taskCondAfterActionList")).empty()) attempt_task([&] { v.Call(store, "ReqTaskClientCondAfterSave", {v.Box(task), v.Box(nodeId), indices, nullptr}); });
                if (!v.Items(v.Get(node, "afterActionList")).empty() && v.Int(v.Call(manager, "GetExcuteNode", {v.Box(task)})) == nodeId)
                    attempt_task([&] { v.Call(store, "ReqTaskClientAfterSave", {v.Box(task), v.Box(nodeId), nullptr}); });
                if (inDungeon) processed_dungeon_task = true;
            } catch (const std::exception& error) {
                ++task_steps_attempted;
                errors.emplace_back(error.what());
            }
            if (processed_dungeon_task) break;
        }
        if (!errors.empty()) {
            const bool candidate_failed_all =
                (task_steps_attempted > 0 && task_steps_succeeded == 0) ||
                candidates.empty() ||
                (!global_recovered && task_steps_succeeded == 0);
            if (candidate_failed_all) {
                throw std::runtime_error("Task recovery was incomplete: " + errors.front());
            }
            if (diagnostics) *diagnostics = std::move(errors);
        }
    }
private:
    static constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
    n::ReplyInbox inbox_; bool active_{}, moving_{}; Target target_;
    std::set<std::tuple<int,int,int>> serverSide_;
    int scene_{}, transfer_{}; std::uint64_t epoch_{}, player_{}, started_{}, due_{};
    struct Point { int id{}; std::array<double, 3> position{}; double distance{}; };
    std::vector<Point> points_; std::size_t point_{}; std::uint32_t previousTeleport_{};
    static auto Key(Target t) { return std::tuple{t.task, t.node, t.index}; }
    static Object* Manager(game::Values& v) { auto* manager = v.Static(kWorld, "get_TaskMgr"); n::Require(manager != nullptr, "Enter the open world first"); return manager; }
    static Object* Map(game::Values& v) { auto* service = v.Static(kWorld, "get_service"); auto* map = v.Get(service, "map"); n::Require(map != nullptr, "Map service is unavailable"); return map; }
    static int World(game::Values& v) { return v.Int(v.Call(v.Static(kWorld, "get_proxyCenter"), "get_curWorldId")); }
    static std::string ShortType(game::Values& v, Object* object) { auto name = n::Canonical(v.r.TypeName(object)); return name.substr(name.rfind('.') + 1); }
    static Object* Node(game::Values& v, Object* manager, int task, int node) { auto* metadata = v.Call(manager, "TryGetLoadedTaskMetadata", {v.Box(task)}); n::Require(metadata != nullptr, "Task metadata has not loaded"); auto* result = v.Static("Azur.Gameplay.Task.TaskHelper", "GetTaskBaseNodeData", {metadata, v.Box(node)}); n::Require(result != nullptr, "Task node is unavailable"); return result; }
    static Target Resolve(game::Values& v) {
        auto* manager = Manager(v); int id = v.Int(v.Call(manager, "GetTraceTaskId"));
        if (id <= 0 || v.Bool(v.Call(manager, "IsFinishTask", {v.Box(id)})) || v.Int(v.Call(manager, "GetExcuteNode", {v.Box(id)})) <= 0) {
            const auto ids = v.Items(v.Call(manager, "GetTaskExecuteTaskId", {v.Box(false)})); n::Require(!ids.empty(), "No active task"); n::Require(ids.size() == 1, "Track the desired task in the game first"); id = v.Int(ids.front());
        }
        const int node = v.Int(v.Call(manager, "GetExcuteNode", {v.Box(id)})); n::Require(id > 0 && node > 0, "Current task target has not loaded"); return {id, node, 0};
    }
    static Progress Read(game::Values& v, Target target) {
        auto* manager = Manager(v); Progress progress; progress.finished = v.Bool(v.Call(manager, "IsFinishTask", {v.Box(target.task)})); progress.node = v.Int(v.Call(manager, "GetExcuteNode", {v.Box(target.task)}));
        if (progress.finished || progress.node != target.node) return progress;
        auto* node = Node(v, manager, target.task, target.node);
        for (const auto& row : Objectives(v, manager, target.task, target.node, v.Items(v.Get(node, "conditionList")))) {
            if (row.index != target.index) continue;
            auto* info = row.info;
            progress.found = true; progress.complete = row.complete; progress.condition = row.condition;
            try { progress.text = v.Text(v.Call(v.Call(manager, "GetTaskUIModule"), "GetTaskNodeTargetText", {info, v.Box(true)})); }
            catch (const std::exception&) {} // Optional target text is used only for transfer-point recognition.
            break;
        }
        return progress;
    }
    static bool StepRewards(game::Values& v, int id) { auto* row = v.Static("Azur.Gameplay.Table.TDPlayableTable", "GetData", {v.Box(id), v.Box(false)}); auto* rewards = v.Get(row, "stepRewards"); return rewards && (v.r.TypeName(rewards) == "System.String" ? !v.Text(rewards).empty() : !v.Items(rewards).empty()); }
    static Request For(game::Values& v, Object* condition, const std::string& type, int task) {
        Request request; request.event = v.Int(v.Get(condition, "conditionId"));
        const auto get = [&](std::string_view field) { return v.Int(v.Get(condition, field)); };
        const auto server = [&](Object* id) { return v.Int(v.Static("Azur.Gameplay.Task.TaskDerivedIdUtility", "ToServerId", {id})); };
        if (type == "TaskCondEntityStatusData") { n::Require(get("status") == 1, "Complete this interaction manually"); request.method = "interact"; request.scene = get("sceneId"); request.object = get("npcId"); n::Require(request.object > 0, "Task object identifier is invalid"); }
        else if (type == "TaskCondCompletePlayableData" || type == "TaskCondPlayableIsFinishData" || type == "TaskCondPlayableStepData") { request.argument = get(type == "TaskCondCompletePlayableData" ? "playableId" : "playableID"); n::Require(request.argument > 0 && !StepRewards(v, request.argument), "Complete this playable manually to preserve its step rewards"); }
        else if (type == "TaskCondInterimBattleData") request.method = "ReqDoTaskStep";
        else if (type == "TaskCondOpenPageData") { request.method = "ReqDoTaskStep"; request.argument = task; }
        else if (type == "TaskCondActiveNPCTriggerData" || type == "TaskCondActiveSpecialNPCTriggerData") request.argument = server(v.Bool(v.Get(condition, "isNowCreate")) ? v.Get(v.Get(condition, "npcData"), "createNpcId") : v.Get(condition, "createNpcId"));
        else if (type == "TaskCondNPCTriggerData") request.argument = get("npcId");
        else if (type == "TaskCondAreaTriggerData") request.argument = get("createNpcId");
        else if (type == "TaskCondEnemiesGroupData") request.argument = server(v.Get(condition, "createNpcId"));
        else if (type == "TaskCondInSceneData") request.argument = get("sceneId");
        else if (type == "TaskCondScanCountData") request.argument = 0;
        else if (type == "TaskCondPackageDownloadCompleteData") request.argument = -1;
        else if (type == "TaskCondSignalReceiverData") request.argument = get("signalType");
        else if (type == "TaskCondWorldUnitVirtualStateData") { request.argument = get("createNpcId"); if (request.argument <= 0) request.argument = get("worldMapId"); }
        else if (type == "TaskCondUseItemData") request.argument = get("itemId");
        else if (type == "TaskCondPetLevelData") request.argument = get("petId");
        else if (type == "TaskCondCreatPlayerData") request.argument = get("saveData");
        else if (type == "TaskCondPhotoSceneData") { request.method = "ReqDoTaskIndexStepCount"; request.count = 1; }
        else {
            auto flags = v.r.Enum("System.Reflection.BindingFlags", "Public") | v.r.Enum("System.Reflection.BindingFlags", "NonPublic") | v.r.Enum("System.Reflection.BindingFlags", "Instance");
            auto* reflected = v.r.SystemType(v.r.Api().v1.il2cpp_object_get_class(condition));
            auto* fields = v.r.Invoke(v.r.Method("System.Type", "GetFields", "System.Reflection.FieldInfo[]", {"System.Reflection.BindingFlags"}), reflected, {&flags});
            static const std::set<std::string> skip{"dataType", "conditionInfoId", "mapData", "mapDatas", "unneedCompleted", "hideOptional", "useMultiData", "mergeTarget"};
            bool picked{};
            for (auto* field : v.r.Items(fields)) { auto name = v.Text(v.Call(field, "get_Name")); if (name.starts_with('<') && name.ends_with(">k__BackingField")) name = name.substr(1, name.size() - 16); if (skip.contains(name)) continue;
                auto* value = v.Call(field, "GetValue", {condition}); if (!value) continue; const auto valueType = v.r.TypeName(value);
                if (valueType != "System.Int32" && valueType != "System.UInt32" && valueType != "System.Int64" && valueType != "System.UInt64") continue;
                const double number = v.Number(value); if (!std::isfinite(number) || number < INT32_MIN || number > INT32_MAX || std::floor(number) != number || number == 0) continue;
                request.argument = static_cast<int>(number); picked = true; break;
            }
            n::Require(picked, "Complete this unsupported target manually");
        }
        return request;
    }
    static void Interact(game::Values& v, Object* map, int id, Object* callback) {
        const int interaction = v.r.Enum("Protocal.Cs.WorldObjInteractType", "InteractNormal");
        v.Call(map, "TryInteractObject", {v.Box(id), v.Box(0), v.Box(false), v.Box(interaction), v.Box(false), callback, v.Box(0), v.Box(0), nullptr, v.Box<std::uint32_t>(0), v.Box<std::uint32_t>(0)});
    }
    static void Send(game::Values& v, const Request& request, Target target, Object* callback) {
        if (request.method == "interact") {
            n::Require(World(v) == request.scene, "Task target is in another scene"); auto* map = Map(v);
            if (v.Bool(v.Call(map, "IsObjectComplete", {v.Box(request.object)}))) return;
            auto* worldMap = v.Static(kWorld, "get_WorldMapMgr");
            n::Require(worldMap != nullptr, "World-map manager is unavailable");
            auto object = request.object;
            auto* unit = v.r.Invoke(v.r.Method(v.r.Api().v1.il2cpp_object_get_class(worldMap), "GetWorldMapUnit",
                "Azur.Gameplay.Units.World.WorldUnit", {"System.Int32"}), worldMap, {&object});
            n::Require(unit != nullptr, "Move near the task target first");
            n::Require(v.Bool(v.Call(map, "IsObjectActive", {v.Box(request.object)})), "Interact with this target manually");
            Interact(v, map, request.object, callback); return;
        }
        auto* store = v.Store("Lens.Gameplay.UI.TaskStore");
        if (request.method == "ReqDoTaskStep") v.Call(store, request.method, {v.Box(request.event), v.Box(request.argument), v.Box(target.task), callback});
        else if (request.method == "ReqDoTaskIndexStepCount") v.Call(store, request.method, {v.Box(request.event), v.Box(target.task), v.Box(target.node), v.Box(target.index), v.Box(request.count), callback});
        else v.Call(store, request.method, {v.Box(request.event), v.Box(request.argument), v.Box(target.task), v.Box(target.node), v.Box(target.index), callback});
    }
    static std::optional<std::array<double, 3>> Valid(std::array<double, 3> point) { double square{}; for (double value : point) { if (!std::isfinite(value) || std::abs(value) > 1e6) return {}; square += value * value; } return square > .0001 ? std::optional(point) : std::nullopt; }
    static std::optional<std::array<double, 3>> Vector(game::Values& v, Object* object) { if (!object) return {}; return Valid({v.Number(v.Get(object, "x")), v.Number(v.Get(object, "y")), v.Number(v.Get(object, "z"))}); }
    static bool TransferText(std::string_view text) {
        // Original dialogue tokens are game data, not user-interface text.
        for (auto token : {"\u661f\u8109", "\u4f20\u9001", "\u951a\u70b9", "\u6fc0\u6d3b"}) if (text.find(token) != text.npos) return true;
        return false;
    }
    static void SendMessage(game::Values& v, std::string_view protocol, Object* payload) {
        v.Call(v.NeedGlobal("L_Net"), "sendMessage", {v.Box(v.r.Enum("Protocal.ProtoID.CSProtoIDType", protocol)), payload});
    }
    static std::vector<Point> TransferPoints(game::Values& v) {
        const int city = World(v); auto* map = Map(v); auto* scene = v.NeedGlobal("L_SceneStore"); auto* marks = v.Call(v.NeedGlobal("L_GameTpl"), "getWorldFilterTpl");
        auto* transferType = v.Path(v.NeedGlobal("L_MapConst"), {"mapSievingType", "transfer"}); n::Require(transferType != nullptr, "Transfer filter is unavailable");
        std::map<int,int> positions;
        for (auto* row : v.Items(v.Call(marks, "getTplListByWorldId", {v.Box(city), transferType}))) { const int id = v.Int(v.Call(marks, "getWorldmapId", {row})), point = v.Int(v.Call(marks, "getPosId", {row})); if (id <= 0) continue; auto [it, added] = positions.emplace(id, point); if (point <= 0 || (!added && it->second != point)) it->second = 0; }
        const bool synced = !v.Items(v.Call(scene, "getAllUnlockPoint")).empty(); std::set<int> locked;
        for (auto [id, point] : positions) if (point > 0) { auto* state = v.Call(scene, "getPointIsUnlock", {v.Box(point)}); if (state && !v.Bool(state) && synced) locked.insert(id); }
        auto* hero = v.Static("Lens.Gameplay.Modules.BigWorld.EntityManager", "get_ControllingHeroEntity"); n::Require(hero && v.Bool(v.Call(hero, "IsValid")), "Player is unavailable"); auto origin = Vector(v, v.Call(v.Get(v.Get(hero, "entity"), "data"), "GetPosition"));
        std::vector<Point> points; std::set<int> seen;
        for (auto kind : {"STP", "TransferPointSmall", "TransferPointSecondary"}) {
            auto* type = v.r.TryField("Lens.Gameplay.Modules.Azur.EWorldObjectType", kind, "Lens.Gameplay.Modules.Azur.EWorldObjectType", true); if (!type) continue;
            const int value = v.r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", kind);
            for (auto* item : v.Items(v.Call(map, "GetObjectsIdByType", {v.Box(city), v.Box(value)}))) { const int id = v.Int(item); if (!locked.contains(id) || !seen.insert(id).second) continue;
                auto point = Vector(v, v.Get(v.Static("Azur.Gameplay.Table.TDWorldmapTable", "GetData", {v.Box(id), v.Box(city)}), "Position")); if (!point) continue;
                double distance{}; if (origin) for (int i{}; i < 3; ++i) distance += ((*point)[i] - (*origin)[i]) * ((*point)[i] - (*origin)[i]); points.push_back({id, *point, distance});
            }
        }
        std::sort(points.begin(), points.end(), [](const auto& a, const auto& b) { return a.distance < b.distance; }); return points;
    }
    void Move(game::Values& v, const CabbirdUnityPlayerTeleportServiceV1* teleport, std::uint64_t now) {
        n::Require(teleport && teleport->teleport && teleport->state, "Task teleport service is unavailable"); point_ = std::min(point_, points_.size() - 1);
        CabbirdUnityPlayerWriteResultV1 previous{sizeof(previous)}; previousTeleport_ = cabbird::sdk::Succeeded(teleport->state(teleport->user, &previous)) ? previous.request_sequence : 0;
        CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)}; request.entity_id = player_; auto point = points_[point_].position; point[0] += 1.2; point[1] += .6; point[2] += 1.2; std::copy(point.begin(), point.end(), request.position);
        n::Require(World(v) == scene_ && cabbird::sdk::Succeeded(teleport->teleport(teleport->user, &request)), "Host refused the transfer-point teleport"); moving_ = true; due_ = now + 3000;
    }
    void TransferTick(game::Values& v, const CabbirdUnityPlayerTeleportServiceV1* teleport, std::uint64_t now) {
        auto& point = points_[point_];
        if (moving_) { CabbirdUnityPlayerWriteResultV1 result{sizeof(result)}; n::Require(cabbird::sdk::Succeeded(teleport->state(teleport->user, &result)), "Transfer-point teleport state is unavailable");
            if (result.request_sequence == previousTeleport_ || result.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_PENDING) { n::Require(now < due_, "Transfer-point teleport timed out"); return; }
            n::Require(result.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK, "Transfer-point teleport was refused");
            const std::array<double, 3> offset{1.2, .6, 1.2}; for (int i{}; i < 3; ++i) n::Require(std::abs(result.applied_position[i] - point.position[i] - offset[i]) < .01, "Transfer-point teleport was superseded");
            moving_ = false; transfer_ = 1; due_ = now + 1000; Discover(v, point.id); return;
        }
        auto* map = Map(v);
        if (transfer_ == 1 && (now >= due_ || v.Bool(v.Call(map, "IsObjectActive", {v.Box(point.id)})))) { Discover(v, point.id); Interact(v, map, point.id, nullptr); transfer_ = 2; due_ = now + 600; }
        else if (transfer_ == 2 && now >= due_) { if (++point_ >= points_.size()) { Stop(v.r); throw std::runtime_error("Transfer points processed; check the task target"); } started_ = now; Move(v, teleport, now); }
    }
    static void RestoreTaskObjectVisibility(game::Values& v, Object* manager) {
        if (v.Has(manager, "SetVisibleAllTaskObjects", 2)) {
            bool called{};
            try {
                if (auto* hide_enum = v.r.SystemType("Lens.Gameplay.Modules.BigWorld.EEntityHideSource")) {
                    const auto values = v.Items(v.Static("System.Enum", "GetValues", {hide_enum}));
                    const std::size_t limit = (std::min)(values.size(), std::size_t{16});
                    for (std::size_t i{}; i < limit; ++i) {
                        if (values[i]) {
                            v.Call(manager, "SetVisibleAllTaskObjects", {v.Box(true), values[i]});
                            called = true;
                        }
                    }
                }
            } catch (...) {
            }
            if (!called) v.Call(manager, "SetVisibleAllTaskObjects", {v.Box(true), v.Box<std::int32_t>(0)});
            return;
        }
        v.Call(manager, "SetVisibleAllTaskObjects", {v.Box(true)});
    }
    static void Discover(game::Values& v, int id) { SendMessage(v, "CSProtoWorldObjDiscovery", v.Table({{"u32s", v.List({v.Box(id)})}})); }
    static void Respawn(game::Values& v, Object* dungeon, Object* map, int city, int id) {
        if (id <= 0) return;
        bool already_complete{};
        int current_step{};
        if (auto* data = v.Call(map, "GetServerData", {v.Box(id)})) {
            already_complete = v.Bool(v.Get(data, "complete"));
            if (auto* state = v.Get(data, "stateData")) {
                already_complete |= v.Bool(v.Get(state, "complete"));
                current_step = v.Int(v.Get(state, "step"));
                if (!already_complete && current_step == 0) {
                    v.Set(state, "complete", v.Box(false));
                    if (v.r.Api().il2cpp_class_is_valuetype(v.r.Api().v1.il2cpp_object_get_class(state)))
                        v.Set(data, "stateData", state);
                }
            }
            if (!already_complete) v.Set(data, "active", v.Box(true));
        }
        if (already_complete) return;
        try { Discover(v, id); } catch (...) {}
        if (dungeon) {
            if (v.Has(dungeon, "CreateWorldObject", 1)) {
                try { v.Call(dungeon, "CreateWorldObject", {v.Box(id)}); } catch (...) {}
            }
            if (v.Has(dungeon, "RefreshWorldObjectStatus", 1)) {
                try { v.Call(dungeon, "RefreshWorldObjectStatus", {v.Box(id)}); } catch (...) {}
            }
        }
        if (current_step != 0) return;
        auto point = Vector(v, v.Get(v.Static("Azur.Gameplay.Table.TDWorldmapTable", "GetData", {v.Box(id), v.Box(city)}), "Position"));
        if (!point) { auto* hero = v.Static("Lens.Gameplay.Modules.BigWorld.EntityManager", "get_MainPlayer"); point = Vector(v, v.Get(v.Get(v.Get(hero, "entity"), "relativeTransform"), "worldPosition")); }
        n::Require(point.has_value(), "Task object recovery position is unavailable");
        auto* position = v.r.Box(Vec3{static_cast<float>((*point)[0]), static_cast<float>((*point)[1]), static_cast<float>((*point)[2])}, "UnityEngine.Vector3");
        auto* server = v.Static("ProtoHelper", "ToServerPos", {position});
        auto* data = v.Table({{"obj_id", v.Box(id)}, {"state_data", v.Table({{"step", v.Box(0)}, {"complete", v.Box(false)}, {"cur_hp", v.Box(100)}})}});
        auto* object = v.Table({{"obj", data}, {"pos", v.Table({{"x", v.Get(server, "x")}, {"y", v.Get(server, "y")}, {"z", v.Get(server, "z")}})}, {"interact_type", v.Box(0)}, {"tool_type", v.Box(0)}, {"tool_cfg_id", v.Box(0)}});
        SendMessage(v, "CSProtoWorldObjInteract", v.Table({{"objs", v.List({object})}}));
    }
};
} // namespace story_extension::tasks
