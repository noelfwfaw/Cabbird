#pragma once

#include "cabbird/plugin_support/automation.hpp"
#include "task_books.hpp"
#include "guides.hpp"
#include "tasks.hpp"
#include "quest_accept.hpp"
#include "rewards.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/profile.hpp"

#include <Windows.h>
#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <sstream>

// Story, task and reward operations are native C++ state machines over typed game metadata.
namespace story_extension {
using namespace cabbird::sdk;
using namespace cabbird::plugins::automation;
using cabbird::plugins::Status;

enum Options : std::uint32_t { AutoPick = 1, SkipAnimation = 2, CloseTutorial = 4, SkipGuide = 8 };
enum Action : std::uint32_t {
    SkipCurrent = 1, StartBulk = 2, StopBulk = 4, Unstuck = 8, Dismiss = 16,
    AdvanceTask = 32, StopTask = 64, RescueTask = 128, FindTask = 256, TeleportTask = 512,
    CloseTutorialOnce = 1024, SkipGuideOnce = 2048, AcceptSideQuests = 4096
};

struct Reward final { const char* id; const char* key; const char* english; };
inline constexpr Reward kRewards[]{
    {"mail", "reward.mail", "Mail"}, {"catalog", "reward.catalog", "Kibo catalog"},
    {"daily", "reward.daily", "Daily / weekly"}, {"messages", "reward.messages", "Messages"},
    {"achievements", "reward.achievements", "Achievements"}, {"exploration", "reward.exploration", "Exploration"},
    {"duel", "reward.duel", "Kibo duel"}, {"reading", "reward.reading", "Reading"},
    {"first-clear", "reward.first-clear", "First-clear chests"}, {"affinity", "reward.affinity", "Affinity"},
    {"entrust", "reward.entrust", "Entrust"}, {"share", "reward.share", "Share"},
    {"events", "reward.events", "Sign-in / events"}, {"celebration", "reward.celebration", "Celebration"},
    {"rank", "reward.rank", "Rank milestones"}, {"free-packs", "reward.free-packs", "Free packs"},
    {"tower", "reward.tower", "Tower"}
};
inline constexpr std::uint32_t kAllRewards = (1U << std::size(kRewards)) - 1;

// A modal can keep the story idle while preventing task objects from loading.
// During automatic story skip, avoid checking unrelated pages unless a book is open.
inline const char* TaskPageBlocker(game::Values& values, bool booksOnly = false) {
    try {
        auto& r = values.r;
        const auto* opened = r.TryMethod("Azur.Gameplay.UI.UIManager", "IsPageOpeningOrOpened",
                                         "System.Boolean", {"System.String"}, true);
        if (!opened) return nullptr;
        auto showing = [&](const char* name) {
            return values.Bool(r.Invoke(opened, nullptr, {r.String(name)}));
        };
        const bool book = showing("pageLibraryBookBrowse");
        if (booksOnly && !book) return nullptr;
        if (showing("pageTaskSubmit")) return "error.task-submit";
        if (showing("pageReward") || showing("pageGachaShow")) return "error.task-reward";
        if (showing("pageGuideInfoWindow") || showing("pageGuideBossInfo")) return "error.task-tutorial";
        return book ? "error.task-book" : nullptr;
    } catch (const std::exception&) {
        // UI metadata may be unavailable during a scene change. Keep the other tasks running.
        return nullptr;
    }
}

class Extension final {
public:
    std::atomic<std::uint32_t> options{};
    void Request(Action action) noexcept { pending_.fetch_or(action); }
    void RequestRewards(std::uint32_t mask) noexcept { rewards_.fetch_or(mask & kAllRewards); }

    void Load(const CabbirdHostApiV1* host, const CabbirdCoreServiceV1* core,
              const CabbirdUnityMetadataServiceV1* metadata, const Profile& profile) {
        core_ = core;
        (void)metadata; (void)profile;
        const Host services(host);
        il2cpp_ = services.Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2).get();
        player_ = services.Query<CabbirdUnityPlayerServiceV1>(CABBIRD_UNITY_PLAYER_SERVICE_V1_ID).get();
        teleport_ = services.Query<CabbirdUnityPlayerTeleportServiceV1>(CABBIRD_UNITY_PLAYER_TELEPORT_SERVICE_V1_ID).get();
        Require(il2cpp_ && il2cpp_->struct_size >= sizeof(*il2cpp_) && il2cpp_->with_runtime_v2 &&
            il2cpp_->release_handles, "Story extension IL2CPP service is unavailable");
        Require(teleport_ && teleport_->struct_size >= sizeof(*teleport_) && teleport_->teleport && teleport_->state,
            "Story task teleport service is unavailable");
        Require(player_ && player_->snapshot, "Story player snapshot service is unavailable");
    }

    void Update() {
        wants_skip_ = false;
        auto_skip_ready_ = false;
        const auto status = il2cpp_->with_runtime_v2(il2cpp_->user, Tick, this);
        if (!Succeeded(status)) Report("error.runtime", "Story extension Game callback is unavailable", false);
    }
    bool WantsSkip() const noexcept { return wants_skip_; } // Game only.
    void SetAutoSkipIntent(bool auto_skip) noexcept {
        auto_skip_intent_.store(auto_skip, std::memory_order_relaxed);
    }
    [[nodiscard]] bool AutoSkipReady() const noexcept { return auto_skip_ready_; } // Game only.
    [[nodiscard]] bool BulkActive() const noexcept { return bulk_.load(std::memory_order_relaxed); } // Game only.
    void AfterSkip(bool skipped) noexcept {
        dialog_fallback_ = !skipped && (skip_once_until_ != 0 || (bulk_.load() && auto_skip_ready_));
        if (!skipped) return;
        skip_once_until_ = 0;
        animation_attempted_ = true;
        if (bulk_.load()) ++bulk_count_;
    }
    CabbirdStatusV1 Cleanup() noexcept { return il2cpp_->with_runtime_v2(il2cpp_->user, StopOnGame, this); }
    bool ReleaseHandles() noexcept {
        if (!guides_.Release(il2cpp_) || !tasks_.Release(il2cpp_) || !acceptance_.Release(il2cpp_)) return false;
        const CabbirdIl2CppGCHandleV1 handles[]{last_branch_, last_fragment_, last_section_};
        std::array<CabbirdIl2CppGCHandleV1, 3> owned{};
        std::size_t count{};
        for (auto handle : handles) if (handle) owned[count++] = handle;
        if (count && !Succeeded(il2cpp_->release_handles(il2cpp_->user, owned.data(), count))) return false;
        last_branch_ = last_fragment_ = last_section_ = nullptr;
        return true;
    }

