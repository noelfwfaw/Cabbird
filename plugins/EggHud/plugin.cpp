#include "cabbird/plugin_support/world_hud.hpp"
#include <map>

namespace {
using namespace cabbird::plugins;
using namespace cabbird::plugins::world_hud;

constexpr auto kEggRow = "Azur.Gameplay.Table.TDPetEgg";
constexpr auto kEggTable = "Azur.Gameplay.Table.TDPetEggTable";
constexpr auto kSpawnerRow = "Azur.Gameplay.Table.TDWorldSpawner";
constexpr auto kPetRow = "Azur.Gameplay.Table.TDPet";

struct Style { std::string name; int quality{}; bool special{}; std::string icon; };
struct EggTemplate { int quality{}, element{}, pet{}; std::string icon; };

// Localized spawn labels in world_spawner, including the JP separator and notes.
std::string_view TrimEgg(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    return first == value.npos ? std::string_view{} :
        value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
}

struct EggLabel {
    std::string_view suffix, shortName;
    bool element{};
};

EggLabel ParseEggLabel(std::string_view name) {
    using namespace std::string_view_literals;
    for (auto word : {"\u5947\u6ce2\u86cb"sv, "\u30ad\u30dc\u306e\u30bf\u30de\u30b4"sv}) {
        const auto marker = name.find(word);
        if (marker == name.npos) continue;
        auto tail = TrimEgg(name.substr(marker + word.size()));
        for (auto sep : {"-"sv, "\uff0d"sv, "\u2014"sv, "\u30fb"sv}) {
            if (!tail.starts_with(sep)) continue;
            tail.remove_prefix(sep.size());
            tail = TrimEgg(tail.substr(0, std::min(tail.find('('), tail.find("\uff08"))));
            auto shortName = tail;
            for (auto end : {"\u7684\u86cb"sv, "\u86cb"sv}) {
                if (shortName.ends_with(end)) { shortName.remove_suffix(end.size()); break; }
            }
            auto attribute = shortName;
            for (auto end : {"\u5c5e\u6027"sv, "\u5c6c\u6027"sv}) {
                if (attribute.ends_with(end)) { attribute.remove_suffix(end.size()); break; }
            }
            constexpr std::array elements{"\u6c34"sv,"\u706b"sv,"\u6697"sv,"\u51b0"sv,"\u98ce"sv,"\u98a8"sv,
                "\u6728"sv,"\u8349"sv,"\u5730"sv,"\u571f"sv,"\u96f7"sv,"\u5149"sv,"\u95c7"sv,"\u6c37"sv};
            return {tail, shortName, std::find(elements.begin(), elements.end(), attribute) != elements.end()};
        }
    }
    return {};
}

// These are game strings, not UI labels: only the prefix before the egg name counts.
bool IsSpecial(std::string_view name) {
    name = TrimEgg(name);
    constexpr std::string_view prefixes[]{
        "\u72EC\u7279\u306A", "\u8F1D\u304F", "\u8B0E\u306E",
        "\u5947\u7279", "\u7A00\u6709", "\u73CD\u7A00", "\u7F55\u89C1", "\u7F55\u898B",
        "\u7279\u6B8A", "\u5065\u5EB7", "\u795E\u79D8", "\u661F\u5F69",
        "\u95EA\u8000", "\u9583\u8000", "\u95EA\u5149", "\u9583\u5149",
        "\u6052\u5149", "\u6046\u5149", "\u5F02\u8272", "\u7570\u8272"};
    return std::any_of(std::begin(prefixes), std::end(prefixes), [&](auto prefix) { return name.starts_with(prefix); });
}

class EggHud final {
public:
    static constexpr auto pluginId = "cabbird.egg-hud";
    static constexpr auto title = "Wild Egg HUD";
    static constexpr auto version = "1.0.3";
    static constexpr std::array kinds{"KiboEgg"};
    static constexpr auto interval = std::chrono::milliseconds(900);
    static constexpr float defaultRange = 5000, maxRange = 50000;
    static constexpr bool uniqueSpecies = false;

