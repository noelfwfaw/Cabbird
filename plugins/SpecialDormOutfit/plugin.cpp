// SpecialDormOutfit: explicitly selected special dorm looks, never ordinary pajamas.
#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "display_retarget.hpp"
#include "mesh_partitions.hpp"
#include "opacity_support.hpp"
#include "skin_tone_support.hpp"
#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include "ui_mailbox.hpp"
#include <cstdio>
namespace {
using namespace cabbird::plugins;using namespace cabbird::plugins::automation;
using cabbird::plugins::native::Object;using cabbird::sdk::Ok;using cabbird::sdk::Localizer;using Clock=std::chrono::steady_clock;
constexpr auto kWorld="Lens.Gameplay.Modules.Azur.AzurWorld";constexpr auto kTable="Azur.Gameplay.Table.";
struct LookSettings{bool enabled{},skinTone{true};std::array<float,4> opacity{100,100,100,100};};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(LookSettings,enabled,skinTone,opacity)
struct Settings{bool enabled{true},interfaceModels{true},inertiaEnabled{true};std::map<std::string,LookSettings> looks;};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings,enabled,interfaceModels,inertiaEnabled,looks)
struct Outfit{std::string key;int hero{},unit{},item{};std::vector<int> groups;};
struct ProfileJob {int unit{};std::filesystem::path garment,partition,skin;std::atomic<int> phase{};special_dorm::GarmentProfile garmentData;special_dorm::PartitionProfile partitionData;special_dorm::SkinProfile skinData;std::string error;};
struct InterfaceSource {special_dorm::ManagedRef object;special_dorm::RetargetSpec spec;special_dorm::ManagedRef owner,visibility;};
struct HeroRow{int hero{},worldUnit{},dormUnit{};};
struct DormLook {
 int hero{}, item{};
 std::string key, character, name;
 bool owned{};
};
struct DormCatalog {
 std::vector<DormLook> looks;
 bool synced{};
};
struct UiLabels {
 std::string enabled,tone;
 std::array<std::string,4> opacity;
};
struct UiEdits {
 Settings requested, activated;
 std::uint64_t revision{},applyRevision{};
};
struct UiStatus {std::array<char,4096> error{},detail{};};
struct Context{
 explicit Context(const CabbirdHostApiV1* host):text(host){}Localizer text;ConfigStore config;
 special_dorm::UiMailbox<DormCatalog> catalog;
 std::vector<Outfit> outfits;special_dorm::DisplayRetarget retarget;special_dorm::MeshPartitions partitions;special_dorm::OpacitySupport opacity;
 std::map<int,std::unique_ptr<special_dorm::SkinToneSupport>> skins;std::map<int,std::unique_ptr<ProfileJob>> profiles;native::Cache metadata;
 special_dorm::ManagedRef localPlayer;std::vector<InterfaceSource> interfaces;Clock::time_point nextInterfaceScan{};const CabbirdSchedulerServiceV1* scheduler{};
 const CabbirdCoreServiceV1* core{};const CabbirdIl2CppServiceV2* il2cpp{};const CabbirdUnityPlayerServiceV1* player{};const CabbirdWindowServiceV1* windows{};const CabbirdGameLifecycleServiceV1* lifecycle{};
 CabbirdGenerationHandleV1 window{},cleanup{};std::atomic_bool running{},armed{},dirty{},rebuild{},appearanceDirty{};
 // settings / labels / expansion belong to Render; requested / applied belong to Game.
 Settings settings,requested,applied;
 std::map<std::string,UiLabels> labels;
 std::set<std::string> expanded;
 std::array<std::string,2> globalTitles,troubleshootingTitles;
 std::string troubleshootingText;
 bool troubleshootingExpanded{};
 std::array<std::string,4> globalLabels;
 bool globalExpanded{true};
 special_dorm::UiMailbox<UiEdits> edits;
 Settings activation;
 special_dorm::UiMailbox<UiStatus> status;
 std::uint64_t uiRevision{},uiApplyRevision{},processedRevision{},processedApplyRevision{};
 std::string error,detail,ownershipLog;Clock::time_point next{};
};
void Log(Context& c, std::uint32_t level, const std::string& message);
Object* Call(special_dorm::Runtime& r, Object* object, const char* method, const char* result,
             std::initializer_list<std::string_view> parameters = {}, std::initializer_list<void*> args = {}) {
    native::Require(object != nullptr, std::string(method) + " receiver is unavailable");
    return r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(object), method, result, parameters), object, args);
}
Object* Row(special_dorm::Runtime& r, const std::string& table, std::int32_t id) {
    if (id <= 0) return nullptr;
    bool errors{};
    auto* row = r.Invoke(r.Method(kTable + table + "Table", "GetData", kTable + table, {"System.Int32", "System.Boolean"}, true),
        nullptr, {&id, &errors});
    return row && r.Read<std::int32_t>(row, "rowOffset", "System.Int32") > 0 ? row : nullptr;
}
int Int(special_dorm::Runtime& r, Object* object, const char* getter) {
    return object ? r.Value<std::int32_t>(Call(r, object, getter, "System.Int32")) : 0;
}


