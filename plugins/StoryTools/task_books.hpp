#pragma once
#include "game_values.hpp"

namespace story_extension::tasks {

// pageLibraryBookBrowse is shared with the library. Only a task action
// waiting for this page to close is allowed to dismiss it.
class TaskBooks final {
public:
    void Watch(int task, std::uint64_t generation, std::uint64_t now) noexcept {
        Remember(task, generation);
        until_ = now + 4000;
    }
    bool Watching(std::uint64_t now) const noexcept { return task_ && now < until_; }
    void PageClosed() noexcept { closed_ = 0; }
    void Reset() noexcept { *this = {}; }

    bool Close(game::Values& v, std::uint64_t generation, std::uint64_t now, bool advance, bool skipping) {
        if (generation != generation_) Reset();
        constexpr auto world = "Lens.Gameplay.Modules.Azur.AzurWorld";
        auto* manager = v.Static(world, "get_TaskMgr");
        if (!v.Bool(v.Get(manager, "m_hasPlayTask"))) return false;
        const int task = v.Int(v.Get(manager, "m_nowPlayId"));
        const bool follow = advance || (task_ == task && Watching(now));
        if (task <= 0 || (!follow && !skipping)) return false;
        const int tracked = v.Int(v.Call(manager, "GetTraceTaskId"));
        if (tracked > 0 && tracked != task) return false;
        auto* story = v.Static(world, "get_StoryMgr");
        if (!story || v.Bool(v.Call(story, "get_IsPlaying"), true)) return false;
        auto* dialogue = v.Static("Lens.Gameplay.Story.StoryManager", "GetPageStory");
        if (dialogue && v.Bool(v.Get(dialogue, "m_IsBranchOpen")) &&
            v.Bool(v.Get(dialogue, "m_IsBranchVisible"))) return false;

        for (auto* handler : v.Items(v.Path(manager, {"m_taskCore", "m_baseHandleList"}))) {
            if (!Is(v, handler, "TaskExecuteContentHandler")) continue;
            auto* node = v.Get(handler, "m_nowExNode");
            if (v.Int(v.Get(node, "taskId")) != task) continue;
            auto* action = v.Get(node, "m_exeEntity");
            if (!Is(v, action, "TaskEntityOpenBook") || !v.Bool(v.Get(action, "m_WaitingPageClose"))) continue;
            auto* data = v.Get(action, "m_taskContent");
            if (!Is(v, data, "TaskOpenBookData")) continue;
            const int book = v.Int(v.Get(action, "m_BookId"));
            auto* persist = v.Get(action, "m_Persist");
            if (!persist || (v.r.TypeName(persist) == "System.Boolean" ? v.Bool(persist) : v.Int(persist) != 0) ||
                book <= 0 || v.Int(v.Get(data, "bookId")) != book) continue;
            // A node can open two different books back to back. Do not
            // repeatedly close the same page while its animation runs.
            if (task_ == task && closed_ == book) return false;
            auto* ui = v.NeedGlobal("L_UI");
            auto* page = v.r.String("pageLibraryBookBrowse");
            if (!v.Bool(v.Call(ui, "checkPageOpen", {page}))) return false;
            v.Call(ui, "close", {page});
            // Only a manual advance can outlive its trigger. Turning skip off
            // between two books should leave the second one open.
            if (follow) Watch(task, generation, now);
            else Remember(task, generation);
            closed_ = book;
            return true;
        }
        return false;
    }

private:
    void Remember(int task, std::uint64_t generation) noexcept {
        if (task_ != task || generation_ != generation) {
            closed_ = 0;
            until_ = 0;
        }
        task_ = task;
        generation_ = generation;
    }
    static bool Is(game::Values& v, game::Object* value, std::string_view type) {
        if (!value) return false;
        const auto name = game::n::Canonical(v.r.TypeName(value));
        return name.substr(name.rfind('.') + 1) == type;
    }
    int task_{}, closed_{};
    std::uint64_t generation_{}, until_{};
};
} // namespace story_extension::tasks