    static std::string Title(const cabbird::sdk::Localizer& text) { return text.Text("window.title", "Wild Egg HUD"); }
    static std::string RangeLabel(const cabbird::sdk::Localizer& text) { return text.Text("range.label", "Range (m)"); }
    static std::string FontLabel(const cabbird::sdk::Localizer& text) { return text.Text("font.label", "Label size (%)"); }
    static std::string IconLabel(const cabbird::sdk::Localizer& text) { return text.Text("icons.label", "Show portraits and egg icons"); }
    static std::string DebugLabel(const cabbird::sdk::Localizer& text) { return text.Text("debug.label", "Log scan results"); }
    static std::string Summary(const cabbird::sdk::Localizer& text, const Display& display) {
        if (!display.records)
            return display.partial ? text.Text("scan.unavailable", "Could not verify all eggs on this map")
                                   : text.Text("scan.empty", "No confirmed eggs on this map");
        return Format(text, "scan.visible", "Active: {0} / Nearby: {1} / In range: {2} / Marked: {3}",
            {std::to_string(display.records), std::to_string(display.visibleEggs),
             std::to_string(display.inRange), std::to_string(display.rows.size())});
    }
    static std::uint32_t Color(const Mark& mark) {
        constexpr std::array<std::uint32_t, 7> color{0xffc2b5abu, 0xfff5f2f0u, 0xff94ed7au, 0xffffc46bu,
            0xffff94c7u, 0xff4dc4ffu, 0xff6b78ffu};
        return color[static_cast<std::size_t>(std::clamp(mark.quality, 0, 6))];
    }
    static std::string Caption(const cabbird::sdk::Localizer& text, const Mark& mark, double distance) {
        const auto metres = Number(std::floor(distance + 0.5), 0);
        return mark.estimated ? Format(text, "mark.map", "~{0}m", {metres})
                              : Format(text, "mark.live", "{0}m", {metres});
    }

    void OnSceneChange() { nextUnits_ = {}; loaded_.clear(); current_ = last_ = {}; }
    void OnScanComplete() { last_ = std::exchange(current_, {}); }
    std::size_t VisibleCount() const { return last_; }
    std::string Statistics() const {
        return " loaded_eggs=" + std::to_string(last_);
    }

    // Loaded units may reach the scene before their map record is published.
    // The loaded-unit scan shares the same per-frame budget as the map lists.
    std::vector<std::int32_t> LoadedIds(Runtime& r, const Scene& scene, Clock::time_point now) {
        if (!scene.manager) return {};
        if (now < nextUnits_) return std::exchange(loaded_, {});
        nextUnits_ = now + std::chrono::milliseconds(2700);
        loaded_.clear();
        if (!scene.units) return {};
        // Dictionary keys are read from a stable snapshot per scan. This only
        // copies native integer IDs; engine objects never survive the callback.
        return CopyIds(r, Ref(r, scene.units, "get_Keys", "@ref"));
    }
    bool ReadLoaded(Runtime& r, const Scene& scene, std::vector<Mark>& pending, std::int32_t id,
                    std::int32_t kind, bool mapListed) {
        const auto egg = ReadWorldEgg(r, scene, id, kind, mapListed);
        if (!egg) return false;
        if (egg->visible) {
            loaded_.push_back(id);
            ++current_;
        }
        const auto& style = SpawnStyle(r, egg->spawner);
        pending.push_back({id, egg->position, style.name, 0, 0, style.quality, !egg->visible, style.special, style.icon});
        return egg->visible;
    }

