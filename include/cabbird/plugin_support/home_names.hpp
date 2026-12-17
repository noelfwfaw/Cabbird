#pragma once

// Shared Chinese names for home items, eggs and recipes, keyed by game id. The game's own names follow the
// client language, so a Japanese client shows Japanese names; when the plugin UI is Chinese these
// names replace them. assets/names.json: {"zh-CN"|"zh-TW": {"item"|"egg"|"recipe": {id: name}}}.
#include <nlohmann/json.hpp>

#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_map>

namespace cabbird::plugins::home_names {
enum Kind { Item, Egg, Recipe, KindCount };

class Names {
public:
    bool Load(const std::filesystem::path& file) {
        for (auto& language : tables_) for (auto& table : language) table.clear();
        std::ifstream input(file, std::ios::binary);
        if (!input) return false;
        const auto document = nlohmann::json::parse(input, nullptr, false);
        if (!document.is_object()) return false;
        constexpr std::array<const char*, KindCount> kinds{"item", "egg", "recipe"};
        std::size_t loaded{};
        for (std::size_t language = 0; language < kLanguages.size(); ++language) {
            const auto found = document.find(kLanguages[language]);
            if (found == document.end() || !found->is_object()) continue;
            for (std::size_t kind = 0; kind < kinds.size(); ++kind) {
                const auto table = found->find(kinds[kind]);
                if (table == found->end() || !table->is_object()) continue;
                for (const auto& [id, name] : table->items()) {
                    int key{};
                    const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), key);
                    if (error == std::errc{} && end == id.data() + id.size() && name.is_string()) {
                        tables_[language][kind][key] = name.get<std::string>();
                        ++loaded;
                    }
                }
            }
        }
        return loaded != 0;
    }
    void SetLocale(std::string_view locale) {
        int language = -1;
        if (locale.starts_with("zh-TW") || locale.starts_with("zh-HK") || locale.starts_with("zh-Hant")) language = 1;
        else if (locale.starts_with("zh")) language = 0;
        language_ = language;
    }
    [[nodiscard]] const std::string* Find(Kind kind, int id) const {
        if (language_ < 0) return nullptr;
        const auto& table = tables_[language_][kind];
        const auto found = table.find(id);
        return found == table.end() ? nullptr : &found->second;
    }

private:
    static constexpr std::array<const char*, 2> kLanguages{"zh-CN", "zh-TW"};
    std::array<std::array<std::unordered_map<int, std::string>, KindCount>, kLanguages.size()> tables_;
    int language_{-1};
};

// Loaded once in Load before any tick runs; read-only afterwards. The UI language is fixed per process.
inline Names& Shared() {
    static Names names;
    return names;
}
} // namespace cabbird::plugins::home_names