    void DrawStory(const CabbirdUiServiceV1* ui, Localizer& text) {
        Button(ui, text, "action.skip-current", "Skip current story", SkipCurrent);
        ui->same_line(ui->user, 0, 6);
        if (bulk_.load()) Button(ui, text, "action.stop-bulk", "Stop continuous skip", StopBulk);
        else Button(ui, text, "action.start-bulk", "Continuously skip stories", StartBulk);
        Button(ui, text, "action.unstuck", "Recover story controls", Unstuck);
        ui->same_line(ui->user, 0, 6);
        Button(ui, text, "action.dismiss", "Remove story masks", Dismiss);
        Button(ui, text, "action.close-tutorial", "Close current tutorial", CloseTutorialOnce);
        ui->same_line(ui->user, 0, 6);
        Button(ui, text, "action.skip-guide", "Skip current guide", SkipGuideOnce);
        DrawError(ui, text);
    }
    void DrawTasks(const CabbirdUiServiceV1* ui, Localizer& text) {
        Button(ui, text, "task.advance", "Advance tracked target", AdvanceTask);
        if (task_pending_.load()) {
            ui->same_line(ui->user, 0, 6);
            Button(ui, text, "task.stop", "Stop task request", StopTask);
        }
        Button(ui, text, "task.rescue", "Recover task objects", RescueTask);
        Button(ui, text, "task.find", "Find tracked target", FindTask);
        ui->same_line(ui->user, 0, 6);
        Button(ui, text, "task.teleport", "Teleport to tracked target", TeleportTask);
        DrawAcceptance(ui, text);
        {
            std::scoped_lock lock(view_mutex_);
            if (position_found_) {
                const std::string values[]{std::to_string(position_[0]), std::to_string(position_[1]), std::to_string(position_[2])};
                const std::string_view args[]{values[0], values[1], values[2]};
                ui->text(ui->user, StringView(text.Format("task.position", "Target: {0}, {1}, {2}", args)));
            }
        }
        DrawError(ui, text, task_pending_.load() ? task_hint_.load() : nullptr);
    }
    void DrawRewards(const CabbirdUiServiceV1* ui, Localizer& text) {
        if (ui->button(ui->user, StringView(text.Text("reward.all", "Claim all eligible rewards")), 0, 0))
            rewards_.fetch_or(kAllRewards);
        ui->separator(ui->user);
        for (std::size_t i{}; i < std::size(kRewards); ++i) {
            if (i % 2) ui->same_line(ui->user, 0, 6);
            if (ui->button(ui->user, StringView(text.Text(kRewards[i].key, kRewards[i].english)), 0, 0))
                rewards_.fetch_or(1U << i);
        }
        DrawError(ui, text);
    }

private:
    const CabbirdCoreServiceV1* core_{};
    const CabbirdIl2CppServiceV2* il2cpp_{};
    const CabbirdUnityPlayerServiceV1* player_{};
    const CabbirdUnityPlayerTeleportServiceV1* teleport_{};
    cabbird::plugins::native::Cache native_cache_;
    tasks::TaskBooks books_;
    guides::Controls guides_;
    tasks::Actions tasks_;
    tasks::SideQuestBatch acceptance_;
    Metadata methods_;
    std::map<std::string, const CabbirdIl2CppTypeV1*> enum_types_;
    std::map<std::pair<std::string, std::string>, int> enum_constants_;
    std::atomic<std::uint32_t> pending_{}, rewards_{};
    std::atomic_bool bulk_{}, task_pending_{}, auto_skip_intent_{};
    std::atomic<const char*> task_hint_{}; // String literals only, no game objects on the UI thread.
    bool guide_pending_{}, guide_manual_{}, tutorial_manual_{}, wants_skip_{}, auto_skip_ready_{}, was_playing_{}, animation_attempted_{}, dialog_fallback_{};
    ULONGLONG next_native_{}, next_guide_{}, bulk_started_{}, bulk_idle_{}, skip_once_until_{}, fragment_since_{}, section_ready_since_{}, story_ended_at_{}, branch_since_{}, last_recovery_{}, next_dialog_{};
    unsigned bulk_count_{};
    CabbirdIl2CppGCHandleV1 last_branch_{}, last_fragment_{}, last_section_{};
    std::mutex view_mutex_;
    std::string error_key_, last_log_;
    std::array<double, 3> position_{}, teleport_target_{};
    bool position_found_{}, teleport_pending_{};
    std::uint32_t previous_teleport_{};
    ULONGLONG teleport_started_{};
    std::uint64_t teleport_generation_{};