    bool Prepare(Runtime& r) {
        if (portraitsReady_) return true;
        constexpr auto petTable = "Azur.Gameplay.Table.TDPetTable";
        if (keys_.empty()) {
            const auto type = qualityReady_ ? petTable : kEggTable;
            keys_ = TableIds(r, type);
            if (keys_.empty()) return true;
        }
        const auto deadline = Clock::now() + std::chrono::microseconds(650);
        for (int rows{}; rows < 12 && cursor_ < keys_.size() && (!rows || Clock::now() < deadline); ++rows) {
            const auto id = keys_[cursor_++];
            if (qualityReady_) {
                auto* pet = TableRow(r, petTable, kPetRow, id);
                if (!pet || Get<int>(r, pet, "get_id") != id) continue;
                const auto name = Name(r, pet);
                const auto icon = IconPath(r, pet, "get_petIcon", "UI/Icon/Pet/");
                if (name.empty() || icon.empty()) continue;
                auto [found, inserted] = portraits_.try_emplace(name, icon);
                if (!inserted && found->second != icon) found->second.clear();
                continue;
            }
            auto* row = TableRow(r, kEggTable, kEggRow, id);
            if (!row || Get<std::int32_t>(r, row, "get_id") != id) continue;
            const auto item = Get<std::int32_t>(r, row, "get_worldItemId");
            if (item <= 0) continue;
            auto* possibilities = Ref(r, row, "get_petProb", "System.Collections.Generic.Dictionary<System.Int32,System.Int32>");
            int pet{};
            if (possibilities && Get<int>(r, possibilities, "get_Count") == 1) {
                const auto keys = r.Keys(possibilities, 1);
                if (!keys.empty()) pet = r.Value<int>(keys.front());
            }
            const auto rarity = Get<int>(r, row, "get_rarity");
            EggTemplate next{rarity >= 1 && rarity <= 6 ? rarity : 0, Get<int>(r, row, "get_element"), pet,
                IconPath(r, row, "get_eggImg", "UI/Icon/PetEgg/")};
            if (next.element > 0 && !next.icon.empty()) {
                auto [best, added] = elementIcons_.try_emplace(next.element, next);
                if (!added && std::tie(next.quality, next.icon) < std::tie(best->second.quality, best->second.icon))
                    best->second = next;
            }
            const auto [match, inserted] = templates_.try_emplace(item, next);
            if (!inserted) {
                auto& known = match->second;
                if (known.quality != next.quality) known.quality = 0;
                if (known.element != next.element) known.element = 0;
                if (known.pet != next.pet) known.pet = 0;
                if (known.icon != next.icon) known.icon.clear();
            }
        }
        if (cursor_ == keys_.size()) {
            keys_.clear();
            cursor_ = 0;
            if (qualityReady_) portraitsReady_ = true;
            else qualityReady_ = true;
            styles_.clear();
        }
        return qualityReady_;
    }

private:
    int current_{}, last_{};
    const Style& SpawnStyle(Runtime& r, std::int32_t spawnerId) {
        auto style = styles_.find(spawnerId);
        if (style == styles_.end()) {
            Style next{};
            auto resourceId = spawnerId;
            if (spawnerId > 0) {
                auto* row = TableRow(r, "Azur.Gameplay.Table.TDWorldSpawnerTable", kSpawnerRow, spawnerId);
                if (row && Get<std::int32_t>(r, row, "get_id") == spawnerId) {
                    next.name = Name(r, row);
                    next.special = IsSpecial(next.name);
                    resourceId = Get<std::int32_t>(r, row, "get_resourceId");
                }
            }
            const auto label = ParseEggLabel(next.name);
            if (!label.element && !label.suffix.empty() && portraitsReady_) {
                auto portrait = portraits_.find(label.suffix);
                if (portrait == portraits_.end()) portrait = portraits_.find(label.shortName);
                if (portrait != portraits_.end()) next.icon = portrait->second;
            }
            if (const auto found = templates_.find(resourceId); found != templates_.end()) {
                const auto& item = found->second;
                next.quality = item.quality;
                if (label.suffix.empty() && item.pet > 0) {
                    auto* pet = TableRow(r, "Azur.Gameplay.Table.TDPetTable", kPetRow, item.pet);
                    if (pet && Get<std::int32_t>(r, pet, "get_id") == item.pet)
                        next.icon = IconPath(r, pet, "get_petIcon", "UI/Icon/Pet/");
                }
                if (next.icon.empty() && item.element > 0) next.icon = item.icon;
                if (const auto element = elementIcons_.find(item.element); next.icon.empty() && element != elementIcons_.end())
                    next.icon = element->second.icon;
            }
            style = styles_.emplace(spawnerId, std::move(next)).first;
        }
        return style->second;
    }


    std::unordered_map<std::int32_t, Style> styles_;
    std::unordered_map<std::int32_t, EggTemplate> templates_, elementIcons_;
    std::vector<int> keys_;
    std::vector<std::int32_t> loaded_;
    Clock::time_point nextUnits_{};
    std::size_t cursor_{};
    std::map<std::string, std::string, std::less<>> portraits_;
    bool qualityReady_{}, portraitsReady_{};
};
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    return Plugin<EggHud>::Entry(descriptor);
}
