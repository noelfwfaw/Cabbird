#include "collection_runtime.hpp"
#include "collection_hold.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/plugin_support/home_names.hpp"
#include "cabbird/plugin_support/lua.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <cstdio>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace cabbird::sdk;
using namespace collectibles;
namespace home_names = cabbird::plugins::home_names;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
constexpr auto kConfig = "settings";
constexpr std::string_view kPluginVersion = CABBIRD_COLLECTIBLES_VERSION;
constexpr std::int32_t kKiboEggCategoryId = std::numeric_limits<std::int32_t>::max();
constexpr std::int32_t kBerryCategoryId = kKiboEggCategoryId - 1;
constexpr std::int32_t kBerryFruitTreeCategoryId = kKiboEggCategoryId - 2;
constexpr int kBerryCategoryLayoutVersion = 1;
constexpr std::int32_t kMedicinalCategoryId = kKiboEggCategoryId - 3;
constexpr std::int32_t kFlowerCategoryId = kKiboEggCategoryId - 4;
constexpr std::int32_t kFoodCategoryId = kKiboEggCategoryId - 5;
constexpr std::int32_t kBuildingMaterialWoodCategoryId = kKiboEggCategoryId - 6;
constexpr std::int32_t kBuildingMaterialOreCategoryId = kKiboEggCategoryId - 7;
constexpr std::int32_t kBuildingMaterialTextileCategoryId = kKiboEggCategoryId - 8;
constexpr std::int32_t kStarLawCategoryId = kKiboEggCategoryId - 9;
constexpr std::int32_t kShrubCategoryId = kKiboEggCategoryId - 10;
constexpr std::int32_t kEagleBiteBeanSpawnerId = 11602;
constexpr std::int32_t kDustStoneSpawnerId = 10561;
// Spawner 11596 is the Paipai Tree; harvesting it yields the Ordinary Paipai item.
constexpr std::int32_t kPaipaiTreeSpawnerId = 11596;
// Lower the teleport destination under the tree canopy; only this spawner uses the offset.
constexpr double kPaipaiTreeLandingOffset = 1.5;
constexpr std::uint32_t kUnsortedColumn = 11;
constexpr std::uint32_t kDistanceSortColumn = 7;
constexpr std::uint32_t kSortableColumnCount = 11;
constexpr double kDistancePreviewMovementThresholdSquared = 1.0;
constexpr auto kDistancePreviewMinimumRefresh = std::chrono::milliseconds(500);
constexpr auto kDistancePreviewMaximumStaleness = std::chrono::milliseconds(1500);
constexpr auto kSchema = R"({"type":"object","required":["chests","collections","settleSeconds"],"additionalProperties":false,"properties":{"chests":{"type":"integer","minimum":0,"maximum":1},"collections":{"type":"integer","minimum":0,"maximum":1},"settleSeconds":{"type":"number","minimum":0.2,"maximum":10},"page":{"type":"integer","minimum":0,"maximum":1000000},"categories":{"type":"array","items":{"type":"integer","minimum":0},"maxItems":64},"categoryLayoutVersion":{"type":"integer","minimum":0,"maximum":1},"readySeconds":{"type":"number","minimum":4,"maximum":30},"skipCompleteChests":{"type":"integer","minimum":0,"maximum":1},"startIndex":{"type":"integer","minimum":1,"maximum":1000000},"earlySkipEmpty":{"type":"integer","minimum":0,"maximum":1},"onlyUnknownNames":{"type":"integer","minimum":0,"maximum":1},"hideEagleBiteBean":{"type":"integer","minimum":0,"maximum":1},"hideDustStone":{"type":"integer","minimum":0,"maximum":1},"hideShrubs":{"type":"integer","minimum":0,"maximum":1},"nameFilter":{"type":"string","maxLength":127},"distanceFilter":{"type":"integer","minimum":0,"maximum":1},"distanceMeters":{"type":"number","minimum":10,"maximum":5000},"sortColumn":{"type":"integer","minimum":0,"maximum":11},"sortAscending":{"type":"integer","minimum":0,"maximum":1}}})";
struct Settings {
    int chests{1}, collections{1};
    // Keep a deliberate pause after each teleport while allowing slower loads when needed.
    float settleSeconds{3.f};
    // How long a target gets to become interactable after arrival, so a slow AOI load is not skipped.
    float readySeconds{10.f};
    // Keep completed chests in the route (they are usually already-opened, empty registrations).
    int skipCompleteChests{1};
    // 1-based queue position the next start begins at.
    std::uint32_t startIndex{1};
    // Off by default: the registry census cannot tell a slow load from a missing object, so an
    // early skip can drop a target that would have loaded a moment later.
    int earlySkipEmpty{0};
    int onlyUnknownNames{};
    int hideEagleBiteBean{1};
    int hideDustStone{1};
    int hideShrubs{1};
    std::string nameFilter;
    int distanceFilter{};
    float distanceMeters{300.f};
    std::uint32_t page{};
    // Visit nearby targets first to limit the distance between consecutive teleports.
    std::uint32_t sortColumn{kDistanceSortColumn};
    int sortAscending{1};
    int categoryLayoutVersion{kBerryCategoryLayoutVersion};
    // Enabled collection categories (TDWorldCollectingType ids). Empty means "every category".
    std::vector<std::int32_t> categories;

    bool operator==(const Settings&) const = default;
};
void to_json(Json& j, const Settings& s) { j = {{"chests",s.chests},{"collections",s.collections},{"settleSeconds",s.settleSeconds},{"readySeconds",s.readySeconds},{"skipCompleteChests",s.skipCompleteChests},{"startIndex",s.startIndex},{"earlySkipEmpty",s.earlySkipEmpty},{"onlyUnknownNames",s.onlyUnknownNames},{"hideEagleBiteBean",s.hideEagleBiteBean},{"hideDustStone",s.hideDustStone},{"hideShrubs",s.hideShrubs},{"nameFilter",s.nameFilter},{"distanceFilter",s.distanceFilter},{"distanceMeters",s.distanceMeters},{"page",s.page},{"sortColumn",s.sortColumn},{"sortAscending",s.sortAscending},{"categories",s.categories},{"categoryLayoutVersion",s.categoryLayoutVersion}}; }
void from_json(const Json& j, Settings& s) { j.at("chests").get_to(s.chests); j.at("collections").get_to(s.collections); j.at("settleSeconds").get_to(s.settleSeconds); s.readySeconds = j.value("readySeconds", 10.f);
    s.skipCompleteChests = j.value("skipCompleteChests", 1);
    s.startIndex = j.value("startIndex", 1u);
    s.earlySkipEmpty = j.value("earlySkipEmpty", 0); s.onlyUnknownNames = j.value("onlyUnknownNames", 0);
    s.hideEagleBiteBean = j.value("hideEagleBiteBean", 1); s.hideDustStone = j.value("hideDustStone", 1);
    s.hideShrubs = j.value("hideShrubs", 1);
    s.nameFilter = j.value("nameFilter", std::string{}); s.distanceFilter = j.value("distanceFilter", 0);
    s.distanceMeters = j.value("distanceMeters", 300.f); s.page = j.value("page", 0u);
    // Column IDs are persisted as-is; any future layout migration must be explicitly versioned,
    // never applied on every deserialize, or saved sort choices will drift across restarts.
    s.sortColumn = j.value("sortColumn", kDistanceSortColumn);
    s.sortAscending = j.value("sortAscending", 1);
    s.categoryLayoutVersion = j.value("categoryLayoutVersion", 0);
    s.categories.clear();
    if (const auto found = j.find("categories"); found != j.end() && found->is_array())
        for (const auto& id : *found) if (id.is_number_integer()) s.categories.push_back(id.get<std::int32_t>()); }
