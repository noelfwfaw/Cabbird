#pragma once
#include "exploration_popups.hpp"
#include "exploration_report.hpp"
#include "cabbird/plugin_support/native_aura.hpp"
#include "cabbird/plugin_support/native_reply.hpp"
#include "cabbird/sdk/services/player_motion.h"
#include <functional>
#include <map>

namespace exploration {
struct AutomaticOptions {
    bool waypoints{true}, oculi{true}, chests{true}, puzzles{true}, books{true}, claim{true}, waypointsOnly{};
    float delay{0.5f};
};

// Native owner of Kibo's three-phase world exploration route. Managed objects
// are borrowed per Game frame; only IDs and explicit GC handles survive it.
class Automatic final {
public:
    void Bind(const CabbirdHostApiV1* host, cabbird::sdk::Localizer& text,
              cabbird::plugins::native_aura::Compatibility aura, std::vector<int> tips, std::uint32_t message) {
        text_ = &text; tips_ = std::move(tips); stateMessage_ = message; aura_.Configure(aura);
        using namespace cabbird::plugins::automation;
        popupPages_.Bind(cabbird::plugins::Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID));
        player_ = cabbird::plugins::Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        teleport_ = cabbird::plugins::Query<CabbirdUnityPlayerTeleportServiceV1>(host, CABBIRD_UNITY_PLAYER_TELEPORT_SERVICE_V1_ID);
        motion_ = cabbird::plugins::Query<CabbirdUnityPlayerMotionServiceV1>(host, CABBIRD_UNITY_PLAYER_MOTION_SERVICE_V1_ID);
        Require(player_ && player_->snapshot && teleport_ && teleport_->teleport && teleport_->state && motion_ && motion_->acquire && motion_->update && motion_->release,
            "Exploration movement services are unavailable");
    }
    bool Running() const noexcept { return running_; }
    std::string_view TipName() const noexcept { return tipName_; }
    bool WaitingForTip() const noexcept { return !tipName_.empty(); }
    std::string_view TargetKind() const noexcept {
        if (!current_ || current_->target.kind.empty()) return "unknown";
        return current_->target.kind;
    }
    // The host skips Tick while the scene is unreadable: freeze the timers so the target is not timed out meanwhile
    void Suspend() noexcept { if (running_) Pause(GetTickCount64()); }
    bool Busy() const noexcept { return running_ || hold_.id || attackPending_; }
    bool Owned() const noexcept {
        return hold_.id || errorSet_.value || !ownedErrors_.empty() || reply_.Active() || aura_.Owned() || !quitOptions_.empty() || !exitPages_.empty();
    }
    int Phase() const noexcept { return phase_; }
    int Done() const noexcept { return done_; }
    int Skipped() const noexcept { return skipped_; }
    int ManualSkipped() const noexcept { return manualSkipped_; }
    int Total() const noexcept { return static_cast<int>(route_.size()); }
    int TargetId() const noexcept { return current_ ? current_->target.id : 0; }
    std::string TipContext() const {
        auto result = std::string(TargetKind()) + " " + std::to_string(TargetId());
        if (current_ && !current_->target.name.empty()) result += " (" + current_->target.name + ")";
        for (const auto& unit : units_) {
            result += ", playable " + std::to_string(unit.id) + " worldmap " + std::to_string(unit.worldmap);
            if (submittedClaims_.contains(unit.id)) result += " claim submitted";
        }
        return result;
    }
    std::string_view Error() const noexcept { return error_; }
    void Start(Access& a, Targets& targets, AutomaticOptions options) {
        Stop(a);
        Require(stateMessage_ > 0 && !tips_.empty(), "Exploration compatibility data is unavailable");
        scene_ = a.Scene(); Require(scene_ > 0 && scene_ != 701, "Exploration is unavailable in this world");
        options_ = options; options_.delay = std::clamp(options.delay, 0.35f, 6.f);
        if (options.waypointsOnly) { options_.waypoints = true; options_.books = options_.claim = false; }
        route_.clear(); seen_.clear(); units_.clear(); books_.clear(); skippedGames_.clear(); index_ = 0;
        done_ = skipped_ = manualSkipped_ = phase_ = attempts_ = retries_ = emptyScans_ = incompleteScans_ = 0;
        state_ = State::Pick; current_.reset(); finished_ = closedCurrent_ = correction_ = false;
        error_.clear(); nextScan_ = pauseAt_ = retryAt_ = quietAt_ = otherWorldAt_ = 0; otherWorld_ = 0;
        requestedRevision_ = targets.Revision() + 1; targets.Refresh();
        running_ = true;
        try { Filter(a, true); }
        catch (...) { try { Stop(a); } catch (...) {} throw; }
        try { UnlockFog(a); } catch (const std::exception& exception) { error_ = exception.what(); }
    }
    void Stop(Access& a, bool releasePages = false) {
        running_ = pendingMove_ = false; state_ = State::Idle; current_.reset();
        tipName_ = {}; submittedClaims_.clear(); claimReadyAt_.clear();
        popupPages_.Reset();
        pauseAt_ = retryAt_ = 0; popupAt_.fill(0); resultAt_.fill(0); lootAt_ = 0; rescan_ = false; books_.clear(); skippedGames_.clear(); closedCurrent_ = false;
        std::exception_ptr first;
        try { Leave(a); } catch (...) {} // the scene may already be gone
        units_.clear(); reply_.Reset(a.r); attackPending_ = false;
        try { ReleaseHold(); } catch (...) { first = std::current_exception(); }
        try { Filter(a, false); } catch (...) { if (!first) first = std::current_exception(); }
        try { aura_.Stop(a.r.Api()); } catch (...) { if (!first) first = std::current_exception(); }
        if (releasePages) {
            ClearHandles(a.r, quitOptions_); ClearHandles(a.r, exitPages_); present_.fill(false); popupAt_.fill(0);
        }
        if (first) std::rethrow_exception(first);
    }
    void Tick(Access& a, Targets& targets, Report& report) {
        if (!running_) return;
        const auto now = GetTickCount64();
        if (retryAt_ && now < retryAt_) return;
        try { Step(a, targets, report, now); retries_ = 0; retryAt_ = 0; }
        catch (const std::exception& exception) {
            error_ = exception.what();
            if (++retries_ >= 5) { Stop(a); throw; }
            Pause(now); retryAt_ = now + std::min<ULONGLONG>(500ULL << (retries_ - 1), 3000);
        }
    }
private:
    enum class State { Idle, Pick, Moving, Poll, Await, Puzzle, Cool };
    struct Spec {
        const char* kind; int phase; const char* key; const char* label; bool anchor{}, attack{}, playable{}, oculus{};
        bool RequiresActive() const { return (phase == 1 && !anchor) || (phase == 3 && !playable); }
    };
    struct Node { Target target; const Spec* spec{}; int visitMission{}; };
    struct UnitRef { int id{}, worldmap{}; };
    static constexpr Spec kSpecs[]{
        {"STP",1,"runtime.12","Main star-vein waypoint",true}, {"TransferPointSmall",1,"runtime.13","Waypoint",true},
        {"TransferPointSecondary",1,"runtime.14","Regional waypoint",true}, {"SuYaDungeonEntry",1,"runtime.15","Dungeon entrance"},
        {"DungeonTransfer",1,"runtime.16","Dungeon portal"}, {"ChestGold",2,"runtime.17","Gold chest"},
        {"ChestSilver",2,"runtime.18","Silver chest"}, {"ChestIron",2,"runtime.19","Iron chest"},
        {"ChestWooden",2,"runtime.20","Wooden chest"}, {"Chest",2,"runtime.21","Chest"}, {"ChestEnemies",2,"runtime.22","Guarded chest"},
        {"Oculus",2,"runtime.23","Star oculus",false,false,false,true}, {"Wumi",2,"runtime.24","Umi"}, {"KiboEgg",2,"runtime.25","Kibo egg"},
        {"Playable",3,"runtime.26","Exploration playable",false,false,true}, {"PuzzleChestItem",3,"runtime.27","Puzzle chest"},
        {"PuzzleItem",3,"runtime.28","Puzzle mechanism"}, {"PetPuzzleAttrItem",3,"runtime.29","Element puzzle"},
        {"PetPuzzleTalkItem",3,"runtime.30","Dialogue puzzle"}, {"GuideNavigator",3,"runtime.31","Guide spirit"},
        {"EMP",3,"runtime.32","Electromagnetic mechanism"}, {"BounceItem",3,"runtime.33","Bounce mechanism"},
        {"PlayableBreakableItem",3,"runtime.34","Puzzle breakable",false,true}, {"RepairItem",3,"runtime.35","Repair mechanism"},
        {"RepairVehicleItem",3,"runtime.36","Repair vehicle"}, {"DungeonRewardPoint",3,"runtime.37","Dungeon reward"}};
    static constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
    static constexpr auto kUnits = "Lens.Gameplay.Modules.Azur.PlayableUnitHelper";
    static constexpr auto kUi = "Azur.Gameplay.UI.UIManager";
    static constexpr const char* kPages[]{"pageGetPetEgg","pageCommonReward","pageCommonRewardsTip","pageMiniGameDragonPlate",
        "pageDieDieLe","pageDieDieLePauseTip","pageDieDieLeFinish","pageDieDieLeJoin"};
    // Result pages some minigames open when they end
    static constexpr const char* kResults[]{"pagePlayableCommonSettleSuccess","pagePlayableCommonSettleFail","pageChallengeSuccess","pageChallengeResult",
        "pagePlayableChallengeFailResult","pageKiboLinkGameComplete","pageKiboLinkGameFailed","pageMusicGameResult"};

