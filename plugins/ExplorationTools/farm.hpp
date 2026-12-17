#pragma once
#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "exploration_popups.hpp"
#include "exploration_targets.hpp"
#include "farm_native.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/player_motion.h"
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <exception>

// Sakuya's AutoCollect traversal, pickup and aura composition
// Ported from LA-Sakuya/cabbird Farm/farm.inc, AGPL-3.0-only
namespace exploration_farm {
namespace sdk = cabbird::sdk;
using namespace cabbird::plugins;
using namespace cabbird::plugins::automation;
struct Settings {
    int groups{30};
    std::string keyword;
    float stay{6}, settle{1.5f};
    int pick{1}, pickItems{1}, pickChests{1}, pickOculus{1}, pickBreakable{}, pickIdle{}, pickMaxSends{3};
    float pickRange{10}, pickInterval{0.5f};
    int aura{1}, auraTargets{8}, auraHits{24}, auraFlash{}, auraColorful{}, auraIdle{};
    float auraRadius{25}, auraInterval{0.6f};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, groups, keyword, stay, settle, pick, pickItems, pickChests,
    pickOculus, pickBreakable, pickIdle, pickMaxSends, pickRange, pickInterval, aura, auraTargets, auraHits,
    auraFlash, auraColorful, auraIdle, auraRadius, auraInterval)
inline Json Integer(int low, int high) { return {{"type", "integer"}, {"minimum", low}, {"maximum", high}}; }
inline Json Schema() {
    return ObjectSchema({{"groups", Integer(0, 30)}, {"keyword", {{"type", "string"}, {"maxLength", 63}}},
        {"stay", NumberSchema(1.5, 120)}, {"settle", NumberSchema(0.5, 10)}, {"pick", ToggleSchema()},
        {"pickItems", ToggleSchema()}, {"pickChests", ToggleSchema()}, {"pickOculus", ToggleSchema()},
        {"pickBreakable", ToggleSchema()}, {"pickIdle", ToggleSchema()}, {"pickMaxSends", Integer(1, 8)},
        {"pickRange", NumberSchema(3, 70)}, {"pickInterval", NumberSchema(0.1, 3)}, {"aura", ToggleSchema()},
        {"auraTargets", Integer(1, 20)}, {"auraHits", Integer(1, 64)}, {"auraFlash", ToggleSchema()},
        {"auraColorful", ToggleSchema()}, {"auraIdle", ToggleSchema()}, {"auraRadius", NumberSchema(1, 200)},
        {"auraInterval", NumberSchema(0.2, 2)}});
}
inline bool Valid(const Settings& s) {
    return s.groups >= 0 && (s.groups & ~30) == 0 && s.keyword.size() <= 63 && Range(s.stay, 1.5, 120) &&
        Range(s.settle, 0.5, 10) && Toggle(s.pick) && Toggle(s.pickItems) && Toggle(s.pickChests) && Toggle(s.pickOculus) &&
        Toggle(s.pickBreakable) && Toggle(s.pickIdle) && s.pickMaxSends >= 1 && s.pickMaxSends <= 8 &&
        Range(s.pickRange, 3, 70) && Range(s.pickInterval, 0.1, 3) && Toggle(s.aura) && Toggle(s.auraFlash) &&
        Toggle(s.auraColorful) && Toggle(s.auraIdle) && s.auraTargets >= 1 && s.auraTargets <= 20 &&
        s.auraHits >= 1 && s.auraHits <= 64 && Range(s.auraRadius, 1, 200) && Range(s.auraInterval, 0.2, 2);
}
enum class Action { None, Start, Stop, Skip, Reset, Area };
class Farm final {
public:
    void Load(const CabbirdHostApiV1* host,const std::filesystem::path&,sdk::Localizer& text) {
        text_=&text;
        core_=Query<CabbirdCoreServiceV1>(host,CABBIRD_CORE_SERVICE_V1_ID);
        popupPages_.Bind(core_);
        player_=Query<CabbirdUnityPlayerServiceV1>(host,CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        teleport_=Query<CabbirdUnityPlayerTeleportServiceV1>(host,CABBIRD_UNITY_PLAYER_TELEPORT_SERVICE_V1_ID);
        motion_=Query<CabbirdUnityPlayerMotionServiceV1>(host,CABBIRD_UNITY_PLAYER_MOTION_SERVICE_V1_ID);
        Require(player_&&player_->snapshot&&teleport_&&teleport_->teleport&&teleport_->state&&motion_&&motion_->acquire&&motion_->update&&motion_->release,"Automatic collection services are unavailable");
        Require(sdk::Succeeded(config_.Bind(host,"auto-collect-settings",Schema())),"Automatic collection configuration is unavailable");
        if(const auto saved=config_.Read()){const auto value=saved->get<Settings>();if(Valid(value))desired_=value;else Failure("Stored automatic collection settings failed validation");}
        effective_=desired_;
        std::snprintf(keyword_.data(),keyword_.size(),"%s",desired_.keyword.c_str());
        const auto profile=sdk::LoadProfile(sdk::Host(host),"compatibility.profile.json",{"ap","GameAssembly.dll","il2cpp","cabbird.exploration.farm.v1"});
        if(!profile){profileError_=profile.error();return;}
        collisionMask_=static_cast<std::int32_t>(profile.value().Value("collisionMask",INT32_MAX));
        Require(collisionMask_>0,"Automatic collection collision mask is invalid");
        cabbird::plugins::native_aura::Compatibility aura;
        aura.elementId=profile.value().Value("auraElement",INT32_MAX);aura.formulaId=profile.value().Value("formulaId",INT32_MAX);
        aura.blockedPetId=profile.value().Value("blockedPetId",INT32_MAX);aura.blockedConfigId=profile.value().Value("blockedConfigId",INT32_MAX);
        stateMessage_=static_cast<std::uint32_t>(profile.value().Value("stateMessage",INT32_MAX));
        const auto tipCount=profile.value().Value("tipCodeCount",128);
        Require(tipCount>0,"Exploration error filter catalogue is empty");
        for(std::uint64_t i{};i<tipCount;++i)tipCodes_.push_back(static_cast<int>(profile.value().Value("tipCode"+std::to_string(i),INT32_MAX)));
        effects_.Load(host,aura,profile.value());compatibility_=aura;configured_=true;
    }
    void BeginFrame(){std::scoped_lock lock(mutex_);effective_=desired_;}
    bool StartRequested()const noexcept{return action_.load()==Action::Start;}
    bool StopRequested()const noexcept{return action_.load()==Action::Stop;}
    bool Running()const noexcept{return running_;}
    bool Busy()const noexcept{return running_||hold_.id||area_.active;}
    bool Owned()const noexcept{return hold_.id||area_.active||effects_.Owned();}
    const cabbird::plugins::native_aura::Compatibility& AuraCompatibility()const noexcept{return compatibility_;}
    std::uint32_t StateMessage()const noexcept{return stateMessage_;}
    const std::vector<int>& TipCodes()const noexcept{return tipCodes_;}
    bool Configured()const noexcept{return configured_;}
    void SetExcluded(std::span<const std::int32_t> ids){effects_.SetExcluded(ids);}
    std::vector<std::int32_t> ActiveIds(std::int32_t scene)const{return effects_.ActiveIds(scene);}
    void AddHotkeys(std::vector<FeatureHotkeys::Entry>& entries) {
        const auto toggle = [&](const char* id, const char* key, const char* english, int Settings::*field) {
            entries.push_back({id, key, english, [this, field] { std::scoped_lock lock(mutex_); return desired_.*field != 0; },
                [this, field](bool value, bool transient) {
                    effective_.*field = value ? 1 : 0;
                    if (transient) return;
                    std::scoped_lock lock(mutex_); desired_.*field = value ? 1 : 0;
                    Require(config_.Queue(Json(desired_)), "Automatic collection hotkey settings could not be queued");
                }, {}, {}});
        };
        toggle("farm.pick", "farm.pick", "Range pickup", &Settings::pick);
        toggle("farm.pick-items", "farm.pick-items", "Collectibles and kibo eggs", &Settings::pickItems);
        toggle("farm.pick-chests", "farm.pick-chests", "Pick up chests", &Settings::pickChests);
        toggle("farm.pick-oculus", "farm.pick-oculus", "Pick up oculi", &Settings::pickOculus);
        toggle("farm.pick-breakable", "farm.pick-breakable", "Harvest trees, ores and crates", &Settings::pickBreakable);
        toggle("farm.pick-idle", "farm.pick-idle", "Pick up while stopped", &Settings::pickIdle);
        toggle("farm.aura", "farm.aura", "Collection combat aura", &Settings::aura);
        toggle("farm.aura-idle", "farm.aura-idle", "Combat aura while stopped", &Settings::auraIdle);
        toggle("farm.aura-flash", "farm.aura-flash", "Also attack shiny kibo", &Settings::auraFlash);
        toggle("farm.aura-colorful", "farm.aura-colorful", "Also attack colorful or special kibo", &Settings::auraColorful);
        const auto action = [&](const char* id, const char* key, const char* english, Action command) {
            entries.push_back({id, key, english, {}, {}, [this, command] { action_.store(command); }, {}});
        };
        action("farm.start", "farm.start", "Start automatic collection", Action::Start);
        action("farm.stop", "farm.stop", "Stop automatic collection", Action::Stop);
        action("farm.skip", "farm.skip", "Skip current collection target", Action::Skip);
        action("farm.reset", "farm.reset", "Reset collection visits and counters", Action::Reset);
        action("farm.area", "farm.area", "Refresh nearby area", Action::Area);
    }

    void Tick(exploration::Access& a,exploration::Targets& targets)noexcept {
        const auto& extended=a.r.Api();const auto runtime=a.r.View();
        Action command=Action::None;
        try{
            command=action_.exchange(Action::None);
            if(!configured_){if(command!=Action::None||(effective_.pick&&effective_.pickIdle)||(effective_.aura&&effective_.auraIdle))Require(false,profileError_);return;}
            const auto now=GetTickCount64();
            if(suspendedSince_){Log("Automatic collection: resumed after "+std::to_string((now-suspendedSince_)/1000)+"s");suspendedSince_=0;resumeAt_=now+1500;}
            if(area_.active&&now>=area_.backAt)RestoreArea(a);
            if(command==Action::Start){Halt(a);Require(effective_.groups!=0,"Select at least one automatic collection group");runGroups_=effective_.groups;runKeyword_=effective_.keyword;running_=true;phase_=Phase::Seek;emptyRevision_=0;seekSince_=0;travelFailures_=0;resumeAt_=0;moveRetryUntil_=0;hopPending_=false;scene_=a.Scene();failed_.store(false);}
            else if(command==Action::Stop)Halt(a);
            else if(command==Action::Skip&&running_){CancelTravel();phase_=Phase::Seek;current_.reset();}
            else if(command==Action::Reset){visited_[a.Scene()].clear();done_=gone_=0;targets.Refresh();effects_.Reset(runtime,extended);failed_.store(false);}
            else if(command==Action::Area)RefreshArea(a,targets);
            if(running_)ClosePopups(a,now);
            const auto player=ReadPlayer(player_);
            if(running_&&a.Scene()!=scene_){Halt(a);throw std::runtime_error("The world changed during automatic collection");}
            if(hold_.id){
                Require(PlayerValid(player)&&player.entity_id==entity_&&player.generation==generation_,"Controlling player changed during automatic collection travel");
                CabbirdUnityPlayerMotionRequestV1 hold{sizeof(hold)};hold.mode=CABBIRD_UNITY_PLAYER_MOTION_V1_HOLD_POSITION;hold.entity_id=entity_;
                Require(sdk::Succeeded(motion_->update(motion_->user,hold_,&hold)),"Automatic collection movement hold was revoked");
            }
            if(running_&&!PlayerValid(player)){
                if(!waitSince_)waitSince_=now;
                Require(now-waitSince_<60000,"Controlling player was unavailable for one minute");
            }else if(PlayerValid(player)){
                waitSince_=0;
                if(pending_)CheckArrival(now);
                if(running_&&!pending_)Traverse(a,targets,player,now);
            }
            effects_.Tick(runtime,extended,running_,Options());
            Publish();
        }catch(const std::exception& error){
            Failure(error.what());
            if(command!=Action::Area&&command!=Action::Reset){try{Halt(a);}catch(...){}try{effects_.Stop(runtime,extended);}catch(...){}}
        }catch(...){Failure("Automatic collection Game callback failed");try{Halt(a);}catch(...){}try{effects_.Stop(runtime,extended);}catch(...){}}
    }
    void ClosePopups(exploration::Access& a,ULONGLONG now)noexcept{
        if(now<popupCheck_)return;popupCheck_=now+250;
        static constexpr const char* kPopups[]{"pageGetPetEgg","pageCommonReward","pageCommonRewardsTip"};
        try{
            auto* ui=a.Global("L_UI");if(!ui||!a.Get(ui,"checkPageOpen")||!a.Get(ui,"close"))return;
            for(std::size_t i{};i<std::size(kPopups);++i){
                try{
                    if(!popupPages_.Open(a,ui,kPopups[i],now))continue;
                    a.Call(ui,"close",{a.String(kPopups[i])});
                    if(!popupLogged_[i]){popupLogged_[i]=true;Log(std::string("Automatic collection: closed reward popup ")+kPopups[i]+" (further closes are silent)");}
                }catch(...){}
            }
        }catch(...){}
    }
    bool Suspend(exploration::Access& a)noexcept{
        const auto now=GetTickCount64();
        try{
            if(!suspendedSince_){
                suspendedSince_=now;Log("Automatic collection: paused, the scene is not prepared (at "+Describe()+")");
                CancelTravel();
                try{effects_.Stop(a.r.View(),a.r.Api());}catch(...){}
                // Re-seek from where we are once the scene is back; a target we never reached may be chosen again.
                if(current_&&(phase_==Phase::Ground||phase_==Phase::Travel))visited_[scene_].erase(current_->id);
                phase_=Phase::Seek;current_.reset();seekSince_=0;seekLogged_=false;
            }
            if(now-suspendedSince_<=120000)return true;
            Log("Automatic collection: stopped, the scene stayed unavailable for 2 minutes");
        }catch(...){}
        suspendedSince_=0;return Cleanup(a);
    }
    void Halt(exploration::Access& a){
        suspendedSince_=0;
        popupLogged_.fill(false);popupCheck_=0;popupPages_.Reset();
        action_.store(Action::None);running_=false;phase_=Phase::Idle;current_.reset();waitSince_=0;
        std::exception_ptr first;
        try{CancelTravel();}catch(...){first=std::current_exception();}
        try{RestoreArea(a);}catch(...){if(!first)first=std::current_exception();}
        if(first)std::rethrow_exception(first);
    }
    bool Cleanup(exploration::Access& a)noexcept {
        std::exception_ptr first;
        try{Halt(a);}catch(...){first=std::current_exception();}
        try{effects_.Stop(a.r.View(),a.r.Api());}catch(...){if(!first)first=std::current_exception();}
        try{if(first)std::rethrow_exception(first);model_.store(nullptr);return true;}
        catch(const std::exception& error){Failure(error.what());}catch(...){Failure("Automatic collection cleanup failed");}
        return false;
    }
    bool Stop()noexcept{const bool saved=config_.Stop();return saved&&!Owned();}
    enum class Page { Collection, Pickup, Aura };
    void Draw(const CabbirdUiServiceV1* ui, Page page) {
        std::unique_lock lock(mutex_);
        const auto before = desired_;
        const auto check = [&](const char* key, const char* english, int& field) { ui->checkbox(ui->user, sdk::StringView(text_->Text(key, english)), &field); };
        const auto slider = [&](const char* key, const char* english, float& field, float low, float high) { ui->slider_float(ui->user, sdk::StringView(text_->Text(key, english)), &field, low, high); };
        const auto number = [&](const char* key, const char* english, int& field, unsigned low, unsigned high) {
            if (!ui->input_uint32) return;
            auto value = static_cast<std::uint32_t>(field);
            if (ui->input_uint32(ui->user, sdk::StringView(text_->Text(key, english)), &value, 1, 1)) field = static_cast<int>(std::clamp(value, low, high));
        };
        if (page == Page::Collection) {
            for (int group = 1; group <= 4; ++group) {
                constexpr const char* keys[]{"", "collection.chests", "collection.puzzles", "collection.resources", "collection.eggs"};
                constexpr const char* names[]{"", "Chests", "Puzzles and oculi", "Resources", "Kibo eggs"};
                int selected = (desired_.groups >> group) & 1;
                check(keys[group], names[group], selected);
                desired_.groups = selected ? desired_.groups | (1 << group) : desired_.groups & ~(1 << group);
            }
            if (ui->input_text && ui->input_text(ui->user, sdk::StringView(text_->Text("farm.keyword", "Collection names or IDs (separate with spaces)")), keyword_.data(), keyword_.size(), 0)) desired_.keyword = keyword_.data();
            slider("farm.settle", "Settle after landing (s)", desired_.settle, 0.5f, 10);
            slider("farm.stay", "Maximum time per target (s)", desired_.stay, 1.5f, 120);
            const auto action = [&](const char* key, const char* english, Action command) {
                if (ui->button(ui->user, sdk::StringView(text_->Text(key, english)), 0, 0)) action_.store(command);
            };
            action("farm.start", "Start automatic collection", Action::Start); action("farm.stop", "Stop automatic collection", Action::Stop);
            action("farm.skip", "Skip current collection target", Action::Skip); action("farm.reset", "Reset collection visits and counters", Action::Reset);
            action("farm.area", "Refresh nearby area", Action::Area);
        }
        if (page == Page::Pickup) {
            check("farm.pick", "Range pickup", desired_.pick); check("farm.pick-items", "Collectibles and kibo eggs", desired_.pickItems);
            check("farm.pick-chests", "Pick up chests", desired_.pickChests); check("farm.pick-oculus", "Pick up oculi", desired_.pickOculus);
            check("farm.pick-breakable", "Harvest trees, ores and crates", desired_.pickBreakable); check("farm.pick-idle", "Pick up while stopped", desired_.pickIdle);
            slider("farm.pick-range", "Pickup range (m)", desired_.pickRange, 3, 70); slider("farm.pick-interval", "Pickup interval (s)", desired_.pickInterval, 0.1f, 3);
            number("farm.pick-budget", "Pickup requests per pass", desired_.pickMaxSends, 1, 8);
        }
        if (page == Page::Aura) {
            check("farm.aura", "Collection combat aura", desired_.aura); check("farm.aura-idle", "Combat aura while stopped", desired_.auraIdle);
            check("farm.aura-flash", "Also attack shiny kibo", desired_.auraFlash); check("farm.aura-colorful", "Also attack colorful or special kibo", desired_.auraColorful);
            slider("farm.aura-radius", "Combat aura range (m)", desired_.auraRadius, 1, 200); slider("farm.aura-interval", "Combat aura interval (s)", desired_.auraInterval, 0.2f, 2);
            number("farm.aura-targets", "Combat targets per pass", desired_.auraTargets, 1, 20); number("farm.aura-hits", "Maximum hits per target", desired_.auraHits, 1, 64);
        }
        if (desired_ != before) Require(config_.Queue(Json(desired_)), "Automatic collection settings could not be queued");
        lock.unlock();
        if (const auto model = model_.load(); model) {
          if(page == Page::Collection && model->value("done",std::uint64_t{})>0){
            const auto done = std::to_string(model->value("done", 0)), gone = std::to_string(model->value("gone", 0)), remaining = std::to_string(model->value("remaining", 0));
            const std::string_view args[]{done, gone, remaining};
            ui->text(ui->user, sdk::StringView(text_->Format("farm.progress", "{0} stops, {1} cleared, {2} left", args)));
            const auto target = model->value("target", std::string{}); if (!target.empty()) ui->text(ui->user, sdk::StringView(target));
          }
          if(model->value("pickSent",std::uint64_t{})||model->value("auraHits",std::uint64_t{})){
            const auto pick=std::to_string(model->value("pickSent",std::uint64_t{})),hits=std::to_string(model->value("auraHits",std::uint64_t{})),kills=std::to_string(model->value("auraKills",std::uint64_t{}));
            const std::string_view args[]{pick,hits,kills};
            ui->text(ui->user,sdk::StringView(text_->Format("farm.worker-counts","Picked {0} - hits {1} - defeats {2}",args)));
          }
        }
        if (failed_.load()) ui->text(ui->user, sdk::StringView(text_->Text("farm.error", "Automatic collection failed; check the log")));
    }
private:
    enum class Phase{Idle=0,Seek=1,Ground=2,Travel=3,Settle=4,Stay=5};
    struct Area {bool active{};std::uint64_t riding{};ULONGLONG backAt{};};
    WorkerOptions Options()const {
        return {effective_.pick,effective_.pickItems,effective_.pickChests,effective_.pickOculus,effective_.pickBreakable,effective_.pickIdle,effective_.pickMaxSends,
            effective_.pickRange,effective_.pickInterval,effective_.aura,effective_.auraTargets,effective_.auraHits,effective_.auraFlash,effective_.auraColorful,effective_.auraIdle,effective_.auraRadius,effective_.auraInterval};
    }
    static std::string Fold(std::string value){for(auto& ch:value)if(ch>='A'&&ch<='Z')ch=static_cast<char>(ch-'A'+'a');return value;}
    // Splits the keyword field into several terms: ASCII space/comma/semicolon/pipe and the full-width
    // forms people type with a CJK IME (U+3000 space, U+FF0C comma, U+3001 enumeration comma, U+FF1B semicolon).
    static std::vector<std::string> Keywords(const std::string& value){
        std::vector<std::string> terms;std::string term;
        const auto flush=[&]{if(!term.empty()){terms.push_back(Fold(term));term.clear();}};
        for(std::size_t i=0;i<value.size();){
            const auto c=static_cast<unsigned char>(value[i]);
            if(c==' '||c=='\t'||c==','||c==';'||c=='|'){flush();++i;continue;}
            if(i+2<value.size()){
                const std::string_view three(value.data()+i,3);
                if(three=="\xE3\x80\x80"||three=="\xEF\xBC\x8C"||three=="\xE3\x80\x81"||three=="\xEF\xBC\x9B"){flush();i+=3;continue;}
            }
            term.push_back(value[i]);++i;
        }
        flush();return terms;
    }
    static bool MatchesAny(const std::vector<std::string>& keywords,const std::string& name,int id){
        if(keywords.empty())return true;
        const auto folded=Fold(name);const auto idText=std::to_string(id);
        for(const auto& keyword:keywords)if(folded.find(keyword)!=std::string::npos||idText.find(keyword)!=std::string::npos)return true;
        return false;
    }
    void Traverse(exploration::Access& a,exploration::Targets& targets,const CabbirdUnityPlayerSnapshotV1& player,ULONGLONG now){
        if(phase_==Phase::Seek){
            // Give an interrupted teleport time to settle before sending a new one.
            if(now<resumeAt_)return;
            if(!seekSince_)seekSince_=now;
            if(!targets.Ready()||targets.Scene()!=scene_){
                if(now-seekSince_>=5000&&!seekLogged_){seekLogged_=true;Log("Automatic collection: waiting for the target scan (ready="+std::to_string(targets.Ready())+", scan scene="+std::to_string(targets.Scene())+", run scene="+std::to_string(scene_)+")");}
                return;
            }
            const Vec3 origin{static_cast<float>(player.position[0]),static_cast<float>(player.position[1]),static_cast<float>(player.position[2])};
            const auto candidates=targets.FarmRows(a);const auto keywords=Keywords(runKeyword_);
            const auto active=effects_.ActiveIds(scene_);
            const exploration::Target* selected{};double nearest=std::numeric_limits<double>::infinity();int remaining{};
            int skipGroup{},skipVisited{},skipComplete{},skipWorker{},skipInactive{},skipSpot{},skipKeyword{};
            for(const auto& target:candidates){
                if(target.group<1||target.group>4||!(runGroups_&(1<<target.group))){++skipGroup;continue;}
                if(visited_[scene_].contains(target.id)){++skipVisited;continue;}
                if(target.complete){++skipComplete;continue;}
                if(std::find(active.begin(),active.end(),target.id)!=active.end()){++skipWorker;continue;}
                const auto distance=exploration::Distance(target.position,origin);
                if(target.spot&&distance<=1600){++skipSpot;continue;}
                if(!target.active&&distance<=1600){++skipInactive;continue;}
                if(!target.spot&&target.id>0&&exploration::Complete(a,target.id)){++skipComplete;continue;}
                if(!target.spot&&target.id>0&&!exploration::Active(a,target.id)&&distance<=1600){++skipInactive;continue;}
                if(!MatchesAny(keywords,target.name,target.id)){++skipKeyword;continue;}
                ++remaining;if(distance<nearest){selected=&target;nearest=distance;}
            }
            if(!selected){
                if(!emptyRevision_){emptyRevision_=targets.Revision()+1;targets.Refresh();return;}
                if(targets.Scanning()||targets.Revision()<emptyRevision_){
                    if(now-seekSince_>=5000&&!seekLogged_){seekLogged_=true;Log("Automatic collection: no target found yet, waiting for a rescan (scanning="+std::to_string(targets.Scanning())+", revision "+std::to_string(targets.Revision())+"/"+std::to_string(emptyRevision_)+")");}
                    return;
                }
                Log("Automatic collection: finished, no remaining targets (candidates "+std::to_string(candidates.size())+", group off "+std::to_string(skipGroup)+
                    ", visited "+std::to_string(skipVisited)+", complete "+std::to_string(skipComplete)+", being picked "+std::to_string(skipWorker)+
                    ", inactive within 40m "+std::to_string(skipInactive)+", egg spot within 40m "+std::to_string(skipSpot)+", keyword "+std::to_string(skipKeyword)+")");
                running_=false;phase_=Phase::Idle;remaining_=0;seekSince_=0;seekLogged_=false;return;
            }
            emptyRevision_=0;seekSince_=0;seekLogged_=false;remaining_=remaining-1;current_=*selected;groundAt_=now;phase_=Phase::Ground;hopPending_=true;moveRetryUntil_=0;
            MoveToTarget(a,player,true);visited_[scene_].insert(selected->id);return;
        }
        if(!current_)return;
        if(phase_==Phase::Ground){MoveToTarget(a,player,hopPending_);return;}
        if(phase_==Phase::Settle&&now>=phaseUntil_){phase_=Phase::Stay;phaseUntil_=now+static_cast<ULONGLONG>(effective_.stay*1000);stayStart_=now;stayCap_=phaseUntil_+8000;nextCheck_=now;return;}
        if(phase_==Phase::Stay){
            if(now>=phaseUntil_){
                // Keep waiting (up to 8 extra seconds) while the target's world unit is still streaming in.
                if(current_->id>0&&effects_.Loading(current_->id)&&now<stayCap_){phaseUntil_=now+500;return;}
                Trace("timed out",now);phase_=Phase::Seek;current_.reset();return;
            }
            if(now<nextCheck_)return;
            const auto presence=targets.Present(a,*current_);
            nextCheck_=now+(presence==exploration::Targets::Presence::Waiting?300:1000);
            if(presence==exploration::Targets::Presence::Gone){++gone_;Trace("cleared",now);phase_=Phase::Seek;current_.reset();return;}
            if(presence==exploration::Targets::Presence::Empty){Trace("no egg at",now);phase_=Phase::Seek;current_.reset();return;}
            // Leave early when the pickup worker already knows it cannot collect this target.
            if(current_->id>0&&effects_.Hopeless(current_->id)){Trace("skipped",now);phase_=Phase::Seek;current_.reset();}
        }
    }
    void MoveToTarget(exploration::Access& a,const CabbirdUnityPlayerSnapshotV1& player,bool first){
        Vec3 ground{};bool landing=Ground(a.r.View(),a.r.Api(),current_->position,ground);Vec3 point=current_->position;
        if(landing)point.y=ground.y<point.y-.5f?point.y+.55f:ground.y+.35f;
        else if(GetTickCount64()-groundAt_>=3500){landing=true;point.y+=.55f;Log("Automatic collection: no ground found near "+Describe()+", landing at target height");}
        else if(first)point.y+=1.2f;else return;
        Json move{{"x",point.x},{"y",point.y},{"z",point.z},{"landing",landing}};
        if(!RequestMove(move,player)){
            // The game refuses a teleport while an earlier one is still settling: retry for a few seconds,
            // then skip this target instead of ending the whole run.
            const auto now=GetTickCount64();
            if(!moveRetryUntil_)moveRetryUntil_=now+8000;
            if(now>=moveRetryUntil_)SkipTarget("teleport request refused for 8s");
            return;
        }
        moveRetryUntil_=0;if(first)hopPending_=false;
        if(landing)phase_=Phase::Travel;
    }
    void SkipTarget(const std::string& reason){
        Log("Automatic collection: skipped "+Describe()+" ("+reason+")");
        CancelTravel();phase_=Phase::Seek;current_.reset();hopPending_=false;moveRetryUntil_=0;
        if(++travelFailures_>=5){travelFailures_=0;throw std::runtime_error("Five collection targets in a row could not be reached ("+reason+")");}
    }
    void CheckArrival(ULONGLONG now){
        CabbirdUnityPlayerWriteResultV1 state{sizeof(state)};
        if(sdk::Succeeded(teleport_->state(teleport_->user,&state))&&state.request_sequence!=baseline_){
            const bool ours=state.entity_id==entity_&&std::equal(target_.begin(),target_.end(),state.applied_position)&&(!observed_||state.request_sequence==sequence_);
            // A result for an earlier (interrupted) request: ignore it and keep waiting for ours.
            if(!ours&&!observed_)baseline_=state.request_sequence;
            else{
                if(!ours||state.result_code>CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK){SkipTarget("teleport was refused, reverted or superseded");return;}
                sequence_=state.request_sequence;observed_=true;
                if(state.result_code==CABBIRD_UNITY_PLAYER_WRITE_V1_RESULT_OK){pending_=false;if(landing_){++done_;travelFailures_=0;phase_=Phase::Settle;phaseUntil_=now+static_cast<ULONGLONG>(effective_.settle*1000);ReleaseHold();}return;}
            }
        }
        if(now>=deadline_)SkipTarget("teleport verification timed out");
    }
    void RefreshArea(exploration::Access& a,exploration::Targets& targets){
        if(area_.active)return;
        auto* manager=a.Static("Lens.Gameplay.Modules.Azur.AzurWorld","mountMgr");Require(manager,"Mount manager is unavailable");
        const auto riding=a.r.Value<std::uint64_t>(a.Call(manager,"GetRideMountId"));
        const auto equipped=a.r.Value<std::uint64_t>(a.Call(manager,"GetEquipMountId"));
        Require(riding||equipped,"No mount is equipped");
        area_={true,riding,GetTickCount64()+2000};
        if(riding)a.Call(manager,"ReqLeaveMount",{a.Box<bool>(false),nullptr});
        else a.Call(manager,"ReqRideMount",{a.Box<std::uint64_t>(equipped),nullptr,nullptr,a.Box<bool>(false),a.Box<bool>(false),a.Box<std::int32_t>(a.r.Enum("Azur.Gameplay.PlayerModule.EMountPreloadSlot","Default"))});
        targets.RefreshRemote(a,true);
    }
    void RestoreArea(exploration::Access& a){
        if(!area_.active)return;
        auto* manager=a.Static("Lens.Gameplay.Modules.Azur.AzurWorld","mountMgr");Require(manager,"Mount manager is unavailable during area restoration");
        if(area_.riding)a.Call(manager,"ReqRideMount",{a.Box<std::uint64_t>(area_.riding),nullptr,nullptr,a.Box<bool>(false),a.Box<bool>(false),a.Box<std::int32_t>(a.r.Enum("Azur.Gameplay.PlayerModule.EMountPreloadSlot","Default"))});
        else a.Call(manager,"ReqLeaveMount",{a.Box<bool>(false),nullptr});
        area_={};
    }
    void Publish(){
        const auto stats=effects_.Stats();
        model_.store(std::make_shared<Json>(Json{{"running",running_},{"phase",static_cast<int>(phase_)},{"target",current_?current_->name:std::string{}},
            {"done",done_},{"gone",gone_},{"remaining",remaining_},{"pickSent",stats.pickSent},{"auraHits",stats.auraHits},{"auraKills",stats.auraKills}}));
    }
    bool Ground(const Runtime& runtime, const CabbirdIl2CppApiV2& extended, Vec3 target, Vec3& result) {
        static_assert(sizeof(Vec3) == sizeof(float) * 3);
        if (!align_) {
            auto* vector = methods_.Find(runtime, "UnityEngine.Vector3");
            std::uint32_t alignment{};
            Require(extended.il2cpp_class_is_valuetype(vector) && extended.il2cpp_class_value_size(vector, &alignment) == sizeof(Vec3) &&
                alignment == alignof(Vec3), "Unity Vector3 native value shape is incompatible");
            auto* nav = methods_.Find(runtime, "Lens.Gameplay.Modules.BigWorld.NavMeshManager");
            const auto* align = methods_.Resolve(runtime, nav, "AlignCollisionPosition", "UnityEngine.Vector3",
                {"UnityEngine.Vector3", "System.Int32"}, true);
            vertical_ = methods_.Resolve(runtime, nav, "VerticalSamplePosition", "System.Boolean",
                {"UnityEngine.Vector3", "UnityEngine.Vector3&", "System.Int32", "System.Int32", "System.Single"}, true);
            align_ = align;
        }
        const float bottom = target.y - 3.f;
        const auto valid = [&](const Vec3& point, const Vec3& from) {
            const float dx = point.x - from.x, dz = point.z - from.z;
            return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z) && point.y > -500.f && point.y < 2000.f &&
                dx * dx + dz * dz < 16.f && point.y >= bottom && point.y < from.y - 0.005f;
        };
        for (float y = target.y; y > bottom; y -= 1.2f) {
            Vec3 probe{target.x, y, target.z}; void* arguments[]{&probe, &collisionMask_};
            const auto point = methods_.Unbox<Vec3>(runtime, methods_.Invoke(runtime, align_, nullptr, arguments), "UnityEngine.Vector3");
            if (valid(point, probe)) { result = point; return true; }
        }
        Vec3 from = target, point = target;
        std::int32_t area = -1, depth = 3; float step = 0.5f;
        void* arguments[]{&from, &point, &area, &depth, &step};
        if (methods_.Unbox<bool>(runtime, methods_.Invoke(runtime, vertical_, nullptr, arguments), "System.Boolean") && valid(point, from)) {
            result = point; return true;
        }
        return false;
    }
    std::string Describe()const{
        if(!current_)return "-";
        return current_->kind+" #"+std::to_string(current_->id)+(current_->name.empty()?std::string{}:" "+current_->name);
    }
    void Log(const std::string& message)noexcept{
        try{if(core_&&core_->log)core_->log(core_->user,CABBIRD_CORE_LOG_LEVEL_V1_INFO,sdk::StringView(message));}catch(...){}
    }
    void Trace(const char* outcome,ULONGLONG now){
        if(!current_)return;
        const auto spent=now>stayStart_?now-stayStart_:0;
        std::string message="Automatic collection: "+std::string(outcome)+" "+Describe()+" after "+std::to_string(spent/1000)+"."+std::to_string(spent%1000/100)+"s";
        if(current_->id>0&&current_->source!="candidate"&&std::string_view(outcome)!="cleared")message+=" (pickup: "+effects_.Note(current_->id)+")";
        if(current_->kind=="KiboEgg"&&std::string_view(outcome)!="cleared")message+=" [eggs within 12m: "+effects_.NearbyEggs(current_->position)+"]";
        Log(message);
    }
    void Failure(std::string_view error) noexcept {
        failed_.store(true);
        try {
            if (lastFailure_ == error) return;
            lastFailure_ = error;
            if (core_ && core_->log) core_->log(core_->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, sdk::StringView("Automatic collection: UNAVAILABLE: " + std::string(error)));
        } catch (...) {}
    }
    void ReleaseHold() {
        if (!hold_.id) return;
        const auto status = motion_->release(motion_->user, hold_);
        Require(sdk::Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND || status.code == CABBIRD_STATUS_V1_UNAVAILABLE, "Automatic collection movement hold could not be released");
        hold_ = {};
    }
    void CancelTravel() { pending_ = false; ReleaseHold(); }
    bool RequestMove(const Json& model, const CabbirdUnityPlayerSnapshotV1& player) {
        CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)}; request.entity_id = player.entity_id;
        const char* names[]{"x", "y", "z"};
        for (int i{}; i < 3; ++i) {
            request.position[i] = model.at(names[i]).get<double>();
            Require(std::isfinite(request.position[i]), "Automatic collection destination is not finite");
        }
        if (!hold_.id) {
            CabbirdUnityPlayerMotionRequestV1 hold{sizeof(hold)}; hold.mode = CABBIRD_UNITY_PLAYER_MOTION_V1_HOLD_POSITION; hold.entity_id = player.entity_id;
            Require(sdk::Succeeded(motion_->acquire(motion_->user, &hold, &hold_)), "Automatic collection movement hold is unavailable");
            entity_ = player.entity_id; generation_ = player.generation;
        }
        CabbirdUnityPlayerWriteResultV1 previous{sizeof(previous)};
        baseline_ = sdk::Succeeded(teleport_->state(teleport_->user, &previous)) ? previous.request_sequence : 0;
        if (!sdk::Succeeded(teleport_->teleport(teleport_->user, &request))) return false;
        std::copy(std::begin(request.position), std::end(request.position), target_.begin());
        pending_ = true; observed_ = false; landing_ = model.at("landing").get<bool>(); deadline_ = GetTickCount64() + 5000;
        return true;
    }

    sdk::Localizer* text_{};
    const CabbirdCoreServiceV1* core_{};
    const CabbirdUnityPlayerServiceV1* player_{};
    const CabbirdUnityPlayerTeleportServiceV1* teleport_{};
    const CabbirdUnityPlayerMotionServiceV1* motion_{};
    ConfigStore config_;NativeWorkers effects_;
    cabbird::plugins::native_aura::Compatibility compatibility_;
    std::uint32_t stateMessage_{};std::vector<int> tipCodes_;
    Metadata methods_;const Method *align_{},*vertical_{};std::int32_t collisionMask_{};
    std::string profileError_,lastFailure_;
    std::mutex mutex_;Settings desired_,effective_;
    std::array<char,64> keyword_{};
    std::atomic<Action> action_{};std::atomic_bool failed_{};
    std::atomic<std::shared_ptr<const Json>> model_;
    CabbirdGenerationHandleV1 hold_{};std::array<double,3> target_{};
    std::uint64_t entity_{},generation_{},done_{},gone_{};
    std::uint32_t baseline_{},sequence_{},emptyRevision_{};
    exploration::PopupPages popupPages_;
    ULONGLONG deadline_{},phaseUntil_{},nextCheck_{},groundAt_{},waitSince_{},stayStart_{},stayCap_{},seekSince_{},suspendedSince_{},resumeAt_{},moveRetryUntil_{};bool seekLogged_{},hopPending_{};std::array<bool,3> popupLogged_{};ULONGLONG popupCheck_{};int travelFailures_{};
    bool configured_{},running_{},pending_{},observed_{},landing_{};
    Phase phase_{};int scene_{},runGroups_{},remaining_{};std::string runKeyword_;
    std::optional<exploration::Target> current_;std::map<int,std::set<int>> visited_;
    Area area_;
};
} // namespace exploration_farm