std::vector<HeroRow> ReadSelected(special_dorm::Runtime& r,Context& c,const Settings& settings) {
    auto* players = r.Invoke(r.Method(kWorld, "get_playerMgr", "Azur.Gameplay.PlayerModule.PlayerManager", {}, true));
    auto* mine = players ? Call(r, players, "get_myPlayerData", "Azur.Gameplay.PlayerModule.MyPlayerData") : nullptr;
    native::Require(mine, "Player data is not ready");
    const auto playerId = r.Value<std::uint32_t>(Call(r, players, "get_myPlayerId", "System.UInt32"));
    native::Require(playerId, "Local player identity is not ready");
    auto* heroStore = r.Read<Object*>(mine, "heroData", "Azur.Gameplay.PlayerModule.HeroStore");
    auto* heroes = Call(r, heroStore, "GetAllHero",
        "System.Collections.Generic.Dictionary<System.UInt64,Azur.Gameplay.PlayerModule.HeroData>");
    auto* heroManager = r.Invoke(r.Method(kWorld, "get_heroMgr", "Azur.Gameplay.PlayerModule.HeroManager", {}, true));
    auto* dorm = r.Invoke(r.Method(kWorld, "get_HomeDormMgr", "Gameplay.Modules.HomeDorm.HomeDormManager", {}, true));
    auto* dormStore = dorm ? Call(r, dorm, "GetHomeDormStore", "Lens.Gameplay.UI.Home.HomeDormStore") : nullptr;
    auto* ownership = dormStore ? Call(r, dormStore, "get_homeDormHeroBackGroundData",
        "Lens.Gameplay.UI.Home.HomeDormHeroBackGroundData") : nullptr;
    const bool synced = ownership && r.Value<bool>(Call(r, ownership, "get_isHasInit", "System.Boolean"));
    const auto* getOwner = r.Method("Lens.Gameplay.UI.Util.DataUtil", "GetUuid2PlayerId",
        "System.Int64", {"System.UInt64"}, true);

    std::vector<HeroRow> selected;
    std::vector<DormLook> catalog;
    std::set<int> seenHeroes;
    for (auto* hero : r.Items(Call(r, heroes, "get_Values", "@ref"), 256)) {
        auto guid = r.Read<std::uint64_t>(hero, "guid", "System.UInt64");
        // The game's local roster uses the owner encoded in the hero GUID.
        if (r.Value<std::int64_t>(r.Invoke(getOwner, nullptr, {&guid})) != playerId) continue;
        auto heroId = r.Read<int>(hero, "configId", "System.Int32");
        if (!seenHeroes.insert(heroId).second) continue;
        auto* scene = Row(r, "TDHomeDormScene", heroId);
        if (!scene) continue;
        auto* spawners = Call(r, scene, "get_PajamasItemId2SpawnerIdDic",
            "System.Collections.ObjectModel.ReadOnlyDictionary<System.Int32,System.Int32>");
        const auto items = r.Keys(spawners, 64);
        const auto defaultUnit = Int(r, Row(r, "TDWorldSpawner",
            Int(r, scene, "get_heroDefaultPajamaSpawnerId")), "get_resourceId");
        if (!defaultUnit) continue;
        auto character = heroManager ? r.View().ReadString(Call(r, heroManager, "GetHeroNameWithDefault", "System.String",
            {"System.UInt64", "System.Int32"}, {&guid, &heroId})).value_or("") : std::string{};
        int selectedUnit{};
        for (auto* key : items) {
            auto item = r.Value<int>(key);
            // The native ownership API admits item zero as the ordinary look.
            if (item <= 0) continue;
            const auto spawner = r.Value<int>(Call(r, spawners, "get_Item", "System.Int32",
                {"System.Int32"}, {&item}));
            const auto unit = Int(r, Row(r, "TDWorldSpawner", spawner), "get_resourceId");
            if (unit <= 0 || unit == defaultUnit) continue;
            auto itemId = static_cast<std::uint32_t>(item);
            // The dorm style page uses the exact item in the HomeSync ownership set.
            const bool owned = synced && r.Value<bool>(Call(r, ownership, "GetIsHasSceneItem",
                "System.Boolean", {"System.UInt32"}, {&itemId}));
            const auto tuned = std::find_if(c.outfits.begin(), c.outfits.end(), [&](const Outfit& outfit) {
                return outfit.hero == heroId && outfit.unit == unit && outfit.item == item;
            });
            auto settingKey = tuned == c.outfits.end()
                ? "dorm-" + std::to_string(heroId) + "-" + std::to_string(item) : tuned->key;
            const auto look = settings.looks.find(settingKey);
            if (settings.enabled && owned && look != settings.looks.end() && look->second.enabled && !selectedUnit) {
                selectedUnit = unit;
            }
            auto name = r.View().ReadString(Call(r, scene, "GetDormSceneNameByItemId", "System.String",
                {"System.UInt32"}, {&itemId})).value_or("");
            catalog.push_back({heroId, item, std::move(settingKey), character, std::move(name), owned});
        }
        if (!selectedUnit) continue;
        auto clothing = r.Read<int>(hero, "clothingId", "System.Int32");
        auto* data = r.Invoke(r.Method(std::string(kTable) + "TDHeroClothingTable", "GetHeroClothingData",
            std::string(kTable) + "TDHeroClothing", {"System.Int32"}, true), nullptr, {&clothing});
        const auto worldUnit = Int(r, data, "get_unitId");
        if (worldUnit > 0 && worldUnit != selectedUnit) selected.push_back({heroId, worldUnit, selectedUnit});
    }
    std::sort(catalog.begin(), catalog.end(), [](const DormLook& a, const DormLook& b) { return a.key < b.key; });
    std::string evidence = synced ? "Dorm ownership synchronized" : "Dorm ownership awaiting synchronization";
    for (const auto& look : catalog) {
        evidence += " " + std::to_string(look.item) + (synced ? (look.owned ? "=owned" : "=locked") : "=pending");
    }
    if (c.ownershipLog != evidence) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, evidence);
        c.ownershipLog = std::move(evidence);
    }
    c.catalog.Write() = {std::move(catalog), synced};
    c.catalog.Publish();
    return selected;
}
std::string UnitPath(special_dorm::Runtime& r,int unit,bool preview) {
    auto* row=Row(r,"TDUnit",unit);
    native::Require(row!=nullptr,"Model unit is not ready");
    const auto paths=r.Items(Call(r,row,"get_model","System.String[]"),16);
    native::Require(!paths.empty(),"Model path is not ready");
    auto path=r.View().ReadString(paths.front()).value_or("");
    native::Require(!path.empty(),"Model path is empty");
    if(!path.starts_with("Assets/"))path="Assets/ResourcesAssets/"+path;
    if(preview) {
        const auto leaf=special_dorm::LeafName(path);
        const auto pv="Assets/Program/Avatar/PV/Prefab/"+leaf;
        auto* symbol=r.Invoke(r.Method("Azur.Core.MMap.VString","AssetPathToExistedVString","Azur.Core.MMap.VString",{"System.String"},true),nullptr,{r.String(pv)});
        if(r.Read<int>(symbol,"<key>k__BackingField","System.Int32")>0)path=pv;
    }
    return path;
}
std::string PrefabName(const std::string& path) {
    auto name=special_dorm::LeafName(path);
    native::Require(name.ends_with(".prefab")&&name.size()>7,"Unexpected model prefab path");
    name.resize(name.size()-7);return name;
}
std::vector<special_dorm::RetargetSpec> FindSources(special_dorm::Runtime& r,Context& c,const Settings& settings,const std::vector<HeroRow>& rows,const std::set<Object*>& owned) {
    std::vector<special_dorm::RetargetSpec> result;
    if(!settings.enabled)return result;
    std::map<int,const HeroRow*> selected;
    for(const auto& row:rows)selected[row.hero]=&row;
    if(selected.empty())return result;
    auto* players=r.Invoke(r.Method(kWorld,"get_playerMgr","Azur.Gameplay.PlayerModule.PlayerManager",{},true));
    auto* mine=Call(r,players,"get_myPlayerData","Azur.Gameplay.PlayerModule.MyPlayerData");
    if(c.localPlayer.Get(r)!=mine)c.localPlayer=special_dorm::ManagedRef(r,mine);
    auto* mount=r.Ref(mine,"mountData");auto* riderHandle=mount?Call(r,mount,"GetRiderEntity","Lens.Gameplay.Modules.BigWorld.EntityHandle"):nullptr;
    auto* riderEntity=riderHandle?Call(r,riderHandle,"get_entity","Lens.Gameplay.Modules.BigWorld.Entity"):nullptr;
    for(auto* formation:r.Items(r.Ref(mine,"formationHeroes"),16)) {
        auto* create=r.Ref(formation,"createData");
        if(!create)continue;
        const auto hero=r.Read<int>(create,"heroConfigId","System.Int32");
        const auto found=selected.find(hero);if(found==selected.end())continue;
        auto* handle=Call(r,formation,"GetHeroEntity","Lens.Gameplay.Modules.BigWorld.EntityHandle");
        auto* entity=handle?Call(r,handle,"get_entity","Lens.Gameplay.Modules.BigWorld.Entity"):nullptr;
        // A mount can display a separate rider entity instead of the parked formation avatar.
        for(auto* sourceEntity:std::array<Object*,2>{riderEntity,entity}){
        entity=sourceEntity;if(!entity)continue;
        auto* entityData=r.Ref(entity,"data");
        auto* transform=Call(r,entityData,"get_transform","Lens.Gameplay.Modules.BigWorld.RelativeTransform");
        auto* go=transform?Call(r,transform,"get_gameObject","UnityEngine.GameObject"):nullptr;
        if(!special_dorm::Alive(r,go))continue;
        bool inactive=true;
        auto* avatars=Call(r,go,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},
            {r.SystemType("Lens.Gameplay.Managers.CostumeChangeManager.BiologyAvatar"),&inactive});
        const auto source=UnitPath(r,found->second->worldUnit,false),target=UnitPath(r,found->second->dormUnit,false);
        const auto name=PrefabName(source);
        for(auto* avatar:r.Items(avatars,32)) {
            if(owned.contains(avatar))continue;
            const auto actual=r.View().ReadString(Call(r,avatar,"get_name","System.String")).value_or("");
            if(actual!=name && actual!=name+"(Clone)")continue;
            result.push_back({Int(r,formation,"get_index"),hero,found->second->dormUnit,avatar,source,target,
                static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(entityData))});break;
        }
        if(!result.empty()&&result.back().slot==Int(r,formation,"get_index"))break;
        }
    }
    if(settings.interfaceModels) {
        const auto now=Clock::now();
        if(now<c.nextInterfaceScan){
            for(auto& cached:c.interfaces){auto spec=cached.spec;spec.source=cached.object.Get(r);
                const auto current=selected.find(spec.hero);
                if(current==selected.end()||current->second->dormUnit!=spec.unit||
                   !special_dorm::Alive(r,spec.source)||owned.contains(spec.source))continue;
                if(cached.visibility&&!r.Value<bool>(Call(r,cached.visibility.Get(r),"get_bShow","System.Boolean")))continue;
                if(cached.owner){auto* owner=cached.owner.Get(r);if(!special_dorm::Alive(r,owner)||!r.Value<bool>(Call(r,owner,"get_activeInHierarchy","System.Boolean")))continue;}
                auto* go=Call(r,spec.source,"get_gameObject","UnityEngine.GameObject");
                if(r.Value<bool>(Call(r,go,"get_activeInHierarchy","System.Boolean"))){std::erase_if(result,[&](const auto& v){return v.source==spec.source;});result.push_back(std::move(spec));}
            }
            return result;
        }
        c.nextInterfaceScan=now+std::chrono::milliseconds(1500);c.interfaces.clear();
        bool inactive=false;
        // UI scenes are managed UIEntity objects, not Unity components. Read the
        // game's existing registry rather than asking Unity to scan for this type.
        auto* uiEntities=r.Static<Object*>(r.Field("Azur.Gameplay.UI.UIEntityRegistry","m_entityMap","System.Collections.Generic.HashSet<Azur.Gameplay.UI.IUIEntity>",true));
        auto* sceneType=r.Class("Azur.Gameplay.UI.UISceneModule");auto* multiType=r.Class("Lens.Gameplay.UI.ModuleMultiUIScene");
        auto* pageType=r.Class("Azur.Gameplay.UI.Page");auto* teamPageType=r.Class("Lens.Gameplay.UI.PageMultiTeamFormation");
        std::vector<std::pair<Object*,Object*>> scenes;
        auto addScene=[&](Object* scene,Object* visibility){if(!scene||!r.Value<bool>(Call(r,visibility,"get_bShow","System.Boolean")))return;
            auto existing=std::find_if(scenes.begin(),scenes.end(),[&](const auto& row){return row.first==scene;});if(existing==scenes.end())scenes.emplace_back(scene,visibility);else if(r.Is(visibility,pageType))existing->second=visibility;
        };
        for(auto* entity:r.Items(uiEntities,2048)){
            if(r.Is(entity,sceneType)){
                auto* visibility=entity;auto* parent=Call(r,entity,"get_parent","Azur.Gameplay.UI.IUIEntity");
                for(int depth=0;parent&&depth<16;++depth){if(r.Is(parent,pageType)){visibility=parent;break;}parent=Call(r,parent,"get_parent","Azur.Gameplay.UI.IUIEntity");}
                addScene(entity,visibility);
            }
            // Static preview modules are owned by their visible page and may not
            // use the standalone UISceneModule.bShow flag or registry entry.
            if(r.Is(entity,teamPageType))addScene(r.Ref(entity,"m_ModuleHeroShow","Lens.Gameplay.UI.ModuleMultiUIScene"),entity);
        }
        for(const auto& [scene,visibility]:scenes){
            auto* sceneRoot=Call(r,scene,"get_modelRoot","UnityEngine.Transform");if(!special_dorm::Alive(r,sceneRoot))sceneRoot=Call(r,scene,"get_sceneRoot","UnityEngine.Transform");
            Object* owner=r.Is(visibility,pageType)?Call(r,visibility,"get_gameObject","UnityEngine.GameObject"):nullptr;
            if(!special_dorm::Alive(r,owner)&&special_dorm::Alive(r,sceneRoot))owner=Call(r,sceneRoot,"get_gameObject","UnityEngine.GameObject");
            if(!special_dorm::Alive(r,owner))continue;
            auto add=[&](Object* avatar,int hero,const HeroRow& row){
                if(owned.contains(avatar)||std::any_of(result.begin(),result.end(),[&](const auto& v){return v.slot<0&&v.source==avatar;}))return;
                special_dorm::RetargetSpec spec{-std::abs(Int(r,avatar,"GetInstanceID"))-32,hero,row.dormUnit,avatar,UnitPath(r,row.worldUnit,true),UnitPath(r,row.dormUnit,true)};
                std::erase_if(result,[&](const auto& v){return v.source==avatar;});c.interfaces.push_back({special_dorm::ManagedRef(r,avatar),spec,special_dorm::ManagedRef(r,owner),special_dorm::ManagedRef(r,visibility)});result.push_back(std::move(spec));
            };
            if(r.Is(scene,multiType))for(const auto& [hero,row]:selected){int id=hero;Object* model{};
                if(!r.Value<bool>(Call(r,scene,"TryGetHeroGameObject","System.Boolean",{"System.Int32","UnityEngine.GameObject&"},{&id,&model}))||!special_dorm::Alive(r,model))continue;
                auto* list=Call(r,model,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType("Lens.Gameplay.Managers.CostumeChangeManager.BiologyAvatar"),&inactive});
                for(auto* avatar:r.Items(list,16))if(!owned.contains(avatar)){add(avatar,hero,*row);break;}
            }
            auto* scanRoot=special_dorm::Alive(r,sceneRoot)?Call(r,sceneRoot,"get_gameObject","UnityEngine.GameObject"):owner;
            auto* list=Call(r,scanRoot,"GetComponentsInChildren","UnityEngine.Component[]",{"System.Type","System.Boolean"},{r.SystemType("Lens.Gameplay.Managers.CostumeChangeManager.BiologyAvatar"),&inactive});
            for(auto* avatar:r.Items(list,128)){if(owned.contains(avatar))continue;auto name=r.View().ReadString(Call(r,avatar,"get_name","System.String")).value_or("");
                for(const auto& [hero,row]:selected){auto expected=PrefabName(UnitPath(r,row->worldUnit,true));if(name==expected||name==expected+"(Clone)"){add(avatar,hero,*row);break;}}
            }
        }
        auto* avatars=r.Invoke(r.Method("UnityEngine.Object","FindObjectsOfType","UnityEngine.Object[]",{"System.Type","System.Boolean"},true),nullptr,
            {r.SystemType("Lens.Gameplay.Managers.CostumeChangeManager.BiologyAvatar"),&inactive});
        for(auto* avatar:r.Items(avatars,512)) {
            if(owned.contains(avatar))continue;
            if(Int(r,avatar,"get_entityId")>0)continue;
            if(std::any_of(result.begin(),result.end(),[&](const auto& s){return s.source==avatar;}))continue;
            const auto actual=r.View().ReadString(Call(r,avatar,"get_name","System.String")).value_or("");
            for(const auto& [hero,row]:selected) {
                const auto source=UnitPath(r,row->worldUnit,true),name=PrefabName(source);
                if(actual!=name && actual!=name+"(Clone)")continue;
                special_dorm::RetargetSpec spec{-std::abs(Int(r,avatar,"GetInstanceID"))-32,hero,row->dormUnit,avatar,source,UnitPath(r,row->dormUnit,true)};
                c.interfaces.push_back({special_dorm::ManagedRef(r,avatar),spec,{}, {}});result.push_back(std::move(spec));break;
            }
        }
    }
    return result;
}