bool Valid(const Settings& s) {
    if (s.categories.size() > 64) return false;
    return (s.chests == 0 || s.chests == 1) && (s.collections == 0 || s.collections == 1) &&
        std::isfinite(s.settleSeconds) && s.settleSeconds >= .2f && s.settleSeconds <= 10 &&
        std::isfinite(s.readySeconds) && s.readySeconds >= 4 && s.readySeconds <= 30 &&
        (s.skipCompleteChests == 0 || s.skipCompleteChests == 1) && s.startIndex >= 1 && s.startIndex <= 1000000 &&
        (s.earlySkipEmpty == 0 || s.earlySkipEmpty == 1) && (s.onlyUnknownNames == 0 || s.onlyUnknownNames == 1) &&
        (s.hideEagleBiteBean == 0 || s.hideEagleBiteBean == 1) &&
        (s.hideDustStone == 0 || s.hideDustStone == 1) &&
        (s.hideShrubs == 0 || s.hideShrubs == 1) &&
        (s.distanceFilter == 0 || s.distanceFilter == 1) &&
        std::isfinite(s.distanceMeters) && s.distanceMeters >= 10 && s.distanceMeters <= 5000 &&
        s.nameFilter.size() <= 127 && s.page <= 1000000 &&
        s.sortColumn <= kUnsortedColumn && (s.sortAscending == 0 || s.sortAscending == 1) &&
        s.categoryLayoutVersion >= 0 && s.categoryLayoutVersion <= kBerryCategoryLayoutVersion;
}
// None is authoritative for a known ID: it has no custom Collectibles category.
enum class NamedCategory { None, Food, Berry, BerryFruitTree, Medicinal, Flower, BuildingMaterialWood, BuildingMaterialOre, BuildingMaterialTextile, StarLaw, Shrub };
struct KnownCollectible {
    std::int32_t spawnerId;
    NamedCategory category;
    std::string_view nameKey;
    std::string_view fallbackName;
};
constexpr std::array<KnownCollectible, 35> kKnownCollectibles{{
    {10650, NamedCategory::BuildingMaterialOre, "name.wind_copper_ore", "Wind Copper Ore"},
    {10651, NamedCategory::BuildingMaterialOre, "name.wind_copper_ore", "Wind Copper Ore"},
    {10652, NamedCategory::BuildingMaterialOre, "name.wind_copper_ore", "Wind Copper Ore"},
    {10653, NamedCategory::BuildingMaterialOre, "name.wind_copper_ore", "Wind Copper Ore"},
    // Red-fruit tree harvests can yield wood, so keep these Spawners in the fruit-tree category.
    {11000, NamedCategory::BerryFruitTree, "name.red_fruit", "Red Fruit"},
    {11001, NamedCategory::BerryFruitTree, "name.red_fruit", "Red Fruit"},
    {11002, NamedCategory::BerryFruitTree, "name.red_fruit", "Red Fruit"},
    {11003, NamedCategory::BerryFruitTree, "name.red_fruit", "Red Fruit"},
    {11010, NamedCategory::Berry, "name.kuyang_fruit", "Kuyang Fruit"},
    // Peach litchi is also a tree harvest that can yield wood.
    {11020, NamedCategory::BerryFruitTree, "name.tao_li_zi", "Taolizi"},
    // These juice-stone fruit-tree harvests can yield wood as well as fruit.
    {11030, NamedCategory::BerryFruitTree, "name.chi_hua_zhi_shi", "Reddened Juice Stone"},
    {11110, NamedCategory::BerryFruitTree, "name.zhi_shi", "Juice Stone"},
    {11340, NamedCategory::Berry, "name.fen_ying_dian", "Fen Ying Mushroom"},
    {11470, NamedCategory::Berry, "name.jing_you_berry", "Crystal Ghost Berry"},
    {11530, NamedCategory::Berry, "name.ban_hong_gu", "Ban Hong Mushroom"},
    {11090, NamedCategory::BuildingMaterialWood, "name.youdang_tree", "You Dang Tree"},
    {11190, NamedCategory::Shrub, "name.shrub", "Shrub"},
    {11200, NamedCategory::Shrub, "name.shrub", "Shrub"},
    {11201, NamedCategory::Shrub, "name.shrub", "Shrub"},
    {11210, NamedCategory::Shrub, "name.shrub", "Shrub"},
    {11220, NamedCategory::Shrub, "name.shrub", "Shrub"},
    {11230, NamedCategory::Shrub, "name.shrub", "Shrub"},
    {11460, NamedCategory::BuildingMaterialWood, "name.fengfeng_tree", "Fengfeng Tree"},
    {11480, NamedCategory::Berry, "name.qingyue_fruit", "Qingyue Fruit"},
    // Spawner 11400 yields Ordinary Golden Wheat (collection ID 400101).
    {11400, NamedCategory::Food, "name.ordinary_golden_wheat", "Ordinary Golden Wheat"},
    {11500, NamedCategory::BuildingMaterialOre, "name.flash_tin_ore", "Flash Tin Ore"},
    {11510, NamedCategory::BuildingMaterialTextile, "name.moonhemp", "Moonhemp"},
    {11552, NamedCategory::BuildingMaterialTextile, "name.cloud_cotton", "Cloud Cotton"},
    {11594, NamedCategory::BuildingMaterialWood, "name.autumn_oak", "Autumn Oak"},
    {11595, NamedCategory::BuildingMaterialWood, "name.xinye_tree", "Xinye Tree"},
    // Keep the tree target in Food, but display the harvest reward rather than the source tree.
    {kPaipaiTreeSpawnerId, NamedCategory::Food, "name.ordinary_paipai", "Ordinary Paipai"},
    {550001, NamedCategory::None, "name.normal_kibo_egg", "Ordinary Enzan Kibo Egg"},
    {552012, NamedCategory::None, "name.sparkle_sparrow_egg", "Sparkle Sparrow Egg"},
    {552013, NamedCategory::None, "name.softwind_eagle_egg", "Softwind Eagle Egg"},
    {8001700, NamedCategory::StarLaw, "name.starlaw_new_sprout_valley", "Star Law - New Sprout Valley"},
}};
constexpr const KnownCollectible* KnownCollectibleFor(std::int32_t spawnerId) {
    for (const auto& item : kKnownCollectibles)
        if (item.spawnerId == spawnerId) return &item;
    return nullptr;
}
std::array<double, 3> TeleportPosition(const Target& target) {
    auto position = target.position;
    if (target.spawnerId == kPaipaiTreeSpawnerId) position[1] -= kPaipaiTreeLandingOffset;
    return position;
}
static_assert(KnownCollectibleFor(11190)->category == NamedCategory::Shrub);
static_assert(KnownCollectibleFor(11230)->category == NamedCategory::Shrub);
static_assert(KnownCollectibleFor(11090)->category == NamedCategory::BuildingMaterialWood);
static_assert(KnownCollectibleFor(11030)->category == NamedCategory::BerryFruitTree);
static_assert(KnownCollectibleFor(11110)->category == NamedCategory::BerryFruitTree);
static_assert(KnownCollectibleFor(11340)->category == NamedCategory::Berry);
static_assert(KnownCollectibleFor(11470)->category == NamedCategory::Berry);
static_assert(KnownCollectibleFor(11530)->category == NamedCategory::Berry);
static_assert(KnownCollectibleFor(11552)->category == NamedCategory::BuildingMaterialTextile);
static_assert(KnownCollectibleFor(11400)->category == NamedCategory::Food);
static_assert(KnownCollectibleFor(11596)->category == NamedCategory::Food);
static_assert(KnownCollectibleFor(-1) == nullptr);
struct CollectionCategory {
    std::int32_t collectionId;
    NamedCategory category;
};
// These IDs were resolved against both locale partitions of the shipped item-name catalog.
constexpr std::array<CollectionCategory, 53> kCollectionCategories{{
    // Fruit-tree harvests that can also yield wood stay in their dedicated category.
    {1005, NamedCategory::BerryFruitTree},
    {1006, NamedCategory::Berry},
    {1007, NamedCategory::Berry},
    // Reddened Juice Stone is another fruit-tree harvest.
    {1008, NamedCategory::BerryFruitTree},
    {1009, NamedCategory::Berry},
    {303000, NamedCategory::BuildingMaterialOre},
    {303001, NamedCategory::BuildingMaterialOre},
    {5012, NamedCategory::BuildingMaterialTextile},
    {305901, NamedCategory::BuildingMaterialTextile},
    {305902, NamedCategory::BuildingMaterialTextile},
    // These catalog IDs identify red fruit, peach litchi, and juice-stone tree harvests.
    {306000, NamedCategory::BerryFruitTree},
    {306001, NamedCategory::Berry},
    {306002, NamedCategory::Berry},
    {306003, NamedCategory::BerryFruitTree},
    {306004, NamedCategory::BerryFruitTree},
    {306006, NamedCategory::Berry},
    {306012, NamedCategory::Food},
    {307000, NamedCategory::Medicinal},
    {307001, NamedCategory::Medicinal},
    {307002, NamedCategory::Medicinal},
    {307003, NamedCategory::Medicinal},
    {307004, NamedCategory::Medicinal},
    {307005, NamedCategory::Medicinal},
    {307006, NamedCategory::Medicinal},
    {307007, NamedCategory::Medicinal},
    {307008, NamedCategory::Medicinal},
    {314001, NamedCategory::Flower},
    {314002, NamedCategory::Flower},
    {314003, NamedCategory::Flower},
    {314004, NamedCategory::Flower},
    {4001, NamedCategory::Food},
    {4002, NamedCategory::Food},
    {4003, NamedCategory::Food},
    {4004, NamedCategory::Food},
    {4005, NamedCategory::Food},
    {4006, NamedCategory::Food},
    {4007, NamedCategory::Food},
    {4008, NamedCategory::Food},
    {4009, NamedCategory::Food},
    {4010, NamedCategory::Food},
    {400101, NamedCategory::Food},
    {400201, NamedCategory::Food},
    {400301, NamedCategory::Food},
    {400401, NamedCategory::Food},
    {400501, NamedCategory::Food},
    {400601, NamedCategory::Food},
    {400701, NamedCategory::Food},
    {400801, NamedCategory::Food},
    {400901, NamedCategory::Food},
    {401001, NamedCategory::Food},
    {602001, NamedCategory::Berry},
    {602002, NamedCategory::BerryFruitTree},
    {602003, NamedCategory::Berry},
}};
constexpr const CollectionCategory* CollectionCategoryFor(std::int32_t collectionId) {
    for (const auto& item : kCollectionCategories)
        if (item.collectionId == collectionId) return &item;
    return nullptr;
}
constexpr bool IsCollectibleShrubSpawner(std::int32_t spawnerId) {
    const auto* item = KnownCollectibleFor(spawnerId);
    return item && item->category == NamedCategory::Shrub;
}
constexpr bool EqualsAsciiInsensitive(std::string_view value, std::string_view expected) {
    if (value.size() != expected.size()) return false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        auto ch = value[i];
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        if (ch != expected[i]) return false;
    }
    return true;
}
// This is the exact game-provided name ("灌木"), not UI copy: keep it independent
// of the selected locale so IsShrubName matches the same source data in every language.
// Unicode escapes keep the non-ASCII game text compatible with the source-literal rule.
constexpr std::string_view kShrubName = "\u704c\u6728";
constexpr bool IsShrubName(std::string_view name) {
    return name == kShrubName || EqualsAsciiInsensitive(name, "shrub") ||
        EqualsAsciiInsensitive(name, "bush");
}
bool IsShrubTarget(const Target& target) {
    return IsCollectibleShrubSpawner(target.spawnerId) ||
        IsShrubName(target.name) || IsShrubName(target.nameKey);
}
constexpr bool HiddenBySettings(int hideEagleBiteBean, int hideDustStone, int hideShrubs,
    std::int32_t spawnerId) {
    return (hideEagleBiteBean && spawnerId == kEagleBiteBeanSpawnerId) ||
        (hideDustStone && spawnerId == kDustStoneSpawnerId) ||
        (hideShrubs && IsCollectibleShrubSpawner(spawnerId));
}
bool HiddenBySettings(int hideEagleBiteBean, int hideDustStone, int hideShrubs,
    const Target& target) {
    return HiddenBySettings(hideEagleBiteBean, hideDustStone, hideShrubs, target.spawnerId) ||
        (hideShrubs && IsShrubTarget(target));
}
static_assert(IsShrubName(kShrubName));
static_assert(IsShrubName("Shrub"));
static_assert(IsShrubName("BUSH"));
static_assert(!IsShrubName("Shrub Tree"));
static_assert(IsCollectibleShrubSpawner(11200));
static_assert(IsCollectibleShrubSpawner(11201));
static_assert(IsCollectibleShrubSpawner(11220));
static_assert(IsCollectibleShrubSpawner(11190));
static_assert(IsCollectibleShrubSpawner(11210));
static_assert(IsCollectibleShrubSpawner(11230));
static_assert(HiddenBySettings(1, 1, 1, kEagleBiteBeanSpawnerId));
static_assert(!HiddenBySettings(0, 1, 1, kEagleBiteBeanSpawnerId));
static_assert(HiddenBySettings(1, 1, 1, kDustStoneSpawnerId));
static_assert(!HiddenBySettings(1, 0, 1, kDustStoneSpawnerId));
static_assert(HiddenBySettings(1, 1, 1, 11220));
static_assert(!HiddenBySettings(1, 1, 0, 11220));
static_assert(HiddenBySettings(1, 1, 1, 11230));
constexpr bool HasUniqueCollectionCategoryIds() {
    for (std::size_t left = 0; left < kCollectionCategories.size(); ++left)
        for (std::size_t right = left + 1; right < kCollectionCategories.size(); ++right)
            if (kCollectionCategories[left].collectionId == kCollectionCategories[right].collectionId)
                return false;
    return true;
}
static_assert(HasUniqueCollectionCategoryIds());
constexpr NamedCategory StableCategoryFor(std::int32_t spawnerId, std::int32_t collectionId, bool official) {
    if (const auto* known = KnownCollectibleFor(spawnerId)) return known->category;
    if (official) {
        if (const auto* known = CollectionCategoryFor(collectionId)) return known->category;
    }
    return NamedCategory::None;
}
static_assert(StableCategoryFor(11190, 602001, true) == NamedCategory::Shrub);
static_assert(StableCategoryFor(11230, 0, true) == NamedCategory::Shrub);
static_assert(StableCategoryFor(11552, 5012, true) == NamedCategory::BuildingMaterialTextile);
static_assert(StableCategoryFor(0, 602001, true) == NamedCategory::Berry);
static_assert(StableCategoryFor(0, 602001, false) == NamedCategory::None);
static_assert(StableCategoryFor(0, 303000, true) == NamedCategory::BuildingMaterialOre);
static_assert(StableCategoryFor(0, 306000, true) == NamedCategory::BerryFruitTree);
static_assert(StableCategoryFor(11110, 1005, true) == NamedCategory::BerryFruitTree);
static_assert(StableCategoryFor(11030, 1008, true) == NamedCategory::BerryFruitTree);
static_assert(StableCategoryFor(11340, 1007, true) == NamedCategory::Berry);
static_assert(StableCategoryFor(11470, 1009, true) == NamedCategory::Berry);
static_assert(StableCategoryFor(11530, 1006, true) == NamedCategory::Berry);
static_assert(StableCategoryFor(0, 1006, true) == NamedCategory::Berry);
static_assert(StableCategoryFor(0, 1007, true) == NamedCategory::Berry);
static_assert(StableCategoryFor(0, 1009, true) == NamedCategory::Berry);
static_assert(StableCategoryFor(0, 4001, true) == NamedCategory::Food);
static_assert(StableCategoryFor(0, 4006, true) == NamedCategory::Food);
static_assert(StableCategoryFor(0, 4008, true) == NamedCategory::Food);
static_assert(StableCategoryFor(0, 4009, true) == NamedCategory::Food);
static_assert(StableCategoryFor(0, 4010, true) == NamedCategory::Food);
struct Context;
std::shared_ptr<const TargetDisplayText> BuildTargetDisplayText(Context& c, const Target& target);
bool IsKnownCategory(const Target& target, NamedCategory category) {
    if (IsShrubTarget(target)) return category == NamedCategory::Shrub;
    return StableCategoryFor(target.spawnerId, target.collectionId, target.official) == category;
}
bool IsStarLaw(const Target& target) {
    return IsKnownCategory(target, NamedCategory::StarLaw);
}
enum class Command { None, Scan, Start, Stop };
enum class Phase { Stopped, Scanning, Ready, Moving, Settling, Interacting, Complete, Unavailable };
enum class Failure { None, Services, Profile, Player, Scene, Binding, Scan, Teleport, Interaction, Completion };
struct CategoryRow {
    std::int32_t id{};
    std::string label;
    std::uint32_t count{};
    bool operator==(const CategoryRow&) const = default;
};
struct Model {
    Phase phase{Phase::Stopped};
    Failure failure{};
    std::uint32_t total{}, visited{}, completed{}, skipped{}, unknownSkipped{};
    bool scanValid{};
    // Targets walked past because their category is switched off; the progress line subtracts them.
    std::uint32_t filtered{};
    // Skip breakdown: already complete, never appeared, unsupported action, timed out.
    std::uint32_t skippedComplete{}, skippedAbsent{}, skippedUnsupported{}, skippedTimeout{};
    // List position (0-based) the run started at, so the visible number matches the list.
    std::size_t listStart{};
    std::vector<CategoryRow> categories;
    bool operator==(const Model&) const = default;
};
constexpr std::size_t kRowsPerPage = 20;
using ResultPage = std::vector<Target>;
struct PlayerPositionSample {
    std::array<double, 3> position{};
    Clock::time_point sampledAt{};
    std::uint64_t generation{};
    bool valid{}, generationValid{};
};
struct Results {
    std::vector<std::shared_ptr<const ResultPage>> pages;
    std::size_t total{};
    std::shared_ptr<const std::array<double, 3>> distanceOrigin;
};
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    home_names::Names itemNames;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdConfigServiceV1* config{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityPlayerTeleportServiceV1* teleport{};
    ConfigSaveQueue saves;
    cabbird::plugins::FeatureHotkeys hotkeys;
    // One-shot teleport request raised by a row button, resolved on the game thread.
    std::atomic<bool> manualRequested{false};
    std::atomic<std::int32_t> manualTarget{0};
    CabbirdGenerationHandleV1 window{};
    Settings settings;
    Collector collector;
    CollectionHold hold;
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 cleanup{};
    std::atomic<std::shared_ptr<const Settings>> options;
    std::atomic<std::shared_ptr<const Model>> model;
    std::atomic<std::shared_ptr<const Results>> results;
    std::atomic<Command> command{};
    std::atomic_bool active{};
    std::vector<Target> queue;
    std::vector<std::size_t> routeOrder;
    std::vector<std::size_t> routeIndex;
    // Category selection the current run started with; changing it restarts the route from the top.
    std::vector<std::int32_t> runCategories;
    int runHideEagleBiteBean{}, runHideDustStone{}, runHideShrubs{};
    std::string runNameFilter;
    bool runDistanceSort{};
    int runDistanceSortAscending{1};
    std::array<char, 128> nameFilterInput{};
    std::array<double, 3> playerPosition{};
    bool playerPositionValid{};
    Clock::time_point playerPositionUpdated{};
    Clock::time_point playerSnapshotUnavailableSince{};
    // Draw remembers the last player-service epoch so cached coordinates cannot cross scenes.
    std::uint64_t playerSnapshotGeneration{};
    bool playerSnapshotGenerationValid{};
    std::atomic<std::shared_ptr<const PlayerPositionSample>> latestPlayerSample;
    Clock::time_point playerSampleAppliedAt{}, lastDistanceViewRefresh{};
    bool distanceViewWasEnabled{};
    std::uint64_t distanceOriginGeneration{}, runDistanceOriginGeneration{};
    bool distanceOriginGenerationValid{}, runDistanceOriginGenerationValid{};
    // Game Update owns distanceOrigin writes; Draw publishes player samples and reads results.
    std::atomic<std::shared_ptr<const std::array<double, 3>>> distanceOrigin;
    std::array<double, 3> runDistanceOrigin{};
    bool runDistanceOriginValid{}, runDistanceFilter{};
    float runDistanceMeters{300.f};
    // Server completion state seen just before the native action; a transition out of it proves
    // this run collected the target even when no reward packet is observable.
    CompletionState preCompletion{CompletionState::Unknown};
    // The list shows the queue minus the categories that are switched off; the queue itself always
    // stays complete so scanning is never affected by the selection.
    std::vector<const Target*> view;
    // Queue index -> position in the result-only view, so a route change marks the right page.
    static constexpr std::uint32_t kNotInView = 0xffffffffu;
    std::vector<std::uint32_t> resultIndex;
    std::atomic_bool viewDirty{true};
    std::uint32_t queueRevision{}, viewRevision{};
    std::vector<const Target*> resultView;
    std::vector<std::shared_ptr<const ResultPage>> gamePages;
    std::set<std::size_t> dirtyPages;
    bool categoriesDirty{true};
    Clock::time_point resultPublished{};
    bool scanLogPending{};
    bool scanPlayerWaitLogged{};
    std::string lastFailure;
    Clock::time_point scanStartedAt{}, scanHeartbeatAt{};
    std::uint64_t scanStepCount{};
    std::uint64_t slowScanStepMicroseconds{};
    ScanProgress slowScanProgressBefore{};
    bool slowScanStepPending{};
    Model game;
    std::uint64_t scene{}, playerId{};
    std::uint32_t baseline{}, observedSequence{};
    bool haveBaseline{}, sequenceObserved{}, puzzlePrepared{};
    std::string lastPlayerSnapshotFailure;
    std::array<double, 3> requested{}, departure{};
    Clock::time_point deadline{}, settled{};
    cabbird::plugins::LuaBridge eggUi;
    Clock::time_point eggPopupUntil{}, nextEggCheck{};
    // Per-target retry state: a failed native read is retried before the target is skipped, and a
    // run of consecutive failures stops the route so it cannot spin through a broken world.
    std::uint32_t attempts{};
    std::uint32_t consecutiveFailures{};
    std::uint32_t hitsIssued{};
    // Registry census while waiting for a target to appear: an unchanged size means loading finished.
    std::uint32_t registryCount{};
    // While waiting for a target to become interactable, refresh the AOI periodically: an object
    // that only appears on the next AOI update never shows up by waiting alone.
    Clock::time_point nextRefresh{};
    Clock::time_point registryStable{};
    Clock::time_point nextHit{};
    Clock::time_point retryAt{};
};
bool IsBerry(const Target& target) { return IsKnownCategory(target, NamedCategory::Berry); }
bool IsBerryFruitTree(const Target& target) { return IsKnownCategory(target, NamedCategory::BerryFruitTree); }
bool IsMedicinal(const Target& target) { return IsKnownCategory(target, NamedCategory::Medicinal); }
bool IsFlower(const Target& target) { return IsKnownCategory(target, NamedCategory::Flower); }
bool IsFood(const Target& target) { return IsKnownCategory(target, NamedCategory::Food); }
bool IsBuildingMaterialWood(const Target& target) { return IsKnownCategory(target, NamedCategory::BuildingMaterialWood); }
bool IsBuildingMaterialTextile(const Target& target) { return IsKnownCategory(target, NamedCategory::BuildingMaterialTextile); }
bool IsBuildingMaterialOre(const Target& target) { return IsKnownCategory(target, NamedCategory::BuildingMaterialOre); }
constexpr std::int32_t SyntheticCategoryId(NamedCategory category) {
    switch (category) {
        case NamedCategory::Food: return kFoodCategoryId;
        case NamedCategory::Berry: return kBerryCategoryId;
        case NamedCategory::BerryFruitTree: return kBerryFruitTreeCategoryId;
        case NamedCategory::Medicinal: return kMedicinalCategoryId;
        case NamedCategory::Flower: return kFlowerCategoryId;
        case NamedCategory::BuildingMaterialWood: return kBuildingMaterialWoodCategoryId;
        case NamedCategory::BuildingMaterialOre: return kBuildingMaterialOreCategoryId;
        case NamedCategory::BuildingMaterialTextile: return kBuildingMaterialTextileCategoryId;
        case NamedCategory::StarLaw: return kStarLawCategoryId;
        case NamedCategory::Shrub: return kShrubCategoryId;
        case NamedCategory::None: return 0;
    }
    return 0;
}
static_assert(SyntheticCategoryId(KnownCollectibleFor(11190)->category) == kShrubCategoryId);
static_assert(SyntheticCategoryId(KnownCollectibleFor(11230)->category) == kShrubCategoryId);
static_assert(SyntheticCategoryId(KnownCollectibleFor(11090)->category) == kBuildingMaterialWoodCategoryId);
static_assert(SyntheticCategoryId(NamedCategory::BerryFruitTree) == kBerryFruitTreeCategoryId);
static_assert(SyntheticCategoryId(KnownCollectibleFor(11110)->category) == kBerryFruitTreeCategoryId);
static_assert(SyntheticCategoryId(KnownCollectibleFor(11030)->category) == kBerryFruitTreeCategoryId);
static_assert(SyntheticCategoryId(KnownCollectibleFor(11003)->category) == kBerryFruitTreeCategoryId);
static_assert(SyntheticCategoryId(KnownCollectibleFor(11020)->category) == kBerryFruitTreeCategoryId);
std::int32_t EffectiveCategoryId(const Target& target) {
    if (target.chest) return 0;
    if (IsKiboEgg(target)) return kKiboEggCategoryId;
    if (IsShrubTarget(target)) return kShrubCategoryId;
    const auto categoryId = SyntheticCategoryId(
        StableCategoryFor(target.spawnerId, target.collectionId, target.official));
    if (categoryId != 0) return categoryId;
    return target.categoryId;
}
bool TargetEnabled(const Settings& settings, const Target& target) {
    if (target.chest) return true;
    if (HiddenBySettings(settings.hideEagleBiteBean, settings.hideDustStone,
            settings.hideShrubs, target))
        return false;
    if (settings.categories.empty()) return true;
    // Queued targets receive this resolved ID before filters or route selection can inspect them.
    return std::find(settings.categories.begin(), settings.categories.end(), target.effectiveCategoryId) !=
        settings.categories.end();
}
double HorizontalDistanceSquared(const std::array<double, 3>& left, const std::array<double, 3>& right) {
    const double dx = right[0] - left[0];
    const double dy = right[2] - left[2];
    return dx * dx + dy * dy;
}
double HorizontalDistanceSquared(const std::array<double, 3>& origin, const Target& target) {
    // This game reports coordinates as X, height-Z, Y; the ground plane is components 0 and 2.
    return HorizontalDistanceSquared(origin, target.position);
}
bool WithinDistance(const std::array<double, 3>& origin, const Target& target, float meters) {
    const double radius = meters;
    return HorizontalDistanceSquared(origin, target) <= radius * radius;
}
bool IsSyntheticCategoryId(std::int32_t categoryId) {
    return categoryId >= kShrubCategoryId && categoryId <= kKiboEggCategoryId;
}
bool MigrateLegacyCategoryIds(Context& c, Settings& settings) {
    bool changed{};
    const bool splitBerryCategories = settings.categoryLayoutVersion < kBerryCategoryLayoutVersion;
    if (splitBerryCategories) {
        settings.categoryLayoutVersion = kBerryCategoryLayoutVersion;
        changed = true;
    }
    const auto includeFruitTreeCategory = [&] {
        const bool berryEnabled = std::find(settings.categories.begin(), settings.categories.end(),
            kBerryCategoryId) != settings.categories.end();
        const bool fruitTreeEnabled = std::find(settings.categories.begin(), settings.categories.end(),
            kBerryFruitTreeCategoryId) != settings.categories.end();
        if (splitBerryCategories && berryEnabled && !fruitTreeEnabled && settings.categories.size() < 64) {
            settings.categories.push_back(kBerryFruitTreeCategoryId);
            changed = true;
        }
    };
    includeFruitTreeCategory();

    std::vector<std::int32_t> legacyIds;
    for (const auto categoryId : settings.categories)
        if (categoryId != 0 && !IsSyntheticCategoryId(categoryId) &&
            std::find(legacyIds.begin(), legacyIds.end(), categoryId) == legacyIds.end())
            legacyIds.push_back(categoryId);
    if (legacyIds.empty()) return changed;

    std::vector<std::int32_t> resolvedIds;
    std::vector<std::int32_t> migratedIds;
    for (const auto legacyId : legacyIds) {
        std::vector<std::int32_t> currentIds;
        bool needsMigration{};
        for (const auto& target : c.queue) {
            if (target.chest || target.categoryId != legacyId) continue;
            // Migrate old settings against the same category ID used by the UI filters.
            const auto categoryId = target.effectiveCategoryId;
            currentIds.push_back(categoryId);
            needsMigration = needsMigration || categoryId != legacyId;
        }
        if (!needsMigration) continue;
        resolvedIds.push_back(legacyId);
        for (const auto categoryId : currentIds)
            if (std::find(migratedIds.begin(), migratedIds.end(), categoryId) == migratedIds.end())
                migratedIds.push_back(categoryId);
    }
    if (resolvedIds.empty()) return changed;

    std::vector<std::int32_t> categories;
    for (const auto categoryId : settings.categories)
        if (std::find(resolvedIds.begin(), resolvedIds.end(), categoryId) == resolvedIds.end() &&
            std::find(categories.begin(), categories.end(), categoryId) == categories.end())
            categories.push_back(categoryId);
    for (const auto categoryId : migratedIds)
        if (std::find(categories.begin(), categories.end(), categoryId) == categories.end())
            categories.push_back(categoryId);
    if (categories.size() > 64) return changed;
    if (categories != settings.categories) {
        settings.categories = std::move(categories);
        changed = true;
    }
    includeFruitTreeCategory();
    return changed;
}
bool NormalizeCategoriesAfterScan(Context& c) {
    auto settings = c.options.load();
    while (settings) {
        Settings updated = *settings;
        bool changed = MigrateLegacyCategoryIds(c, updated);
        if (!updated.categories.empty()) {
            const bool any = std::any_of(c.queue.begin(), c.queue.end(),
                [&](const Target& target) {
                    return !target.chest && TargetEnabled(updated, target);
                });
            if (!any) {
                updated.categories.clear();
                changed = true;
            }
        }
        if (!changed) return false;
        const auto replacement = std::make_shared<const Settings>(updated);
        if (c.options.compare_exchange_weak(settings, replacement)) {
            c.viewDirty.store(true, std::memory_order_release);
            static_cast<void>(c.saves.Queue(Json(updated).dump()));
            return true;
        }
    }
    return false;
}
CabbirdStatusV1 Status(std::uint32_t code) noexcept { return {code, 0, {}}; }
template<class T> const T* Query(const CabbirdHostApiV1* host, std::string_view id) {
    const auto service = Host(host).Query<T>(id);
    return service && service->struct_size >= sizeof(T) ? service.get() : nullptr;
}
bool PlayerValid(const CabbirdUnityPlayerSnapshotV1& player) {
    return (player.flags & CABBIRD_UNITY_PLAYER_V1_VALID) && player.entity_id;
}
std::string_view PlayerSnapshotReason(const CabbirdUnityPlayerSnapshotV1& snapshot) noexcept {
    // The SDK marks an absent diagnostic with an empty buffer but does not promise NUL
    // termination, so every read must stay within the fixed-size reason array.
    const auto* const end = std::find(snapshot.reason, snapshot.reason + sizeof(snapshot.reason), '\0');
    return {snapshot.reason, static_cast<std::size_t>(end - snapshot.reason)};
}
bool Executing(Phase phase) {
    return phase == Phase::Scanning || phase == Phase::Moving || phase == Phase::Settling || phase == Phase::Interacting;
}
CabbirdStatusV1 BindHotkeys(Context& c, const CabbirdHostApiV1* host) {
    using Hotkeys = cabbird::plugins::FeatureHotkeys;
    std::vector<Hotkeys::Entry> entries;
    entries.push_back({"collect.scan", "action.scan", "Scan", {}, {}, [&c] {
        if (!Executing(c.game.phase)) c.command.store(Command::Scan);
    }, {}});
    entries.push_back({"collect.start", "action.start", "Start", {}, {}, [&c] {
        const bool resume = c.game.phase == Phase::Stopped || c.game.phase == Phase::Unavailable;
        if (!Executing(c.game.phase) && c.game.scanValid && c.game.total && (c.game.phase == Phase::Ready || resume))
            c.command.store(Command::Start);
    }, {}});
    entries.push_back({"collect.stop", "action.stop", "Stop", {}, {}, [&c] {
        if (Executing(c.game.phase)) { c.hold.Cancel(); c.command.store(Command::Stop); }
    }, {}});
    return c.hotkeys.Bind(host, c.text, std::move(entries));
}
void ClearResults(Context& c) {
    c.gamePages.clear(); c.dirtyPages.clear();
    c.results.store(std::make_shared<Results>());
    c.resultPublished = Clock::now();
    c.routeOrder.clear();
    c.routeIndex.clear();
}
std::size_t RouteQueueIndex(const Context& c) { return c.routeOrder.at(c.game.visited); }
Target& RouteTarget(Context& c) { return c.queue.at(RouteQueueIndex(c)); }
void BuildRouteOrder(Context& c, bool distanceSorted) {
    c.routeOrder.clear();
    c.routeOrder.reserve(c.queue.size());
    if (distanceSorted) {
        // Visit distance-sorted visible targets first, then let the route mark excluded targets filtered.
        std::vector<std::uint8_t> included(c.queue.size());
        for (const auto* target : c.view) {
            const auto index = static_cast<std::size_t>(target - c.queue.data());
            c.routeOrder.push_back(index);
            included[index] = 1;
        }
        for (std::size_t index = 0; index < c.queue.size(); ++index)
            if (!included[index]) c.routeOrder.push_back(index);
    } else {
        for (std::size_t index = 0; index < c.queue.size(); ++index)
            c.routeOrder.push_back(index);
    }
    c.routeIndex.resize(c.queue.size());
    for (std::size_t position = 0; position < c.routeOrder.size(); ++position)
        c.routeIndex[c.routeOrder[position]] = position;
}
void Changed(Context& c, std::size_t index) {
    // Pages are built from the filtered list, so a queue index has to be translated first;
    // marking index / kRowsPerPage directly refreshed the wrong page and left rows stale.
    if (index < c.resultIndex.size()) {
        const auto position = c.resultIndex[index];
        if (position != Context::kNotInView) c.dirtyPages.insert(position / kRowsPerPage);
        return;
    }
    c.viewDirty.store(true, std::memory_order_release);
}
std::string_view FailureName(Failure failure) {
    switch (failure) {
        case Failure::Profile: return "profile";
        case Failure::Player: return "player";
        case Failure::Scene: return "scene";
        case Failure::Binding: return "binding";
        case Failure::Scan: return "scan";
        case Failure::Teleport: return "teleport";
        case Failure::Interaction: return "interaction";
        case Failure::Completion: return "completion";
        default: return "services";
    }
}
std::string StatusDetail(std::string_view api, const CabbirdStatusV1& status) {
    auto detail = std::string(api) + " status=" + std::to_string(status.code);
    if (status.message.data && status.message.size) detail.append(" reason=").append(status.message.data, status.message.size);
    return detail;
}
void RebuildCategories(Context& c) {
    std::map<std::int32_t, CategoryRow> rows;
    for (const auto& target : c.queue) {
        if (target.chest) continue;
        // Reuse the enqueue-time category decision; do not rerun ID lookup during rebuilding.
        const auto categoryId = target.effectiveCategoryId;
        auto [position, inserted] = rows.try_emplace(categoryId);
        auto& row = position->second;
        if (inserted) {
            row.id = categoryId;
            switch (categoryId) {
                case kShrubCategoryId:
                    row.label = c.text.Text("category.shrub", "Shrubs"); break;
                case kStarLawCategoryId:
                    row.label = c.text.Text("category.starlaw", "Star Law"); break;
                case kKiboEggCategoryId:
                    row.label = c.text.Text("category.kibo_egg", "Kibo Egg"); break;
                case kBerryFruitTreeCategoryId:
                    row.label = c.text.Text("category.berry_fruit_tree", "Berries (fruit trees)"); break;
                case kBerryCategoryId:
                    row.label = c.text.Text("category.berry", "Berries"); break;
                case kMedicinalCategoryId:
                    row.label = c.text.Text("category.medicinal", "Medicinal herbs"); break;
                case kFlowerCategoryId:
                    row.label = c.text.Text("category.flower", "Flowers"); break;
                case kBuildingMaterialWoodCategoryId:
                    row.label = c.text.Text("category.material_wood", "Building materials (wood)"); break;
                case kBuildingMaterialOreCategoryId:
                    row.label = c.text.Text("category.material_ore", "Building materials (ore)"); break;
                case kBuildingMaterialTextileCategoryId:
                    row.label = c.text.Text("category.material_textile", "Building materials (textile)"); break;
                case kFoodCategoryId:
                    row.label = c.text.Text("category.food", "Food"); break;
                default:
                    row.label = target.categoryLabel; break;
            }
        } else if (row.label.empty() && !target.categoryLabel.empty()) {
            row.label = target.categoryLabel;
        }
        ++row.count;
    }
    c.game.categories.clear();
    for (auto& [id, row] : rows) {
        if (row.label.empty() || id == 0) row.label = c.text.Text("category.uncategorized", "Uncategorized");
        c.game.categories.push_back(std::move(row));
    }
}
bool HasGenericName(const Target& target) {
    return target.name.empty() || (!target.categoryLabel.empty() && target.name == target.categoryLabel);
}
const std::string* MappedItemName(const Context& c, const Target& target) {
    if (!target.official || target.collectionId <= 0) return nullptr;
    return c.itemNames.Find(home_names::Item, target.collectionId);
}
bool NameMatchesFilter(const Target& target, std::string_view filter);
void SortResultView(Context& c, std::uint32_t column, int ascending,
    const std::shared_ptr<const std::array<double, 3>>& distanceOrigin);
