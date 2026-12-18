#pragma once
// Kibo collection/exploration redesign by sunxiaoshou (CarolBcsi/Kibo db74441)
#include "exploration_targets.hpp"
#include "cabbird/sdk/localization.hpp"
#include <algorithm>
#include <array>

namespace exploration {
// The ordinal values match the legacy single-category setting.
enum class ProgressMetric : unsigned {
    None, Puzzles, Challenges, Umi, StarOculi, Starlinks, Waypoints, Facilities, StrongEnemies, PhotoSpots, Gatherables, KiboEggs
};
using MetricMask = unsigned;
constexpr MetricMask MetricBit(ProgressMetric metric) {
    if (metric < ProgressMetric::Puzzles || metric > ProgressMetric::KiboEggs) return 0;
    return 1u << (static_cast<unsigned>(metric) - 1);
}
constexpr MetricMask kAllProgressMetrics = (MetricBit(ProgressMetric::KiboEggs) << 1) - 1;
constexpr const char* MetricKey(ProgressMetric metric) {
    constexpr const char* keys[]{"", "puzzles", "challenges", "umi", "star_oculi", "starlinks", "waypoints", "facilities",
        "strong_enemies", "photo_spots", "gatherables", "kibo_eggs"};
    const auto index = static_cast<unsigned>(metric);
    return index < std::size(keys) ? keys[index] : "";
}

// The route and the progress list must agree on which games need player input.
constexpr bool RequiresManualPlay(int type) { return type == 2 || type == 18 || type == 19; }

// Borrow the store only for this Game callback. Completion survives a replayable
// challenge resetting its world object. A finish flag alone does not prove payout.
class ChallengeProgress final {
public:
    std::optional<bool> Read(Access& a, int playable, bool allowFinish = false) {
        if (playable <= 0) return {};
        if (!resolved_) {
            resolved_ = true;
            auto* manager = a.Static("Lens.Gameplay.UI.StoreManager", "Instance");
            auto* dictionary = a.Get(manager, "m_typeDict");
            if (!dictionary) return {};
            auto* type = a.r.SystemType("Lens.Gameplay.UI.PlayableStore");
            if (!a.Boolean(a.Call(dictionary, "ContainsKey", {type}))) return {};
            store_ = a.Call(dictionary, "get_Item", {type});
            if (!store_) return {};
            auto* cls = a.r.Api().v1.il2cpp_object_get_class(store_);
            completed_ = a.r.TryMethod(cls, "CheckIsCompleted", "System.Boolean", {"System.UInt32"});
            if (!completed_) finish_ = a.r.TryMethod(cls, "CheckIsFinish", "System.Boolean", {"System.UInt32"});
        }
        const auto* method = completed_ ? completed_ : allowFinish ? finish_ : nullptr;
        if (!method) return {};
        auto id = static_cast<std::uint32_t>(playable);
        return a.r.Value<bool>(a.r.Invoke(method, store_, {&id}));
    }
private:
    bool resolved_{};
    Object* store_{};
    const Method *completed_{}, *finish_{};
};

// C++ equivalent of Kibo's official exploration configuration and progress join
class Report final {
public:
    void Bind(cabbird::sdk::Localizer& text) noexcept { text_ = &text; }
    static int PrimaryArea(Access& a, int scene, int area) {
        auto* game = a.Global("L_GameTpl"); return game ? CatalogArea(a, a.Call(game,"getWorldAreaTpl"), scene, area) : 0;
    }
    // Zero means a known list without this marker. An unavailable catalogue
    // cannot establish that a locked destination is outside exploration.
    static std::optional<int> WaypointVisit(Access& a, int scene, int id) {
        try {
            auto* game = a.Global("L_GameTpl");
            if (!game || !a.Get(game, "getExploreTpl")) return std::nullopt;
            auto* explore = a.Call(game, "getExploreTpl");
            if (!explore || !a.Get(explore, "getExploreTplByMapId")) return std::nullopt;
            auto* store = a.StaticCall(kStore, "GetStore");
            if (!store) return std::nullopt;
            auto* info = a.Call(store, "GetExploreInfo", {a.Box<std::int32_t>(scene)});
            // Subscenes share a map catalogue, but conditions still identify the scene.
            const int map = a.Int(a.Get(info, "mapId"), scene);
            bool listed{};
            for (auto* row : a.Items(a.Call(explore, "getExploreTplByMapId", {a.Box<std::int32_t>(map)}))) {
                if (a.Int(a.Get(row, "exploreType")) != 6) continue;
                const auto parts = a.Ints(a.Get(row, "condition"));
                if (parts.size() < 4 || parts[0] != 2500 || parts[1] != 26009 || parts[2] != scene) continue;
                listed = true;
                if (parts[3] != id) continue;
                if (!a.Get(explore, "getId")) return std::nullopt;
                const int mission = a.Int(a.Call(explore, "getId", {row}));
                return mission > 0 ? std::optional<int>{mission} : std::nullopt;
            }
            return listed ? std::optional<int>{0} : std::nullopt;
        } catch (const std::runtime_error&) {
            // A failed template read is inconclusive. The route already bounds incomplete scans.
            return std::nullopt;
        }
    }
    static bool VisitCredited(Access& a, int mission) {
        Entry entry; entry.id = mission; entry.areaTotal = 1;
        return ReadProgress(a, a.StaticCall(kStore, "GetStore"), entry).complete.value_or(false);
    }
    Json Snapshot(Access& a, Targets& targets, int selectedScene, MetricMask selectedMetrics, int collectionGroup, unsigned revision) {
        const int current = a.Scene(); if (!selectedScene) selectedScene = current == 201 ? 200 : current;
        auto* store = a.StaticCall(kStore, "GetStore");
        auto* info = a.Call(store, "GetExploreInfo", {a.Box<std::int32_t>(current)});
        Json region{{"scene_id", current}, {"map_id", Nullable(a, a.Get(info, "mapId"))}, {"map_name", nullptr},
            {"area_id", nullptr}, {"area_name", nullptr}, {"level", Nullable(a, a.Get(info, "lv"))},
            {"experience", Nullable(a, a.Get(info, "exp"))}, {"next_level_experience", nullptr}};
        auto* game = a.Global("L_GameTpl"); Require(game, "Game exploration templates are unavailable");
        auto* areas = a.Call(game, "getWorldAreaTpl");
        auto* areaManager = a.Static("Lens.Gameplay.Modules.Azur.AzurWorld", "areaManager");
        const int area = a.Int(a.Call(areaManager, "GetAreaId"));
        if (area > 0) { region["area_id"] = area; region["area_name"] = AreaName(a, areas, current, area); }
        auto* cities = a.Call(game, "getWorldCityTpl");
        const int mapId = info ? a.Int(a.Get(info, "mapId"), current) : current;
        auto* city = a.Call(cities, "getTplById", {a.Box<std::int32_t>(mapId)});
        if (city) region["map_name"] = a.Text(a.Call(cities, "getCity", {city}));
        if (info) {
            auto* levels = a.Call(game, "getExploreLevelTpl");
            for (auto* row : a.Items(a.Call(levels, "getExploreRewardTplByMapId", {a.Box<std::int32_t>(current)})))
                if (a.Int(a.Call(levels, "getLv", {row})) == a.Int(a.Get(info, "lv")) + 1)
                    region["next_level_experience"] = Nullable(a, a.Call(levels, "getExp", {row}));
        }
        auto* selectedInfo = selectedScene == current ? info : a.Call(store, "GetExploreInfo", {a.Box<std::int32_t>(selectedScene)});
        const int selectedMap = selectedInfo ? a.Int(a.Get(selectedInfo, "mapId"), selectedScene) : selectedScene;
        auto found = cache_.find(selectedScene);
        if (found == cache_.end() || found->second.map != selectedMap || found->second.revision != revision)
            found = cache_.insert_or_assign(selectedScene, Configuration(a, game, selectedScene, selectedMap, revision)).first;
        const auto& config = found->second;
        std::map<std::string, Stat> statistics;
        std::map<int, Progress> missions;
        for (const auto& entry : config.entries) {
            auto progress = ReadProgress(a, store, entry);
            auto detailProgress = progress;
            if (progress.count && entry.areaTotal && *entry.areaTotal > 0 && *progress.count >= *entry.areaTotal) detailProgress.complete = true;
            missions.emplace(entry.id, detailProgress);
            if (AreaScene(entry.area) == selectedScene) Add(statistics, entry, progress);
        }
        Json metrics = Json::object(); double done{}, total{};
        for (const auto& [name, stat] : statistics) {
            metrics[name] = {{"count", stat.count ? Json(*stat.count) : Json(nullptr)}, {"total", stat.total ? Json(*stat.total) : Json(nullptr)}};
            if (stat.count && stat.total && *stat.total > 0) { done += std::min(*stat.count, *stat.total); total += *stat.total; }
        }
        Json overview{{"scene_id", selectedScene}, {"area_count", selectedScene == 100 ? 5 : selectedScene == 101 ? 4 : 0},
            {"exploration_percent", total > 0 ? Json(static_cast<int>(std::floor(done * 100 / total + 0.5))) : Json(nullptr)}, {"metrics", std::move(metrics)}};
        Json result{{"region", std::move(region)}, {"current_overview_scene", current == 201 ? 200 : current},
            {"area_overview", std::move(overview)}, {"areas", config.areas}, {"groups", config.groups}};
        if (selectedScene == current || (current == 201 && selectedScene == 200)) {
            // The collection UI joins real static, dynamic, remote and loaded
            // records. Farm's candidate/dwell flag is not a display filter
            auto merged = targets.RouteRows();
            std::map<int,std::size_t> indices;
            for (std::size_t i{};i<merged.size();++i) indices.emplace(merged[i].id,i);
            for (auto row : targets.FarmRows(a)) {
                if (row.source == "candidate" || row.world != current) continue;
                const auto existing = indices.find(row.id);
                if (existing == indices.end()) { indices.emplace(row.id,merged.size()); merged.push_back(std::move(row)); }
                else {
                    if (row.name.empty()) row.name = merged[existing->second].name;
                    merged[existing->second] = std::move(row);
                }
            }
            const bool collection = collectionGroup >= 0;
            Json rows = collection || !selectedMetrics ? Json::array() : Details(a, config, missions, current, selectedMetrics);
            const bool ready = targets.Ready();
            struct Count { int done{}, total{}; };
            constexpr ProgressMetric routeMetrics[]{ProgressMetric::Gatherables, ProgressMetric::KiboEggs};
            std::array<Count, std::size(routeMetrics)> counts{};
            for (const auto& row : merged) {
                if (row.world != current) continue;
                if (collection && row.group > 0) rows.push_back(TargetJson(row));
                if (row.group != 3 && row.group != 4) continue;
                const auto index = row.group - 3;
                const auto metric = routeMetrics[index];
                const bool completed = row.complete || !row.active;
                if (ready) {
                    ++counts[index].total;
                    if (completed) ++counts[index].done;
                }
                if (collection || !(selectedMetrics & MetricBit(metric))) continue;
                auto item = TargetJson(row);
                item["completed"] = completed;
                item["progress_metric"] = static_cast<unsigned>(metric);
                rows.push_back(std::move(item));
            }
            if (collection || selectedMetrics) result["details"] = {{"items", std::move(rows)}};
            if (ready) for (std::size_t i{}; i < counts.size(); ++i) {
                result["area_overview"]["metrics"][MetricKey(routeMetrics[i])] = {{"count", counts[i].done}, {"total", counts[i].total}};
            }
        }
        return result;
    }
    void Claim(Access& a) {
        auto* store = a.StaticCall(kStore, "GetStore"); auto* info = a.Call(store, "GetExploreInfo", {a.Box<std::int32_t>(a.Scene())});
        if (info && a.Int(a.Get(info, "lv")) > static_cast<int>(a.Items(a.Get(info, "rewards")).size()))
            a.Call(store, "ReqWorldExploreReward", {a.Box<std::int32_t>(a.Scene()), nullptr});
    }
private:
    static constexpr auto kStore = "Lens.Gameplay.UI.worldExplore.WorldExploreStore";
    struct Entry { int id{}, area{}, category{}; std::string name; ProgressMetric metric{}; std::optional<int> total, areaTotal; };
    struct Detail { int id{}, area{}, entry{}, teleport{}, playable{}; std::string name, tag, kind; ProgressMetric metric{}; bool simple{}; int pet{}; };
    struct Config { int scene{}, map{}; unsigned revision{}; std::vector<Entry> entries; std::vector<Detail> details; Json areas = Json::array(), groups = Json::array(); };
    struct Progress { std::optional<int> count; std::optional<bool> complete; };
    struct Stat { std::optional<int> count{0}, total{0}; };
    std::string T(const char* key, const char* english) const { return text_->Text(key, english); }
    static Json Nullable(Access& a, Object* value) { return value ? Json(a.Number(value)) : Json(nullptr); }
    static int AreaScene(int id) { return id >= 100001 && id <= 100005 ? 100 : id >= 101001 && id <= 101004 ? 101 : 0; }
    static std::string AreaName(Access& a, Object* areas, int scene, int area) {
        auto* row = a.Call(areas, "getTplById", {a.Box<std::int32_t>(area)});
        return row && a.Int(a.Call(areas, "getSceneId", {row})) == scene ? a.Text(a.Call(areas, "getName", {row})) : std::string{};
    }
    static int CatalogArea(Access& a, Object* areas, int scene, int area) {
        for (int level{}; level < 5 && area > 0; ++level) {
            if (AreaScene(area) == scene) return area;
            auto* row = a.Call(areas, "getTplById", {a.Box<std::int32_t>(area)});
            if (!row || a.Int(a.Call(areas, "getSceneId", {row})) != scene) return 0;
            area = a.Int(a.Get(row, "mainArea"));
        }
        return 0;
    }
    static bool InArea(Access& a, Object* areas, int scene, Object* values, int expected) {
        for (const int id : a.Ints(values)) if (id == expected || CatalogArea(a, areas, scene, id) == expected) return true;
        return false;
    }
    static int By(Access& a, Object* module, std::string_view method, Object* row, std::string_view field) {
        return a.Get(module, method) ? a.Int(a.Call(module, method, {row})) : a.Int(a.Get(row, field));
    }
    static ProgressMetric Metric(int type) {
        switch (type) { case 1: case 6: return ProgressMetric::Waypoints; case 2: return ProgressMetric::Facilities;
            case 3: case 8: return ProgressMetric::StrongEnemies; case 4: return ProgressMetric::PhotoSpots;
            case 5: case 9: return ProgressMetric::Starlinks; default: return ProgressMetric::None; }
    }
    static ProgressMetric ObjectMetric(int type) {
        switch (type) { case 18: case 161: case 162: return ProgressMetric::Puzzles; case 101: return ProgressMetric::Challenges;
            case 163: return ProgressMetric::Umi; case 37: return ProgressMetric::StarOculi; default: return ProgressMetric::None; }
    }
    std::string EntryName(Access& a, Object* game, Object* row, ProgressMetric metric, std::string fallback) {
        if (metric != ProgressMetric::Starlinks && metric != ProgressMetric::StrongEnemies) return fallback;
        const auto raw = a.Get(row, "kibo"); const auto ids = a.Ints(raw); int id = ids.empty() ? 0 : ids.front();
        const auto parts = a.Ints(a.Get(row, "condition"));
        if (!id && metric == ProgressMetric::StrongEnemies && parts.size() >= 5 && parts[0] == 12002) id = parts[4];
        if (!id && metric == ProgressMetric::Starlinks && parts.size() >= 3 && parts[0] == 12040) id = parts[2];
        if (id <= 0) return fallback;
        auto* nativeRow = a.Table(metric == ProgressMetric::Starlinks ? "TDPetTable" : "TDEnemyTable", id);
        const auto name = a.Name(nativeRow); if (!name.empty()) return name;
        if (metric == ProgressMetric::Starlinks) {
            auto* pets = a.Call(game, "getPetTpl"); auto* pet = a.Call(pets, "getTplById", {a.Box<std::int32_t>(id)});
            if (pet) return a.Text(a.Call(pets, "getName", {pet}), fallback);
        }
        return fallback;
    }
    Config Configuration(Access& a, Object* game, int scene, int map, unsigned revision) {
        Config result; result.scene = scene; result.map = map; result.revision = revision;
        auto* explore = a.Call(game, "getExploreTpl"); auto* world = a.Call(game, "getWorldMapTpl");
        auto* spawners = a.Call(game, "getWorldSpawnerTpl"); auto* buildings = a.Call(game, "getHomeCollectionWorldTpl");
        auto* domains = a.Call(game, "getDomainTpl"); auto* areas = a.Call(game, "getWorldAreaTpl");
        auto* filters = a.Get(a.Global("L_MapConst"), "mapExploreFilter");
        Require(filters, "Exploration filter catalogue is unavailable");
        const int spawnerFilter = a.Int(a.Get(filters, "spawner")), buildingFilter = a.Int(a.Get(filters, "collectionBuilding")), singleFilter = a.Int(a.Get(filters, "singleCount"));
        const auto rows = a.Items(a.Call(explore, "getExploreTplByMapId", {a.Box<std::int32_t>(map)}));
        std::set<int> photos, areaIds; std::set<std::tuple<ProgressMetric, std::string, int>> detailKeys;
        for (auto* row : rows) if (a.Int(a.Get(row, "exploreType")) == 4) {
            const auto parts = a.Ints(a.Get(row, "condition")); if (parts.size() >= 3 && parts[0] == 13059 && parts[1] == scene && parts[2] > 0) photos.insert(parts[2]);
        }
        std::map<std::pair<int, std::string>, int> bossExact; std::vector<std::tuple<int, std::string, int>> bosses;
        for (auto* row : WorldFilterMarks(a, scene)) {
            const int owner = a.Int(a.Get(row, "worldId")), type = a.Int(a.Get(row, "bossType"));
            if (owner != scene || (type != 1 && type != 2)) continue;
            const int id = a.Int(a.Get(row, "worldmapId")); const auto name = a.Name(row);
            if (id > 0 && !name.empty()) { bossExact[{type, name}] = id; bosses.emplace_back(type, name, id); }
        }
        const auto add = [&](Detail detail) { if (detail.id > 0 && detail.area > 0 && detail.metric != ProgressMetric::None && detailKeys.emplace(detail.metric, detail.kind, detail.id).second) result.details.push_back(std::move(detail)); };
        std::set<int> groupIds;
        for (auto* row : rows) {
            Entry entry; entry.id = a.Int(a.Call(explore, "getId", {row})); entry.category = a.Int(a.Call(explore, "getCategory", {row}));
            if (entry.id <= 0 || entry.category < 0 || entry.category > 4) continue;
            entry.area = a.Int(a.Get(row, "areaid")); if (entry.area > 0) areaIds.insert(entry.area);
            entry.name = a.Text(a.Call(explore, "getExploreName", {row})); if (entry.name.empty()) entry.name = std::to_string(entry.id);
            const int filter = a.Int(a.Call(explore, "getFiller", {row})), type = a.Int(a.Get(row, "exploreType"));
            entry.metric = Metric(type);
            const auto objectTypes = filter == spawnerFilter ? a.Ints(a.Call(explore, "getFillerSpawner", {row})) : std::vector<int>{};
            if (type == 7) for (const int object : objectTypes) {
                const auto key = ObjectMetric(object);
                if (key == ProgressMetric::None || (entry.metric != ProgressMetric::None && entry.metric != key)) { entry.metric = ProgressMetric::None; break; }
                entry.metric = key;
            }
            if (entry.metric != ProgressMetric::None && entry.metric != ProgressMetric::Facilities && type != 7) entry.areaTotal = 1;
            if (entry.area > 0 && type == 7 && entry.metric != ProgressMetric::None) entry.areaTotal = 0;
            if (entry.category == 4) entry.total = 1;
            else if (filter == spawnerFilter) {
                entry.total = 0;
                for (const int objectType : objectTypes) for (auto* spawner : a.Items(a.Call(spawners, "getAllTplByObjectType", {a.Box<std::int32_t>(objectType)}))) {
                    const int spawn = a.Int(a.Call(spawners, "getId", {spawner}));
                    for (auto* instance : a.Items(a.Call(world, "getAllTplBySpawnerId", {a.Box<std::int32_t>(scene), a.Box<std::int32_t>(spawn)}))) {
                        const int id = a.Int(a.Call(world, "getId", {instance})); int playable{}, playableType{};
                        bool skip{};
                        if (entry.metric == ProgressMetric::Challenges) {
                            auto* playables = a.Call(game, "getPlayableTpl"); playable = By(a, world, "getExpandId", instance, "expandId");
                            auto* config = a.Call(playables, "getTplById", {a.Box<std::int32_t>(playable)});
                            if (config) playableType = a.Int(a.Call(playables, "getType", {config}));
                            // The area panel counts types 28 and 29. Unconfigured objects and
                            // types 1 and 17 do not contribute to its challenge totals.
                            skip = !config || photos.contains(id) || playableType == 1 || playableType == 4 ||
                                playableType == 17 || playableType == 22 || playableType == 38 || playableType == 39;
                        }
                        auto* areaValues = a.Get(instance, "worldAreaIds"); auto* story = a.Get(instance, "isstory");
                        const bool matches = story && a.False(story) && InArea(a, areas, scene, areaValues, entry.area);
                        if (type == 7 && entry.metric != ProgressMetric::None && entry.area > 0 && !skip && matches) {
                            Detail detail{id, entry.area, entry.id, id, playable, entry.name, {}, entry.metric == ProgressMetric::Challenges ? "challenge" : "object", entry.metric};
                            if (entry.metric == ProgressMetric::Puzzles) {
                                auto* source = a.Table("TDWorldSpawnerTable", spawn); detail.name = a.Name(source);
                                if (detail.name.empty()) detail.name = PuzzleName(a, source, spawn);
                                detail.tag = detail.name;
                            } else if (entry.metric == ProgressMetric::Challenges) {
                                detail.tag = Challenge(playableType);
                                if (RequiresManualPlay(playableType)) {
                                    const std::string_view args[]{detail.tag, detail.name};
                                    detail.name = text_->Format("target.manual-challenge", "{0} (manual) - {1}", args);
                                }
                            }
                            add(std::move(detail));
                        }
                        ++*entry.total;
                        if (entry.areaTotal && type == 7 && !skip) {
                            if (!areaValues || !story) entry.areaTotal.reset(); else if (matches) ++*entry.areaTotal;
                        }
                    }
                }
            } else if (filter == buildingFilter) {
                entry.total = 0; const auto types = a.Ints(a.Call(explore, "getFillerSpawner", {row})); const int buildingType = types.empty() ? 0 : types.front();
                auto* byType = a.Call(buildings, "getAllTplByType");
                if (entry.metric == ProgressMetric::Facilities) {
                    const auto condition = a.Ints(a.Get(row, "condition")); std::vector<Object*> facilities;
                    if (condition.size() >= 4 && condition[0] == 13039) for (auto* bucket : a.Items(byType)) for (auto* item : a.Items(bucket))
                        if (By(a, buildings, "getAreaId", item, "areaID") == entry.area && By(a, buildings, "getCollectionType", item, "collectionType") == condition[3]) facilities.push_back(item);
                    if (!facilities.empty()) entry.areaTotal = static_cast<int>(facilities.size());
                    for (auto* facility : facilities) {
                        auto name = a.Text(a.Call(buildings, "getName", {facility}), entry.name); const auto local = a.Text(a.Call(buildings, "getLocalName", {facility}));
                        int teleport = a.Int(a.Call(buildings, "getWorldMapObjectUnfixed", {facility}));
                        if (teleport <= 0) for (auto* fixed : a.Items(a.Get(facility, "worldMapObjectFixed"))) { teleport = a.Int(a.Get(fixed, 2)); if (teleport > 0) break; }
                        add({a.Int(a.Get(facility, "id")), entry.area, entry.id, teleport, 0, local + name, name, facilities.size() == 1 ? "mission" : "facility", entry.metric});
                    }
                }
                for (auto* building : a.Items(a.Get(byType, buildingType))) {
                    const int domainId = a.Int(a.Call(buildings, "getDomainId", {building})); auto* domain = a.Call(domains, "getTplById", {a.Box<std::int32_t>(domainId)});
                    if (domain && a.Int(a.Call(domains, "getSceneId", {domain})) == scene) ++*entry.total;
                }
            } else if (filter == singleFilter) { const int count = a.Int(a.Call(explore, "getFillerCount", {row})); if (count > 0) entry.total = count; }
            if (entry.metric == ProgressMetric::Waypoints) {
                const auto parts = a.Ints(a.Get(row, "condition"));
                if (parts.size() >= 4 && parts[0] == 2500 && parts[2] == scene) add({parts[3], entry.area, entry.id, parts[3], 0, entry.name,
                    parts[1] == 26009 ? T("runtime.69", "Simple node") : T("runtime.70", "Star-vein node"), "waypoint", entry.metric, parts[1] == 26009});
            } else if (entry.metric == ProgressMetric::Starlinks || entry.metric == ProgressMetric::PhotoSpots || entry.metric == ProgressMetric::StrongEnemies) {
                const auto name = EntryName(a, game, row, entry.metric, entry.name); std::string tag; int teleport{};
                if (entry.metric == ProgressMetric::StrongEnemies) {
                    const int bossType = type == 8 ? 2 : 1; tag = type == 8 ? T("runtime.71", "Elite") : T("runtime.72", "Boss");
                    if (const auto exact = bossExact.find({bossType, name}); exact != bossExact.end()) teleport = exact->second;
                    else for (const auto& [kind, label, id] : bosses) if (kind == bossType && (label.find(name) != label.npos || name.find(label) != name.npos)) { teleport = id; break; }
                } else if (entry.metric == ProgressMetric::PhotoSpots) {
                    const auto parts = a.Ints(a.Get(row, "condition")); if (parts.size() >= 3 && parts[0] == 13059 && parts[1] == scene) teleport = parts[2];
                } else if (type == 9) tag = T("runtime.73", "Special kibo");
                Detail detail{entry.id, entry.area, entry.id, teleport, 0, name, tag, "mission", entry.metric};
                // The kibo species id: the guide borrows a live monster's position by this id.
                if (entry.metric == ProgressMetric::Starlinks) {
                    const auto kibos = a.Ints(a.Get(row, "kibo"));
                    if (!kibos.empty()) detail.pet = kibos.front();
                    if (!detail.pet) {
                        const auto parts = a.Ints(a.Get(row, "condition"));
                        if (parts.size() >= 3 && parts[0] == 12040) detail.pet = parts[2];
                    }
                }
                add(std::move(detail));
            }
            if (entry.category > 0) groupIds.insert(entry.category);
            result.entries.push_back(std::move(entry));
        }
        for (const int area : areaIds) result.areas.push_back({{"id", area}, {"name", AreaName(a, areas, scene, area)}});
        for (const int group : groupIds) {
            constexpr const char* keys[]{"", "runtime.44", "runtime.45", "runtime.46", "runtime.47"};
            constexpr const char* names[]{"", "Star-vein nodes and facilities", "Regional playables", "Regional observations", "Viewpoints"};
            result.groups.push_back({{"id", group}, {"name", T(keys[group], names[group])}});
        }
        std::sort(result.details.begin(), result.details.end(), [](const Detail& a, const Detail& b) { return std::pair{a.area, a.id} < std::pair{b.area, b.id}; });
        std::map<int,int> photoCount, photoIndex;
        for (const auto& detail : result.details) if (detail.metric == ProgressMetric::PhotoSpots) ++photoCount[detail.area];
        for (auto& detail : result.details) if (detail.metric == ProgressMetric::PhotoSpots && photoCount[detail.area] > 1) detail.name += " #" + std::to_string(++photoIndex[detail.area]);
        return result;
    }
    std::string Challenge(int type) const {
        if (type == 2) return T("runtime.51", "Mount challenge");
        if (type == 18) return T("challenge.taiko", "Taiko");
        if (type == 19) return T("challenge.bowling", "Bowling");
        if (type == 5 || type == 24 || type == 26 || type == 41) return T("runtime.52", "Transformation challenge");
        if (type == 27 || type == 32) return T("runtime.53", "Tracking challenge");
        if (type <= 0) return T("runtime.68", "Exploration challenge");
        const auto number = std::to_string(type); const std::string_view args[]{number};
        return text_->Format("runtime.playable-type", "Playable #{0}", args);
    }
    std::string PuzzleName(Access& a, Object* row, int spawner) const {
        if (spawner == 999006) return T("runtime.54","Leaf pile");
        const int type = a.Int(a.Get(row,"objectType")), element = a.Int(a.Get(row,"scanEleType"));
        const auto base = type == 18 ? T("runtime.27","Puzzle chest") : type == 161 ? T("runtime.29","Element puzzle") : type == 162 ? T("runtime.64","Spirit puzzle") : T("runtime.65","Kibo puzzle");
        if (element < 1 || element > 9) return base;
        constexpr const char* names[]{"Fire","Wind","Earth","Wood","Ice","Water","Lightning","Light","Dark"};
        const auto elementName = T(("runtime." + std::to_string(element + 54)).c_str(),names[element-1]);
        const std::string_view args[]{elementName,base};
        return text_->Format("runtime.element-puzzle", "{0} element {1}", args);
    }
    static Progress ReadProgress(Access& a, Object* store, const Entry& entry) {
        auto* mission = a.Call(store, "GetMissionInfoById", {a.Box<std::int32_t>(entry.id)});
        if (!mission) return {0, false};
        auto* rawCount = a.Get(mission, "num"); auto* rawComplete = a.Get(mission, "complete");
        const std::optional<bool> complete = rawComplete ? std::optional<bool>(a.Boolean(rawComplete)) : std::optional<bool>{};
        int count = rawCount ? a.Int(rawCount) : complete.value_or(false) ? 1 : 0;
        if (entry.category == 4 && complete) count = *complete ? 1 : 0;
        Progress result; if (count >= 0) result.count = count;
        result.complete = entry.areaTotal == 1 ? std::optional<bool>(complete.value_or(false) || count > 0) : complete ? complete : std::optional<bool>(count > 0);
        return result;
    }
    static void Add(std::map<std::string, Stat>& overview, const Entry& entry, const Progress& progress) {
        if (entry.metric == ProgressMetric::None) return;
        auto& stat = overview[MetricKey(entry.metric)]; auto count = progress.count; auto total = entry.areaTotal;
        if (entry.areaTotal == 1) count = progress.complete.value_or(false) || count.value_or(0) > 0 ? 1 : 0;
        if (count && total && *count > *total) total = count;
        if (stat.count && count) *stat.count += *count; else stat.count.reset();
        if (stat.total && total) *stat.total += *total; else stat.total.reset();
    }
    Json Details(Access& a, const Config& config, const std::map<int, Progress>& missions, int scene, MetricMask metrics) {
        Json rows = Json::array();
        const bool waypoints = (metrics & MetricBit(ProgressMetric::Waypoints)) != 0;
        std::map<int,std::string> markNames;
        const auto unlocks = waypoints ? TransferUnlocks(a, scene, &markNames) : std::map<int,bool>{};
        ChallengeProgress challenges;
        for (const auto& detail : config.details) {
            if (!(metrics & MetricBit(detail.metric))) continue;
            const auto mission = missions.find(detail.entry); const Progress progress = mission == missions.end() ? Progress{} : mission->second;
            std::optional<bool> complete;
            if (detail.kind == "waypoint") {
                if (const auto found = unlocks.find(detail.id); found != unlocks.end())
                    complete = found->second && (!detail.simple || progress.complete.value_or(true));
                else if (progress.complete.value_or(false)) complete = true;
                else complete = Complete(a, detail.id);
            } else if (detail.kind == "challenge") {
                complete = challenges.Read(a, detail.playable, true);
            }
            if (!complete && (detail.kind == "object" || detail.kind == "challenge")) complete = progress.complete.value_or(false) || Complete(a, detail.id);
            else if (!complete && detail.kind == "facility") {
                if (progress.complete.value_or(false)) complete = true;
                else if (progress.count == 0) complete = false;
                else if (detail.teleport > 0) complete = Complete(a, detail.teleport);
            } else if (!complete && detail.kind == "mission") complete = progress.complete;
            const auto label = detail.metric == ProgressMetric::Waypoints ? markNames.find(detail.id) : markNames.end();
            Json row{{"id", detail.id}, {"progress_metric", static_cast<unsigned>(detail.metric)}, {"area_id", detail.area},
                {"name", label != markNames.end() && !label->second.empty() ? label->second : detail.name}, {"tag", detail.tag},
                {"completed", complete ? Json(*complete) : Json(nullptr)}, {"teleport_id", detail.teleport > 0 ? Json(detail.teleport) : Json(nullptr)},
                {"play_id", detail.playable > 0 ? Json(detail.playable) : Json(nullptr)}, {"pet", detail.pet}};
            Vec3 point{};
            if (detail.teleport > 0 && Position(a, scene, detail.teleport, point)) {
                row["x"] = point.x; row["y"] = point.y; row["z"] = point.z; row["active"] = Active(a, detail.teleport);
            }
            rows.push_back(std::move(row));
        }
        return rows;
    }
    cabbird::sdk::Localizer* text_{};
    std::map<int, Config> cache_;
};
} // namespace exploration