void Log(Context& c,std::uint32_t level,const std::string& message){c.core->log(c.core->user,level,cabbird::sdk::StringView(message));}
void PublishStatus(Context& c){
 auto& next=c.status.Write();
 auto copy=[&](auto& buffer,const std::string& message){
  if(message.empty()){buffer[0]='\0';return;}
  std::string_view args[]{message};
  const auto localized=c.text.Format("state.error","Error: {0}",args);
  std::snprintf(buffer.data(),buffer.size(),"%s",localized.c_str());
 };
 copy(next.error,c.error);copy(next.detail,c.detail);c.status.Publish();
}
void Fail(Context& c,const std::string& message){if(c.error==message)return;c.error=message;PublishStatus(c);Log(c,CABBIRD_CORE_LOG_LEVEL_V1_WARNING,message);}
void Snapshot(Context& c){std::string detail=c.retarget.error;if(!c.partitions.error.empty())detail+="\n"+c.partitions.error;if(!c.opacity.error.empty())detail+="\n"+c.opacity.error;for(const auto& [unit,skin]:c.skins)if(!skin->error.empty())detail+="\n"+std::to_string(unit)+": "+skin->error;if(c.detail!=detail){c.detail=detail;PublishStatus(c);if(!detail.empty())Log(c,CABBIRD_CORE_LOG_LEVEL_V1_WARNING,detail);}}
void ConsumeEdits(Context& c){
 if(!c.edits.Receive())return;
 const auto& edit=c.edits.Read();
 c.requested=edit.requested;
 if(edit.revision!=c.processedRevision){c.config.Queue(Json(c.requested));c.processedRevision=edit.revision;}
 if(edit.applyRevision!=c.processedApplyRevision){
  c.processedApplyRevision=edit.applyRevision;
  c.applied=edit.activated;
  for(auto& [unit,job]:c.profiles)if(job->phase.load(std::memory_order_acquire)==3){job->error.clear();job->phase.store(0,std::memory_order_release);}
  c.armed.store(true);c.rebuild.store(true);c.dirty.store(true);
 }
 // Appearance edits remain live; a selection changed after Apply waits for the next click.
 for(const auto& [key,look]:c.requested.looks){c.applied.looks[key].opacity=look.opacity;c.applied.looks[key].skinTone=look.skinTone;}
 c.appearanceDirty.store(true);
}
void ClearAppearance(Context& c,special_dorm::Runtime& r){special_dorm::CleanupBatch cleanup;for(auto& [unit,skin]:c.skins)cleanup.Step([&]{skin->Clear(r);});cleanup.Step([&]{c.opacity.Clear(r);});cleanup.Step([&]{c.partitions.Clear(r);});cleanup.Finish();}
void ApplyAppearance(Context& c,special_dorm::Runtime& r,const Settings& settings){
 try{auto displays=c.retarget.Displays(r);c.partitions.Update(r,displays,[&]{c.opacity.Clear(r);});std::map<int,std::array<float,4>> levels;
 for(const auto& outfit:c.outfits){auto it=settings.looks.find(outfit.key);if(it==settings.looks.end())continue;levels[outfit.unit]=it->second.opacity;auto skin=c.skins.find(outfit.unit);if(skin!=c.skins.end())skin->second->Update(r,displays,it->second.skinTone);}
 c.opacity.Update(r,displays,levels);
 }catch(...){auto failure=std::current_exception();special_dorm::CleanupBatch cleanup;cleanup.Step([&]{ClearAppearance(c,r);});cleanup.Step([&]{c.retarget.Clear(r);});try{cleanup.Finish();}catch(...){Log(c,CABBIRD_CORE_LOG_LEVEL_V1_WARNING,"Appearance rollback requires cleanup retry");}c.armed.store(false);std::rethrow_exception(failure);}
}
// Worker owns parsing; a release/acquire phase publishes only compact C++ data.
// Host scheduler leases are drained before Stop/Unload, as for ConfigSaveQueue.
void CABBIRD_CALL LoadOutfitRules(void* raw,CabbirdGenerationHandleV1)noexcept{
 auto& job=*static_cast<ProfileJob*>(raw);
 try{auto read=[&](const std::filesystem::path& path){std::ifstream file(path,std::ios::binary);native::Require(bool(file),"Outfit rule file unavailable: "+path.filename().string());auto data=Json::from_cbor(file);native::Require(data.value("schemaVersion",0)==1&&data.at("unit").get<int>()==job.unit,"Outfit rule schema/unit differs from selected outfit");return data;};
  job.garmentData=special_dorm::GarmentProfile::Parse(read(job.garment));
  job.partitionData=special_dorm::PartitionProfile::Parse(read(job.partition));
  job.skinData=special_dorm::SkinProfile::Parse(read(job.skin));job.phase.store(2,std::memory_order_release);
 }catch(const std::exception& e){job.error=e.what();job.phase.store(3,std::memory_order_release);}catch(...){job.error="Outfit rules could not be loaded";job.phase.store(3,std::memory_order_release);}
}
bool EnsureProfiles(Context& c,const std::vector<HeroRow>& rows){bool ready=true;
 for(const auto& row:rows){auto profile=c.profiles.find(row.dormUnit);if(profile==c.profiles.end())continue;
  const auto unit=row.dormUnit;auto& job=*profile->second;int phase=job.phase.load(std::memory_order_acquire);
  if(phase==0){job.phase.store(1,std::memory_order_release);CabbirdGenerationHandleV1 task{};auto status=c.scheduler->schedule(c.scheduler->user,0,LoadOutfitRules,&job,&task);if(!Succeeded(status)||!task.id){job.phase.store(0,std::memory_order_release);Fail(c,"Could not schedule outfit rule loading");}ready=false;}
  else if(phase==1)ready=false;
  else if(phase==3){Fail(c,job.error);ready=false;}
  else if(phase==2){c.retarget.garmentProfiles[unit]=std::move(job.garmentData);c.partitions.profiles[unit]=std::move(job.partitionData);auto skin=std::make_unique<special_dorm::SkinToneSupport>();skin->profile=std::move(job.skinData);c.skins[unit]=std::move(skin);job.phase.store(4,std::memory_order_release);}
 }
 return ready;
}
void DropInactiveProfiles(Context& c){
 if(c.retarget.Count()||c.partitions.Count()||c.opacity.Count())return;for(const auto& [id,skin]:c.skins)if(skin->Count())return;
 c.retarget.garmentProfiles.clear();c.partitions.profiles.clear();c.skins.clear();
 for(auto& [id,ptr]:c.profiles){auto& job=*ptr;int phase=job.phase.load(std::memory_order_acquire);if(phase==2||phase==4){job.garmentData={};job.partitionData={};job.skinData={};job.phase.store(0,std::memory_order_release);}}
 c.interfaces.clear();c.nextInterfaceScan={};
}
CabbirdStatusV1 CABBIRD_CALL AppearanceWork(void* raw,const CabbirdIl2CppApiV2* api)noexcept{
 auto& c=*static_cast<Context*>(raw);try{native::Require(api,"Game runtime unavailable");special_dorm::Runtime r(*api,&c.metadata,c.il2cpp);const auto& settings=c.applied;ApplyAppearance(c,r,settings);Snapshot(c);return Ok();}catch(const std::exception& e){Fail(c,e.what());return Status(CABBIRD_STATUS_V1_FAILED);}catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}
}
CabbirdStatusV1 CABBIRD_CALL Work(void* raw,const CabbirdIl2CppApiV2* api)noexcept{
 auto& c=*static_cast<Context*>(raw);
 const auto clearUnverified=[&]{
  c.catalog.Write() = {};
  c.catalog.Publish();
  if(!api)return;
  try{special_dorm::Runtime r(*api,&c.metadata,c.il2cpp);special_dorm::CleanupBatch cleanup;
   cleanup.Step([&]{ClearAppearance(c,r);});cleanup.Step([&]{c.retarget.Clear(r);});cleanup.Finish();
  }catch(...){Log(c,CABBIRD_CORE_LOG_LEVEL_V1_WARNING,"Outfit ownership failure requires display cleanup retry");}
 };
 try{
  native::Require(api,"Game runtime unavailable");special_dorm::Runtime r(*api,&c.metadata,c.il2cpp);const auto& settings=c.applied;
  if(c.rebuild.exchange(false)){special_dorm::CleanupBatch cleanup;cleanup.Step([&]{ClearAppearance(c,r);});cleanup.Step([&]{c.retarget.Clear(r);});cleanup.Finish();c.interfaces.clear();c.nextInterfaceScan={};}
  auto rows=ReadSelected(r,c,settings);if(!c.armed.load()){if(!c.error.empty()){c.error.clear();PublishStatus(c);}return Ok();}
  if(!EnsureProfiles(c,rows)){special_dorm::CleanupBatch cleanup;cleanup.Step([&]{ClearAppearance(c,r);});cleanup.Step([&]{c.retarget.Clear(r);});cleanup.Finish();return Ok();}
  auto wanted=FindSources(r,c,settings,rows,c.retarget.OwnedAvatars(r));c.retarget.inertiaEnabled=settings.inertiaEnabled;c.retarget.Reconcile(r,wanted);c.retarget.Tick(r);
  ApplyAppearance(c,r,settings);if(!settings.enabled)DropInactiveProfiles(c);if(!c.error.empty()){c.error.clear();PublishStatus(c);}Snapshot(c);return Ok();
 }catch(const std::exception& ex){clearUnverified();Fail(c,ex.what());return Status(CABBIRD_STATUS_V1_UNAVAILABLE);}
 catch(...){clearUnverified();Fail(c,"Special dorm display update failed");return Status(CABBIRD_STATUS_V1_FAILED);}
}
void CABBIRD_CALL Update(void* raw,double)noexcept{auto& c=*static_cast<Context*>(raw);try{
 if(!c.running.load())return;ConsumeEdits(c);
 if(c.appearanceDirty.exchange(false)&&!(c.rebuild.load()&&c.dirty.load())&&c.retarget.Count())static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user,AppearanceWork,&c));
 auto now=Clock::now();if(!c.dirty.exchange(false)&&!c.retarget.BindingDirty()&&now<c.next)return;c.next=now+std::chrono::milliseconds(c.retarget.Pending()?100:1500);
 static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user,Work,&c));
 }catch(const std::exception& e){Fail(c,e.what());}catch(...){}}