    void Button(const CabbirdUiServiceV1* ui, Localizer& text, const char* key, const char* english, Action action) {
        if (ui->button(ui->user, StringView(text.Text(key, english)), 0, 0)) pending_.fetch_or(action);
    }
    void DrawError(const CabbirdUiServiceV1* ui, Localizer& text, const char* hint = nullptr) {
        std::string key;
        { std::scoped_lock lock(view_mutex_); key = error_key_; }
        if (key.empty() && hint) key = hint;
        if (key == "error.task-reward")
            ui->text(ui->user, StringView(text.Text("error.task-reward", "Close the rewards or item display to continue.")));
        else if (key == "error.task-book")
            ui->text(ui->user, StringView(text.Text("error.task-book", "Close the open letter or book to continue.")));
        else if (key == "error.task-tutorial")
            ui->text(ui->user, StringView(text.Text("error.task-tutorial", "Use Close current tutorial before continuing the task.")));
        else if (key == "error.task-submit")
            ui->text(ui->user, StringView(text.Text("error.task-submit", "Finish or cancel the item submission before continuing.")));
        else if (!key.empty()) ui->text(ui->user, StringView(text.Text(key, "Action unavailable; check the current game state")));
    }
    void Report(const char* key, std::string_view reason, bool user_action) noexcept {
        try {
            if (reason != last_log_) {
                const auto line = std::string("Story Tools: ") + std::string(reason);
                core_->log(core_->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(line));
                last_log_ = reason;
            }
            if (user_action) { std::scoped_lock lock(view_mutex_); error_key_ = key; }
        } catch (...) {}
    }
    void ClearError() { std::scoped_lock lock(view_mutex_); error_key_.clear(); }
    void ReplaceRoot(const Runtime& r, CabbirdIl2CppGCHandleV1& handle, Object* object) {
        const auto& api = r.Functions();
        if (handle) api.il2cpp_gchandle_free(handle);
        handle = object ? api.il2cpp_gchandle_new(object, false) : nullptr;
        Require(!object || handle, "Story object could not be retained");
    }
    Object* Call(const Runtime& r, Object* object, const char* name, const char* result,
                 std::initializer_list<const char*> parameters = {}, void** args = nullptr) {
        return methods_.Invoke(r, methods_.Member(r, object, name, result, parameters), object, args);
    }
    Object* Static(const Runtime& r, const char* type, const char* name, const char* result,
                   std::initializer_list<const char*> parameters = {}, void** args = nullptr) {
        return methods_.Invoke(r, methods_.Resolve(r, methods_.Find(r, type), name, result, parameters, true), nullptr, args);
    }
    Object* Manager(const Runtime& r) {
        return Static(r, "Lens.Gameplay.Modules.Azur.AzurWorld", "get_StoryMgr", "Lens.Gameplay.Story.StoryManager");
    }
    Object* Page(const Runtime& r) {
        return Static(r, "Lens.Gameplay.Story.StoryManager", "GetPageStory", "Azur.Gameplay.UI.PageStory");
    }
    std::string EnumType(const Runtime& r, const CabbirdIl2CppTypeV1* type) {
        const auto name = r.TypeName(type);
        if (enum_types_.contains(name)) return name;
        // Type objects also cover nested enums, which class_from_name cannot
        // necessarily find by the fully qualified name returned by IL2CPP.
        Root reflected(r, r.Functions().il2cpp_type_get_object(type));
        Require(reflected.get() && methods_.Value<bool>(r, reflected.get(), "get_IsEnum", "System.Boolean"), name + " is not an enum");
        Root underlying(r, Call(r, reflected.get(), "GetEnumUnderlyingType", "System.Type"));
        Root fullname(r, Call(r, underlying.get(), "get_FullName", "System.String"));
        Require(r.ReadString(fullname.get()) == std::optional<std::string>("System.Int32"), name + " is not an Int32 enum");
        enum_types_.emplace(name, type);
        return name;
    }
    int Constant(const Runtime& r, const std::string& type, const char* name) {
        const auto key = std::make_pair(type, std::string(name));
        if (auto found = enum_constants_.find(key); found != enum_constants_.end()) return found->second;
        Root reflected(r, r.Functions().il2cpp_type_get_object(enum_types_.at(type)));
        Root member(r, r.Functions().il2cpp_string_new(name));
        void* args[]{reflected.get(), member.get()};
        Root boxed(r, Static(r, "System.Enum", "Parse", "System.Object", {"System.Type", "System.String"}, args));
        const auto value = methods_.Unbox<int>(r, boxed.get(), type.c_str());
        enum_constants_.emplace(key, value);
        return value;
    }
    std::pair<int, std::string> EnumField(const Runtime& r, Object* object, const char* name) {
        auto* field = r.FindField(r.Functions().il2cpp_object_get_class(object), name);
        Require(field != nullptr, std::string("Story field unavailable: ") + name);
        const auto type = EnumType(r, r.Functions().il2cpp_field_get_type(field));
        return {methods_.Field<int>(r, object, name, type.c_str()), type};
    }
    std::pair<int, std::string> EnumMethod(const Runtime& r, Object* object, const char* name) {
        const auto* method = r.FindMethod(r.Functions().il2cpp_object_get_class(object), name, 0);
        Require(method != nullptr, std::string("Story method unavailable: ") + name);
        const auto type = EnumType(r, r.Functions().il2cpp_method_get_return_type(method));
        return {methods_.Value<int>(r, object, name, type.c_str()), type};
    }
    bool Flag(const Runtime& r, Object* object, const char* name) { return methods_.Field<bool>(r, object, name, "System.Boolean"); }
    Object* Reference(const Runtime& r, Object* object, const char* name) {
        auto* field = r.FindField(r.Functions().il2cpp_object_get_class(object), name);
        Require(field != nullptr, std::string("Story reference field unavailable: ") + name);
        Root type(r, r.Functions().il2cpp_type_get_object(r.Functions().il2cpp_field_get_type(field)));
        Require(type.get() && !methods_.Value<bool>(r, type.get(), "get_IsValueType", "System.Boolean"),
            std::string("Story field is not a managed reference: ") + name);
        const auto expected = r.TypeName(r.Functions().il2cpp_field_get_type(field));
        return methods_.Field<Object*>(r, object, name, expected.c_str());
    }
    void WriteBool(cabbird::plugins::native::Runtime& r, Object* object, const char* name, bool value) {
        r.Set<bool>(object, name, "System.Boolean", value);
    }
    void PickBranch(const Runtime& r, ULONGLONG now) {
        Root page(r, Page(r));
        if (!page.get() || !Flag(r, page.get(), "m_IsBranchOpen") || !Flag(r, page.get(), "m_IsBranchVisible") ||
            Flag(r, page.get(), "m_IsUIPause") || Flag(r, page.get(), "m_ExternalForbidSkip")) {
            ReplaceRoot(r, last_branch_, nullptr); branch_since_ = 0; return;
        }
        Root branch(r, methods_.Field<Object*>(r, page.get(), "m_BranchModule", "Azur.Gameplay.UI.PageStoryBranch"));
        if (!branch.get()) return;
        Root opts(r, Call(r, branch.get(), "get_opt", "Azur.Gameplay.UI.PageStoryBranchParams"));
        if (!opts.get()) return;
        const auto previous = last_branch_ ? r.Functions().il2cpp_gchandle_get_target(last_branch_) : nullptr;
        if (previous != opts.get()) { ReplaceRoot(r, last_branch_, opts.get()); branch_since_ = now; return; }
        if (!branch_since_ || now - branch_since_ < 350) return;
        Root list(r, methods_.Field<Object*>(r, opts.get(), "textList", "System.Collections.Generic.List<Azur.Gameplay.Table.StoryBranchOption>"));
        auto choices = methods_.List(r, list.get(), "Azur.Gameplay.Table.StoryBranchOption");
        int selected = -1;
        for (std::size_t i{}; i < choices.size(); ++i) {
            if (!choices[i].get() || Flag(r, choices[i].get(), "isLocked")) continue;
            if (selected < 0) selected = static_cast<int>(i);
            if (!Flag(r, choices[i].get(), "isGreyed")) { selected = static_cast<int>(i); break; }
        }
        if (selected < 0) return;
        void* args[]{&selected};
        Call(r, branch.get(), "OnInteractClick", "System.Void", {"System.Int32"}, args);
        branch_since_ = 0; // Do not choose twice while the same options await dismissal.
    }
    bool AdvanceDialogue(const Runtime& r) {
        Root manager(r, Manager(r));
        Root page(r, Page(r));
        if (!manager.get() || !page.get() || !methods_.Value<bool>(r, manager.get(), "get_IsPlaying", "System.Boolean") ||
            Flag(r, page.get(), "m_IsBranchOpen") || Flag(r, page.get(), "m_IsUIPause") || Flag(r, page.get(), "m_ExternalForbidSkip")) return false;
        const auto [state, state_type] = EnumMethod(r, manager.get(), "get_CurrentState");
        const auto [dialogue, dialogue_type] = EnumField(r, page.get(), "m_currState");
        if (state != Constant(r, state_type, "PlaySectionStart") || dialogue != Constant(r, dialogue_type, "WAIT_FOR_CLICK")) return false;
        Call(r, page.get(), "DoPlayNextDialog", "System.Void");
        return true;
    }
    bool Animation(const Runtime& r, ULONGLONG now) {
        Root manager(r, Manager(r));
        if (!manager.get() || !methods_.Value<bool>(r, manager.get(), "get_IsPlaying", "System.Boolean")) return false;
        const auto [state, state_type] = EnumMethod(r, manager.get(), "get_CurrentState");
        if (state != Constant(r, state_type, "PlaySectionStart")) return false;
        Root controller(r, methods_.Field<Object*>(r, manager.get(), "<controller>k__BackingField", "Lens.Gameplay.Story.StoryController"));
        if (!controller.get() || methods_.Field<float>(r, controller.get(), "<sectionPlayTime>k__BackingField", "System.Single") < 0.35F)
            return false;
        Root section(r, Call(r, manager.get(), "get_Section", "Lens.Gameplay.Story.StorySection"));
        if (!section.get() || !Flag(r, section.get(), "m_IsInitFinished") || Flag(r, section.get(), "m_IsPaused") ||
            Flag(r, section.get(), "m_IsDestroy") || methods_.Value<bool>(r, section.get(), "get_isBlockAutoNext", "System.Boolean")) return false;
        Root fragment(r, methods_.Field<Object*>(r, section.get(), "m_CurrentFragment", "Lens.Gameplay.Story.StoryFragment"));
        if (!fragment.get()) return false;
        auto* previous = last_fragment_ ? r.Functions().il2cpp_gchandle_get_target(last_fragment_) : nullptr;
        if (previous != fragment.get()) {
            ReplaceRoot(r, last_fragment_, fragment.get()); fragment_since_ = now; animation_attempted_ = false;
        }
        if (animation_attempted_ || now - fragment_since_ < 350 || Flag(r, fragment.get(), "m_IsDestroy") || Flag(r, fragment.get(), "config_IsSkipBreak") ||
            Flag(r, fragment.get(), "IsEnding") || Flag(r, fragment.get(), "m_IsReadyToEndInterrupted")) return false;
        const auto [fragment_state, fragment_type] = EnumField(r, fragment.get(), "m_fragmentState");
        if (fragment_state == Constant(r, fragment_type, "kIdle") || fragment_state == Constant(r, fragment_type, "kDone")) return false;
        Root page(r, Page(r));
        if (page.get() && (Flag(r, page.get(), "m_IsBranchOpen") || Flag(r, page.get(), "m_IsUIPause") ||
            Flag(r, page.get(), "m_ExternalForbidSkip"))) return false;
        const auto [kind, type] = EnumMethod(r, fragment.get(), "get_FragmentType");
        if (kind == Constant(r, type, "kBranch")) return false;
        const auto [story, story_type] = EnumField(r, section.get(), "StoryType");
        return story == Constant(r, story_type, "TimelineStory") || kind == Constant(r, type, "kVideo") ||
            kind == Constant(r, type, "kShow") || kind == Constant(r, type, "kALevel") ||
            (kind != Constant(r, type, "kDialog") && Reference(r, fragment.get(), "movieObj"));
    }
    void Masks(const Runtime& r, game::Values& values) {
        Static(r, "Lens.Gameplay.Story.StoryManager", "StoryScreenMaskOff", "System.Void");
        Static(r, "Lens.Gameplay.Story.StoryManager", "StoryScreenNewMaskOff", "System.Void");
        Root page(r, Page(r));
        if (page.get()) {
            for (const auto* method : {"StoryScreenMaskOff", "StoryScreenNewMaskOff", "HideBlackScreenImmediate", "CheckAndCloseSkipPage"})
                Call(r, page.get(), method, "System.Void");
        }
        Root mask(r, Static(r, "Lens.Gameplay.UI.BlackMask.BlackMaskManager", "get_Instance", "Lens.Gameplay.UI.BlackMask.BlackMaskManager"));
        if (mask.get() && methods_.Value<bool>(r, mask.get(), "get_IsAnyShowing", "System.Boolean")) {
            Root reason(r, r.Functions().il2cpp_string_new("CabbirdStoryRecovery"));
            void* args[]{reason.get()};
            Call(r, mask.get(), "ForceCloseAll", "System.Void", {"System.String"}, args);
        }
        guides_.Dismiss(values, GetTickCount64());
        guide_pending_ = guides_.Pending(); guide_manual_ = guide_pending_;
    }
    void Recover(const Runtime& r, game::Values& values) {
        bulk_ = false;
        const auto now = GetTickCount64();
        const bool repeated = last_recovery_ && now - last_recovery_ <= 6000;
        last_recovery_ = now;
        Root manager(r, Manager(r));
        Root page(r, Page(r));
        if (manager.get()) {
            Root section(r, Call(r, manager.get(), "get_Section", "Lens.Gameplay.Story.StorySection"));
            if (section.get()) {
                float speed = 1; bool audio = true;
                void* args[]{&speed, &audio};
                Call(r, section.get(), "SetPlaySpeed", "System.Void", {"System.Single", "System.Boolean"}, args);
                WriteBool(values.r, section.get(), "m_IsPaused", false);
            }
            if (page.get()) {
                if (Reference(r, page.get(), "m_DialogWriter") && Reference(r, page.get(), "m_BlackWriter") &&
                    Reference(r, page.get(), "m_SubtitleWriter")) {
                    bool paused = false; void* args[]{&paused};
                    Call(r, page.get(), "SetUIPause", "System.Void", {"System.Boolean"}, args);
                } else WriteBool(values.r, page.get(), "m_IsUIPause", false);
            }
            if (methods_.Value<bool>(r, manager.get(), "get_IsPlaying", "System.Boolean")) {
                Root controller(r, methods_.Field<Object*>(r, manager.get(), "<controller>k__BackingField", "Lens.Gameplay.Story.StoryController"));
                const auto [state, state_type] = EnumMethod(r, manager.get(), "get_CurrentState");
                if (controller.get() && (state == Constant(r, state_type, "StoryEndMask") || state == Constant(r, state_type, "RecoverProcessStart"))) {
                    Call(r, controller.get(), "ForceCloseEndMask", "System.Void");
                    if (repeated && methods_.Value<bool>(r, manager.get(), "get_IsPlaying", "System.Boolean"))
                        Call(r, controller.get(), "DoStoryRealEnd", "System.Void");
                } else if (repeated || !section.get() || !methods_.Value<bool>(r, manager.get(), "Stop", "System.Boolean")) {
                    Call(r, manager.get(), "ForceCleanupQTE", "System.Void");
                    if (controller.get()) {
                        Call(r, controller.get(), "ForceCloseEndMask", "System.Void");
                        Call(r, controller.get(), "ForceDispose", "System.Void");
                        if (methods_.Value<bool>(r, manager.get(), "get_IsPlaying", "System.Boolean"))
                            Call(r, controller.get(), "DoStoryRealEnd", "System.Void");
                    }
                }
            }
            if (page.get() && !methods_.Value<bool>(r, manager.get(), "get_IsPlaying", "System.Boolean")) {
                void* args[]{nullptr};
                Call(r, page.get(), "PlayHideAnimAndClose", "System.Void", {"System.Action"}, args);
            }
        }
        Masks(r, values);
        auto* input = methods_.Find(r, "Lens.Framework.Managers.InputManager");
        const auto* clean = r.FindMethod(input, "ForceCleanForbidInput", 1);
        Require(clean != nullptr, "Story input recovery method is unavailable");
        const auto type = EnumType(r, r.Functions().il2cpp_method_get_param(clean, 0));
        clean = methods_.Resolve(r, input, "ForceCleanForbidInput", "System.Void", {type.c_str()}, true);
        for (const auto* name : {"PlayStory", "PlayNoUIStory", "LuaPageForbid", "PlayTimeline", "TaskPlayCamera"}) {
            auto reason = Constant(r, type, name);
            void* args[]{&reason}; methods_.Invoke(r, clean, nullptr, args);
        }
        bool disabled = false; void* args[]{&disabled};
        Static(r, "Lens.Framework.Managers.InputManager", "SetForceDisable", "System.Void", {"System.Boolean"}, args);
        Static(r, "Lens.Framework.Managers.InputManager", "ActivatePlayerInput", "System.Void");
        auto* scale = Static(r, "UnityEngine.Time", "get_timeScale", "System.Single");
        if (methods_.Unbox<float>(r, scale, "System.Single") < 0.05F) {
            float value = 1; void* arguments[]{&value};
            Static(r, "UnityEngine.Time", "set_timeScale", "System.Void", {"System.Single"}, arguments);
        }
    }
    void FindPosition(game::Values& values, bool move) {
        { std::scoped_lock lock(view_mutex_); position_found_ = false; }
        const auto point = tasks_.Position(values);
        { std::scoped_lock lock(view_mutex_); position_found_ = true; position_ = point; }
        if (!move) return;
        CabbirdUnityPlayerWriteResultV1 previous{sizeof(previous)};
        previous_teleport_ = Succeeded(teleport_->state(teleport_->user, &previous)) ? previous.request_sequence : 0;
        const auto player = cabbird::plugins::ReadPlayer(player_);
        Require(cabbird::plugins::PlayerValid(player), "Player is unavailable for task teleport");
        teleport_generation_ = player.generation;
        CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)}; request.entity_id = player.entity_id;
        std::copy(point.begin(), point.end(), request.position);
        Require(Succeeded(teleport_->teleport(teleport_->user, &request)), "Host refused the task teleport request");
        teleport_target_ = point; teleport_pending_ = true; teleport_started_ = GetTickCount64();
    }
    void CheckTeleport(ULONGLONG now) {
        if (!teleport_pending_) return;
        const auto player = cabbird::plugins::ReadPlayer(player_);
        if (!cabbird::plugins::PlayerValid(player) || player.generation != teleport_generation_) {
            teleport_pending_ = false; Report("error.teleport", "Scene changed during task teleport", true); return;
        }
        CabbirdUnityPlayerWriteResultV1 state{sizeof(state)};
        if (Succeeded(teleport_->state(teleport_->user, &state)) && state.request_sequence != previous_teleport_) {
            bool same = true;
            for (std::size_t i{}; i != 3; ++i) same &= std::abs(state.applied_position[i] - teleport_target_[i]) < 0.001;
            if (!same || state.result_code > CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK) {
                teleport_pending_ = false;
                Report("error.teleport", "Task teleport was refused or reverted by the game", true);
            } else if (state.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK) {
                teleport_pending_ = false; ClearError();
            }
        }
        if (teleport_pending_ && now - teleport_started_ >= 3000) {
            teleport_pending_ = false;
            Report("error.teleport", "Task teleport verification timed out", true);
        }
    }
    void DrawAcceptance(const CabbirdUiServiceV1* ui, Localizer& text) {
        using State = tasks::SideQuestBatch::State;
        const auto state = acceptance_.Status();
        if (state == State::Running) Button(ui, text, "task.stop-accept", "Stop accepting", StopTask);
        else if (state != State::Stopping) Button(ui, text, "task.accept", "Accept all available side quests", AcceptSideQuests);
        if (state == State::Idle) return;
        const int accepted = acceptance_.Accepted();
        const auto count = std::to_string(accepted);
        const std::string_view args[]{count};
        std::string message;
        switch (state) {
        case State::Done:
            message = accepted ? text.Format("task.accept-done", "Accepted {0} side quests", args)
                               : text.Text("task.accept-none", "No available side quests");
            break;
        case State::Running:
            message = text.Format("task.accept-running", "Accepting side quests, {0} confirmed", args);
            break;
        case State::Stopping:
            message = text.Format("task.accept-stopping", "Stopping after the pending reply ({0} confirmed)", args);
            break;
        case State::Stopped:
            message = text.Format("task.accept-stopped", "Stopped after accepting {0} side quests", args);
            break;
        case State::Blocked:
            message = text.Format("task.accept-blocked", "Try again when idle in the open world ({0} confirmed)", args);
            break;
        case State::Rejected:
            message = text.Format("task.accept-rejected", "The game declined a request, stopped ({0} confirmed)", args);
            break;
        case State::Timeout:
            message = text.Format("task.accept-timeout", "No confirmation, check the quest list ({0} confirmed)", args);
            break;
        case State::Failed:
            message = text.Format("task.accept-failed", "Could not continue, check the quest list ({0} confirmed)", args);
            break;
        default: return;
        }
        ui->text(ui->user, StringView(message));
    }
    void Claim(game::Values& values, std::uint32_t requested) {
        const auto result = rewards::Claims(values).Run(requested);
        const auto summary = "Story Tools rewards: requests=" + std::to_string(result.requests) +
            " unavailable=" + std::to_string(result.unavailable) + " errors=" + std::to_string(result.errors.size());
        core_->log(core_->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(summary));
        for (const auto& reason : result.errors) Report("error.rewards", reason, true);
        if (result.unavailable || !result.errors.empty()) Report("error.rewards", "Some requested rewards could not be processed", true);
        else ClearError();
    }
    // Wait for a playing story section to finish initializing and avoid firing
    // duplicate skips while the manager or fragment is already tearing down.
    bool CheckAutoSkipReady(const Runtime& r, ULONGLONG now) {
        Object* raw_manager{};
        try { raw_manager = Manager(r); } catch (...) { return true; }
        Root manager(r, raw_manager);
        bool playing{};
        try {
            playing = manager.get() && methods_.Value<bool>(r, manager.get(), "get_IsPlaying", "System.Boolean");
        } catch (...) {
            return true;
        }
        if (!playing) {
            ReplaceRoot(r, last_section_, nullptr);
            section_ready_since_ = 0;
            if (was_playing_) {
                was_playing_ = false;
                story_ended_at_ = now;
            }
            return !story_ended_at_ || now - story_ended_at_ >= 500;
        }
        was_playing_ = true;
        story_ended_at_ = 0;
        try {
            const auto [state, state_type] = EnumMethod(r, manager.get(), "get_CurrentState");
            if (state != Constant(r, state_type, "PlaySectionStart")) {
                section_ready_since_ = 0;
                return false;
            }
        } catch (...) {}
        Object* raw_section{};
        try { raw_section = Call(r, manager.get(), "get_Section", "Lens.Gameplay.Story.StorySection"); }
        catch (...) { return true; }
        Root section(r, raw_section);
        if (!section.get()) {
            section_ready_since_ = 0;
            return false;
        }
        try {
            if (!Flag(r, section.get(), "m_IsInitFinished")) {
                section_ready_since_ = 0;
                return false;
            }
        } catch (...) {}
        try {
            if (Flag(r, section.get(), "m_IsDestroy")) {
                section_ready_since_ = 0;
                return false;
            }
        } catch (...) {}
        try {
            if (Flag(r, section.get(), "m_IsPaused")) {
                section_ready_since_ = 0;
                return false;
            }
        } catch (...) {}
        auto* previous = last_section_ ? r.Functions().il2cpp_gchandle_get_target(last_section_) : nullptr;
        if (previous != section.get() || section_ready_since_ == 0) {
            ReplaceRoot(r, last_section_, section.get());
            section_ready_since_ = now;
        }
        if (now - section_ready_since_ < 250) return false;
        try {
            Root fragment(r, methods_.Field<Object*>(r, section.get(), "m_CurrentFragment", "Lens.Gameplay.Story.StoryFragment"));
            if (fragment.get()) {
                try { if (Flag(r, fragment.get(), "m_IsDestroy")) return false; } catch (...) {}
                try { if (Flag(r, fragment.get(), "IsEnding")) return false; } catch (...) {}
                try {
                    const auto [fragment_state, fragment_type] = EnumField(r, fragment.get(), "m_fragmentState");
                    if (fragment_state == Constant(r, fragment_type, "kIdle") ||
                        fragment_state == Constant(r, fragment_type, "kDone")) {
                        return false;
                    }
                } catch (...) {}
                try {
                    const auto [kind, type] = EnumMethod(r, fragment.get(), "get_FragmentType");
                    if (kind == Constant(r, type, "kBranch")) return false;
                } catch (...) {}
            }
        } catch (...) {}
        return true;
    }

    void Step(const Runtime& r, cabbird::plugins::native::Runtime& native) {
        game::Values values(native);
        const auto now = GetTickCount64();
        auto commands = pending_.exchange(0);
        const auto reward_requests = rewards_.exchange(0);
        const auto selected = options.load();
        if (commands || reward_requests) ClearError();
        if (commands & SkipCurrent) skip_once_until_ = now + 2000;
        if (commands & StartBulk) { bulk_ = true; bulk_started_ = now; bulk_idle_ = 0; bulk_count_ = 0; }
        if (commands & StopBulk) bulk_ = false;
        auto_skip_ready_ = false;
        if (auto_skip_intent_.load(std::memory_order_relaxed) || bulk_.load()) {
            try { auto_skip_ready_ = CheckAutoSkipReady(r, now); }
            catch (...) { auto_skip_ready_ = true; }
        } else {
            ReplaceRoot(r, last_section_, nullptr);
            section_ready_since_ = 0;
            was_playing_ = false;
            story_ended_at_ = 0;
        }
        if (dialog_fallback_ && now >= next_dialog_) {
            dialog_fallback_ = false;
            try {
                if (AdvanceDialogue(r)) { skip_once_until_ = 0; next_dialog_ = now + 450; }
            } catch (const std::exception& error) { Report("error.action", error.what(), false); }
        }
        if (commands & (Unstuck | Dismiss)) {
            try { if (commands & Unstuck) Recover(r, values); else Masks(r, values); }
            catch (const std::exception& error) { Report("error.action", error.what(), true); }
        }
        if ((selected & AutoPick) || bulk_.load()) {
            try { PickBranch(r, now); }
            catch (const std::exception& error) { Report("error.branch", error.what(), false); }
        }
        bool animation{};
        if (selected & SkipAnimation) {
            try { animation = Animation(r, now); }
            catch (const std::exception& error) { Report("error.animation", error.what(), false); }
        }
        if (bulk_.load()) {
            try {
                Root manager(r, Manager(r));
                const bool playing = manager.get() && methods_.Value<bool>(r, manager.get(), "get_IsPlaying", "System.Boolean");
                if (playing) bulk_idle_ = 0;
                else if (!bulk_idle_) bulk_idle_ = now;
                if ((bulk_idle_ && now - bulk_idle_ >= 2200) || now - bulk_started_ >= 90000 || bulk_count_ >= 100) bulk_ = false;
            } catch (const std::exception& error) { bulk_ = false; Report("error.action", error.what(), true); }
        }
        if (skip_once_until_ && now >= skip_once_until_) {
            skip_once_until_ = 0;
            Report("error.action", "Current story could not be skipped", true);
        }
        wants_skip_ = animation || skip_once_until_ != 0;
        CheckTeleport(now);
        if ((commands & AcceptSideQuests) || tasks::SideQuestBatch::Busy(acceptance_.Status())) {
            const bool interrupt = tasks_.Pending() || teleport_pending_ || bulk_.load() || reward_requests ||
                (commands & (StopTask | AdvanceTask | RescueTask | TeleportTask | SkipCurrent | Unstuck |
                             Dismiss | CloseTutorialOnce | SkipGuideOnce));
            try {
                acceptance_.Tick(values, cabbird::plugins::ReadPlayer(player_), now,
                                 (commands & AcceptSideQuests) != 0, interrupt);
            } catch (const std::exception& error) {
                acceptance_.Reset(native, tasks::SideQuestBatch::State::Failed);
                Report("error.action", error.what(), false);
            }
        }
        const bool action = commands & (AdvanceTask | StopTask | RescueTask | FindTask | TeleportTask | CloseTutorialOnce | SkipGuideOnce);
        const bool skip_books = auto_skip_intent_.load(std::memory_order_relaxed) || bulk_.load();
        const bool work = action || reward_requests || tutorial_manual_ || guide_pending_ || task_pending_.load() ||
            (selected & (CloseTutorial | SkipGuide)) || skip_books || books_.Watching(now);
        if (!work || (!action && !reward_requests && now < next_native_)) return;
        next_native_ = now + 200;
        const bool report_action = action || reward_requests || task_pending_.load() || guide_manual_ || tutorial_manual_;
        try {
            if (commands & SkipGuideOnce) guide_manual_ = true;
            if (commands & CloseTutorialOnce) tutorial_manual_ = true;
            if (guide_pending_ && !(selected & SkipGuide) && !guide_manual_) { guides_.StopGuide(native); guide_pending_ = false; }
            if (commands & StopTask) {
                tasks_.Stop(native);
                books_.Reset();
                task_pending_ = false;
                task_hint_ = nullptr;
                commands &= ~AdvanceTask;
            }
            const auto player = cabbird::plugins::ReadPlayer(player_);
            constexpr auto world_actions = AdvanceTask | RescueTask | TeleportTask;
            const bool requested = (commands & world_actions) || tasks_.Pending();
            const bool may_close = !(commands & (StopTask | StopBulk)) &&
                ((commands & AdvanceTask) || skip_books || books_.Watching(now));
            if (requested || may_close) {
                const auto* blocker = TaskPageBlocker(values, !requested);
                if (!blocker) books_.PageClosed();
                bool closed = false;
                if (blocker && std::string_view(blocker) == "error.task-book" && may_close &&
                    cabbird::plugins::PlayerValid(player) && (!tasks_.Pending() || tasks_.Owns(player))) {
                    try {
                        closed = books_.Close(values, player.generation, now, (commands & AdvanceTask) != 0, skip_books);
                    } catch (const std::exception& error) { Report(blocker, error.what(), false); }
                }
                task_hint_ = closed ? nullptr : blocker;
                if (blocker && (commands & world_actions)) {
                    commands &= ~world_actions;
                    if (!closed) Report(blocker, blocker, true);
                }
                if (closed && bulk_.load()) bulk_idle_ = 0;
            }
            if (commands & AdvanceTask) {
                Require(cabbird::plugins::PlayerValid(player), "Player is unavailable for task advancement");
                tasks_.Start(values, teleport_, player, now);
                task_pending_ = tasks_.Pending();
            }
            if (commands & RescueTask) {
                std::vector<std::string> warnings;
                tasks_.Rescue(values, &warnings);
                for (const auto& warning : warnings) Report("error.action", warning, false);
            }
            if (commands & (FindTask | TeleportTask)) FindPosition(values, (commands & TeleportTask) != 0);
            if (reward_requests) Claim(values, reward_requests);
            if (tasks_.Pending()) {
                const auto task = tasks_.PendingId();
                tasks_.Tick(values, teleport_, player.generation, now);
                // The page can open after the task counter has already advanced.
                books_.Watch(task, player.generation, now);
                task_pending_ = tasks_.Pending();
            }
            if ((selected & CloseTutorial) || bulk_.load() || tutorial_manual_) {
                const auto tutorial = guides_.Tutorial(values);
                if (tutorial != guides::Controls::Closing) tutorial_manual_ = false;
                if (bulk_.load() && tutorial != guides::Controls::None) { bulk_idle_ = 0; if (tutorial == guides::Controls::Closed) ++bulk_count_; }
            }
            if (guide_pending_) guide_pending_ = guides_.Poll(values, now);
            else if ((commands & SkipGuideOnce) || ((selected & SkipGuide) && now >= next_guide_)) {
                next_guide_ = now + 1000; guide_pending_ = guides_.Start(values, now);
            }
            if (!guide_pending_) guide_manual_ = false;
        } catch (const std::exception& error) {
            const auto* blocker = task_pending_.load() && !tasks_.Pending() ? task_hint_.load() : nullptr;
            if (task_pending_.load() && !tasks_.Pending()) books_.Reset();
            task_pending_ = tasks_.Pending();
            guides_.StopGuide(native); guide_pending_ = guide_manual_ = tutorial_manual_ = false;
            Report(blocker ? blocker : "error.action", error.what(), report_action);
        }
    }

    static CabbirdStatusV1 CABBIRD_CALL Tick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
        try {
            Require(api != nullptr, "Story runtime API is incomplete");
            auto& self = *static_cast<Extension*>(raw);
            cabbird::plugins::native::Runtime native(*api, &self.native_cache_);
            self.Step(native.View(), native);
            return Ok();
        } catch (const std::exception& error) {
            static_cast<Extension*>(raw)->Report("error.action", error.what(), false);
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
    }
    static CabbirdStatusV1 CABBIRD_CALL StopOnGame(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
        try {
            auto& self = *static_cast<Extension*>(raw);
            self.options = 0; self.pending_ = 0; self.rewards_ = 0;
            self.auto_skip_intent_ = false;
            self.bulk_ = false; self.task_pending_ = false; self.wants_skip_ = false;
            self.books_.Reset(); self.task_hint_ = nullptr;
            self.auto_skip_ready_ = false; self.was_playing_ = false;
            self.section_ready_since_ = 0; self.story_ended_at_ = 0;
            self.guide_pending_ = self.guide_manual_ = self.tutorial_manual_ = false;
            cabbird::plugins::native::Runtime native(*api, &self.native_cache_);
            const auto r = native.View();
            self.guides_.Stop(native); self.tasks_.Stop(native); self.acceptance_.Reset(native);
            self.ReplaceRoot(r, self.last_branch_, nullptr);
            self.ReplaceRoot(r, self.last_fragment_, nullptr);
            self.ReplaceRoot(r, self.last_section_, nullptr);
            return Ok();
        } catch (const std::exception& error) {
            static_cast<Extension*>(raw)->Report("error.runtime", error.what(), false);
            return Status(CABBIRD_STATUS_V1_FAILED);
        } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
    }
};
} // namespace story_extension