    void Pause(ULONGLONG now) noexcept { if (!pauseAt_) pauseAt_ = now; }
    void Resume(ULONGLONG now) noexcept {
        if (!pauseAt_) return;
        const auto elapsed = now - pauseAt_;
        for (auto* time : {&startedAt_, &holdAt_, &waitAt_, &deadline_, &nextInteract_, &nextScan_, &quietAt_, &moveDeadline_}) if (*time) *time += elapsed;
        pauseAt_ = 0;
    }
    static void ClearHandles(native::Runtime& r, std::vector<Handle>& values) {
        for (auto& value : values) value.Reset(r); values.clear();
    }
    static bool Seen(native::Runtime& r, const std::vector<Handle>& values, Object* value) {
        return std::any_of(values.begin(), values.end(), [&](const Handle& entry) { return entry.Get(r) == value; });
    }
    static void Mark(native::Runtime& r, std::vector<Handle>& values, Object* value) {
        if (!value || Seen(r, values, value)) return;
        Handle next; next.Reset(r, value);
        try { values.push_back(next); } catch (...) { next.Reset(r); throw; }
    }
    void Filter(Access& a, bool enabled) {
        if (enabled && !errorSet_.value) errorSet_.Reset(a.r, a.Static("Azur.Gameplay.Core.Net.NetDefine", "NetErrCodeIgnoreSet"));
        auto* set = errorSet_.Get(a.r);
        if (!enabled && !set) { Require(ownedErrors_.empty(), "Exploration error filter ownership was lost"); return; }
        Require(set, "Exploration error filter is unavailable");
        if (enabled) for (const int code : tips_) {
            // Record intent before Add: a managed Add can throw after mutation
            if (!a.Boolean(a.Call(set, "Contains", {a.Box<std::int32_t>(code)}))) {
                ownedErrors_.insert(code);
                if (!a.Boolean(a.Call(set, "Add", {a.Box<std::int32_t>(code)}))) ownedErrors_.erase(code);
            }
        } else {
            std::exception_ptr first;
            for (auto it = ownedErrors_.begin(); it != ownedErrors_.end();) {
                try { a.Call(set, "Remove", {a.Box<std::int32_t>(*it)}); it = ownedErrors_.erase(it); }
                catch (...) { if (!first) first = std::current_exception(); ++it; }
            }
            if (ownedErrors_.empty()) errorSet_.Reset(a.r);
            if (first) std::rethrow_exception(first);
        }
    }
    static void UnlockFog(Access& a) {
        auto* manager = a.Static(kWorld, "MapMgr");
        if (manager) { auto* store = a.Call(manager, "GetMapStore"); if (store) a.Call(store, "setUnlockAllArea"); }
    }
    static bool AllDone(Access& a, Object* unit) {
        if (!a.Boolean(a.StaticCall(kUnits, "IsAllRewardClaimed", {unit}))) return false;
        if (a.Boolean(a.StaticCall(kUnits, "CanClaimAllReward", {unit})) ||
            (a.Boolean(a.StaticCall(kUnits, "IsFinish", {unit})) && a.Boolean(a.Get(unit, "stateComplete")))) return true;
        // Replayable challenges can reset their finish flags after payout. An empty reward list proves nothing.
        auto* config = a.Get(unit, "Config");
        return config && !a.Ints(a.Get(config, "statusReward")).empty();
    }
    Object* Unit(Access& a, UnitRef ref) const {
        auto* manager = a.Static(kWorld, "PlayableUnitMgr");
        auto* unit = manager ? a.Call(manager, "GetUnit", {a.Box<std::int32_t>(ref.id)}) : nullptr;
        return unit && a.Int(a.Get(unit,"id")) == ref.id && a.Int(a.Get(unit,"worldmapId")) == ref.worldmap ? unit : nullptr;
    }
    // The game checks the result of a rider challenge, a taiko song or bowling: a requested finish never lands and the challenge
    // cannot be left, so these stay for the player
    static bool ManualConfig(Access& a, Object* config) {
        return config && RequiresManualPlay(a.Int(a.Get(config, "type")));
    }
    static bool Manual(Access& a, const Target& target) {
        for (auto* unit : a.Items(a.Get(a.Static(kWorld, "PlayableUnitMgr"), "PlayableUnits"))) {
            if (a.Int(a.Get(unit, "worldmapId")) != target.id) continue;
            if (auto* config = a.Get(unit, "Config")) return ManualConfig(a, config);
        }
        // Distant challenges may have no live unit until after we travel.
        // A missing template is inconclusive. Keep the usual on-site checks.
        if (target.playable <= 0) return false;
        try { return ManualConfig(a, a.Table("TDPlayableTable", target.playable)); }
        catch (const std::runtime_error&) { return false; }
    }
    // A running or nearby unit may belong to a different challenge. Only the
    // current map object owns the interaction, reward and exit that follow.
    std::vector<UnitRef> TargetUnits(Access& a, const Node& node) const {
        auto* manager = a.Static(kWorld, "PlayableUnitMgr"); std::vector<UnitRef> result;
        for (auto* unit : a.Items(a.Get(manager, "PlayableUnits"))) {
            const int id = a.Int(a.Get(unit, "id")), map = a.Int(a.Get(unit, "worldmapId"));
            if (id <= 0 || map != node.target.id || skippedGames_.contains(map) || ManualConfig(a, a.Get(unit, "Config"))) continue;
            if (!AllDone(a, unit)) result.push_back({id,map});
        }
        return result;
    }
    static bool Settled(Access& a, Object* unit) {
        if (AllDone(a, unit)) return true;
        // A transformation can return to idle while this target still owns
        // the route. Do not restart it, or cut short a pending first payout.
        if (a.Boolean(a.Get(unit, "isRunning")) || a.Boolean(a.StaticCall(kUnits, "IsFinish", {unit}))) return false;
        return ChallengeProgress{}.Read(a, a.Int(a.Get(unit, "id"))).value_or(false);
    }
    std::optional<bool> Completed(Access& a, const Node& node) const {
        if (node.visitMission) return Report::VisitCredited(a, node.visitMission);
        if (node.spec->anchor) {
            const auto unlocks = TransferUnlocks(a, scene_); const auto found = unlocks.find(node.target.id);
            return found == unlocks.end() ? std::optional<bool>{} : found->second;
        }
        if (current_ && node.target.id == current_->target.id && !units_.empty()) {
            for (const auto ref : units_) { auto* unit = Unit(a, ref); if (!unit || !Settled(a, unit)) return false; }
            return true;
        }
        if (Complete(a, node.target.id)) return true;
        if (node.spec->playable) {
            auto* manager = a.Static(kWorld, "PlayableUnitMgr");
            for (auto* unit : a.Items(a.Get(manager, "PlayableUnits")))
                if (a.Int(a.Get(unit, "worldmapId")) == node.target.id && Settled(a, unit)) return true;
        }
        return ServerComplete(a, node.target.id);
    }
    static bool ServerComplete(Access& a, int id) {
        auto* server = a.Call(a.Map(), "GetServerData", {a.Box<std::int32_t>(id)});
        return server && a.Boolean(a.Get(server, "complete"));
    }
    std::pair<int, bool> Append(Access& a, Targets& targets, Vec3 origin) {
        bool ready = targets.LastScanReady(); int count{};
        ChallengeProgress challenges;
        const auto unlocks = options_.waypoints ? TransferUnlocks(a, scene_) : std::map<int,bool>{};
        for (int phase = 1; phase <= 3; ++phase) {
            std::vector<Node> candidates;
            for (const auto& row : targets.RouteRows()) {
                if (row.world != scene_ || row.id <= 0 || seen_.contains(row.id)) continue;
                const Spec* spec{};
                for (const auto& value : kSpecs) if (value.kind == row.kind && value.phase == phase) { spec = &value; break; }
                if (!spec || (phase == 1 && !options_.waypoints) || (phase > 1 && options_.waypointsOnly) || (phase == 3 && !options_.puzzles)) continue;
                if (phase == 2 && (row.kind == "Oculus" || row.kind == "Wumi" || row.kind == "KiboEgg" ? !options_.oculi : !options_.chests)) continue;
                // Inactive dungeon entrances and mechanisms cannot be interacted with. Leave them unseen
                // so a puzzle or a later refresh can make them eligible again.
                if (spec->RequiresActive() && !row.active) continue;
                if (spec->playable && challenges.Read(a, row.playable).value_or(false)) { seen_.insert(row.id); continue; }
                Node node{row, spec};
                if (spec->anchor) {
                    const auto found = unlocks.find(row.id);
                    if (found == unlocks.end()) { ready = false; continue; }
                    const bool simple = row.kind == "TransferPointSecondary";
                    if (found->second) {
                        if (!simple || Complete(a, row.id)) { seen_.insert(row.id); continue; }
                        if (!Active(a, row.id)) continue;
                        const auto mission = Report::WaypointVisit(a, scene_, row.id);
                        if (!mission) { ready = false; continue; }
                        if (*mission <= 0 || Report::VisitCredited(a, *mission)) { seen_.insert(row.id); continue; }
                        node.visitMission = *mission;
                    } else if (simple && Complete(a, row.id) && ServerComplete(a, row.id) && Report::WaypointVisit(a, scene_, row.id) == 0) {
                        // Extra markers can remain locked after the object is complete.
                        // With no visit mission, there is nothing left to interact with.
                        seen_.insert(row.id); continue;
                    }
                } else if (Completed(a, node).value_or(false)) { seen_.insert(row.id); continue; }
                Require(Finite(row.position) && std::abs(row.position.x) < 20000 && std::abs(row.position.z) < 20000 && row.position.y > -500 && row.position.y < 3000,
                    "World map target coordinates are invalid");
                if (node.target.name.empty()) node.target.name = text_->Text(spec->key, spec->label);
                candidates.push_back(std::move(node)); seen_.insert(row.id);
            }
            while (!candidates.empty()) {
                const auto next = std::min_element(candidates.begin(), candidates.end(), [&](const Node& left, const Node& right) { return Distance(left.target.position, origin) < Distance(right.target.position, origin); });
                origin = next->target.position; route_.push_back(std::move(*next)); candidates.erase(next); ++count;
            }
        }
        return {count, ready};
    }
    // A timed challenge whose finish did not land keeps running after the run moves on: quit it the way the game's exit does
    void Leave(Access& a) {
        auto* manager = a.Static(kWorld, "PlayableUnitMgr");
        for (const auto ref : units_) if (auto* unit = Unit(a, ref); unit && a.Boolean(a.Get(unit, "isRunning"))) a.Call(manager, "TryStopPlayable", {unit});
    }
    void Finish(Access& a, bool success, ULONGLONG now, std::string_view reason = {}) {
        // Quit first: if that throws, the retry finishes this target again instead of from a half-updated state
        if (!success) Leave(a);
        claimReadyAt_.clear();
        if (success) { ++done_; error_.clear(); } else { ++skipped_; error_ = reason; }
        finished_ = true; reply_.Reset(a.r); attackPending_ = false;
        state_ = State::Cool; waitAt_ = now + static_cast<ULONGLONG>(options_.delay * 1000);
    }
    void ReleaseHold() {
        if (!hold_.id) return;
        const auto status = motion_->release(motion_->user, hold_);
        Require(cabbird::sdk::Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND || status.code == CABBIRD_STATUS_V1_UNAVAILABLE,
            "Exploration movement hold could not be released");
        hold_ = {};
    }
    // Kibo transformation and riding minigames swap the controlled entity, so the hold follows whichever one the player controls
    void Hold(const CabbirdUnityPlayerSnapshotV1& player) {
        if (hold_.id && player.entity_id == entity_ && player.generation == generation_) return;
        ReleaseHold();
        CabbirdUnityPlayerMotionRequestV1 request{sizeof(request)}; request.entity_id = player.entity_id; request.mode = CABBIRD_UNITY_PLAYER_MOTION_V1_HOLD_POSITION;
        Require(cabbird::sdk::Succeeded(motion_->acquire(motion_->user, &request, &hold_)), "Exploration movement hold is unavailable");
        entity_ = player.entity_id; generation_ = player.generation;
    }
    void Move(const CabbirdUnityPlayerSnapshotV1& player, Vec3 destination) {
        Require(cabbird::plugins::PlayerValid(player), "Controlling hero is unavailable for exploration travel");
        Hold(player);
        CabbirdUnityPlayerWriteResultV1 before{sizeof(before)};
        baseline_ = cabbird::sdk::Succeeded(teleport_->state(teleport_->user, &before)) ? before.request_sequence : 0;
        CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)}; request.entity_id = entity_;
        request.position[0] = destination.x; request.position[1] = destination.y; request.position[2] = destination.z;
        Require(cabbird::sdk::Succeeded(teleport_->teleport(teleport_->user, &request)), "Exploration teleport was refused");
        destination_ = destination; pendingMove_ = true; moveObserved_ = false; moveDeadline_ = GetTickCount64() + 5000;
    }
    bool Arrived() {
        CabbirdUnityPlayerWriteResultV1 state{sizeof(state)};
        if (cabbird::sdk::Succeeded(teleport_->state(teleport_->user, &state)) && state.request_sequence != baseline_) {
            const bool ours = state.entity_id == entity_ && state.applied_position[0] == destination_.x && state.applied_position[1] == destination_.y && state.applied_position[2] == destination_.z &&
                (!moveObserved_ || state.request_sequence == moveSequence_);
            Require(ours && state.result_code <= CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK, "Exploration teleport was refused, reverted or superseded");
            moveSequence_ = state.request_sequence; moveObserved_ = true;
            if (state.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK) { pendingMove_ = false; return true; }
        }
        Require(GetTickCount64() < moveDeadline_, "Exploration teleport confirmation timed out"); return false;
    }
    void Interact(Access& a, int id, bool attack) {
        int zero{}; bool no{}; std::uint32_t zero32{}; int kind = a.r.Enum("Protocal.Cs.WorldObjInteractType", attack ? "InteractAttacked" : "InteractNormal");
        auto* map = a.Map();
        a.r.Invoke(a.r.Method(a.r.Api().v1.il2cpp_object_get_class(map), "TryInteractObject", "System.Void",
            {"System.Int32","System.Int32","System.Boolean","Protocal.Cs.WorldObjInteractType","System.Boolean","Azur.Gameplay.Core.Net.OnNetMsgCallback",
             "System.Int32","System.Int32","Protocal.Cs.ExtWorldContext","System.UInt32","System.UInt32"}), map,
            {&id,&zero,&no,&kind,&no,nullptr,&zero,&zero,nullptr,&zero32,&zero32});
    }
    void AttackState(Access& a, const Node& node) {
        auto* request = a.r.New("Protocal.Cs.CSWorldMapObjInteract");
        auto* entry = a.r.New("Protocal.Cs.CSWorldMapObjInteract.WorldMapObjInteract");
        auto* object = a.r.New("Protocal.Cs.WorldObj"); auto* state = a.r.New("Protocal.Cs.WorldObj.StateData");
        a.Set(object,"objId",a.Box<std::uint32_t>(static_cast<std::uint32_t>(node.target.id)));
        a.Set(state,"step",a.Box<std::uint32_t>(1)); a.Set(state,"complete",a.Box<bool>(false)); a.Set(state,"curHp",a.Box<std::uint32_t>(0));
        a.Set(object,"state_data",state); a.Set(entry,"obj",object);
        auto point = node.target.position;
        auto* position = a.r.Invoke(a.r.Method("ProtoHelper","ToServerPos","Protocal.Cs.Position",{"UnityEngine.Vector3"},true),nullptr,{&point});
        a.Set(entry,"pos",position);
        a.Set(entry,"interactType",a.Box<std::uint32_t>(static_cast<std::uint32_t>(a.r.Enum("Protocal.Cs.WorldObjInteractType","InteractAttacked"))));
        a.Set(entry,"toolType",a.Box<std::int32_t>(0)); a.Set(entry,"toolCfgId",a.Box<std::uint32_t>(0));
        a.Call(a.Get(request,"objs"),"Add",{entry});
        auto code = a.r.Enum("Protocal.ProtoID.CSProtoIDType","CSProtoWorldObjInteract");
        Require(static_cast<std::uint32_t>(code) == stateMessage_,"Breakable interaction message does not match the active compatibility profile");
        auto channel = a.r.Enum("Lens.Framework.Managers.NetChannel","Main"); bool mask{};
        reply_.Reset(a.r); reply_.Create(a.r); attackPending_ = true;
        a.r.Invoke(a.r.Method("Azur.Gameplay.Core.Net.NetManager","SendMessage","System.Void",{
            "Protocal.ProtoID.CSProtoIDType","ProtoBuf.IExtensible","Azur.Gameplay.Core.Net.OnNetMsgCallback","System.Boolean","Lens.Framework.Managers.NetChannel"},true),
            nullptr,{&code,request,reply_.Callback(a.r),&mask,&channel});
    }
    void Request(Access& a, const Node& node, ULONGLONG now) {
        ++attempts_; nextInteract_ = now + 1000; state_ = State::Await;
        if (node.spec->attack) AttackState(a,node); else Interact(a,node.target.id,false);
    }
    // No configured rewards means there is no slot zero to claim.
    static Object* RewardSlots(Access& a, Object* unit) {
        const auto slots = a.Ints(a.Get(a.Get(unit,"Config"),"statusReward")).size();
        if (!slots) return nullptr;
        auto* list = a.r.NewGeneric("System.Collections.Generic.List`1, mscorlib",{"System.Int32"});
        for (std::size_t index{}; index < slots; ++index) a.Call(list,"Add",{a.Box<std::int32_t>(static_cast<std::int32_t>(index))});
        return list;
    }
    void Drive(Access& a, Object* unit, bool allowStart, bool& acted) {
        if (!a.Boolean(a.Get(unit,"initialized"))) return;
        const int id = a.Int(a.Get(unit,"id"));
        if (id <= 0 || submittedClaims_.contains(id)) return;
        if (AllDone(a, unit)) { claimReadyAt_.erase(id); return; }
        if (!a.Boolean(a.StaticCall(kUnits,"IsFinish",{unit}))) {
            claimReadyAt_.erase(id);
            if (!a.Boolean(a.Get(unit,"isRunning"))) { if (!allowStart) return; a.StaticCall(kUnits,"TryStartPlayable",{unit,nullptr}); }
            else a.StaticCall(kUnits,"SetPlayableUnitFinish",{unit,a.Box<std::int32_t>(0),nullptr,a.Box<std::uint32_t>(9999)});
        } else if (!a.Boolean(a.Get(unit,"stateComplete"))) {
            claimReadyAt_.erase(id);
            a.StaticCall(kUnits,"SetPlayableUnitComplete",{unit,a.Box<std::int32_t>(0),nullptr});
        } else if (a.Boolean(a.StaticCall(kUnits,"CanClaimAllReward",{unit})) && !a.Boolean(a.StaticCall(kUnits,"IsAllRewardClaimed",{unit}))) {
            // Some challenges briefly look claimable while their automatic payout is in flight.
            // Recheck eligibility on a later tick before building a manual claim.
            constexpr ULONGLONG payoutGraceMs = 2100;
            const auto now = GetTickCount64();
            if (now < claimReadyAt_.try_emplace(id, now + payoutGraceMs).first->second) return;
            auto* slots = RewardSlots(a,unit);
            if (!slots) return;
            // An accepted request can outlive the next 750 ms tick. Only the game can confirm completion.
            if (!a.Boolean(a.StaticCall(kUnits,"ClaimPlayableFinishRewards",{unit,slots,a.Box<std::int32_t>(-1),nullptr}))) return;
            submittedClaims_.insert(id);
            claimReadyAt_.erase(id);
        } else { claimReadyAt_.erase(id); return; }
        acted = true;
    }
    bool FinishMinigame(Access& a, ULONGLONG now) {
        if (state_ != State::Puzzle || !current_ || finished_ || closedCurrent_ || attempts_ >= 8) return false;
        for (const auto ref : units_) {
            auto* unit = Unit(a,ref);
            if (!unit || a.Int(a.Get(unit,"worldmapId")) != current_->target.id) continue;
            if (now < jengaFinishAt_) return true;
            jengaFinishAt_ = now + 750;
            bool acted{}; Drive(a,unit,false,acted);
            const auto wait = claimReadyAt_.find(ref.id);
            if (wait != claimReadyAt_.end() && now < wait->second) return true;
            ++attempts_;
            return acted;
        }
        return false;
    }
    // UIManager also has a generic GetPage<T>(string), so a lookup by name alone is ambiguous: take the one returning a Page.
    static Object* Page(Access& a, const char* name) {
        return a.r.Invoke(a.r.Method(kUi,"GetPage","Azur.Gameplay.UI.Page",{"System.String"},true),nullptr,{a.String(name)});
    }
    // UI groups can be sparse: GetShowedTopPage throws for an unregistered group.
    // Query the two dialog pages by name, including their opening transition.
    static std::string_view CommonTip(Access& a) {
        const auto* shown = a.r.TryMethod(kUi, "IsPageOpeningOrOpened", "System.Boolean", {"System.String"}, true);
        if (!shown) return {};
        if (a.Boolean(a.r.Invoke(shown, nullptr, {a.String("pageNetCommonTip")}))) return "PageNetCommonTip";
        if (a.Boolean(a.r.Invoke(shown, nullptr, {a.String("pageCommonTip")}))) return "PageCommonTip";
        return {};
    }
    bool Popups(Access& a, ULONGLONG now) {
        auto* ui = a.Global("L_UI"); bool blocked{};
        for (std::size_t i{}; i < 4; ++i) {
            if (!ui || !a.Get(ui,"checkPageOpen")) continue;
            const bool opened = popupPages_.Open(a,ui,kPages[i],now);
            if (!opened) { popupAt_[i] = 0; continue; }
            blocked = true; if (now < popupAt_[i]) continue; popupAt_[i] = now + 500;
            try {
                if (i == 3 && a.Get(ui,"getPage")) {
                    auto* cls = a.Get(a.Call(ui,"getPage",{a.String(kPages[i])}),"cls");
                    if (cls && a.Get(cls,"closeDragonPlate")) { a.Call(cls,"closeDragonPlate"); continue; }
                }
                Require(!a.False(a.Call(ui,"close",{a.String(kPages[i])})),"Reward page could not close");
            } catch (const std::exception& exception) { error_ = exception.what(); }
        }
        for (std::size_t i{}; i < std::size(kResults); ++i) {
            if (!ui || !a.Get(ui,"checkPageOpen")) break;
            if (!popupPages_.Open(a,ui,kResults[i],now)) { resultAt_[i] = 0; continue; }
            blocked = true; if (now < resultAt_[i]) continue; resultAt_[i] = now + 500;
            try { Require(!a.False(a.Call(ui,"close",{a.String(kResults[i])})),"Result page could not close"); }
            catch (const std::exception& exception) { error_ = exception.what(); }
        }
        // The 獲得 loot page some challenges and chests open: tap it closed so its own callback still runs
        bool loot{};
        try { loot = a.Boolean(a.StaticCall(kUi,"IsPageOpeningOrOpened",{a.String("pageReward")})); }
        catch (const std::exception& exception) { error_ = exception.what(); }
        if (loot) {
            blocked = true;
            if (now >= lootAt_) {
                lootAt_ = now + 500;
                try { if (auto* page = Page(a,"pageReward")) a.Call(page,"OnClickClose"); }
                catch (const std::exception& exception) { error_ = exception.what(); }
            }
        } else lootAt_ = 0;
        std::array<bool,4> opened{}; bool family{}, allKnown = true;
        for (std::size_t i{}; i < 4; ++i) {
            bool known{};
            try {
                opened[i] = a.Boolean(a.StaticCall(kUi,"IsPageOpeningOrOpened",{a.String(kPages[i+4])}));
                const bool visible = opened[i] || a.Boolean(a.StaticCall(kUi,"IsPageShowed",{a.String(kPages[i+4])}));
                present_[i] = visible; known = true;
            } catch (...) {
                if (ui && a.Get(ui,"checkPageOpen")) try {
                    const bool visible = a.Boolean(a.Call(ui,"checkPageOpen",{a.String(kPages[i+4])}));
                    if (visible) { present_[i] = opened[i] = true; known = true; }
                } catch (...) {}
            }
            family = family || present_[i]; allKnown = allKnown && known;
        }
        if (!family) {
            if (allKnown) {
                ClearHandles(a.r,quitOptions_); ClearHandles(a.r,exitPages_); jengaFinishAt_ = 0;
                std::fill(popupAt_.begin()+4,popupAt_.end(),0);
            }
            return blocked;
        }
        try {
            if ((present_[0] || present_[2]) && FinishMinigame(a,now)) return true;
            const int index = opened[1] ? 1 : opened[2] ? 2 : opened[3] ? 3 : opened[0] ? 0 : -1;
            if (index < 0 || now < popupAt_[index+4]) return true;
            popupAt_[index+4] = now + 500;
            auto* page = Page(a,kPages[index+4]); Require(page,"Minigame page is unavailable");
            if (index == 1) {
                auto* options = a.Get(page,"options"); Require(options,"Minigame exit options are unavailable");
                if (!Seen(a.r,quitOptions_,options)) {
                    auto* callback = a.Get(options,"quitCallback"); Require(callback,"Minigame exit callback is unavailable");
                    auto* main = present_[0] ? Page(a,kPages[4]) : nullptr;
                    Require(!present_[0] || main,"Minigame main page is unavailable");
                    Mark(a.r,quitOptions_,options);
                    if (!main || !Seen(a.r,exitPages_,main)) {
                        Mark(a.r,exitPages_,main); closedCurrent_ = current_ && !finished_;
                        try { a.Function(callback); } catch (const std::exception& exception) { error_ = exception.what(); }
                    }
                }
                a.StaticCall(kUi,"Close",{a.String(kPages[5]),nullptr,nullptr,a.Box<bool>(false)});
            } else if (index == 3) {
                closedCurrent_ = current_ && !finished_;
                a.StaticCall(kUi,"Close",{a.String(kPages[7]),nullptr,nullptr,a.Box<bool>(false)});
            } else if (index == 2 || !Seen(a.r,exitPages_,page)) {
                if (index == 2) closedCurrent_ = current_ && !finished_;
                a.Call(page,"OnEsc");
            }
        } catch (const std::exception& exception) { error_ = exception.what(); }
        return true;
    }
    void Book(Access& a, Vec3 origin) {
        auto* manager = a.Static(kWorld,"InteractMgr"); Require(manager,"World interaction manager is unavailable");
        const auto* getAll = a.r.Method(a.r.Api().v1.il2cpp_object_get_class(manager),"GetAllWorldInteracts","System.Void",
            {"System.Collections.Generic.List<Azur.Gameplay.World.WorldInteract.WorldInteractObject>&"});
        // The game clears and fills this ref list; it does not allocate it, so a null list throws inside the game.
        Object* output = a.r.New(a.r.Api().il2cpp_class_from_type(a.r.Api().v1.il2cpp_method_get_param(getAll,0)));
        a.r.Invoke(getAll,manager,{&output});
        a.r.Keep(output);
        const auto book = a.r.Enum("Azur.Gameplay.World.WorldInteract.InteractType","pickUpBook");
        const auto voice = a.r.Enum("Azur.Gameplay.World.WorldInteract.InteractType","FoundVoiceOnce");
        const auto click = a.r.Enum("Azur.Gameplay.World.WorldInteract.WorldInteractActionInvoker.InteractReason","BtnClick");
        for (auto* item : a.Items(output)) {
            if (!a.Boolean(a.Get(item,"IsEnabled")) || !a.Boolean(a.Get(item,"CanTrigger"))) continue;
            const int sid = a.Int(a.Call(item,"GetSID")); if (sid > 0 && books_.contains(sid)) continue;
            const int kind = a.Int(a.Call(item,"GetInteractType")); bool eligible = kind == book;
            if (kind == voice) {
                auto* action = a.Call(item,"GetAction");
                eligible = action && !a.r.Read<bool>(action,"m_Played","System.Boolean");
            }
            if (eligible && Distance(a.Position(a.Call(item,"GetWorldPosition")),origin) <= 22*22) {
                a.Call(item,"TriggerInteractEvt",{a.Box<std::int32_t>(click)}); if (sid > 0) books_.insert(sid); return;
            }
        }
    }
    void Guard(Access& a, ULONGLONG now) {
        // Healing and guard are independent best-effort source actions
        try {
            if (now >= lastHeal_ + 4000) {
                auto* hero = a.Static("Lens.Gameplay.Modules.BigWorld.EntityManager","ControllingHeroEntity");
                if (hero && a.Boolean(a.Call(hero,"IsValid"))) {
                    auto* data = a.Get(a.Get(hero,"entity"),"data"); const auto id = a.Int(a.Get(data,"entityId"));
                    bool needs = a.Boolean(a.StaticCall("Lens.Gameplay.Modules.BigWorld.EntityManager","IsEntityDead",{a.Box<std::int32_t>(id)}));
                    if (!needs) {
                        const auto percent = cabbird::plugins::native_aura::Aura::RemainingPercent(a.r,data);
                        needs = percent && *percent > 0 && *percent < 38;
                    }
                    if (needs) { lastHeal_ = now; a.Call(a.Global("L_StarHealingStore"),"req_CSProtoWorldMapActiveBehavior"); }
                }
            }
        } catch (const std::exception& exception) { error_ = exception.what(); }
        try {
            cabbird::plugins::native_aura::Options options; options.radius = 40; options.targets = 1; options.maxHits = 8; options.avoidMimics = true;
            const auto result = aura_.Pass(a.r.Api(),options);
            if (result.hits || result.kills) {
                auto* list = a.r.NewGeneric("System.Collections.Generic.List`1, mscorlib",{"System.Int32"});
                auto* type = a.r.GenericType("System.Action`1, mscorlib",{"System.Int32"});
                auto* callback = a.r.Invoke(a.r.Method("System.Delegate","CreateDelegate","System.Delegate",{"System.Type","System.Object","System.String"},true),
                    nullptr,{type,list,a.String("Add")});
                a.StaticCall("Lens.Gameplay.Modules.BigWorld.BattleManager","ForceOutBattle",{callback});
            }
        } catch (const std::exception& exception) { error_ = exception.what(); }
    }
    void Sweep(Access& a, Targets& targets, Vec3 origin) {
        int sent{};
        for (const auto& target : targets.RouteRows()) {
            if (sent >= 3) break;
            if (target.group != 1 || target.world != scene_ || Distance(target.position,origin) > 24*24 || !Active(a,target.id) || Complete(a,target.id)) continue;
            auto* data = a.Call(a.Map(),"GetServerData",{a.Box<std::int32_t>(target.id)});
            if (data && a.Boolean(a.Get(data,"complete"))) continue;
            Interact(a,target.id,false); ++sent;
        }
    }
    void Step(Access& a, Targets& targets, Report& report, ULONGLONG now) {
        const int scene = a.Scene();
        if (scene > 0 && scene != scene_) {
            Pause(now); if (otherWorld_ != scene) { otherWorld_ = scene; otherWorldAt_ = now; }
            if (now - otherWorldAt_ >= 1000) Stop(a);
            return;
        }
        otherWorld_ = 0; otherWorldAt_ = 0;
        tipName_ = CommonTip(a);
        if (WaitingForTip() || Popups(a,now)) { Pause(now); return; }
        auto* map = a.Map();
        if (!a.World() || !map || scene != scene_ || a.False(a.Get(map,"IsScenePrepared"))) { Pause(now); return; }
        const auto player = cabbird::plugins::ReadPlayer(player_);
        if (!cabbird::plugins::PlayerValid(player)) { Pause(now); return; }
        Resume(now);
        const Vec3 origin{static_cast<float>(player.position[0]),static_cast<float>(player.position[1]),static_cast<float>(player.position[2])};
        if (hold_.id) {
            const bool swapped = player.entity_id != entity_ || player.generation != generation_;
            Hold(player);
            CabbirdUnityPlayerMotionRequestV1 hold{sizeof(hold)}; hold.entity_id = entity_; hold.mode = CABBIRD_UNITY_PLAYER_MOTION_V1_HOLD_POSITION;
            Require(cabbird::sdk::Succeeded(motion_->update(motion_->user,hold_,&hold)),"Exploration movement hold was revoked");
            // A teleport sent for the previous entity is never confirmed for the new one: send it again
            if (swapped && state_ == State::Moving) { Move(player,destination_); return; }
        }
        if (state_ == State::Moving) {
            if (!Arrived()) return;
            if (correction_) { correction_ = false; state_ = stateBeforeMove_; }
            else { state_ = State::Poll; startedAt_ = holdAt_ = now; deadline_ = now + (current_->spec->phase == 3 ? 12000 : 8000); }
        }
        if (state_ == State::Cool) {
            if (options_.books && !booksChecked_) { Book(a,origin); booksChecked_ = true; }
            if (now < waitAt_) return;
            state_ = State::Pick; current_.reset(); units_.clear(); ReleaseHold();
        }
        if (state_ == State::Pick && rescan_ && index_ < route_.size()) {
            // A finished puzzle can drop a chest or open new targets nearby: scan again and visit what appeared first
            if (!requestedRevision_) { requestedRevision_ = targets.Revision() + 1; targets.Refresh(); return; }
            if (targets.Scanning() || !targets.Ready() || targets.Scene() != scene_ || targets.Revision() < requestedRevision_) return;
            requestedRevision_ = 0;
            const auto tail = route_.size(); Append(a,targets,origin);
            std::rotate(route_.begin() + index_, route_.begin() + tail, route_.end());
            rescan_ = false;
        }
        if (state_ == State::Pick) {
            while (index_ >= route_.size()) {
                if (now < nextScan_) return;
                if (!requestedRevision_) { requestedRevision_ = targets.Revision() + 1; targets.Refresh(); return; }
                if (targets.Scanning() || !targets.Ready() || targets.Scene() != scene_ || targets.Revision() < requestedRevision_) return;
                requestedRevision_ = 0; nextScan_ = now + 750;
                const auto [added, ready] = Append(a,targets,origin);
                if (added) { quietAt_ = 0; emptyScans_ = incompleteScans_ = 0; break; }
                if (!ready) {
                    quietAt_ = 0; emptyScans_ = 0;
                    if (++incompleteScans_ >= 8) {
                        Stop(a);
                        error_ = text_->Text("error.scan", "Exploration stopped after repeated incomplete map scans. Refresh and retry.");
                    }
                    return;
                }
                incompleteScans_ = 0;
                if (!quietAt_) quietAt_ = now; ++emptyScans_;
                if (emptyScans_ >= 3 && now - quietAt_ >= 2000) {
                    if (options_.claim && now >= lastClaim_ + 10000) { report.Claim(a); lastClaim_ = now; }
                    phase_ = 4; Stop(a); return;
                }
                return;
            }
            ChallengeProgress challenges;
            while (index_ < route_.size()) {
                auto node = route_[index_]; const auto completed = Completed(a,node);
                if (!completed) { ++index_; ++skipped_; continue; }
                if (*completed || (node.spec->playable && challenges.Read(a, node.target.playable).value_or(false))) {
                    ++index_; ++done_; continue;
                }
                if ((node.visitMission > 0 || node.spec->RequiresActive()) && !Active(a, node.target.id)) {
                    seen_.erase(node.target.id); ++index_; ++skipped_; continue;
                }
                if (node.spec->playable && Manual(a,node.target)) { ++index_; ++skipped_; ++manualSkipped_; continue; }
                current_ = std::move(node); ++index_; units_.clear(); finished_ = closedCurrent_ = booksChecked_ = false;
                phase_ = current_->spec->phase; attempts_ = 0; nextInteract_ = now;
                auto destination = current_->target.position;
                if (!current_->spec->oculus) { destination.x += .8f; destination.y += .5f; destination.z += .8f; }
                Move(player,destination); state_ = State::Moving; return;
            }
            return;
        }
        if (!current_) { state_ = State::Pick; return; }
        const auto completed = Completed(a,*current_);
        if (!completed) { Finish(a,false,now,text_->Text("runtime.42","Waypoint unlock state is unknown")); return; }
        if (*completed) {
            if (phase_ == 3) { Guard(a,now); Sweep(a,targets,current_->target.position); rescan_ = true; }
            Finish(a,true,now); return;
        }
        if (closedCurrent_) { skippedGames_.insert(current_->target.id); Finish(a,false,now,text_->Text("runtime.43","Left unfinished minigame")); return; }
        if (now >= deadline_) {
            Finish(a, false, now, "Target did not complete after bounded retries, skipped " + TipContext());
            return;
        }
        if (now - holdAt_ >= 180 && Distance(origin,destination_) > .15*.15) {
            Move(player,destination_); stateBeforeMove_ = state_; state_ = State::Moving;
            // Arrival of a correction must preserve interaction state/deadline
            correction_ = true; holdAt_ = now; return;
        }
        // Proximity credits a visit. Never send an unlock interaction for an open node.
        if (current_->visitMission) return;
        if (attackPending_) if (const auto reply = reply_.Poll(a.r)) {
            reply_.Reset(a.r); attackPending_ = false;
            Require(reply->code == 0,"Breakable state request was rejected by the game"); Interact(a,current_->target.id,true);
        }
        if (state_ == State::Poll) {
            if (now - startedAt_ < 450) return;
            const bool active = Active(a,current_->target.id);
            if (!active && !current_->spec->playable) return;
            Guard(a,now);
            if (phase_ == 3) {
                auto matched = TargetUnits(a,*current_);
                if (!matched.empty()) { units_ = std::move(matched); state_ = State::Puzzle; }
                else if (current_->spec->playable) return;
                else Request(a,*current_,now);
            } else Request(a,*current_,now);
        } else if (state_ == State::Await && now >= nextInteract_ && attempts_ < 3 && Active(a,current_->target.id)) Request(a,*current_,now);
        if (state_ == State::Puzzle && now >= nextInteract_ && attempts_ < 8) {
            bool acted{}; for (const auto ref : units_) if (auto* unit = Unit(a,ref)) Drive(a,unit,true,acted);
            if (acted) ++attempts_; nextInteract_ = now + 750;
        }
        if (Completed(a,*current_).value_or(false)) {
            if (phase_ == 3) { Guard(a,now); Sweep(a,targets,current_->target.position); rescan_ = true; }
            Finish(a,true,now);
        }
    }
    cabbird::sdk::Localizer* text_{};
    const CabbirdUnityPlayerServiceV1* player_{};
    const CabbirdUnityPlayerTeleportServiceV1* teleport_{};
    const CabbirdUnityPlayerMotionServiceV1* motion_{};
    cabbird::plugins::native_aura::Aura aura_;
    native::ReplyInbox reply_;
    Handle errorSet_;
    std::vector<Handle> quitOptions_, exitPages_;
    std::array<bool,4> present_{};
    PopupPages popupPages_;
    std::array<ULONGLONG,8> popupAt_{};
    std::array<ULONGLONG,std::size(kResults)> resultAt_{};
    ULONGLONG lootAt_{};
    std::vector<int> tips_;
    std::vector<UnitRef> units_;
    std::set<int> ownedErrors_, seen_, books_, skippedGames_, submittedClaims_;
    std::map<int, ULONGLONG> claimReadyAt_;
    std::vector<Node> route_;
    std::optional<Node> current_;
    AutomaticOptions options_;
    CabbirdGenerationHandleV1 hold_{};
    Vec3 destination_{};
    std::uint64_t entity_{},generation_{};
    std::uint32_t stateMessage_{},baseline_{},moveSequence_{},requestedRevision_{};
    ULONGLONG nextScan_{},quietAt_{},pauseAt_{},retryAt_{},otherWorldAt_{},startedAt_{},holdAt_{},deadline_{},nextInteract_{},waitAt_{},moveDeadline_{},jengaFinishAt_{},lastHeal_{},lastClaim_{};
    std::size_t index_{};
    int scene_{},otherWorld_{},phase_{},done_{},skipped_{},manualSkipped_{},attempts_{},retries_{},emptyScans_{},incompleteScans_{};
    State state_{},stateBeforeMove_{};
    std::string_view tipName_{};
    bool rescan_{},running_{},pendingMove_{},moveObserved_{},attackPending_{},finished_{},closedCurrent_{},booksChecked_{},correction_{};
    std::string error_;
};
} // namespace exploration