void RebuildView(Context& c) {
    c.view.clear();
    c.resultView.clear();
    c.resultIndex.assign(c.queue.size(), Context::kNotInView);
    c.gamePages.clear();
    c.dirtyPages.clear();
    const auto settings = c.options.load();
    const auto distanceOrigin = c.distanceOrigin.load(std::memory_order_acquire);
    for (std::size_t index = 0; index < c.queue.size(); ++index) {
        const auto& target = c.queue[index];
        if (settings && !TargetEnabled(*settings, target)) continue;
        if (settings && !NameMatchesFilter(target, settings->nameFilter)) continue;
        if (settings && settings->distanceFilter &&
            (!distanceOrigin || !WithinDistance(*distanceOrigin, target, settings->distanceMeters))) continue;
        c.view.push_back(&target);
        // The cached flag uses the old HasSpecificName rule, not translated display wording.
        if (settings && settings->onlyUnknownNames && target.displayText->hasSpecificName) continue;
        c.resultView.push_back(&target);
    }
    if (settings && settings->sortColumn == kDistanceSortColumn && distanceOrigin) {
        const bool ascending = settings->sortAscending != 0;
        std::stable_sort(c.view.begin(), c.view.end(),
            [ascending, &distanceOrigin](const Target* left, const Target* right) {
                const double leftDistance = HorizontalDistanceSquared(*distanceOrigin, *left);
                const double rightDistance = HorizontalDistanceSquared(*distanceOrigin, *right);
                return ascending ? leftDistance < rightDistance : leftDistance > rightDistance;
            });
    }
    if (settings && settings->sortColumn < kSortableColumnCount)
        SortResultView(c, settings->sortColumn, settings->sortAscending, distanceOrigin);
    for (std::size_t position = 0; position < c.resultView.size(); ++position) {
        const auto index = static_cast<std::size_t>(c.resultView[position] - c.queue.data());
        if (index < c.resultIndex.size())
            c.resultIndex[index] = static_cast<std::uint32_t>(position);
    }
    for (std::size_t index = 0; index < c.resultView.size(); index += kRowsPerPage)
        c.dirtyPages.insert(index / kRowsPerPage);
    c.viewRevision = c.queueRevision;
    c.game.total = static_cast<std::uint32_t>(c.view.size());
}
bool ConsumeViewDirty(Context& c) {
    const bool dirty = c.viewDirty.exchange(false, std::memory_order_acq_rel);
    return dirty || c.viewRevision != c.queueRevision;
}
void Publish(Context& c) {
    if (ConsumeViewDirty(c)) RebuildView(c);
    if (const auto settings = c.options.load()) c.dirtyPages.insert(settings->page);
    if (c.categoriesDirty && c.game.phase != Phase::Scanning) {
        RebuildCategories(c);
        c.categoriesDirty = false;
    }
    const auto old = c.model.load();
    if (!old || *old != c.game) c.model.store(std::make_shared<Model>(c.game));
    if (c.dirtyPages.empty() || Clock::now() - c.resultPublished < std::chrono::milliseconds(250)) return;
    for (auto page : c.dirtyPages) {
        const auto first = page * kRowsPerPage;
        if (first >= c.resultView.size()) continue;
        if (c.gamePages.size() <= page) c.gamePages.resize(page + 1);
        auto rows = std::make_shared<ResultPage>();
        for (std::size_t index = first; index < std::min(c.resultView.size(), first + kRowsPerPage); ++index)
            rows->push_back(*c.resultView[index]);
        c.gamePages[page] = std::move(rows);
    }
    c.results.store(std::make_shared<Results>(Results{
        c.gamePages, c.resultView.size(), c.distanceOrigin.load(std::memory_order_acquire)}));
    c.game.total = static_cast<std::uint32_t>(c.view.size());
    c.dirtyPages.clear(); c.resultPublished = Clock::now();
}
void ApplyLatestPlayerSample(Context& c) {
    const auto sample = c.latestPlayerSample.load(std::memory_order_acquire);
    if (!sample || Executing(c.game.phase)) return;
    const auto settings = c.options.load();
    const bool distanceViewEnabled = settings &&
        (settings->distanceFilter || settings->sortColumn == kDistanceSortColumn);
    const bool distanceViewModeChanged = distanceViewEnabled != c.distanceViewWasEnabled;
    const bool newSample = sample->sampledAt > c.playerSampleAppliedAt;
    if (!newSample && !distanceViewModeChanged) return;
    if (newSample) c.playerSampleAppliedAt = sample->sampledAt;
    c.distanceViewWasEnabled = distanceViewEnabled;

    const auto now = Clock::now();
    const auto currentOrigin = c.distanceOrigin.load(std::memory_order_acquire);
    const bool generationChanged = sample->generationValid &&
        c.distanceOriginGenerationValid && sample->generation != c.distanceOriginGeneration;
    if (sample->generationValid) {
        c.distanceOriginGeneration = sample->generation;
        c.distanceOriginGenerationValid = true;
    }
    if (generationChanged) {
        std::shared_ptr<const std::array<double, 3>> origin;
        if (sample->valid)
            origin = std::make_shared<const std::array<double, 3>>(sample->position);
        c.distanceOrigin.store(std::move(origin), std::memory_order_release);
        c.lastDistanceViewRefresh = now;
        c.viewDirty.store(true, std::memory_order_release);
        return;
    }
    if (!sample->valid) {
        if (currentOrigin) {
            c.distanceOrigin.store({}, std::memory_order_release);
            c.lastDistanceViewRefresh = now;
            if (distanceViewEnabled)
                c.viewDirty.store(true, std::memory_order_release);
        }
        return;
    }
    if (!distanceViewEnabled) return;
    if (distanceViewModeChanged || !currentOrigin) {
        c.distanceOrigin.store(
            std::make_shared<const std::array<double, 3>>(sample->position),
            std::memory_order_release);
        c.lastDistanceViewRefresh = now;
        c.viewDirty.store(true, std::memory_order_release);
        return;
    }
    const double movementSquared = HorizontalDistanceSquared(*currentOrigin, sample->position);
    if (movementSquared <= 0.0) return;
    const auto elapsed = now - c.lastDistanceViewRefresh;
    if (elapsed < kDistancePreviewMinimumRefresh ||
        (movementSquared < kDistancePreviewMovementThresholdSquared &&
            elapsed < kDistancePreviewMaximumStaleness)) return;
    c.distanceOrigin.store(
        std::make_shared<const std::array<double, 3>>(sample->position),
        std::memory_order_release);
    c.lastDistanceViewRefresh = now;
    c.viewDirty.store(true, std::memory_order_release);
}
void CommitUiSettings(Context& c, const Settings& before, const Settings& edited) {
    auto expected = c.options.load();
    for (;;) {
        Settings updated = expected ? *expected : edited;
        if (edited.chests != before.chests) updated.chests = edited.chests;
        if (edited.collections != before.collections) updated.collections = edited.collections;
        if (edited.settleSeconds != before.settleSeconds) updated.settleSeconds = edited.settleSeconds;
        if (edited.readySeconds != before.readySeconds) updated.readySeconds = edited.readySeconds;
        if (edited.skipCompleteChests != before.skipCompleteChests)
            updated.skipCompleteChests = edited.skipCompleteChests;
        if (edited.startIndex != before.startIndex) updated.startIndex = edited.startIndex;
        if (edited.earlySkipEmpty != before.earlySkipEmpty) updated.earlySkipEmpty = edited.earlySkipEmpty;
        if (edited.onlyUnknownNames != before.onlyUnknownNames)
            updated.onlyUnknownNames = edited.onlyUnknownNames;
        if (edited.hideEagleBiteBean != before.hideEagleBiteBean)
            updated.hideEagleBiteBean = edited.hideEagleBiteBean;
        if (edited.hideDustStone != before.hideDustStone)
            updated.hideDustStone = edited.hideDustStone;
        if (edited.hideShrubs != before.hideShrubs)
            updated.hideShrubs = edited.hideShrubs;
        if (edited.nameFilter != before.nameFilter) updated.nameFilter = edited.nameFilter;
        if (edited.distanceFilter != before.distanceFilter) updated.distanceFilter = edited.distanceFilter;
        if (edited.distanceMeters != before.distanceMeters) updated.distanceMeters = edited.distanceMeters;
        if (edited.page != before.page) updated.page = edited.page;
        if (edited.sortColumn != before.sortColumn) updated.sortColumn = edited.sortColumn;
        if (edited.sortAscending != before.sortAscending) updated.sortAscending = edited.sortAscending;
        // A scan may migrate IDs while this UI frame still shows the previous category rows.
        if (expected && expected->categories != before.categories)
            updated.categories = expected->categories;
        else if (edited.categories != before.categories)
            updated.categories = edited.categories;
        const auto replacement = std::make_shared<const Settings>(updated);
        if (!c.options.compare_exchange_weak(expected, replacement)) continue;
        c.settings = updated;
        c.viewDirty.store(true, std::memory_order_release);
        static_cast<void>(c.saves.Queue(Json(updated).dump()));
        return;
    }
}
void ScanLog(Context& c) {
    if (!c.scanLogPending || (c.game.phase != Phase::Ready && c.game.phase != Phase::Unavailable)) return;
    c.scanLogPending = false;
    if (!c.core || !c.core->log) return;
    auto detail = c.collector.ScanSummary(c.queue.size());
    detail += " categoryRows=[";
    for (std::size_t i = 0; i < c.game.categories.size(); ++i) {
        if (i) detail += ',';
        detail += std::to_string(c.game.categories[i].id);
        detail += ':';
        detail += std::to_string(c.game.categories[i].count);
    }
    detail += ']';
    if (c.scanStartedAt != Clock::time_point{}) {
        detail += " scanSteps=" + std::to_string(c.scanStepCount);
        detail += " scanElapsedMs=" + std::to_string(
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - c.scanStartedAt).count());
    }
    if (c.game.phase == Phase::Unavailable) {
        detail += " stage=" + std::string(FailureName(c.game.failure));
        if (c.collector.LastFailure().empty() && !c.lastFailure.empty()) detail += " NativeDetails=" + c.lastFailure;
    }
    const std::string_view args[]{detail};
    const bool degraded = c.game.phase == Phase::Ready && c.collector.ScanDegraded();
    const auto message = degraded
        ? c.text.Format("log.scan_partial", "Collectibles scan classification unavailable: {0}", args)
        : c.game.phase == Phase::Ready ? c.text.Format("log.scan_complete", "Collectibles scan completed: {0}", args)
        : c.text.Format("log.scan_failed", "Collectibles scan failed: {0}", args);
    c.core->log(c.core->user, c.game.phase == Phase::Ready && !degraded ? CABBIRD_CORE_LOG_LEVEL_V1_INFO : CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
}
void AppendScanProgress(std::ostringstream& out, const ScanProgress& progress) {
    out << "stage=" << progress.stage;
    if (!progress.kind.empty()) out << " kind=" << progress.kind;
    if (progress.total || progress.cursor) out << " cursor=" << progress.cursor << '/' << progress.total;
    if (progress.stage.starts_with("catalog_"))
        out << " catalogRows=" << progress.catalogRows << " catalogSpawners="
            << progress.catalogSpawnerCursor << '/' << progress.catalogSpawnerTotal;
    if (progress.stage == "loaded_registry")
        out << " loadedIndex=" << progress.loadedCursor << '/' << progress.loadedTotal
            << " loadedInspected=" << progress.loadedInspected;
    if (!progress.lastOperation.empty())
        out << " lastOperation=" << progress.lastOperation << " targetId=" << progress.lastTargetId
            << " operationUs=" << progress.lastOperationMicroseconds;
    if (progress.registryCopyMicroseconds)
        out << " registryCopyUs=" << progress.registryCopyMicroseconds;
}
void LogScanProgress(Context& c, std::string_view event, std::uint64_t step,
    std::uint64_t elapsedMicroseconds, const ScanProgress& before, const ScanProgress* after = nullptr) {
    if (!c.core || !c.core->log) return;
    std::ostringstream details;
    details << "event=" << event << " step=" << step;
    if (elapsedMicroseconds) details << " stepUs=" << elapsedMicroseconds;
    details << " before{";
    AppendScanProgress(details, before);
    details << '}';
    if (after) {
        details << " after{";
        AppendScanProgress(details, *after);
        details << '}';
    }
    // Keep diagnostic terms searchable and rate-limit heartbeat calls at their source.
    const auto message = "Collectibles scan progress: " + details.str();
    const auto level = event == "slow_step"
        ? CABBIRD_CORE_LOG_LEVEL_V1_WARNING : CABBIRD_CORE_LOG_LEVEL_V1_INFO;
    c.core->log(c.core->user, level, StringView(message));
}
void Fail(Context& c, Failure failure, std::string_view detail = {}) {
    c.hold.End();
    const bool changed = c.game.phase != Phase::Unavailable || c.game.failure != failure;
    if (Executing(c.game.phase) && c.game.phase != Phase::Scanning && c.game.visited < c.routeOrder.size()) {
        const auto index = RouteQueueIndex(c);
        c.queue[index].route = RouteState::Failed; Changed(c, index);
    }
    c.game.phase = Phase::Unavailable;
    c.game.failure = failure;
    c.lastFailure = detail.empty() ? c.collector.LastFailure() : detail;
    if (changed && !c.scanLogPending && c.core && c.core->log) {
        const std::string_view args[]{FailureName(failure), c.lastFailure};
        const auto message = c.text.Format("log.task_failed", "Collectibles task failed at {0}: {1}", args);
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
    }
}
void LogInteractionSkip(Context& c, std::string_view outcome) {
    if (!c.core || !c.core->log) return;
    const std::string detail = std::string(outcome) + "; " + std::string(c.collector.LastInteractionDetails()) + c.collector.RewardDetails();
    const std::string_view args[]{detail};
    const auto message = c.text.Format("log.interaction_skipped", "Collectibles interaction skipped: {0}", args);
    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
}
void LogTargetResult(Context& c, const Target& target, std::string_view result) {
    if (!c.core || !c.core->log) return;
    const auto detail = "mapId=" + std::to_string(target.mapId) + " kind=" + target.kind + " result=" + std::string(result) + c.collector.RewardDetails();
    const std::string_view args[]{detail};
    const auto message = c.text.Format("log.target_result", "Collectibles target result: {0}", args);
    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
}
// One target failing must not end the run: log it, skip it, and keep going until several fail in
// a row (that indicates the world or the services are broken rather than one bad object).
constexpr std::uint32_t kTargetAttempts = 2;
// Hits a hit-collection node may need before its damage steps are exhausted.
constexpr std::uint32_t kHitAttempts = 24;
constexpr std::uint32_t kConsecutiveFailureLimit = 5;
void Advance(Context& c, bool completed, bool unknown, RouteState result);
void SkipTarget(Context& c, RouteState result, std::string_view reason) {
    ++c.consecutiveFailures;
    LogInteractionSkip(c, reason);
    if (c.consecutiveFailures >= kConsecutiveFailureLimit) {
        Fail(c, Failure::Interaction, "consecutive target failures: " + std::string(reason));
        return;
    }
    Advance(c, false, false, result);
}
bool RetryTarget(Context& c, Clock::time_point now, std::string_view reason) {
    if (c.attempts >= kTargetAttempts) return false;
    ++c.attempts;
    c.retryAt = now + std::chrono::seconds(1);
    LogTargetResult(c, RouteTarget(c), reason);
    return true;
}
void Advance(Context& c, bool completed, bool unknown = false, RouteState result = RouteState::Skipped) {
    c.hold.End();
    if (!c.collector.CancelInteraction(c.il2cpp)) { Fail(c, Failure::Binding, "puzzle discovery handle cleanup failed"); return; }
    const auto index = RouteQueueIndex(c);
    c.queue[index].route = completed ? RouteState::Complete : unknown ? RouteState::UnknownTimeout : result;
    Changed(c, index);
    if (completed) ++c.game.completed;
    else {
        ++c.game.skipped;
        switch (result) {
            case RouteState::AlreadyComplete: ++c.game.skippedComplete; break;
            case RouteState::NotSpawned: ++c.game.skippedAbsent; break;
            case RouteState::Unsupported: ++c.game.skippedUnsupported; break;
            case RouteState::InteractionTimeout: case RouteState::UnknownTimeout: ++c.game.skippedTimeout; break;
            default: break;
        }
    }
    if (unknown) ++c.game.unknownSkipped;
    ++c.game.visited;
    c.attempts = 0;
    c.retryAt = {};
    if (completed) c.consecutiveFailures = 0;
    c.hitsIssued = 0; c.nextHit = {};
    c.registryCount = 0; c.registryStable = {}; c.nextRefresh = {};
    c.game.phase = c.game.visited == c.routeOrder.size() ? Phase::Complete : Phase::Moving;
    c.deadline = {};
}
struct Work {
    Context* context;
    CabbirdUnityPlayerSnapshotV1 player;
    Command command;
};
CabbirdStatusV1 Execute(Work& work, const CabbirdIl2CppApiV1& api) {
    auto& c = *work.context;
    const il2cpp::Context runtime(api);
    if (!c.collector.Resolve(runtime)) {
        Fail(c, Failure::Binding);
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
    const bool identityChanged = c.scene != work.player.generation || c.playerId != work.player.entity_id;
    if (work.command != Command::Scan && (work.command == Command::Start || identityChanged)) {
        const auto world = c.collector.CheckScanWorld(runtime);
        if (world != ScanWorld::Current) {
            if (world == ScanWorld::Changed) c.game.scanValid = false;
            Fail(c, Failure::Scene);
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        if (identityChanged) {
            c.hold.End();
            if (!c.collector.CancelInteraction(c.il2cpp)) { Fail(c, Failure::Binding, "puzzle discovery identity cleanup failed"); return Status(CABBIRD_STATUS_V1_UNAVAILABLE); }
            c.scene = work.player.generation;
            c.playerId = work.player.entity_id;
            c.deadline = {}; c.settled = {}; c.haveBaseline = c.sequenceObserved = false;
            c.attempts = 0; c.consecutiveFailures = 0; c.retryAt = {};
            if (Executing(c.game.phase) && c.game.phase != Phase::Scanning && c.game.visited < c.routeOrder.size()) {
                const auto index = RouteQueueIndex(c);
                c.game.phase = Phase::Moving;
                c.queue[index].route = RouteState::Queued; Changed(c, index);
            }
        }
    }
    if (work.command == Command::Scan) {
        const auto settings = c.options.load();
        if (!c.collector.BeginScan(runtime, settings->chests != 0, settings->collections != 0, settings->skipCompleteChests != 0)) {
            Fail(c, Failure::Scan);
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        // Only value records survive this callback. Unity objects are resolved
        // again after teleport/streaming and are never retained by the route.
        c.scene = work.player.generation;
        c.playerId = work.player.entity_id;
        c.scanStartedAt = Clock::now();
        c.scanHeartbeatAt = {};
        c.scanStepCount = 0;
        c.slowScanStepPending = false;
        c.game.scanValid = false;
        c.game.phase = Phase::Scanning;
        return Ok();
    }
    if (c.game.phase == Phase::Scanning) {
        const auto before = c.queue.size();
        const auto scanProgress = c.collector.Progress();
        const auto stepStartedAt = Clock::now();
        ++c.scanStepCount;
        if (c.scanHeartbeatAt == Clock::time_point{} ||
            stepStartedAt - c.scanHeartbeatAt >= std::chrono::seconds(2)) {
            LogScanProgress(c, "heartbeat", c.scanStepCount, 0, scanProgress);
            c.scanHeartbeatAt = stepStartedAt;
        }
        const auto result = c.collector.ScanStep(runtime, c.queue);
        const auto elapsed = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - stepStartedAt).count());
        if (elapsed >= 250000) {
            c.slowScanProgressBefore = scanProgress;
            c.slowScanStepMicroseconds = elapsed;
            c.slowScanStepPending = true;
        }
        // The list is built from the queue, so every growth has to invalidate the view.
        if (c.queue.size() != before) {
            ++c.queueRevision;
            c.categoriesDirty = true;
        }
        for (auto index = before; index < c.queue.size(); ++index) {
            // Resolve the stable category while the new target and its source IDs are together.
            c.queue[index].effectiveCategoryId = EffectiveCategoryId(c.queue[index]);
            // Mark this appended row for view publication only after its cached category is ready.
            Changed(c, index);
        }
        c.game.total = static_cast<std::uint32_t>(c.queue.size());
        if (result == ScanState::Complete) {
            c.game.phase = Phase::Ready; c.game.scanValid = true;
            c.viewDirty.store(true, std::memory_order_release);
            static_cast<void>(NormalizeCategoriesAfterScan(c));
        }
        else if (result == ScanState::Unavailable) { c.game.scanValid = false; Fail(c, Failure::Scan); }
        return result == ScanState::Unavailable ? Status(CABBIRD_STATUS_V1_UNAVAILABLE) : Ok();
    }
    if (work.command == Command::Start) {
        if (c.queue.empty() || !c.game.scanValid) {
            Fail(c, Failure::Scene);
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        // A run that is not being resumed begins at the configured target number, counted in the
        // list the user sees (the category filter decides which targets that list holds).
        const auto settings = c.options.load();
        const std::string nameFilter = settings ? settings->nameFilter : std::string{};
        const bool distanceSort = settings && settings->sortColumn == kDistanceSortColumn;
        const bool distanceSortChanged = c.runDistanceSort != distanceSort ||
            (distanceSort && c.runDistanceSortAscending != settings->sortAscending);
        // A failed start can leave targets queued without a complete route or reverse index.
        // Such state cannot be resumed safely, even if the remaining settings still match.
        const bool routeOrderIncomplete = c.routeOrder.size() != c.queue.size() ||
            c.routeIndex.size() != c.queue.size();
        const bool runOriginGenerationChanged = c.runDistanceOriginValid &&
            (!c.runDistanceOriginGenerationValid ||
                c.runDistanceOriginGeneration != work.player.generation);
        const bool fresh = routeOrderIncomplete ||
            (c.game.phase != Phase::Stopped && c.game.phase != Phase::Unavailable) ||
            (settings && (c.runCategories != settings->categories ||
                c.runHideEagleBiteBean != settings->hideEagleBiteBean ||
                c.runHideDustStone != settings->hideDustStone ||
                c.runHideShrubs != settings->hideShrubs ||
                c.runDistanceFilter != (settings->distanceFilter != 0) ||
                c.runDistanceMeters != settings->distanceMeters)) ||
            distanceSortChanged || c.runNameFilter != nameFilter || runOriginGenerationChanged;
        if (fresh) {
            const bool nextDistanceFilter = settings && settings->distanceFilter != 0;
            const float nextDistanceMeters = settings ? settings->distanceMeters : 300.f;
            const int nextDistanceSortAscending = settings ? settings->sortAscending : 1;
            std::array<double, 3> nextDistanceOrigin{};
            bool nextDistanceOriginValid{};
            std::shared_ptr<const std::array<double, 3>> nextDistanceOriginSnapshot;
            // Validate and allocate the new origin before changing the active run. A failed
            // coordinate check must leave the old settings intact so retry is still a fresh start.
            if (nextDistanceFilter || distanceSort) {
                if (!PlayerValid(work.player) ||
                    !std::isfinite(work.player.position[0]) ||
                    !std::isfinite(work.player.position[1]) ||
                    !std::isfinite(work.player.position[2])) {
                    Fail(c, Failure::Player);
                    return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
                }
                std::copy_n(work.player.position, nextDistanceOrigin.size(), nextDistanceOrigin.begin());
                nextDistanceOriginValid = true;
                nextDistanceOriginSnapshot =
                    std::make_shared<const std::array<double, 3>>(nextDistanceOrigin);
            }
            // Commit the run settings together only after all fallible preparation has succeeded.
            c.runDistanceFilter = nextDistanceFilter;
            c.runDistanceMeters = nextDistanceMeters;
            c.runDistanceSort = distanceSort;
            c.runDistanceSortAscending = nextDistanceSortAscending;
            c.runDistanceOrigin = nextDistanceOrigin;
            c.runDistanceOriginValid = nextDistanceOriginValid;
            c.runDistanceOriginGeneration = work.player.generation;
            c.runDistanceOriginGenerationValid = true;
            c.distanceOrigin.store(std::move(nextDistanceOriginSnapshot), std::memory_order_release);
            c.distanceOriginGeneration = work.player.generation;
            c.distanceOriginGenerationValid = true;
            c.lastDistanceViewRefresh = Clock::now();
            c.viewDirty.store(true, std::memory_order_release);
            if (ConsumeViewDirty(c)) RebuildView(c);
            BuildRouteOrder(c, c.runDistanceSort);
            c.game.visited = 0;
            c.game.listStart = 0;
            const auto position = settings && settings->startIndex > 0 ? settings->startIndex - 1 : 0;
            if (position < c.view.size() && !c.view.empty() && !c.queue.empty()) {
                const auto index = static_cast<std::size_t>(c.view[position] - c.queue.data());
                if (index < c.queue.size()) {
                    c.game.visited = static_cast<std::uint32_t>(c.routeIndex[index]);
                    c.game.listStart = position;
                }
            }
            c.game.completed = c.game.skipped = c.game.unknownSkipped = 0;
            if (settings) {
                c.runCategories = settings->categories;
                c.runHideEagleBiteBean = settings->hideEagleBiteBean;
                c.runHideDustStone = settings->hideDustStone;
                c.runHideShrubs = settings->hideShrubs;
            }
            c.runNameFilter = nameFilter;
        } else if ((c.runDistanceFilter || c.runDistanceSort) && c.runDistanceOriginValid) {
            c.distanceOrigin.store(
                std::make_shared<const std::array<double, 3>>(c.runDistanceOrigin),
                std::memory_order_release);
            c.distanceOriginGeneration = c.runDistanceOriginGeneration;
            c.distanceOriginGenerationValid = c.runDistanceOriginGenerationValid;
            c.lastDistanceViewRefresh = Clock::now();
            c.viewDirty.store(true, std::memory_order_release);
            if (ConsumeViewDirty(c)) RebuildView(c);
        }
        // Only a fresh run re-bases the visible position. A resume keeps the counter it stopped at;
        // recomputing it here made the list number restart at 1 after every pause.
        if (fresh) {
            c.game.filtered = c.game.visited > c.game.listStart
                ? static_cast<std::uint32_t>(c.game.visited - c.game.listStart) : 0;
        }
        c.game.phase = c.game.visited < c.routeOrder.size() ? Phase::Moving : Phase::Complete;
        c.game.failure = Failure::None;
        c.lastFailure.clear();
        c.deadline = {};
        c.attempts = 0; c.consecutiveFailures = 0; c.retryAt = {};
    }
    if (!Executing(c.game.phase)) return Ok();
    {
        const auto settings = c.options.load();
        while (c.game.visited < c.routeOrder.size()) {
            const auto index = RouteQueueIndex(c);
            auto& target = c.queue[index];
            const bool categoryEnabled = TargetEnabled(*settings, target);
            const bool nameMatches = categoryEnabled && NameMatchesFilter(target, c.runNameFilter);
            const bool distanceMatches = categoryEnabled && nameMatches &&
                (!c.runDistanceFilter || (c.runDistanceOriginValid &&
                    WithinDistance(c.runDistanceOrigin, target, c.runDistanceMeters)));
            if (categoryEnabled && nameMatches && distanceMatches) break;
            target.route = !categoryEnabled ? RouteState::Filtered :
                !nameMatches ? RouteState::FilteredByName : RouteState::FilteredByDistance;
            Changed(c, index);
            ++c.game.visited;
            ++c.game.filtered;
        }
        if (c.game.visited >= c.routeOrder.size()) {
            c.game.phase = Phase::Complete;
            c.deadline = {};
            return Ok();
        }
    }
    auto& target = RouteTarget(c);
    const auto now = Clock::now();
    if (c.game.phase == Phase::Moving && c.deadline == Clock::time_point{}) {
        if (now < c.retryAt) return Ok();
        c.puzzlePrepared = false;
        const auto presence = target.chest ? c.collector.ProbeTarget(runtime, target) : TargetPresence{c.collector.Completion(runtime, target), PresenceState::MayLoad};
        if (presence.transient) {
            if (RetryTarget(c, now, "native target read failed; retrying")) return Ok();
            SkipTarget(c, RouteState::Failed, "native target read failed");
            return Ok();
        }
        const auto state = presence.completion;
        target.completion = state; Changed(c, RouteQueueIndex(c));
        if (state == CompletionState::Complete && !target.chest && !c.puzzlePrepared) { LogTargetResult(c, target, "previous_complete_no_reward_counted"); Advance(c, false, false, RouteState::AlreadyComplete); return Ok(); }
        if (state == CompletionState::Unavailable) { SkipTarget(c, RouteState::Failed, "server completion state unavailable"); return Ok(); }
        if (presence.presence == PresenceState::Unavailable) { SkipTarget(c, RouteState::Failed, "native target presence query failed"); return Ok(); }
        if (presence.presence == PresenceState::NotSpawned) { LogInteractionSkip(c, "target is not spawned by the native creation gate"); Advance(c, false, false, RouteState::NotSpawned); return Ok(); }
        CabbirdUnityPlayerWriteResultV1 previous{sizeof(previous)};
        const auto previousStatus = c.teleport->state(c.teleport->user, &previous);
        if (!Succeeded(previousStatus) && previousStatus.code != CABBIRD_STATUS_V1_NOT_FOUND) {
            Fail(c, Failure::Teleport, StatusDetail("player-teleport.state", previousStatus));
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        // NOT_FOUND is the documented state before the first applied request.
        // Invalidation clears that result without resetting the service counter.
        c.haveBaseline = Succeeded(previousStatus);
        c.baseline = previous.request_sequence;
        c.sequenceObserved = false;
        CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
        if (!c.hold.Begin(runtime, work.player.entity_id)) {
            Fail(c, Failure::Binding, c.hold.LastFailure());
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        request.entity_id = work.player.entity_id;
        c.requested = TeleportPosition(target);
        std::copy(std::begin(work.player.position), std::end(work.player.position), c.departure.begin());
        std::copy(c.requested.begin(), c.requested.end(), request.position);
        const auto submitted = c.teleport->teleport(c.teleport->user, &request);
        if (!Succeeded(submitted)) {
            Fail(c, Failure::Teleport, StatusDetail("player-teleport.teleport", submitted));
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        c.deadline = now + std::chrono::seconds(10);
        target.route = RouteState::Moving; Changed(c, RouteQueueIndex(c));
        return Ok();
    }
    if (c.game.phase == Phase::Moving) {
        CabbirdUnityPlayerWriteResultV1 result{sizeof(result)};
        const auto status = c.teleport->state(c.teleport->user, &result);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) {
            Fail(c, Failure::Teleport, StatusDetail("player-teleport.state", status));
            return status;
        }
        if (Succeeded(status) && (c.sequenceObserved || !c.haveBaseline || result.request_sequence != c.baseline)) {
            const bool ours = (!c.sequenceObserved || result.request_sequence == c.observedSequence) && result.entity_id == c.playerId &&
                std::equal(c.requested.begin(), c.requested.end(), result.applied_position);
            const bool accepted = result.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK ||
                result.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_PENDING;
            // applied_position echoes the request even when application was
            // refused; only the service's confirmed OK verdict proves arrival.
            if (!ours || !accepted) {
                const auto coordinates = [](const auto& values) {
                    return '(' + std::to_string(values[0]) + ',' + std::to_string(values[1]) + ',' + std::to_string(values[2]) + ')';
                };
                auto detail = "player-teleport.state mapId=" + std::to_string(target.mapId) + " result=" + std::to_string(result.result_code) +
                    " sequence=" + std::to_string(result.request_sequence) + " sequenceObserved=" + std::to_string(c.sequenceObserved) +
                    " sequenceMismatch=" + std::to_string(c.sequenceObserved && result.request_sequence != c.observedSequence) +
                    " playerMismatch=" + std::to_string(result.entity_id != c.playerId) +
                    " targetMismatch=" + std::to_string(!std::equal(c.requested.begin(), c.requested.end(), result.applied_position)) +
                    " positionError=" + std::to_string(result.position_error) + " applyMicros=" + std::to_string(result.apply_micros) +
                    " departure=" + coordinates(c.departure) + " requested=" + coordinates(c.requested) +
                    " measured=" + coordinates(result.measured_position) +
                    " delta=(" + std::to_string(result.measured_position[0] - c.requested[0]) + ',' +
                    std::to_string(result.measured_position[1] - c.requested[1]) + ',' +
                    std::to_string(result.measured_position[2] - c.requested[2]) + ')';
                if (status.message.data && status.message.size) detail.append(" nativeReason=").append(status.message.data, status.message.size);
                detail += " " + c.hold.Diagnostics();
                c.hold.End();
                // A refused or reverted teleport is a target-level skip; only a genuine identity or
                // position mismatch is worth showing as a failure.
                const bool refused = result.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_REFUSED ||
                    result.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_REVERTED;
                SkipTarget(c, refused ? RouteState::Skipped : RouteState::Failed, detail);
                return Ok();
            }
            c.observedSequence = result.request_sequence;
            c.sequenceObserved = true;
            if (result.result_code == CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK) {
                if (!c.collector.RefreshArrival(runtime, target))
                    LogInteractionSkip(c, "arrival AOI refresh failed; settling anyway");
                c.game.phase = Phase::Settling;
                target.route = RouteState::Waiting; Changed(c, RouteQueueIndex(c));
                c.settled = now + std::chrono::duration_cast<Clock::duration>(
                    std::chrono::duration<double>(c.options.load()->settleSeconds));
                c.deadline = now + std::chrono::duration_cast<Clock::duration>(
                    std::chrono::duration<double>(c.options.load()->readySeconds));
            }
        }
        if (now >= c.deadline) SkipTarget(c, RouteState::Skipped, "player-teleport.state confirmation timeout");
        return Ok();
    }
    if (c.game.phase == Phase::Settling) {
        if (now < c.settled) return Ok();
        if (c.puzzlePrepared && c.collector.RewardConfirmed()) { LogTargetResult(c, target, "reward_confirmed"); Advance(c, true); return Ok(); }
        const auto presence = target.chest ? c.collector.ProbeTarget(runtime, target) : TargetPresence{c.collector.Completion(runtime, target), PresenceState::MayLoad};
        if (presence.transient) {
            if (RetryTarget(c, now, "native target read failed while settling; retrying")) return Ok();
            SkipTarget(c, RouteState::Failed, "native target read failed while settling");
            return Ok();
        }
        const auto state = presence.completion;
        if (target.completion != state) { target.completion = state; Changed(c, RouteQueueIndex(c)); }
        if (state == CompletionState::Complete && !target.chest && !c.puzzlePrepared) { LogTargetResult(c, target, "previous_complete_no_reward_counted"); Advance(c, false, false, RouteState::AlreadyComplete); return Ok(); }
        if (state == CompletionState::Unavailable) { SkipTarget(c, RouteState::Failed, "server completion state unavailable while settling"); return Ok(); }
        if (presence.presence == PresenceState::Unavailable) { SkipTarget(c, RouteState::Failed, "native target presence query failed"); return Ok(); }
        if (presence.presence == PresenceState::NotSpawned && !c.puzzlePrepared) { LogInteractionSkip(c, "target is no longer spawned by the native creation gate"); Advance(c, false, false, RouteState::NotSpawned); return Ok(); }
        if (now >= c.deadline) { LogInteractionSkip(c, "native interaction readiness timed out"); Advance(c, false, state == CompletionState::Unknown, RouteState::InteractionTimeout); return Ok(); }
        c.preCompletion = state;
        const auto action = c.collector.Interact(runtime, target);
        if (action == InteractionState::Prepared) {
            c.puzzlePrepared = true;
            c.settled = now;
        } else if (action == InteractionState::Accepted) {
            c.game.phase = Phase::Interacting;
            target.route = RouteState::Interacting; Changed(c, RouteQueueIndex(c));
            c.deadline = now + std::chrono::seconds(10);
            if (IsKiboEgg(target)) c.eggPopupUntil = c.deadline;
            c.hitsIssued = c.collector.LastHitCollection() ? 1 : 0;
            c.nextHit = now + std::chrono::milliseconds(300);
        } else if (action == InteractionState::Unavailable) {
            // A failed registry query is not fatal: keep trying until this target's deadline.
            if (now >= c.deadline) SkipTarget(c, RouteState::Failed, c.collector.LastInteractionDetails());
            else c.settled = now + std::chrono::milliseconds(200);
        } else if (action == InteractionState::Unsupported) {
            LogInteractionSkip(c, "unsupported native action");
            Advance(c, false, false, RouteState::Unsupported);
        } else if (const auto settings = c.options.load();
                   settings && settings->earlySkipEmpty != 0 &&
                   c.collector.LastTargetMatches() == 0) {
            // No entry for this target yet. Loading grows the registry, so a registry that keeps the
            // same size for a moment means the scene is settled and the object simply is not there.
            if (c.collector.LastRegistered() != c.registryCount) {
                c.registryCount = c.collector.LastRegistered();
                c.registryStable = now;
            } else if (c.registryStable != Clock::time_point{} &&
                       now - c.registryStable >= std::chrono::milliseconds(2000)) {
                LogInteractionSkip(c, "target never appeared in the interaction registry");
                Advance(c, false, false, RouteState::NotSpawned);
                return Ok();
            }
            c.settled = now + std::chrono::milliseconds(200);
        } else {
            c.registryCount = 0;
            c.registryStable = {};
            if (now >= c.nextRefresh) {
                static_cast<void>(c.collector.RefreshArrival(runtime, target));
                c.nextRefresh = now + std::chrono::seconds(1);
            }
            c.settled = action == InteractionState::Discovering ? now : now + std::chrono::milliseconds(200);
        }
        return Ok();
    }
    if (c.game.phase == Phase::Interacting) {
        bool transient{};
        const auto state = c.collector.Completion(runtime, target, &transient);
        if (target.completion != state) { target.completion = state; Changed(c, RouteQueueIndex(c)); }
        if (c.collector.RewardConfirmed()) { LogTargetResult(c, target, "reward_confirmed"); Advance(c, true); }
        else if (state == CompletionState::Complete && c.preCompletion != CompletionState::Complete) {
            // Some native actions never surface the reward packet to the observer, but the server
            // completion flag flipping during this interaction is this run's own evidence.
            LogTargetResult(c, target, "completed_by_state_transition");
            Advance(c, true);
        }
        else if (transient && now < c.deadline) return Ok();
        else if (c.collector.LastHitCollection() && c.hitsIssued > 0 && c.hitsIssued < kHitAttempts && now >= c.nextHit) {
            // Chopping and mining nodes lose one damage step per hit, so keep hitting while the
            // server has not reported the collection yet.
            ++c.hitsIssued;
            c.nextHit = now + std::chrono::milliseconds(300);
            static_cast<void>(c.collector.Interact(runtime, target));
        }
        else if (state == CompletionState::Unavailable) SkipTarget(c, RouteState::Failed, "server completion state unavailable while waiting for the reward response");
        else if (now >= c.deadline) { LogInteractionSkip(c, "native action dispatched but no matching completed reward response was confirmed"); Advance(c, false, state == CompletionState::Unknown, RouteState::InteractionTimeout); }
    }
    return Ok();
}
CabbirdStatusV1 ExecuteEntry(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 1)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        auto& work = *static_cast<Work*>(raw);
        auto& c = *work.context;
        const auto now = Clock::now();
        if (now < c.eggPopupUntil && now >= c.nextEggCheck) {
            c.nextEggCheck = now + std::chrono::milliseconds(250);
            const il2cpp::Context runtime(*api);
            constexpr auto closeEgg = R"lua(
                local page = "pageGetPetEgg"
                if L_UI and L_UI:checkPageOpen(page) and L_UI:close(page) ~= false then
                    return "closed"
                end
            )lua";
            std::vector<std::string> values;
            std::string error;
            if (!c.eggUi.Bind(runtime, error) || !c.eggUi.Started(runtime, error) ||
                !c.eggUi.Evaluate(runtime, closeEgg, values, error)) {
                if (c.core && c.core->log && !error.empty())
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(error));
                c.eggPopupUntil = {};
            } else if (!values.empty() && values.front() == "closed") {
                c.eggPopupUntil = {};
            }
        }
        if (work.command == Command::None && !Executing(c.game.phase)) return Ok();
        return Execute(work, *api);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL RuntimeEntry(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    __try { return ExecuteEntry(raw, api); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Update(void* raw, double) noexcept {
    // Keep these outside the try so catch can remove only this update's incomplete queue suffix.
    std::size_t firstNewTarget{};
    bool hasAppendBoundary{};
    // Publish and its view/filter code dereference every target's display cache.
    bool displayRecordsComplete{};
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.active.load()) return;
        ApplyLatestPlayerSample(c);
        if (!c.hotkeys.Update()) Fail(c, Failure::Services, "Collection feature hotkeys could not be applied");
        const auto command = c.command.exchange(Command::None);
        if (command == Command::Stop || command == Command::Scan) c.eggPopupUntil = {};

        if (command == Command::Stop) {
            c.hold.End();
            const bool released = c.collector.CancelScan(c.il2cpp);
            if (c.game.phase == Phase::Scanning) { c.game.scanValid = false; c.scanLogPending = false; }
            else if (Executing(c.game.phase) && c.game.visited < c.routeOrder.size()) {
                const auto index = RouteQueueIndex(c);
                c.queue[index].route = RouteState::Stopped; Changed(c, index);
            }
            c.game.phase = Phase::Stopped; c.game.failure = {};
            if (!released) Fail(c, Failure::Binding, "il2cpp.release_handles failed");
            Publish(c); return;
        }
        if (command == Command::Scan) {
            if (!c.scanLogPending) {
                c.scanPlayerWaitLogged = false;
                if (c.core && c.core->log) {
                    const auto message = c.text.Text("log.scan_requested", "Collectibles scan requested");
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
                }
            }
            c.hold.End();
            if (!c.collector.CancelScan(c.il2cpp)) { Fail(c, Failure::Binding, "il2cpp.release_handles failed"); Publish(c); return; }
            c.queue.clear(); ClearResults(c);
            c.game = {};
            c.viewDirty.store(true, std::memory_order_release);
            c.categoriesDirty = true; ++c.queueRevision;
            c.collector.ResetScanReport(); c.scanLogPending = true;
            c.scanStartedAt = {}; c.scanHeartbeatAt = {}; c.scanStepCount = 0;
            c.slowScanStepPending = false;
        }
        // A pending manual teleport has to get past this idle shortcut, because it is handled below
        // and does not go through the route state machine.
        if (command == Command::None && !Executing(c.game.phase) && !c.manualRequested.load()) {
            // The last egg can open its reward page after the route has already completed.
            const auto now = Clock::now();
            if (now >= c.eggPopupUntil || now < c.nextEggCheck) { Publish(c); return; }
        }
        if (!c.collector.Available()) { Fail(c, Failure::Profile); ScanLog(c); Publish(c); return; }
        CabbirdUnityPlayerSnapshotV1 player{sizeof(player)};
        const auto playerStatus = c.player->snapshot(c.player->user, &player);
        if (!Succeeded(playerStatus) || !PlayerValid(player)) {
            if (command == Command::Scan && !c.scanPlayerWaitLogged && c.core && c.core->log) {
                const auto detail = StatusDetail("player.snapshot", playerStatus) +
                    " flags=" + std::to_string(player.flags) + " entityId=" + std::to_string(player.entity_id);
                const std::string_view args[]{detail};
                const auto message = c.text.Format("log.scan_waiting_player", "Collectibles scan waiting for player: {0}", args);
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
                c.scanPlayerWaitLogged = true;
            }
            // The player entity is briefly unavailable around a teleport and while the scene streams.
            // Only a phase that already ran past its own deadline ends the route; otherwise retry.
            const auto now = Clock::now();
            // A snapshot that fails right at a deadline expiry is a race with the phase that was
            // about to end, not a broken player service, so keep a short grace period.
            const bool transient = c.deadline == Clock::time_point{} ||
                now < c.deadline + std::chrono::seconds(2);
            if (transient) {
                if (command != Command::None) c.command.store(command, std::memory_order_release);
                Publish(c);
                return;
            }
            c.collector.CancelScan(c.il2cpp);
            Fail(c, Failure::Player, StatusDetail("player.snapshot", playerStatus)); ScanLog(c); Publish(c); return;
        }
        if (c.manualRequested.exchange(false)) {
            const auto requested = c.manualTarget.exchange(0);
            // A manual teleport wins over the running route: stop it first so the state machine
            // cannot pull the player straight back to its own target.
            if (Executing(c.game.phase)) {
                c.hold.End();
                static_cast<void>(c.collector.CancelInteraction(c.il2cpp));
                c.game.phase = Phase::Stopped;
                c.deadline = {};
            }
            const auto found = std::find_if(c.queue.begin(), c.queue.end(),
                [&](const Target& item) { return item.mapId == requested; });
            // Only failures are worth a log line: a successful manual teleport is visible on screen.
            std::string failure;
            if (found == c.queue.end()) failure = "not in queue";
            else if (!c.teleport) failure = "teleport service unavailable";
            else {
                CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
                request.entity_id = player.entity_id;
                const auto position = TeleportPosition(*found);
                std::copy(position.begin(), position.end(), request.position);
                const auto status = c.teleport->teleport(c.teleport->user, &request);
                if (!Succeeded(status)) failure = "failed=" + std::to_string(status.code);
            }
            if (!failure.empty() && c.core && c.core->log) {
                const std::string detail = "manual teleport rejected: " + failure;
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
            }
        }
        Work work{&c, player, command};
        // Keep the append boundary so existing targets retain their immutable display records.
        firstNewTarget = c.queue.size();
        hasAppendBoundary = true;
        const auto runtimeStatus = c.il2cpp->with_runtime(c.il2cpp->user, RuntimeEntry, &work);
        if (c.slowScanStepPending) {
            const auto after = c.collector.Progress();
            LogScanProgress(c, "slow_step", c.scanStepCount, c.slowScanStepMicroseconds,
                c.slowScanProgressBefore, &after);
            c.slowScanStepPending = false;
        }
        // Build localized display records on the Game thread, after leaving the IL2CPP callback.
        for (auto index = firstNewTarget; index < c.queue.size(); ++index) {
            // Finish every new record before Publish can filter, sort, or copy its Target into a result page.
            c.queue[index].displayText = BuildTargetDisplayText(c, c.queue[index]);
        }
        displayRecordsComplete = true;
        if (!Succeeded(runtimeStatus) && c.game.failure == Failure::None)
            Fail(c, Failure::Binding, StatusDetail("il2cpp.with_runtime", runtimeStatus));
        if (command == Command::Scan && c.game.phase == Phase::Scanning && c.core && c.core->log) {
            const auto message = c.text.Text("log.scan_started", "Collectibles scan started for current map");
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
        }
        if (c.game.phase == Phase::Unavailable) c.collector.CancelScan(c.il2cpp);
        ScanLog(c); Publish(c);
    } catch (...) {
        try {
            auto& c = *static_cast<Context*>(raw);
            if (hasAppendBoundary && !displayRecordsComplete && c.queue.size() > firstNewTarget) {
                // Discard this update's incomplete suffix; the collector has advanced past it,
                // so that scan is invalid and must be repeated rather than resumed.
                c.queue.resize(firstNewTarget);
                ++c.queueRevision;
                c.categoriesDirty = true;
                c.viewDirty.store(true, std::memory_order_release);
                c.game.scanValid = false;
            }
            c.collector.CancelScan(c.il2cpp);
            Fail(c, Failure::Binding);
            ScanLog(c);
            Publish(c);
        } catch (...) {}
    }
}
std::string CompletionText(Context& c, CompletionState state) {
    switch (state) {
        case CompletionState::Complete: return c.text.Text("completion.complete", "Object complete; reward unconfirmed");
        case CompletionState::Incomplete: return c.text.Text("completion.incomplete", "Incomplete");
        default: return c.text.Text("completion.unknown", "Unknown");
    }
}
std::string RouteText(Context& c, RouteState state) {
    switch (state) {
        case RouteState::Moving: return c.text.Text("route.moving", "Teleporting");
        case RouteState::Waiting: return c.text.Text("route.waiting", "Waiting for game state");
        case RouteState::AlreadyComplete: return c.text.Text("route.already_complete", "Previously complete; skipped");
        case RouteState::NotSpawned: return c.text.Text("route.not_spawned", "Not spawned; reward unconfirmed");
        case RouteState::Interacting: return c.text.Text("route.interacting", "Interaction sent");
        case RouteState::Complete: return c.text.Text("route.complete", "Confirmed complete");
        case RouteState::Skipped: return c.text.Text("route.skipped", "Skipped");
        case RouteState::UnknownTimeout: return c.text.Text("route.unknown_timeout", "Skipped: state remained unknown");
        case RouteState::Unsupported: return c.text.Text("route.unsupported", "Skipped: unsupported interaction");
        case RouteState::InteractionTimeout: return c.text.Text("route.interaction_timeout", "Skipped: no confirmed completion");
        case RouteState::Stopped: return c.text.Text("route.stopped", "Stopped");
        case RouteState::Failed: return c.text.Text("route.failed", "Failed");
        case RouteState::Filtered: return c.text.Text("route.filtered", "Filtered out by category");
        case RouteState::FilteredByName: return c.text.Text("route.filtered_by_name", "Filtered out by name");
        case RouteState::FilteredByDistance: return c.text.Text("route.filtered_by_distance", "Filtered out by distance");
        default: return c.text.Text("route.queued", "Queued");
    }
}
std::string PositionText(const std::array<double, 3>& position) {
    char buffer[128]{};
    std::snprintf(buffer, sizeof(buffer), "%.1f, %.1f, %.1f", position[0], position[1], position[2]);
    return buffer;
}
std::string PositionText(const Target& target) { return PositionText(target.position); }
std::string DistanceText(const std::array<double, 3>& origin, const Target& target) {
    const double distance = std::sqrt(HorizontalDistanceSquared(origin, target));
    if (!std::isfinite(distance)) return "--";
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "%.1f", distance);
    return buffer;
}
std::string CategoryText(Context& c, const Target& target) {
    // EffectiveCategoryId is the canonical precedence for overlapping rules (for example,
    // KiboEgg is resolved before Shrub). Reuse it here rather than rerunning Is* predicates
    // in a second order, so the displayed label agrees with filtering and routing.
    switch (EffectiveCategoryId(target)) {
        case kKiboEggCategoryId:
            return c.text.Text("category.kibo_egg", "Kibo Egg");
        case kShrubCategoryId:
            return c.text.Text("category.shrub", "Shrubs");
        case kStarLawCategoryId:
            return c.text.Text("category.starlaw", "Star Law");
        case kBerryFruitTreeCategoryId:
            return c.text.Text("category.berry_fruit_tree", "Berries (fruit trees)");
        case kBerryCategoryId:
            return c.text.Text("category.berry", "Berries");
        case kMedicinalCategoryId:
            return c.text.Text("category.medicinal", "Medicinal herbs");
        case kFlowerCategoryId:
            return c.text.Text("category.flower", "Flowers");
        case kBuildingMaterialWoodCategoryId:
            return c.text.Text("category.material_wood", "Building materials (wood)");
        case kBuildingMaterialOreCategoryId:
            return c.text.Text("category.material_ore", "Building materials (ore)");
        case kBuildingMaterialTextileCategoryId:
            return c.text.Text("category.material_textile", "Building materials (textile)");
        case kFoodCategoryId:
            return c.text.Text("category.food", "Food");
        default:
            break;
    }
    // Non-synthetic IDs keep their existing game-provided category and chest fallbacks.
    if (target.official) {
        if (!target.categoryLabel.empty()) return target.categoryLabel;
        if (target.categoryId == 0) return c.text.Text("category.catalogue", "Catalog collectible");
        const auto id = std::to_string(target.categoryId); const std::string_view args[]{id};
        return c.text.Format("category.official_id", "Collection type {0}", args);
    }
    if (target.kind == "ChestWooden") return c.text.Text("category.wooden", "Wooden chest");
    if (target.kind == "ChestSilver") return c.text.Text("category.silver", "Silver chest");
    if (target.kind == "ChestIron") return c.text.Text("category.iron", "Iron chest");
    if (target.kind == "ChestGold") return c.text.Text("category.gold", "Gold chest");
    if (target.kind == "PuzzleChestItem") return c.text.Text("category.puzzle", "Puzzle chest");
    if (target.chest) return c.text.Text("category.chest", "Chest");
    if (target.kind == "Oculus") return c.text.Text("category.special", "Special collectible");
    if (target.nativePickup == PickupKind::Collection) return c.text.Text("category.collection", "Collectible");
    if (target.nativePickup == PickupKind::Book) return c.text.Text("category.book", "Book");
    if (target.nativePickup == PickupKind::Special) return c.text.Text("category.special", "Special collectible");
    return c.text.Text("category.unknown", "Unclassified");
}
struct ResolvedName {
    std::string text;
    bool hasSpecificName{};
};
// Keep the former NameText branch order so cached display and filter semantics do not drift.
ResolvedName ResolveName(Context& c, const Target& target, std::string_view categoryText) {
    if (const auto* known = KnownCollectibleFor(target.spawnerId))
        return {c.text.Text(known->nameKey, known->fallbackName), true};
    if (!HasGenericName(target)) return {target.name, true};
    if (const auto* itemName = MappedItemName(c, target)) return {*itemName, true};
    if (target.official && target.collectionId > 0) {
        const auto id = std::to_string(target.collectionId); const std::string_view args[]{id};
        // A chest remains a specific target even when it needs the collection-ID fallback text.
        return {c.text.Format("name.collection_id", "Unidentified name (collection ID {0})", args), target.chest};
    }
    if (target.chest) return {std::string(categoryText), true};
    return {c.text.Text("name.unknown", "Unidentified name"), false};
}
std::shared_ptr<const TargetDisplayText> BuildTargetDisplayText(Context& c, const Target& target) {
    auto display = std::make_shared<TargetDisplayText>();
    // Resolve the category once; chest names reuse it instead of translating the same text twice.
    display->category = CategoryText(c, target);
    auto resolvedName = ResolveName(c, target, display->category);
    display->name = std::move(resolvedName.text);
    display->hasSpecificName = resolvedName.hasSpecificName;
    // Conversion to shared_ptr<const ...> makes the completed cache immutable to every consumer.
    return display;
}
bool NameMatchesFilter(const Target& target, std::string_view filter) {
    if (filter.empty()) return true;
    // Search the exact cached name shown in the table; do not resolve or allocate it again.
    const auto& name = target.displayText->name;
    const auto equalInsensitive = [](unsigned char left, unsigned char right) {
        if (left < 0x80 && right < 0x80)
            return std::tolower(left) == std::tolower(right);
        return left == right;
    };
    return std::search(name.begin(), name.end(), filter.begin(), filter.end(), equalInsensitive) != name.end();
}
std::string IdentityText(const Target& target) {
    // Reuse the cached semantic result so this row does not query the item-name map again.
    if (target.displayText->hasSpecificName) return {};
    std::string identity;
    const auto append = [&identity](std::string_view key, std::string_view value) {
        if (value.empty()) return;
        if (!identity.empty()) identity += " | ";
        identity.append(key).append("=").append(value);
    };
    append("kind", target.kind);
    if (target.spawnerId > 0) append("spawnerId", std::to_string(target.spawnerId));
    if (target.categoryId > 0) append("typeId", std::to_string(target.categoryId));
    append("langKey", target.nameKey);
    return identity;
}
std::string SourceText(Context& c, const Target& target) {
    if (target.official) return std::string(c.text.Text("source.catalog", "Catalog"));
    if (target.nativePickup != PickupKind::None || target.livePosition)
        return std::string(c.text.Text("source.loaded", "Loaded interaction"));
    return std::string(c.text.Text("source.map", "Map"));
}
void SortResultView(Context& c, std::uint32_t column, int ascending,
    const std::shared_ptr<const std::array<double, 3>>& distanceOrigin) {
    const auto sortCachedText = [&](auto keyFor) {
        // Compare views into immutable target text directly; do not build or copy a text-key vector.
        std::stable_sort(c.resultView.begin(), c.resultView.end(),
            [ascending, &keyFor](const Target* left, const Target* right) {
                const auto leftText = keyFor(*left);
                const auto rightText = keyFor(*right);
                return ascending ? leftText < rightText : rightText < leftText;
            });
    };
    const auto sortText = [&](auto keyFor) {
        std::vector<std::pair<const Target*, std::string>> keyed;
        keyed.reserve(c.resultView.size());
        for (const auto* target : c.resultView)
            keyed.emplace_back(target, keyFor(*target));
        std::stable_sort(keyed.begin(), keyed.end(), [ascending](const auto& left, const auto& right) {
            return ascending ? left.second < right.second : right.second < left.second;
        });
        for (std::size_t index = 0; index < keyed.size(); ++index)
            c.resultView[index] = keyed[index].first;
    };
    const auto sortBy = [&](auto valueFor) {
        std::stable_sort(c.resultView.begin(), c.resultView.end(),
            [ascending, &valueFor](const Target* left, const Target* right) {
                return ascending ? valueFor(*left) < valueFor(*right)
                                 : valueFor(*right) < valueFor(*left);
            });
    };
    switch (column) {
        case 0: sortCachedText([](const Target& target) { return std::string_view(target.displayText->category); }); break;
        case 1: sortCachedText([](const Target& target) { return std::string_view(target.displayText->name); }); break;
        case 2: sortBy([](const Target& target) { return target.mapId; }); break;
        case 3: sortBy([](const Target& target) { return target.collectionId; }); break;
        case 4: sortBy([](const Target& target) { return target.spawnerId; }); break;
        case 5: sortText([](const Target& target) { return IdentityText(target); }); break;
        case 6:
            std::stable_sort(c.resultView.begin(), c.resultView.end(),
                [ascending](const Target* left, const Target* right) {
                    return ascending
                        ? std::lexicographical_compare(left->position.begin(), left->position.end(),
                            right->position.begin(), right->position.end())
                        : std::lexicographical_compare(right->position.begin(), right->position.end(),
                            left->position.begin(), left->position.end());
                });
            break;
        case 7:
            if (distanceOrigin)
                sortBy([&distanceOrigin](const Target& target) {
                    return HorizontalDistanceSquared(*distanceOrigin, target);
                });
            break;
        case 8: sortBy([](const Target& target) { return target.completion; }); break;
        case 9: sortBy([](const Target& target) { return target.route; }); break;
        case 10: sortText([&](const Target& target) { return SourceText(c, target); }); break;
        default: break;
    }
}
void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open) {
            c.hotkeys.CancelCapture(); return;
        }
        int visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct End { Context& c; ~End() { c.windows->end(c.windows->user, c.window); } } end{c};
        if (!visible) { c.hotkeys.CancelCapture(); return; }
        const auto model = c.model.load();
        const bool busy = model && Executing(model->phase);
        if (const auto settings = c.options.load(); settings && c.settings != *settings)
            c.settings = *settings;
        const auto now = Clock::now();
        // Keep snapshot requests inside the host's short Game-domain refresh window. A 1s
        // polling interval can let each read expire the prior player sample before it is observed.
        if (c.playerPositionUpdated == Clock::time_point{} ||
            now - c.playerPositionUpdated >= std::chrono::milliseconds(100)) {
            c.playerPositionUpdated = now;
            CabbirdUnityPlayerSnapshotV1 snapshot{sizeof(snapshot)};
            const auto playerStatus = c.player && c.player->snapshot
                ? c.player->snapshot(c.player->user, &snapshot)
                : CabbirdStatusV1{CABBIRD_STATUS_V1_UNAVAILABLE, 0, {}};
            const bool playerSnapshotValid = c.player && c.player->snapshot &&
                Succeeded(playerStatus) && PlayerValid(snapshot) &&
                std::isfinite(snapshot.position[0]) && std::isfinite(snapshot.position[1]) &&
                std::isfinite(snapshot.position[2]);
            // Use generation only from successful snapshots; NOT_FOUND does not promise one.
            const bool snapshotHasGeneration = Succeeded(playerStatus);
            const bool sceneGenerationChanged = snapshotHasGeneration && c.playerSnapshotGenerationValid &&
                snapshot.generation != c.playerSnapshotGeneration;
            if (snapshotHasGeneration) {
                c.playerSnapshotGeneration = snapshot.generation;
                c.playerSnapshotGenerationValid = true;
            }
            if (sceneGenerationChanged) {
                // A new lifecycle invalidates cached coordinates before publishing its new sample.
                c.playerPositionValid = false;
                c.playerSnapshotUnavailableSince = {};
                c.lastPlayerSnapshotFailure.clear();
            }
            const auto snapshotReason = PlayerSnapshotReason(snapshot);
            if (playerSnapshotValid) {
                std::copy_n(snapshot.position, c.playerPosition.size(), c.playerPosition.begin());
                c.playerPositionValid = true;
                c.playerSnapshotUnavailableSince = {};
                c.lastPlayerSnapshotFailure.clear();
            } else if (c.playerPositionValid) {
                // Snapshot polling is every 100ms; tolerate brief gaps so one transient
                // NOT_FOUND/UNAVAILABLE does not erase the distance-filter origin or flash "--".
                if (c.playerSnapshotUnavailableSince == Clock::time_point{})
                    c.playerSnapshotUnavailableSince = now;
                else if (now - c.playerSnapshotUnavailableSince >= std::chrono::seconds(3))
                    c.playerPositionValid = false;
            }
            if (!playerSnapshotValid && c.core && c.core->log) {
                std::string failure = StatusDetail("player.snapshot", playerStatus);
                failure += " flags=" + std::to_string(snapshot.flags);
                failure += " entityId=" + std::to_string(snapshot.entity_id);
                if (!snapshotReason.empty())
                    failure += " reason=" + std::string(snapshotReason);
                if (failure != c.lastPlayerSnapshotFailure) {
                    c.lastPlayerSnapshotFailure = failure;
                    const std::string_view args[]{failure};
                    const auto message = c.text.Format("log.player_position_unavailable",
                        "Collectibles player coordinates unavailable: {0}", args);
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
                }
            } else if (c.playerPositionValid) {
                c.lastPlayerSnapshotFailure.clear();
            }
            auto sample = std::make_shared<PlayerPositionSample>();
            sample->position = c.playerPosition;
            sample->sampledAt = now;
            sample->generation = c.playerSnapshotGeneration;
            sample->valid = c.playerPositionValid;
            sample->generationValid = c.playerSnapshotGenerationValid;
            c.latestPlayerSample.store(std::move(sample), std::memory_order_release);
        }
        const std::string playerPosition = c.playerPositionValid
            ? PositionText(c.playerPosition)
            : c.text.Text("player.position_unavailable", "Current player coordinates unavailable");
        const std::string_view playerPositionArgs[]{playerPosition};
        c.ui->text(c.ui->user, StringView(c.text.Format("player.position",
            "Current player world coordinates (X, Z height, Y): {0}", playerPositionArgs)));
        const auto before = c.settings;
        c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.chests", "Chests")), &c.settings.chests);
        c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.collections", "Collectibles")), &c.settings.collections);
        c.ui->slider_float(c.ui->user, StringView(c.text.Text("settings.settle", "Wait after teleport (seconds)")), &c.settings.settleSeconds, .2f, 10);
        c.ui->slider_float(c.ui->user, StringView(c.text.Text("settings.ready", "Wait until the target is interactable (seconds)")), &c.settings.readySeconds, 4, 30);
        // Only meaningful while chest scanning is on.
        if (c.settings.chests != 0)
            c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.skip_complete_chests", "Skip chests already marked complete")), &c.settings.skipCompleteChests);
        c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.early_skip_empty", "Skip points that never appear (may skip on slow loads)")), &c.settings.earlySkipEmpty);
        c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.unknown_names",
            "Show unidentified names only (list filter; does not affect route)")), &c.settings.onlyUnknownNames);
        c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.hide_eagle_bite_bean",
            "Hide Ordinary Eagle Bite Bean (Spawner 11602)")), &c.settings.hideEagleBiteBean);
        c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.hide_dust_stone",
            "Hide Dust Stone (Spawner 10561)")), &c.settings.hideDustStone);
        c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.hide_shrubs",
            "Hide Shrubs")), &c.settings.hideShrubs);
        if (!busy && c.ui->input_text) {
            c.ui->input_text(c.ui->user, StringView(c.text.Text("settings.name_filter",
                "Name filter (list and collection route)") + "##collectibles-name-filter"),
                c.nameFilterInput.data(), c.nameFilterInput.size(), CABBIRD_UI_TEXT_INPUT_V1_NONE);
            c.settings.nameFilter = c.nameFilterInput.data();
            if (c.settings.nameFilter != before.nameFilter) c.settings.page = 0;
        } else if (busy) {
            c.ui->text(c.ui->user, StringView(c.text.Text("settings.name_filter_locked",
                "Name filter is locked while collecting.")));
        }
        c.ui->input_uint32(c.ui->user, StringView(c.text.Text("settings.start_index", "Start at target number")), &c.settings.startIndex, 1, 10);
        if (model && !model->categories.empty()) {
            c.ui->text(c.ui->user, StringView(c.text.Text("settings.categories",
                "Collectible categories (all selected by default)")));
            for (const auto& row : model->categories) {
                const bool all = c.settings.categories.empty();
                const bool on = all || std::find(c.settings.categories.begin(), c.settings.categories.end(), row.id) != c.settings.categories.end();
                int checked = on ? 1 : 0;
                const auto count = std::to_string(row.count);
                const auto label = c.text.Format("label.count", "{0} ({1})", std::array<std::string_view, 2>{row.label, count});
                c.ui->checkbox(c.ui->user, StringView(label), &checked);
                if ((checked != 0) == on) continue;
                // Leaving "all" makes the set explicit, so a single category can be switched off.
                if (all)
                    for (const auto& other : model->categories) c.settings.categories.push_back(other.id);
                auto& ids = c.settings.categories;
                if (checked != 0) {
                    if (std::find(ids.begin(), ids.end(), row.id) == ids.end()) ids.push_back(row.id);
                } else {
                    ids.erase(std::remove(ids.begin(), ids.end(), row.id), ids.end());
                }
            }
            if (c.ui->button_enabled(c.ui->user, StringView(c.text.Text("settings.categories_all", "Select all")), 0, 0,
                    !c.settings.categories.empty()))
                c.settings.categories.clear();
        }
        if (!busy) {
            c.ui->checkbox(c.ui->user, StringView(c.text.Text("settings.distance_filter",
                "Enable nearby distance filter (after categories)")), &c.settings.distanceFilter);
        } else if (c.settings.distanceFilter) {
            c.ui->text(c.ui->user, StringView(c.text.Text("settings.distance_locked",
                "Distance filter settings are locked while collecting.")));
        }
        if (c.settings.distanceFilter) {
            if (!busy)
                c.ui->slider_float(c.ui->user, StringView(c.text.Text("settings.distance_radius",
                    "Horizontal radius (meters)")), &c.settings.distanceMeters, 10.f, 5000.f);
        }
        if ((c.settings.distanceFilter || c.settings.sortColumn == kDistanceSortColumn) &&
            !c.playerPositionValid)
            c.ui->text(c.ui->user, StringView(c.text.Text("settings.distance_unavailable",
                "Player coordinates are unavailable; distance filtering and sorting are unavailable.")));
        if (c.ui->button_enabled(c.ui->user, StringView(c.text.Text("action.scan", "Scan")), 0, 0, !busy))
            c.command.store(Command::Scan);
        const bool resume = model && (model->phase == Phase::Stopped || model->phase == Phase::Unavailable);
        const auto startLabel = resume ? c.text.Text("action.resume", "Resume") : c.text.Text("action.start", "Start");
        if (c.ui->button_enabled(c.ui->user, StringView(startLabel), 0, 0,
                !busy && model && model->scanValid && model->total > 0 &&
                (!(c.settings.distanceFilter || c.settings.sortColumn == kDistanceSortColumn) ||
                    c.playerPositionValid) &&
                (model->phase == Phase::Ready || resume))) c.command.store(Command::Start);
        if (c.ui->button_enabled(c.ui->user, StringView(c.text.Text("action.stop", "Stop")), 0, 0, busy))
            { c.hold.Cancel(); c.command.store(Command::Stop); }


        if (model && (model->total || model->phase == Phase::Ready)) {
            if (!model->scanValid) c.ui->text(c.ui->user, StringView(c.text.Text("queue.map_invalid", "The map changed or scanning did not finish. Scan again before continuing.")));
            const auto visitedCount = model->visited > model->filtered ? model->visited - model->filtered : 0;
            const std::string total = std::to_string(model->total), completed = std::to_string(model->completed),
                skipped = std::to_string(model->skipped),
                visited = std::to_string(visitedCount),
                unknown = std::to_string(model->unknownSkipped),
                // 1-based position in the list the user sees, so the run has a visible place.
                current = std::to_string(std::min<std::uint32_t>(visitedCount + 1, model->total ? model->total : 1)),
                done = std::to_string(model->skippedComplete), absent = std::to_string(model->skippedAbsent),
                unsupported = std::to_string(model->skippedUnsupported), timedOut = std::to_string(model->skippedTimeout);
            const std::string_view args[]{total, visited, completed, skipped, unknown, current};
            c.ui->text(c.ui->user, StringView(c.text.Format("queue.progress",
                "{0} targets; current #{5}; {1} visited; {2} rewards confirmed; {3} skipped ({4} unknown-state timeouts)", args)));
            // Its own argument list: the placeholder contract only allows {0}..{7}.
            const std::string_view skipArgs[]{done, absent, unsupported, timedOut};
            c.ui->text(c.ui->user, StringView(c.text.Format("queue.skip_breakdown",
                "skipped: {0} already complete, {1} never appeared, {2} unsupported, {3} timed out", skipArgs)));
        }
        const auto results = c.results.load();
        if (results && results->total && !results->pages.empty()) {
            const auto distanceOrigin = results->distanceOrigin;
            const bool useResultDistanceOrigin =
                c.settings.distanceFilter || c.settings.sortColumn == kDistanceSortColumn;
            const auto page = std::min<std::size_t>(c.settings.page, results->pages.size() - 1);
            c.settings.page = static_cast<std::uint32_t>(page);
            const std::string pageNumber = std::to_string(page + 1), pageCount = std::to_string(results->pages.size());
            const std::string_view pageArgs[]{pageNumber, pageCount};
            c.ui->text(c.ui->user, StringView(c.text.Format("table.page", "Page {0}/{1}", pageArgs)));
            const auto pagination = [&](std::string_view location) {
                const std::string previousLabel = std::string(c.text.Text("table.previous", "Previous page")) +
                    "##page-previous-" + std::string(location);
                const std::string nextLabel = std::string(c.text.Text("table.next", "Next page")) +
                    "##page-next-" + std::string(location);
                if (c.ui->button_enabled(c.ui->user, StringView(previousLabel), 0, 0, page > 0))
                    c.settings.page = static_cast<std::uint32_t>(page - 1);
                if (c.ui->button_enabled(c.ui->user, StringView(nextLabel), 0, 0, page + 1 < results->pages.size()))
                    c.settings.page = static_cast<std::uint32_t>(page + 1);
            };
            pagination("top");
            if (c.ui->begin_table(c.ui->user, StringView("collectibles-results"), 12, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
                const auto cell = [&](std::string_view text) {
                    c.ui->table_next_column(c.ui->user);
                    if (c.ui->text_wrapped) c.ui->text_wrapped(c.ui->user, StringView(text));
                    else c.ui->text(c.ui->user, StringView(text));
                };
                const auto sortableHeader = [&](std::uint32_t column, std::string_view label) {
                    std::string buttonLabel(label);
                    if (c.settings.sortColumn == column)
                        buttonLabel += c.settings.sortAscending
                            ? c.text.Text("table.sort_ascending", " ^")
                            : c.text.Text("table.sort_descending", " v");
                    buttonLabel += "##collectibles-sort-" + std::to_string(column);
                    c.ui->table_next_column(c.ui->user);
                    if (c.ui->button_enabled(c.ui->user, StringView(buttonLabel), 0, 0, true)) {
                        if (c.settings.sortColumn == column) {
                            if (c.settings.sortAscending) c.settings.sortAscending = 0;
                            else {
                                c.settings.sortColumn = kUnsortedColumn;
                                c.settings.sortAscending = 1;
                            }
                        } else {
                            c.settings.sortColumn = column;
                            c.settings.sortAscending = 1;
                        }
                        c.settings.page = 0;
                    }
                };
                c.ui->table_next_row(c.ui->user);
                sortableHeader(0, c.text.Text("table.kind", "Category"));
                sortableHeader(1, c.text.Text("table.name", "Name"));
                sortableHeader(2, c.text.Text("table.id", "Map ID"));
                sortableHeader(3, c.text.Text("table.collection_id", "Collection ID"));
                sortableHeader(4, c.text.Text("table.spawner_id", "Spawner ID"));
                sortableHeader(5, c.text.Text("table.identity", "Game identifiers"));
                sortableHeader(6, c.text.Text("table.position", "World coordinates (X, Z height, Y)"));
                sortableHeader(7, c.text.Text("table.distance", "Horizontal distance (m)"));
                sortableHeader(8, c.text.Text("table.completion", "Completion"));
                sortableHeader(9, c.text.Text("table.result", "Route result"));
                sortableHeader(10, c.text.Text("table.source", "Source"));
                cell(c.text.Text("table.action", "Action"));
                const std::span<const Target> rows = results->pages[page]
                    ? std::span<const Target>(*results->pages[page])
                    : std::span<const Target>{};
                for (const auto& target : rows) {
                    c.ui->table_next_row(c.ui->user);
                    // Result-page Targets share immutable text with the queue; drawing never translates target text.
                    cell(target.displayText->category); cell(target.displayText->name);
                    cell(std::to_string(target.mapId));
                    cell(target.collectionId > 0 ? std::to_string(target.collectionId) : std::string{});
                    cell(target.spawnerId > 0 ? std::to_string(target.spawnerId) : std::string{});
                    const bool targetComplete = target.completion == CompletionState::Complete ||
                        target.route == RouteState::Complete || target.route == RouteState::AlreadyComplete;
                    cell(IdentityText(target));
                    cell(targetComplete ? "--" : PositionText(target));
                    cell(useResultDistanceOrigin && distanceOrigin ? DistanceText(*distanceOrigin, target) :
                        c.playerPositionValid ? DistanceText(c.playerPosition, target) : "--");
                    cell(CompletionText(c, target.completion)); cell(RouteText(c, target.route));
                    cell(SourceText(c, target));
                    c.ui->table_next_column(c.ui->user);
                    // Each row needs its own widget id, otherwise the repeated label collapses to one id.
                    const std::string teleportLabel = std::string(c.text.Text("action.teleport", "Teleport")) +
                        "##teleport" + std::to_string(target.mapId);
                    if (c.ui->button_enabled(c.ui->user, StringView(teleportLabel), 0, 0, true)) {
                        c.manualTarget.store(target.mapId);
                        c.manualRequested.store(true);
                    }

                }
                c.ui->end_table(c.ui->user);
            }
            pagination("bottom");
        } else if (model && model->scanValid && results && c.settings.distanceFilter) {
            c.ui->text(c.ui->user, StringView(c.text.Text(
                "table.no_distance_matches", "No targets match the selected categories and distance range.")));
        } else if (model && model->scanValid && results && !c.settings.nameFilter.empty()) {
            c.ui->text(c.ui->user, StringView(c.text.Text(
                "table.no_name_matches", "No collectibles match this name filter.")));
        } else if (model && model->scanValid && results && c.settings.onlyUnknownNames) {
            c.ui->text(c.ui->user, StringView(c.text.Text(
                "table.no_unknown_names", "No unidentified names in this result set.")));
        }
        if (c.settings != before) CommitUiSettings(c, before, c.settings);
        c.hotkeys.Draw(c.ui);
    } catch (...) {}
}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    if (!c.hotkeys.ReleaseHolds()) return Status(CABBIRD_STATUS_V1_FAILED);
    c.hold.Cancel();
    return c.hold.End() ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
}
void LogStopFailure(Context& c, const char* reason) noexcept {
    try {
        if (!c.core || !c.core->log) return;
        const std::string detail = std::string("Collectibles stop: ") + reason;
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
    } catch (...) {}
}
void LogItemNamesFailure(Context& c, const char* reason) noexcept {
    try {
        if (!c.core || !c.core->log) return;
        const std::string detail = std::string("Collectibles item-name map unavailable: ") + reason;
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
    } catch (...) {}
}
bool LoadItemNames(Context& c) {
    if (!c.core || !c.core->plugin_directory) {
        LogItemNamesFailure(c, "plugin directory service unavailable");
        return false;
    }
    std::size_t size{};
    const auto query = c.core->plugin_directory(c.core->user, nullptr, &size);
    if (!Succeeded(query) && query.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) {
        LogItemNamesFailure(c, "plugin directory query failed");
        return false;
    }
    if (!size) {
        LogItemNamesFailure(c, "plugin directory is empty");
        return false;
    }
    std::string directory(size, '\0');
    const auto read = c.core->plugin_directory(c.core->user, directory.data(), &size);
    if (!Succeeded(read)) {
        LogItemNamesFailure(c, "plugin directory read failed");
        return false;
    }
    while (!directory.empty() && directory.back() == '\0') directory.pop_back();
    const auto file = std::filesystem::path(
        std::u8string_view(reinterpret_cast<const char8_t*>(directory.data()), directory.size())) /
        "assets" / "names.json";
    if (!c.itemNames.Load(file)) {
        LogItemNamesFailure(c, "assets/names.json could not be parsed or contains no names");
        return false;
    }
    // The host freezes locale/catalogs for this plugin generation; a new generation reloads this table and target caches.
    c.itemNames.SetLocale(c.text.Locale());
    return true;
}
void LogLoadFailure(const CabbirdHostApiV1* host, const char* stage, const char* reason) noexcept {
    try {
        const auto core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        if (!core || !core->log) return;
        const std::string detail = std::string("Collectibles load failed at ") + stage + ": " + reason;
        core->log(core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
    } catch (...) {}
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** out) noexcept {
    if (!host || !out) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *out = nullptr;
    // Which step failed: a load failure only surfaces as a status code otherwise, and a reload of
    // this plugin is rejected without any hint of where it stopped.
    const char* stage = "context";
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->config = Query<CabbirdConfigServiceV1>(host, CABBIRD_CONFIG_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        c->teleport = Query<CabbirdUnityPlayerTeleportServiceV1>(host, CABBIRD_UNITY_PLAYER_TELEPORT_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        const auto* scheduler = Query<CabbirdSchedulerServiceV1>(host, CABBIRD_SCHEDULER_SERVICE_V1_ID);
        if (!c->ui || !c->ui->text || !c->ui->checkbox || !c->ui->slider_float || !c->ui->button_enabled ||
            !c->ui->begin_table || !c->ui->table_next_row || !c->ui->table_next_column || !c->ui->end_table ||
            !c->windows || !c->windows->register_window || !c->windows->release_window || !c->windows->state ||
            !c->windows->begin || !c->windows->end || !c->config || !c->config->register_schema ||
            !c->config->read || !c->config->write_atomic || !scheduler || !scheduler->schedule ||
            !c->il2cpp || !c->il2cpp->with_runtime || !c->il2cpp->release_handles || !c->player || !c->player->snapshot ||
            !c->teleport || !c->teleport->teleport || !c->teleport->state || !c->lifecycle ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        static_cast<void>(LoadItemNames(*c));
        stage = "schema";
        CabbirdGenerationHandleV1 schema{};
        const auto status = c->config->register_schema(c->config->user, StringView(kConfig), 1,
            {reinterpret_cast<const std::uint8_t*>(kSchema), std::strlen(kSchema)}, &schema);
        if (!Succeeded(status)) return status;
        stage = "config-read";
        bool migrateSettings{};
        std::size_t size{}; std::uint32_t version{};
        const auto reading = c->config->read(c->config->user, StringView(kConfig), &version, {}, &size);
        if ((Succeeded(reading) || reading.code == CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) && size && size <= 4096 && version == 1) {
            std::vector<std::uint8_t> bytes(size);
            if (Succeeded(c->config->read(c->config->user, StringView(kConfig), &version, {bytes.data(), bytes.size()}, &size)) && version == 1 && size <= bytes.size()) {
                try {
                    const auto stored = Json::parse(bytes.begin(), bytes.begin() + size);
                    const auto settings = stored.get<Settings>();
                    if (Valid(settings)) { c->settings = settings; migrateSettings = stored.contains("landingHeight"); }
                } catch (...) {}
            }
        }
        std::copy_n(c->settings.nameFilter.begin(),
            std::min(c->settings.nameFilter.size(), c->nameFilterInput.size() - 1),
            c->nameFilterInput.begin());
        stage = "saves-bind";
        c->saves.Bind(host, c->config, kConfig, 1);
        if (migrateSettings) static_cast<void>(c->saves.Queue(Json(c->settings).dump()));
        c->options.store(std::make_shared<Settings>(c->settings));
        const auto hotkeys = BindHotkeys(*c, host);
        if (!Succeeded(hotkeys)) return hotkeys;
        stage = "services-bind";
        if (!c->collector.Bind(host) || !c->hold.Bind(host)) Fail(*c, Failure::Profile);
        stage = "stop-cleanup";
        const auto cleanup = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(cleanup)) return cleanup;
        stage = "publish";
        ClearResults(*c);
        Publish(*c);
        *out = c.release();
        return Ok();
    } catch (const std::exception& error) {
        LogLoadFailure(host, stage, error.what());
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        LogLoadFailure(host, stage, "unknown exception");
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Collectibles");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("collectibles"); spec.title = StringView(title);
        spec.initial_width = 860; spec.initial_height = 520;
        spec.minimum_width = 100; spec.minimum_height = 100;
        spec.maximum_width = 8192; spec.maximum_height = 8192; spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (Succeeded(status)) c.active.store(true);
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.active.store(false); c.command.store(Command::None);
        // The motion hold belongs to the player service and is dropped with the generation anyway,
        // so a refused release must not quarantine this plugin on reload.
        if (!c.hold.Release()) LogStopFailure(c, "player motion hold release refused");
        if (!c.collector.StopReceipt()) { LogStopFailure(c, "reward hook release failed"); return Status(CABBIRD_STATUS_V1_FAILED); }
        if (!c.collector.CancelScan(c.il2cpp)) { LogStopFailure(c, "il2cpp handle release failed"); return Status(CABBIRD_STATUS_V1_FAILED); }
        c.queue.clear(); c.game.phase = Phase::Stopped;
        // Failed saves remain queued; retain this generation so Stop can flush them again
        if (!c.saves.Flush()) { LogStopFailure(c, "settings flush refused"); return Status(CABBIRD_STATUS_V1_FAILED); }
        if (!c.hotkeys.Stop()) { LogStopFailure(c, "hotkey settings flush refused"); return Status(CABBIRD_STATUS_V1_FAILED); }
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND && status.code != CABBIRD_STATUS_V1_UNAVAILABLE)
                LogStopFailure(c, "window release refused");
            c.window = {};
        }
        if (c.cleanup.id) {
            const auto cleanup = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (!Succeeded(cleanup) && cleanup.code != CABBIRD_STATUS_V1_NOT_FOUND && cleanup.code != CABBIRD_STATUS_V1_UNAVAILABLE)
                LogStopFailure(c, "stop cleanup unregister refused");
            c.cleanup = {};
        }
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept { try { delete static_cast<Context*>(raw); } catch (...) {} }
} // namespace
CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor)) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        cabbird::sdk::StringView("cabbird.collectibles"), cabbird::sdk::StringView("Collectibles"),
        cabbird::sdk::StringView("Cabbird"), cabbird::sdk::StringView(kPluginVersion), Load, Start, Stop, Unload, Update, Draw};
    return cabbird::sdk::Ok();
}