bool Section(const CabbirdUiServiceV1* ui,const std::array<std::string,2>& titles,bool open){
 if(ui->button(ui->user,cabbird::sdk::StringView(titles[open?1:0]),-1,0))open=!open;
 return open;
}
std::array<std::string,2> SectionTitles(const std::string& label,const std::string& id) {
 return {label+"  +###"+id,label+"  -###"+id};
}
std::string_view OutfitNameWithoutCharacter(std::string_view character, std::string_view name) {
 if (character.empty() || !name.starts_with(character)) return name;
 const auto suffix = name.substr(character.size());
 for (const std::string_view separator : {"\u00b7", "\u30fb"}) {
  if (suffix.starts_with(separator) && suffix.size() > separator.size()) return suffix.substr(separator.size());
 }
 return name;
}
void CABBIRD_CALL Draw(void* raw,const CabbirdUiServiceV1* ui)noexcept{auto& c=*static_cast<Context*>(raw);try{
 constexpr auto required=offsetof(CabbirdUiServiceV1,slider_float)+sizeof(ui->slider_float);
 if(!ui||ui->struct_size<required||!ui->button||!ui->checkbox||!ui->slider_float||!ui->text)return;
 WindowFrame frame(c.windows,c.window);if(!frame)return;using cabbird::sdk::StringView;
 auto& settings=c.settings;
 bool apply=ui->button(ui->user,StringView(c.globalLabels[0]),-1,0)!=0,changed=false;
 c.status.Receive();const auto& status=c.status.Read();
 if(status.error[0])ui->text(ui->user,StringView(status.error.data()));
 if(status.detail[0])ui->text(ui->user,StringView(status.detail.data()));
 c.troubleshootingExpanded=Section(ui,c.troubleshootingTitles,c.troubleshootingExpanded);
 if(c.troubleshootingExpanded){
  if(ui->struct_size>=offsetof(CabbirdUiServiceV1,text_wrapped)+sizeof(ui->text_wrapped)&&ui->text_wrapped)ui->text_wrapped(ui->user,StringView(c.troubleshootingText));
  else ui->text(ui->user,StringView(c.troubleshootingText));
 }
 c.globalExpanded=Section(ui,c.globalTitles,c.globalExpanded);
 if(c.globalExpanded){
  int enabled=settings.enabled,interfaces=settings.interfaceModels,inertia=settings.inertiaEnabled;
  if(ui->checkbox(ui->user,StringView(c.globalLabels[1]),&enabled)){settings.enabled=enabled!=0;changed=true;}
  if(ui->checkbox(ui->user,StringView(c.globalLabels[2]),&interfaces)){settings.interfaceModels=interfaces!=0;changed=true;}
  if(ui->checkbox(ui->user,StringView(c.globalLabels[3]),&inertia)){settings.inertiaEnabled=inertia!=0;changed=true;}
 }
 c.catalog.Receive();
 const auto& snapshot=c.catalog.Read();
 const auto& catalog=snapshot.looks;
 if(!snapshot.synced)ui->text(ui->user,StringView(c.text.Text("outfit.open-dorm","Enter your dorm to sync unlocked outfits")));
 for(const auto& look:catalog){
  const auto tuned=c.labels.find(look.key);
  const auto heroId=std::to_string(look.hero);
  const std::string_view heroArgs[]{heroId};
  const auto character=look.character.empty()?c.text.Format("character.id","Hero {0}",heroArgs):look.character;
  const auto name=look.name.empty()?c.text.Text("outfit.special","Special dorm outfit"):look.name;
  const std::string_view titleArgs[]{character,OutfitNameWithoutCharacter(look.character,name)};
  const auto titles=SectionTitles(c.text.Format("outfit.section","{0} - {1}",titleArgs),"outfit-"+look.key);
  if(!Section(ui,titles,c.expanded.contains(look.key))){c.expanded.erase(look.key);continue;}
  c.expanded.insert(look.key);
  if(!look.owned){
   if(snapshot.synced)ui->text(ui->user,StringView(c.text.Text("outfit.requires-owned","Unlock this outfit in the game first")));
   continue;
  }
  auto& selected=settings.looks[look.key];
  int enabled=selected.enabled;
  const auto enabledLabel=tuned!=c.labels.end()?tuned->second.enabled:
      c.text.Text("outfit.enabled","Apply this outfit")+"###enabled-"+look.key;
  if(ui->checkbox(ui->user,StringView(enabledLabel),&enabled)){
   selected.enabled=enabled!=0;changed=true;
   if(selected.enabled)for(const auto& other:catalog)if(other.hero==look.hero&&other.key!=look.key){
    if(auto found=settings.looks.find(other.key);found!=settings.looks.end())found->second.enabled=false;
   }
  }
  if(tuned==c.labels.end())continue;
  for(int group=0;group<4;++group)if(!tuned->second.opacity[group].empty()){
   float value=selected.opacity[group];
   if(ui->slider_float(ui->user,StringView(tuned->second.opacity[group]),&value,0,100)){
    selected.opacity[group]=std::clamp(value,0.f,100.f);changed=true;
   }
  }
  int tone=selected.skinTone;
  if(ui->checkbox(ui->user,StringView(tuned->second.tone),&tone)){selected.skinTone=tone!=0;changed=true;}
 }
 if(changed||apply){
  if(changed)++c.uiRevision;
  if(apply){++c.uiApplyRevision;c.activation=settings;}
  auto& edit=c.edits.Write();edit.requested=settings;edit.activated=c.activation;
  edit.revision=c.uiRevision;edit.applyRevision=c.uiApplyRevision;
  c.edits.Publish();
 }
 }catch(...){}
}
void PrepareUi(Context& c){
 c.globalTitles=SectionTitles(c.text.Text("global.title","Global settings"),"special-global");
 c.troubleshootingTitles=SectionTitles(c.text.Text("troubleshooting.title","Troubleshooting"),"special-troubleshooting");
 c.troubleshootingText=c.text.Text("troubleshooting.help","If models appear distorted or abnormal, disable the affected outfit and contact DC/@1yuz3._ in the Cabbird Discord server and attach Cabbird\\logs\\cabbird-runtime.jsonl from the launcher directory.");
 c.globalLabels={c.text.Text("action.apply","Apply / rebuild selected outfits"),c.text.Text("global.enabled","Enable special dorm outfits"),c.text.Text("global.interfaces","Include character UI / PV models"),c.text.Text("global.inertia","Garment inertia and external motion")};
 const char* keys[]{"opacity.sleeves","opacity.coat","opacity.underwear","opacity.stockings"};
 const char* labels[]{"Lace sleeves opacity","Outer outfit and decorations opacity","Underwear opacity","Stockings opacity"};
 for(const auto& outfit:c.outfits){UiLabels ui;
  ui.enabled=c.text.Text("outfit.enabled","Apply this outfit")+"###enabled-"+outfit.key;
  ui.tone=c.text.Text("outfit.skin","Local skin tone override")+"###skin-"+outfit.key;
  for(int group:outfit.groups)ui.opacity[group]=c.text.Text(keys[group],labels[group])+"###opacity-"+outfit.key+"-"+std::to_string(group);
  c.labels.emplace(outfit.key,std::move(ui));
 }
 c.requested=c.settings;
}
CabbirdStatusV1 CABBIRD_CALL CleanupRuntime(void* raw,const CabbirdIl2CppApiV2* api)noexcept{auto& c=*static_cast<Context*>(raw);try{native::Require(api,"Cleanup runtime unavailable");special_dorm::Runtime r(*api,&c.metadata,c.il2cpp);special_dorm::CleanupBatch cleanup;cleanup.Step([&]{ClearAppearance(c,r);});cleanup.Step([&]{c.retarget.Shutdown(r);});cleanup.Finish();return Ok();}catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}}
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw)noexcept{auto& c=*static_cast<Context*>(raw);bool skins=false;for(const auto& [id,skin]:c.skins)skins|=skin->Count()!=0;if(!c.retarget.RequiresCleanup()&&!c.partitions.Count()&&!c.opacity.Count()&&!skins)return Ok();return c.il2cpp->with_runtime_v2(c.il2cpp->user,CleanupRuntime,&c);}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host,void** output)noexcept{if(!host||!output)return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);*output=nullptr;try{
 auto c=std::make_unique<Context>(host);c->core=Query<CabbirdCoreServiceV1>(host,CABBIRD_CORE_SERVICE_V1_ID);auto invocation=cabbird::sdk::Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID,2);c->il2cpp=invocation&&invocation.get()->struct_size>=sizeof(CabbirdIl2CppServiceV2)?invocation.get():nullptr;c->player=Query<CabbirdUnityPlayerServiceV1>(host,CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);c->windows=Query<CabbirdWindowServiceV1>(host,CABBIRD_WINDOW_SERVICE_V1_ID);c->lifecycle=Query<CabbirdGameLifecycleServiceV1>(host,CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);auto* hooks=Query<CabbirdUnityMethodHookServiceV1>(host,CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID);
 if(!c->core||!c->core->log||!c->core->plugin_directory||!c->il2cpp||!c->il2cpp->with_runtime_v2||!c->il2cpp->release_handles||!c->player||!c->player->snapshot||!c->windows||!c->windows->register_window||!c->windows->release_window||!c->windows->begin||!c->windows->end||!c->lifecycle||!c->lifecycle->register_stop_cleanup||!c->lifecycle->unregister_stop_cleanup||!hooks||!hooks->create||!hooks->refresh||!hooks->release||!hooks->begin_callback||!hooks->end_callback||!hooks->with_runtime)return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
 c->scheduler=Query<CabbirdSchedulerServiceV1>(host,CABBIRD_SCHEDULER_SERVICE_V1_ID);if(!c->scheduler||!c->scheduler->schedule)return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
 c->retarget.Bind(hooks,c->il2cpp);auto* context=c.get();auto logger=[context](const std::string& line){Log(*context,CABBIRD_CORE_LOG_LEVEL_V1_INFO,"SpecialDormOutfit: "+line);};c->retarget.activeEntity=[context](special_dorm::Runtime& r){
  auto* mine=context->localPlayer.Get(r);if(mine){auto* mount=r.Ref(mine,"mountData");auto* rider=mount?Call(r,mount,"GetRiderEntity","Lens.Gameplay.Modules.BigWorld.EntityHandle"):nullptr;
   for(auto* handle:std::array<Object*,2>{rider,Call(r,mine,"GetHeroEntity","Lens.Gameplay.Modules.BigWorld.EntityHandle")}){auto* entity=handle?Call(r,handle,"get_entity","Lens.Gameplay.Modules.BigWorld.Entity"):nullptr;auto* data=entity?r.Ref(entity,"data"):nullptr;if(data)return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(data));}
  }const auto player=ReadPlayer(context->player);return PlayerValid(player)?player.entity_id:std::uint64_t{0};
 };c->retarget.beforeRelease=[context](special_dorm::Runtime& r){ClearAppearance(*context,r);};c->retarget.log=logger;c->partitions.log=logger;c->retarget.afterPose=[context](special_dorm::Runtime& r){for(auto& [id,skin]:context->skins)skin->Refresh(r);context->partitions.AfterPose(r);Snapshot(*context);};
 std::size_t size{};auto status=c->core->plugin_directory(c->core->user,nullptr,&size);if(!Succeeded(status)&&status.code!=CABBIRD_STATUS_V1_BUFFER_TOO_SMALL)return status;std::string directory(size,'\0');status=c->core->plugin_directory(c->core->user,directory.data(),&size);if(!Succeeded(status))return status;while(!directory.empty()&&directory.back()=='\0')directory.pop_back();auto assets=std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(directory.data()),directory.size()))/"assets";
 auto read=[&](const std::string& file){std::ifstream input(assets/file);native::Require(bool(input),"Outfit data unavailable: "+file);return Json::parse(input);};auto roster=read("outfits.json");std::set<int> heroes,units;native::Require(!roster.at("outfits").empty()&&roster.at("outfits").size()<=64,"Invalid special outfit count");
 for(const auto& row:roster.at("outfits")){Outfit outfit{row.at("key"),row.at("hero"),row.at("unit"),row.at("item"),row.at("groups").get<std::vector<int>>()};native::Require(heroes.insert(outfit.hero).second&&units.insert(outfit.unit).second,"Duplicate special outfit entry");for(int group:outfit.groups)native::Require(group>=0&&group<4,"Invalid outfit opacity group");
  auto job=std::make_unique<ProfileJob>();job->unit=outfit.unit;job->garment=assets/row.at("garment").get<std::string>();job->partition=assets/row.at("partition").get<std::string>();job->skin=assets/row.at("skin").get<std::string>();c->profiles.emplace(outfit.unit,std::move(job));
  c->opacity.rendererGroups[outfit.unit]=row.at("opacityGroups").get<std::map<std::string,int>>();c->outfits.push_back(std::move(outfit));
 }
 c->retarget.tailProfile=read("tail-motion.json");
 Json lookSchema={{"type","object"},{"properties",{{"enabled",{{"type","boolean"}}},{"skinTone",{{"type","boolean"}}},{"opacity",{{"type","array"},{"minItems",4},{"maxItems",4},{"items",{{"type","number"},{"minimum",0},{"maximum",100}}}}}}}};
 status=c->config.Bind(host,"special-dorm-outfit-settings",ObjectSchema({{"enabled",{{"type","boolean"}}},{"interfaceModels",{{"type","boolean"}}},{"inertiaEnabled",{{"type","boolean"}}},{"looks",{{"type","object"},{"additionalProperties",lookSchema}}}}));if(!Succeeded(status))return status;try{if(auto saved=c->config.Read())c->settings=saved->get<Settings>();}catch(...){}
 for(const auto& outfit:c->outfits){auto& look=c->settings.looks[outfit.key];for(int i=0;i<4;++i)look.opacity[i]=std::clamp(look.opacity[i],0.f,100.f);}
 PrepareUi(*c);
 status=c->lifecycle->register_stop_cleanup(c->lifecycle->user,Cleanup,c.get(),&c->cleanup);if(!Succeeded(status))return status;*output=c.release();return Ok();
 }catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw)noexcept{try{auto& c=*static_cast<Context*>(raw);CabbirdWindowSpecV1 spec{sizeof(spec)};auto title=c.text.Text("window.title","Special Dorm Outfit");spec.id=cabbird::sdk::StringView("special-dorm-outfit");spec.title=cabbird::sdk::StringView(title);spec.initial_width=410;spec.initial_height=500;spec.minimum_width=200;spec.minimum_height=120;spec.maximum_width=8192;spec.maximum_height=8192;spec.default_open=1;auto status=c.windows->register_window(c.windows->user,&spec,&c.window);if(Succeeded(status))c.running.store(true);return status;}catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw,std::uint32_t)noexcept{try{auto& c=*static_cast<Context*>(raw);c.running.store(false);if(c.uiRevision!=c.processedRevision&&!c.config.Queue(Json(c.settings)))return Status(CABBIRD_STATUS_V1_FAILED);bool saved=c.config.Stop();if(c.retarget.Count()||!saved)return Status(CABBIRD_STATUS_V1_FAILED);if(c.cleanup.id){auto status=c.lifecycle->unregister_stop_cleanup(c.lifecycle->user,c.cleanup);if(!Succeeded(status)&&status.code!=CABBIRD_STATUS_V1_NOT_FOUND)return status;c.cleanup={};}if(c.window.id){auto status=c.windows->release_window(c.windows->user,c.window);if(!Succeeded(status)&&status.code!=CABBIRD_STATUS_V1_NOT_FOUND)return status;c.window={};}return Ok();}catch(...){return Status(CABBIRD_STATUS_V1_FAILED);}}
void CABBIRD_CALL Unload(void* raw)noexcept{try{delete static_cast<Context*>(raw);}catch(...){}}
}
CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor)noexcept{if(!descriptor||descriptor->struct_size<sizeof(*descriptor)||descriptor->api_major!=CABBIRD_PLUGIN_API_V1_MAJOR)return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);*descriptor={sizeof(*descriptor),CABBIRD_PLUGIN_API_V1_MAJOR,CABBIRD_PLUGIN_API_V1_MINOR,cabbird::sdk::StringView("cabbird.special-dorm-outfit"),cabbird::sdk::StringView("Special Dorm Outfit"),cabbird::sdk::StringView("Lazarites"),cabbird::sdk::StringView("1.2.0"),Load,Start,Stop,Unload,Update,Draw};return Ok();}
