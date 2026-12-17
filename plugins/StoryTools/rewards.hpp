#pragma once
#include "game_values.hpp"
#include <functional>
#include <set>

// Reward predicates are the recovered Kibo rules, implemented in C++.
namespace story_extension::rewards {
using Object = game::Object;
struct Result { unsigned requests{}, unavailable{}; std::vector<std::string> errors; };
class Claims final {
public:
    explicit Claims(game::Values& values) : v(values) {}
    Result Run(std::uint32_t mask) {
        for (unsigned i{}; i < 17; ++i) if (mask & (1U << i)) {
            try { Category(i); } catch (const std::exception& error) { ++result.unavailable; result.errors.push_back(std::string(names[i]) + ": " + error.what()); }
        }
        return std::move(result);
    }
private:
    game::Values& v;
    Result result;
    static constexpr const char* names[]{"mail", "catalog", "daily", "messages", "achievements", "exploration", "duel", "reading", "first-clear", "affinity", "entrust", "share", "events", "celebration", "rank", "free-packs", "tower"};
    template<class F> void Each(F action) { try { action(); } catch (const std::exception& error) { result.errors.emplace_back(error.what()); } }
    Object* B(bool x) { return v.Box(x); } Object* I(int x) { return v.Box<std::int32_t>(x); }
    int N(Object* o, std::string_view key, int fallback = 0) { return v.Int(v.Get(o, key), fallback); }
    bool Yes(Object* o, std::string_view key) { return v.Bool(v.Get(o, key)); }
    bool No(Object* o, std::string_view key) { auto* value = v.Get(o, key); return value && !v.Bool(value); }
    bool Has(Object* o, std::string_view name, std::size_t count = 0) { return v.Has(o, name, count); }
    void Request(Object* store, std::string_view method, std::initializer_list<Object*> args = {}) { v.Call(store, method, args); ++result.requests; }
    Object* Template(std::string_view method) { return v.Call(v.NeedGlobal("L_GameTpl"), method); }
    void Send(std::string_view code, Object* payload) {
        auto* id = v.Get(v.NeedGlobal("MsgGenCode"), code); game::n::Require(id != nullptr, "Reward protocol is unavailable: " + std::string(code));
        Request(v.NeedGlobal("L_Net"), "sendMessage", {id, payload});
    }
    void Category(unsigned id) {
        switch (id) {
        case 0: Mail(); break; case 1: Catalog(); break; case 2: Daily(); break; case 3: Messages(); break;
        case 4: Achievements(); break; case 5: Exploration(); break; case 6: Duel(); break; case 7: Reading(); break;
        case 8: FirstClear(); break; case 9: Affinity(); break; case 10: Entrust(); break; case 11: Share(); break;
        case 12: Events(); break; case 13: Celebration(); break; case 14: Rank(); break; case 15: FreePacks(); break; case 16: Tower(); break;
        default: throw std::runtime_error("Unknown reward category");
        }
    }
    void Mail() {
        auto* store = v.NeedGlobal("L_MailStore");
        for (auto* item : v.Items(v.Call(store, "getAllMailInfo"))) if (v.Id(v.Get(item, "guid")) && !Yes(item, "fetch")) {
            Request(store, "req_changeCSProtoFetchMail", {v.Table({{"u64", v.Box<std::uint64_t>(0)}})}); break;
        }
    }
    void Catalog() { auto* store = v.NeedGlobal("L_CatalogStore"); if (v.Bool(v.Call(store, "checkCanGetReward"))) Request(store, "tryGetReward"); }
    void Daily() {
        auto* store = v.NeedGlobal("L_ActivityTaskStore"); std::vector<Object*> ids;
        for (auto* item : v.Items(v.Path(store, {"data", "activityTaskList"}))) if (N(item, "finishState") == 1 && v.Get(item, "taskId")) ids.push_back(v.Get(item, "taskId"));
        if (!ids.empty()) Request(store, "req_getActivityItemReward", {v.List(ids)});
        for (int index = 1; index <= 2; ++index) Each([&] {
            for (auto* reward : v.Items(v.Call(store, "getActivityRewardListByIndex", {I(index)}))) if (N(reward, "canReward") == 1 && No(reward, "isFinish")) {
                Request(store, "req_getActivityTaskReward", {I(index)}); break;
            }
        });
    }
    void Messages() {
        auto* unlock = v.Store("Lens.Gameplay.UI.SystemUnlockStore");
        std::int32_t system = 60;
        const auto* query = v.r.Method("Lens.Gameplay.UI.SystemUnlockStore", "GetOnlySystemUnlock", "System.Boolean", {"System.Int32"});
        game::n::Require(v.r.Value<bool>(v.r.Invoke(query, unlock, {&system})), "Message system is locked");
        auto* store = v.NeedGlobal("L_PamiTalkStore"); auto* manager = v.NeedGlobal("L_PamiTalkManager");
        auto* texts = Template("getPamiLetterTextTpl"); auto* replies = Template("getPamiLetterReplyTpl");
        const auto sendType = v.Get(v.Get(manager, "pamiTalkTextType"), "Send");
        for (auto* letter : v.Items(v.Call(store, "getPamiLetterMap"))) Each([&] {
            auto* mail = v.Get(letter, "mail_id"); if (!mail) return;
            if (!Yes(letter, "latest_read") && Has(store, "req_pamiTalkReadMail", 1)) Request(store, "req_pamiTalkReadMail", {mail});
            const auto sequence = v.Sequence(v.Get(letter, "letterSequnce"));
            for (auto* talk : sequence) if (v.Int(v.Get(talk, "textType")) == v.Int(sendType)) {
                auto* textId = v.Get(talk, "letterTextId"); auto* config = v.Call(texts, "getTplById", {textId});
                if (config && !v.Items(v.Call(texts, "getReward", {config})).empty() && !v.Bool(v.Call(manager, "isLetterRewardGot", {mail, textId})))
                    Request(store, "req_pamiTalkGetReward", {mail, textId});
            }
            if (sequence.empty() || !v.Bool(v.Call(manager, "isLetterNotReplyed", {letter}))) return;
            auto* textId = v.Get(sequence.back(), "letterTextId"); auto* config = v.Call(texts, "getTplById", {textId});
            auto* team = config ? v.Call(texts, "getTeamId", {config}) : nullptr; if (!team) return;
            for (auto* row : v.Items(v.Get(replies, "data"))) if (v.Id(v.Call(replies, "getTeamId", {row})) == v.Id(team)) {
                auto* reply = v.Call(replies, "getId", {row}); if (reply) { Request(store, "req_chooseReply", {textId, reply}); break; }
            }
        });
    }
    void Achievements() {
        auto output = v.Lua().Call(v.Global("require"), {v.r.String("ui.store.achievement.achievementUtil")});
        game::n::Require(!output.empty() && output[0], "Achievement utility is unavailable"); auto* store = output[0];
        for (auto* item : v.Items(v.Function(store, "getAchievementList"))) if (v.Get(item, "guid") && !Yes(item, "isReward") && v.Number(v.Get(item, "finishTime")) > 0) {
            v.Function(store, "req_collectAchievementReward", {v.Get(item, "guid")}); ++result.requests;
        }
        Each([&] {
            auto* groups = Template("getAchievementGroupTpl");
            for (auto* key : v.Keys(v.Get(groups, "data"))) {
                const int id = v.Int(key); if (id <= 0) continue;
                const auto counts = v.Results(store, "getFinishCountOfGroup", {I(id)}, true);
                if (counts.size() >= 2 && v.Int(counts[1]) > 0 && v.Int(counts[0]) == v.Int(counts[1]) && !v.Bool(v.Function(store, "isAchievementRewardCollect", {I(id)}))) {
                    v.Function(store, "req_collectAchievementGroupReward", {I(id)}); ++result.requests;
                }
            }
        });
        Each([&] {
            const auto points = v.Int(v.Function(store, "getCurPoint")); std::set<int> got;
            for (auto* value : v.Items(v.Function(store, "getHasGetPointRewardList"))) got.insert(v.Int(value));
            int index{};
            for (auto* reward : v.Sequence(v.Function(store, "getAchievementFirstRewardList"))) {
                const int need = N(reward, "point", N(reward, "needPoint")); const int id = N(reward, "id", index + 1);
                if (need > 0 && points >= need && !got.contains(id) && !got.contains(index)) { v.Function(store, "req_getAchievementPointRewaed", {I(index)}); ++result.requests; }
                ++index;
            }
        });
    }
    void Exploration() {
        auto* store = v.Global("L_WorldExploreStore"); const bool managed = !store;
        if (!store) store = v.Static("Lens.Gameplay.UI.worldExplore.WorldExploreStore", "GetStore");
        // The Lua city table can have no enumerable keys even when the managed
        // store has progress. Use the same level and claimed list as ExplorationTools.
        if (managed && Has(store, "GetExploreAllInfo")) {
            for (auto* info : v.Items(v.Call(store, "GetExploreAllInfo"))) Each([&] {
                const int scene = N(info, "mapId"), level = N(info, "lv");
                if (scene <= 0 || level <= 0) return;
                auto* claimed = v.Get(info, "rewards");
                if (claimed && v.Items(claimed).size() < static_cast<std::size_t>(level))
                    Request(store, "ReqWorldExploreReward", {I(scene), nullptr});
            });
            return;
        }
        auto* levels = Template("getExploreLevelTpl"); auto* cities = Template("getWorldCityTpl");
        for (auto* key : v.Keys(v.Get(cities, "data"))) Each([&] {
            const int scene = v.Int(key); if (scene <= 0) return;
            auto* info = v.Call(store, managed ? "GetExploreInfo" : "getExploreInfo", {I(scene)}); const int level = N(info, "lv"); if (level <= 0) return;
            for (auto* reward : v.Items(v.Call(levels, "getExploreRewardTplByMapId", {I(scene)}))) {
                const int rewardLevel = v.Int(v.Call(levels, "getLv", {reward})); const int id = v.Int(v.Call(levels, "getId", {reward}));
                if (id <= 0 || level < rewardLevel) continue;
                if (Has(levels, "getReward", 1) && v.Items(v.Call(levels, "getReward", {reward})).empty()) continue;
                if (v.Bool(v.Call(store, managed ? "GetExploreGotId" : "getExploreGotId", {I(id), I(scene)}))) continue;
                if (managed) Request(store, "ReqWorldExploreReward", {I(scene), nullptr});
                else Request(store, "req_worldExploreReward", {I(scene)});
                break;
            }
        });
    }
    void Duel() {
        auto* store = v.NeedGlobal("L_PetDuelStore"); auto* areas = v.Path(store, {"data", "petDuelAreaInfo"});
        for (auto* key : v.Keys(areas)) { auto* area = v.Index(areas, key); if (!Has(area, "getCompleteLvls")) continue;
            for (auto* level : v.Items(v.Call(area, "getCompleteLvls"))) Request(store, "req_CSProtoKiboDuelGetAreaRearwd", {key, level}); }
    }
    void Reading() {
        auto* store = v.Static("Lens.Gameplay.UI.LibraryBookStore", "GetStore"); auto* series = Template("getLibrarySeriesTpl");
        for (auto* key : v.Keys(v.Get(series, "data"))) { const int id = v.Int(key); if (id > 0 && v.Bool(v.Call(store, "IsSeriesContainNew", {I(id)}))) Request(store, "ReqBookReadBySeriesId", {I(id)}); }
    }
    void FirstClear() {
        auto* manager = v.Static("Lens.Gameplay.Modules.Azur.AzurWorld", "get_BossFirstChestMgr");
        for (int id = 1; id <= 64; ++id) Each([&] { auto* chest = v.Call(manager, "GetChestData", {I(id)}); if (chest && !Yes(chest, "isReceived") && v.Bool(v.Call(chest, "ShouldShow"))) Send("CSProtoWorldBossChestGetReq", v.Table({{"u32", I(id)}})); });
    }
    void Affinity() {
        auto* heroes = v.NeedGlobal("L_HeroStore"); auto* store = v.NeedGlobal("L_FavorabilityStore");
        auto* all = v.Call(heroes, "getAllHero");
        for (auto* key : v.Keys(all)) Each([&] {
            auto* hero = v.Index(all, key); if (v.Items(v.Call(heroes, "getHeroStoreFavorRewards", {hero})).empty()) return;
            auto* id = Has(heroes, "getHeroGuid", 1) ? v.Call(heroes, "getHeroGuid", {hero}) : v.Get(hero, "guid");
            if (!id) id = key; if (v.Id(id)) Request(store, "req_getFavorabilityReward", {id});
        });
    }
    void Entrust() {
        Object* store = v.Global("L_EntrustStore"); if (!store) { auto* cls = v.NeedGlobal("C_EntrustStore"); store = v.Function(cls, "GetStore"); }
        auto* types = v.Path(v.NeedGlobal("L_Const"), {"EntrustTypeEnum"});
        auto* duel = v.Get(types, "PetDuel"); auto* area = v.Get(types, "AreaEntrust"); game::n::Require(duel && area, "Entrust categories are unavailable");
        const auto claim = [&](Object* type, int difficulty) { auto* stars = v.Call(store, "getEntrustStarNumByDifficulty", {type, I(difficulty)}); auto* ids = v.Call(store, "getCanReceiveRewardIdList", {type, stars, I(difficulty)}); if (!v.Items(ids).empty()) Request(store, "req_getEntrustReward", {ids}); };
        Each([&] { claim(duel, 0); }); for (int difficulty{}; difficulty <= 4; ++difficulty) Each([&] { claim(area, difficulty); });
    }
    void Share() {
        auto* store = v.NeedGlobal("L_GameEventStore");
        if (Has(store, "checkHasGetFirstShareReward", 1) && Has(store, "req_CSProtoShareFirstReward", 1)) Each([&] {
            auto* config = Template("getShareRewardTpl"); std::set<int> types;
            for (auto* row : v.Items(v.Get(config, "data"))) { const int type = Has(config, "getRewardType", 1) ? v.Int(v.Call(config, "getRewardType", {row})) : N(row, "rewardType"); if (type > 0) types.insert(type); }
            for (auto type : types) if (!v.Bool(v.Call(store, "checkHasGetFirstShareReward", {I(type)}))) Request(store, "req_CSProtoShareFirstReward", {I(type)});
        });
        if (!Has(store, "getAllGameEventDatas") || !Has(store, "req_CSProtoActivityRewardAppShare", 1)) return;
        auto* events = v.Call(store, "getAllGameEventDatas");
        for (auto* key : v.Keys(events)) Each([&] { auto* data = v.Index(events, key); auto* event = v.Call(data, "getGameEvent"); if (Has(event, "CheckHasGetShareReward") && !v.Bool(v.Call(event, "CheckHasGetShareReward"))) { const int id = v.Int(key, N(event, "activityId")); if (id > 0) Request(store, "req_CSProtoActivityRewardAppShare", {I(id)}); } });
    }
    void Events() {
        auto* store = v.NeedGlobal("L_GameEventStore"); auto* events = v.Call(store, "getAllGameEventDatas");
        auto* finished = v.Path(v.NeedGlobal("L_Const"), {"ActivityRewardState", "ARS_FINISH"}); game::n::Require(finished != nullptr, "Activity reward state is unavailable");
        for (auto* key : v.Keys(events)) Each([&] {
            auto* event = v.Call(v.Index(events, key), "getGameEvent"); if (!event) return;
            if (Has(event, "checkIfCanReceiveReward") && v.Bool(v.Call(event, "checkIfCanReceiveReward"))) {
                if (Has(event, "req_activityDailySign")) Request(event, "req_activityDailySign"); else if (Has(event, "req_signIn")) Request(event, "req_signIn");
            }
            if (!Has(event, "getActivityRewards") || !Has(store, "req_CsProtoActivityReward", 2)) return;
            std::vector<Object*> ids; for (auto* reward : v.Items(v.Call(event, "getActivityRewards"))) if (N(reward, "reward_state") == v.Int(finished) && v.Get(reward, "id")) ids.push_back(v.Get(reward, "id"));
            const int id = v.Int(key); if (id > 0 && !ids.empty()) Request(store, "req_CsProtoActivityReward", {I(id), v.List(ids)});
        });
    }
    void Celebration() {
        auto* store = v.Static("Lens.Gameplay.UI.NDaysActivityStore", "GetInstance");
        if (v.Int(v.Call(store, "GetTotalState")) == 1) Request(store, "ReqTotalReward");
        for (auto* group : v.Items(v.Call(store, "GetDayIds"))) for (auto* target : v.Items(v.Call(store, "GetTargetByGroup", {group}))) if (v.Int(v.Call(store, "GetTargetStateByTargetId", {target})) == 1) Request(store, "ReqNDayReward", {I(1), target});
        for (auto* reward : v.Items(v.Call(store, "GetRewardIds"))) if (v.Int(v.Call(store, "GetRewardStateByRewardId", {reward})) == 1) Request(store, "ReqNDayReward", {I(2), reward});
    }
    void Rank() {
        auto* heroes = v.NeedGlobal("L_HeroStore");
        auto* config = v.Static("Azur.Gameplay.Table.TDTalentRankRewardTable", "GetInstance", {B(false)});
        game::n::Require(config && N(config, "count") > 0, "Rank reward configuration is unavailable");
        std::vector<int> levels; auto* iterator = v.Call(config, "GetKeysEnumerator"); int count{};
        try { while (v.Bool(v.Call(iterator, "MoveNext"))) { const int id = v.Int(v.Get(iterator, "Current")); auto* row = v.Static("Azur.Gameplay.Table.TDTalentRankRewardTable", "GetData", {I(id), B(false)}); game::n::Require(row && N(row, "id") == id, "Rank reward row mismatch"); const int level = N(row, "level"); if (level > 0) levels.push_back(level); ++count; } }
        catch (...) { try { v.Call(iterator, "Dispose"); } catch (...) {} throw; }
        v.Call(iterator, "Dispose"); game::n::Require(count == N(config, "count"), "Rank reward enumeration is incomplete");
        for (auto* hero : v.Items(v.Call(heroes, "getAllNormalHero"))) Each([&] {
            auto* id = v.Call(heroes, "getHeroGuid", {hero}); const int rank = v.Int(v.Call(heroes, "getHeroRank", {hero})); if (!v.Id(id) || rank <= 0) return;
            for (int level : levels) if (rank >= level && !v.Bool(v.Call(heroes, "IsRankRewardGetted", {hero, I(level)}))) {
                if (Has(heroes, "req_heroRankReward", 2)) Request(heroes, "req_heroRankReward", {id, I(0)});
                else Send("CSProtoHeroRankReward", v.Table({{"hero_id", id}, {"rank_id", I(0)}})); break;
            }
        });
    }
    void FreePacks() {
        auto* store = v.NeedGlobal("L_MoneyShopStore"); auto* shops = Template("getMoneyShopTpl"); auto* goods = Template("getGoodsPurchaseTpl");
        game::n::Require(Has(goods, "getIsCashGoods", 1) && Has(goods, "getCostId", 1), "Free-pack cost metadata is unavailable");
        for (auto* key : v.Keys(v.Get(shops, "data"))) Each([&] {
            const int shop = v.Int(key);
            for (auto* slot : v.Items(v.Call(store, "getShopList", {I(shop)}))) {
                auto* id = v.Get(slot, "goodsId"); auto* slotId = v.Get(slot, "slotId"); if (!id || !slotId) continue;
                auto* info = v.Call(store, "getGoodsInfo", {id}); auto* config = v.Call(goods, "getTplById", {id});
                if (!info || !config || Yes(info, "isSoldOut") || (v.Number(v.Get(info, "deadTime")) > 0 && Yes(info, "isExpired"))) continue;
                auto* cash = v.Call(goods, "getIsCashGoods", {config}); auto* cost = v.Call(goods, "getCostId", {config}); auto* price = v.Get(info, "currency");
                if (cash && !v.Bool(cash) && price && v.Number(price) == 0 && cost && v.Items(cost).empty()) Request(store, "req_buyMoneyShopGoods", {I(shop), slotId, I(1)});
            }
        });
    }
    void Tower() {
        auto* store = v.NeedGlobal("L_TowerStore");
        for (auto* reward : v.Items(v.Call(store, "getTowerScoreRewards"))) if (Yes(reward, "canGet") && !Yes(reward, "isGot") && v.Get(reward, "id")) Request(store, "req_CSProtoTowerScoreReward", {v.Get(reward, "id")});
    }
};
} // namespace story_extension::rewards
