#pragma once

#include <string>
#include <string_view>

namespace cabbird {

// Host-owned restrictions apply to package manifests and DLL descriptors alike.
// An empty result admits the plugin; otherwise the result explains the rejection.
[[nodiscard]] std::string PluginLoadPolicyError(
    std::string_view id, std::string_view version);

}  // namespace cabbird
