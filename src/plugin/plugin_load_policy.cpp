#include "cabbird/plugin_load_policy.hpp"

#include "cabbird/semver.hpp"

namespace cabbird {

std::string PluginLoadPolicyError(std::string_view id, std::string_view version) {
    if (id == "cabbird.dorm-outfit" || id == "cabbird.appearance-tools") {
        return "plugin has been retired by this host: " + std::string(id);
    }
    std::string_view minimum;
    if (id == "cabbird.combat-tools" || id == "cabbird.special-dorm-outfit") minimum = "1.2.0";
    else if (id == "cabbird.damage-replay") minimum = "1.1.0";
    else return {};

    const auto actual = ParseSemanticVersion(version);
    const auto required = ParseSemanticVersion(minimum);
    if (!actual || CompareSemanticVersionPrecedence(*actual, *required) < 0) {
        return "plugin version has been retired by this host: " + std::string(id) +
            " requires >=" + std::string(minimum) + "; actual=" + std::string(version);
    }
    return {};
}

}  // namespace cabbird
