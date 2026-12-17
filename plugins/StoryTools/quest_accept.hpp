#pragma once
#include "game_values.hpp"
#include "cabbird/plugin_support/native_reply.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include <algorithm>
#include <atomic>
#include <vector>

namespace story_extension::tasks {
namespace n = game::n;

// A button press walks the table once. Keep just IDs, never managed rows or
// iterators, between Game callbacks.
class SideQuestBatch final {
public:
    enum class State { Idle, Running, Stopping, Done, Stopped, Blocked, Rejected, Timeout, Failed };
    State Status() const noexcept { return state_.load(); }
    int Accepted() const noexcept { return accepted_.load(); }
    static bool Busy(State state) noexcept { return state == State::Running || state == State::Stopping; }
    bool Release(const CabbirdIl2CppServiceV2* service) noexcept { return reply_.Release(service); }
    void Reset(n::Runtime& r, State state = State::Idle) noexcept {
        reply_.Reset(r);
        ids_.clear();
        cursor_ = 0;
        pending_ = 0;
        next_ = 0;
        state_ = state;
    }

    void Tick(game::Values& v, const CabbirdUnityPlayerSnapshotV1& player, std::uint64_t now,
              bool start, bool stop) {
        if (!Busy(Status())) {
            if (!start) return;
            accepted_ = 0;
            if (stop) return Reset(v.r, State::Blocked);
            generation_ = player.generation;
            entity_ = player.entity_id;
            world_ = 0;
            state_ = State::Running;
        }
        if (stop) state_ = State::Stopping;
        if (Status() == State::Stopping && !pending_) return Reset(v.r, State::Stopped);
        if (!cabbird::plugins::PlayerValid(player) || player.generation != generation_ ||
            player.entity_id != entity_) return Reset(v.r, State::Blocked);
        if (now < next_) return;
        next_ = now + 100;
        const int world = v.Int(v.Call(v.Static(kWorld, "get_proxyCenter"), "get_curWorldId"));
        if (world <= 0 || world > 1000 || (world_ && world_ != world)) return Reset(v.r, State::Blocked);
        world_ = world;
        auto* manager = v.Static(kWorld, "get_TaskMgr");
        n::Require(manager != nullptr, "Task manager unavailable");
        if (pending_) {
            // A zero reply can arrive before the task list changes. Never send
            // another request until the game confirms this particular task.
            if (reply_.Active()) {
                if (const auto reply = reply_.Poll(v.r)) {
                    if (reply->code) return Reset(v.r, State::Rejected);
                    reply_.Reset(v.r);
                }
            }
            if (Recorded(v, manager, pending_)) {
                ++accepted_;
                reply_.Reset(v.r);
                pending_ = 0;
                if (Status() == State::Stopping) return Reset(v.r, State::Stopped);
                next_ = now + 1000;
            } else if (now - sent_ >= 8000) return Reset(v.r, State::Timeout);
            return;
        }
        if (!CanStart(v)) return Reset(v.r, State::Blocked);
        if (ids_.empty()) ids_ = TaskIds(v);
        // Bound the amount of configuration work in one frame. Recheck the
        // current task state and unlock conditions just before sending.
        for (int budget = 8; budget && cursor_ < ids_.size(); --budget) {
            const auto id = ids_[cursor_++];
            if (!Eligible(v, manager, id)) continue;
            auto* store = v.Store("Lens.Gameplay.UI.TaskStore");
            n::Require(store != nullptr, "Task store unavailable");
            reply_.Create(v.r);
            pending_ = id;
            sent_ = now;
            v.Call(store, "ReqGetTaskAccept", {v.Box(id), reply_.Callback(v.r)});
            return;
        }
        if (cursor_ == ids_.size()) Reset(v.r, State::Done);
    }

private:
    static constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
    static constexpr auto kTable = "Azur.Gameplay.Table.TDTaskTable";
    std::atomic<State> state_{State::Idle};
    std::atomic<int> accepted_{};
    n::ReplyInbox reply_;
    std::vector<int> ids_;
    std::size_t cursor_{};
    int world_{}, pending_{};
    std::uint64_t generation_{}, entity_{}, next_{}, sent_{};

    static bool CanStart(game::Values& v) {
        auto* dungeon = v.Static(kWorld, "get_DungeonMgr");
        if (!dungeon || v.Bool(v.Call(dungeon, "CheckIsDungeonScene"), true)) return false;
        auto* story = v.Static(kWorld, "get_StoryMgr");
        if (!story || v.Bool(v.Call(story, "get_IsPlaying"), true)) return false;
        auto* page = v.Static("Lens.Gameplay.Story.StoryManager", "GetPageStory");
        return !page || !v.Bool(v.Get(page, "m_IsBranchOpen")) || !v.Bool(v.Get(page, "m_IsBranchVisible"));
    }

    static std::vector<int> TaskIds(game::Values& v) {
        auto* table = v.Static(kTable, "GetInstance", {v.Box(false)});
        const int count = v.Int(v.Get(table, "count"));
        n::Require(count > 0 && count <= 4096, "Invalid task table size");
        std::vector<int> ids;
        ids.reserve(count);
        auto* iter = v.Call(table, "GetKeysEnumerator");
        try {
            while (v.Bool(v.Call(iter, "MoveNext"))) {
                const int id = v.Int(v.Get(iter, "Current"));
                n::Require(id > 0 && ids.size() < static_cast<std::size_t>(count), "Invalid task key");
                ids.push_back(id);
            }
        } catch (...) {
            try { v.Call(iter, "Dispose"); } catch (...) {}
            throw;
        }
        v.Call(iter, "Dispose");
        std::sort(ids.begin(), ids.end());
        n::Require(ids.size() == static_cast<std::size_t>(count) &&
                   std::adjacent_find(ids.begin(), ids.end()) == ids.end(), "Inconsistent task table");
        return ids;
    }

    static bool Recorded(game::Values& v, game::Object* manager, int id) {
        auto* active = v.Call(manager, "HasExecuteTaskById", {v.Box(id)});
        auto* finished = v.Call(manager, "IsFinishTask", {v.Box(id)});
        n::Require(active && finished, "Task status unavailable");
        return v.Bool(active) || v.Bool(finished);
    }

    static bool Eligible(game::Values& v, game::Object* manager, int id) {
        auto* row = v.Static(kTable, "GetData", {v.Box(id), v.Box(false)});
        n::Require(row && v.Int(v.Get(row, "id")) == id, "Task row mismatch");
        // Event quests can share the side quest type. Only accept named,
        // visible, manual, non-repeatable tasks in the side quest tab.
        if (v.Int(v.Get(row, "type")) != 2 || v.Int(v.Get(row, "tabType")) != 2 ||
            v.Int(v.Get(row, "filter")) != 1 || v.Int(v.Get(row, "autoAccept"), -1) != 0 ||
            v.Int(v.Get(row, "canRepeat"), -1) != 0 || v.Text(v.Path(row, {"name", "value"})).empty() ||
            Recorded(v, manager, id)) return false;
        auto* condition = v.Call(manager, "GetTaskIsOpenCondition", {v.Box(id)});
        return v.Bool(v.Get(condition, "pass"));
    }
};
} // namespace story_extension::tasks
