#pragma once
#include "exploration_access.hpp"
#include <array>
#include <string>
#include <vector>

namespace exploration {
// On clients without these pages, checkPageOpen logs a missing PageConfig
// and a stack trace for every probe. Discover the optional names from live
// pages first. No page or group is retained across Game callbacks.
class PopupPages final {
public:
    void Bind(const CabbirdCoreServiceV1* core) noexcept { core_ = core; }
    // Restart discovery for each run, but report a missing method only once per owner.
    void Reset() noexcept { known_.fill(false); next_ = 0; }
    bool Open(Access& a, Object* ui, std::string_view name, ULONGLONG now) {
        for (std::size_t i{}; i < names_.size(); ++i) {
            if (name != names_[i]) continue;
            if (!known_[i] && now >= next_) {
                next_ = now + 250;
                try { Discover(a); }
                catch (const std::exception&) { /* Retry discovery next poll without blocking known pages. */ }
            }
            if (!known_[i]) return false;
            break;
        }
        return a.Boolean(a.Call(ui, "checkPageOpen", {a.String(name)}));
    }
private:
    static std::string PageName(Access& a, Object* page) {
        const auto text = [&](Object* value) {
            return value && a.Type(value) == "System.String" ? a.Text(value) : std::string{};
        };
        auto name = text(a.Get(page, "pageName"));
        if (name.empty()) name = text(a.Get(a.Get(page, "scriptObject"), "pageName"));
        if (name.empty()) name = text(a.Get(page, "name"));
        return name;
    }
    void Discover(Access& a) {
        constexpr auto manager = "Azur.Gameplay.UI.UIManager";
        const auto* all = a.r.TryMethod(manager, "GetAllPages", "System.Collections.Generic.List<Azur.Gameplay.UI.Page>",
            {"Azur.Gameplay.EUIGroup"}, true);
        if (!all) {
            if (!reportedMissing_ && core_ && core_->log) {
                reportedMissing_ = true;
                core_->log(core_->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE,
                    cabbird::sdk::StringView("ExplorationTools: UIManager.GetAllPages unavailable for optional reward pages"));
            }
            return;
        }
        // A group or page may disappear independently during a UI transition.
        for (auto* key : a.r.Keys(a.Static(manager, "m_groupMode"))) {
            std::vector<Object*> pages;
            try {
                auto group = a.Int(key);
                pages = a.Items(a.r.Invoke(all, nullptr, {&group}));
            } catch (const std::exception&) { continue; }
            for (auto* page : pages) {
                try {
                    const auto name = PageName(a, page);
                    for (std::size_t i{}; i < names_.size(); ++i)
                        if (name == names_[i]) known_[i] = true;
                } catch (const std::exception&) { continue; }
            }
        }
    }
    static constexpr std::array<std::string_view,3> names_{"pageCommonReward","pageChallengeSuccess","pageChallengeResult"};
    std::array<bool,names_.size()> known_{};
    ULONGLONG next_{};
    const CabbirdCoreServiceV1* core_{};
    bool reportedMissing_{};
};
} // namespace exploration
