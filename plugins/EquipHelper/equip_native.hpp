#pragma once

// Game access for EquipHelper. Every function runs inside one Game with_runtime_v2 callback;
// only plain values and the reply inbox's GC handles outlive it. Requests go through the
// game's own AccessoryManager and SoulEssenceManager methods, the same ones its bag pages use.
#include "cabbird/plugin_support/inventory_native.hpp"
#include "cabbird/plugin_support/native_reply.hpp"
#include "equip_rules.hpp"

#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace equiphelper::game {
using cabbird::plugins::native::Object;
using cabbird::plugins::native::ReplyInbox;
using cabbird::plugins::native::Runtime;
namespace inventory = cabbird::plugins::inventory;

constexpr auto kAccessoryManager = "Azur.Gameplay.PlayerModule.AccessoryManager";
constexpr auto kSoulManager = "Lens.Gameplay.Modules.BigWorld.SoulEssenceManager";
constexpr auto kCallback = "Azur.Gameplay.Core.Net.OnNetMsgCallback";
constexpr auto kLangString = "Lens.Gameplay.Modules.BigWorld.Config.LangString";

// Server codes the runner reacts to; the rest are only reported.
constexpr std::int32_t kTooFrequent = 10208;
// Local outcomes, negative so they never collide with server codes.
constexpr std::int32_t kNoReply = -1;
constexpr std::int32_t kUnconfirmed = -2;
constexpr std::int32_t kAccountChanged = -3;
constexpr std::int32_t kCancelled = -4;
constexpr std::int32_t kUnavailable = -5;
constexpr std::int32_t kSendFailed = -6;

inline bool TablesReady(Runtime& r) {
    return r.Value<bool>(r.Invoke(r.Method("Azur.Gameplay.Core.Table.TableMgr", "TableLoadReady", "System.Boolean", {}, true)));
}
inline Object* Manager(Runtime& r, Kind kind) {
    return kind == Kind::Accessory
        ? inventory::Static(r, inventory::World, "get_AccessoryMgr", kAccessoryManager)
        : inventory::Static(r, inventory::World, "get_SoulEssenceMgr", kSoulManager);
}
// Owned item guids, read once per scan.
inline std::vector<std::int32_t> Guids(Runtime& r, Object* manager, Kind kind) {
    if (kind == Kind::Accessory)
        return r.Ints(inventory::Call(r, manager, "getAccessoryGuidList", "System.Collections.Generic.List<System.Int32>"), 10000);
    std::vector<std::int32_t> result;
    for (auto* key : r.Keys(inventory::Call(r, manager, "getSoulEssenceMap", "@ref"), 10000))
        result.push_back(r.Value<std::int32_t>(key));
    return result;
}
inline Object* Find(Runtime& r, Object* manager, Kind kind, std::int32_t guid) {
    auto id = guid;
    return inventory::Call(r, manager, kind == Kind::Accessory ? "getAccessory" : "getsoulessenceItem", "@ref",
        {"System.Int32"}, {&id});
}

struct ConfigInfo {
    bool known{};
    int rarity{}, slot{}, set{};
    bool decomposable{true};
    std::string name;   // the client's own text
};

// Table rows by config id, read once per session. The accessory and soul essence tables are
// global (bag sync and reward popups read them everywhere), so GetData runs without a scene
// check; a row whose id does not answer back is treated as unknown and never touched.
class Tables final {
public:
    const ConfigInfo& Get(Runtime& r, Kind kind, int id) {
        auto& cache = kind == Kind::Accessory ? accessory_ : soul_;
        if (const auto found = cache.find(id); found != cache.end()) return found->second;
        ConfigInfo info;
        if (auto* row = Row(r, kind == Kind::Accessory ? "TDAccessoryTable" : "TDSoulessenceTable",
                kind == Kind::Accessory ? "TDAccessory" : "TDSoulessence", id)) {
            info.known = true;
            info.rarity = Int(r, row, "get_rarity");
            info.name = Name(r, row);
            if (kind == Kind::Accessory) {
                info.slot = Int(r, row, "get_type");
                info.set = Int(r, row, "get_setId");
            } else {
                info.decomposable = !inventory::ReadText(r, inventory::Call(r, row, "get_decomposed", "System.String")).empty();
            }
        }
        return cache.emplace(id, std::move(info)).first->second;
    }
    const std::string& SetName(Runtime& r, int set) {
        if (const auto found = sets_.find(set); found != sets_.end()) return found->second;
        std::string name;
        if (set > 0) if (auto* row = Row(r, "TDAccessorySetTable", "TDAccessorySet", set)) name = Name(r, row);
        return sets_.emplace(set, std::move(name)).first->second;
    }
    void Clear() { accessory_.clear(); soul_.clear(); sets_.clear(); }

private:
    static int Int(Runtime& r, Object* row, const char* getter) {
        return r.Value<std::int32_t>(inventory::Call(r, row, getter, "System.Int32"));
    }
    static std::string Name(Runtime& r, Object* row) {
        auto* text = inventory::Call(r, row, "get_name", kLangString);
        return text ? inventory::ReadText(r, inventory::Call(r, text, "get_value", "System.String")) : std::string{};
    }
    static Object* Row(Runtime& r, std::string_view table, std::string_view row, int id) {
        // GetData answers a missing id with an all-zero row, whose id 0 would echo an id of 0.
        if (id <= 0) return nullptr;
        auto key = static_cast<std::int32_t>(id);
        bool errors = false;
        auto* value = r.Invoke(r.Method("Azur.Gameplay.Table." + std::string(table), "GetData",
            "Azur.Gameplay.Table." + std::string(row), {"System.Int32", "System.Boolean"}, true), nullptr, {&key, &errors});
        return value && Int(r, value, "get_id") == id ? value : nullptr;
    }
    std::unordered_map<int, ConfigInfo> accessory_, soul_;
    std::unordered_map<int, std::string> sets_;
};

inline Item ReadItem(Runtime& r, Tables& tables, Kind kind, Object* object) {
    Item item;
    item.guid = r.Read<std::int32_t>(object, "guid", "System.Int32");
    item.level = r.Read<std::int32_t>(object, "level", "System.Int32");
    item.equipped = r.Read<std::uint64_t>(object, "wearHero", "System.UInt64") != 0;
    item.locked = r.Read<bool>(object, "bLock", "System.Boolean");
    if (kind == Kind::Accessory) {
        item.config = r.Read<std::int32_t>(object, "accessoryId", "System.Int32");
        item.star = static_cast<int>(r.Read<std::uint32_t>(object, "grade", "System.UInt32"));
        item.quality = static_cast<int>(r.Read<std::uint32_t>(object, "quality", "System.UInt32"));
        const auto score = r.Read<float>(object, "score", "System.Single");
        item.score = std::isfinite(score) ? static_cast<int>(std::lround(score)) : 0;
    } else {
        item.config = r.Read<std::int32_t>(object, "soulEssenceId", "System.Int32");
        item.star = r.Read<std::int32_t>(object, "star", "System.Int32");
        const auto exp = r.Read<std::uint32_t>(object, "exp", "System.UInt32");
        item.exp = exp > 0x7fffffffu ? 0x7fffffff : static_cast<int>(exp);
    }
    const auto& info = tables.Get(r, kind, item.config);
    item.known = info.known;
    item.rarity = info.rarity;
    item.slot = info.slot;
    item.set = info.set;
    item.decomposable = info.decomposable;
    return item;
}

inline Object* UIntArray(Runtime& r, const std::vector<std::int32_t>& values) {
    auto* array = r.Array(r.Class("System.UInt32"), values.size());
    for (std::size_t i{}; i < values.size(); ++i) r.ArraySet(array, i, r.Box(static_cast<std::uint32_t>(values[i])));
    return array;
}

enum class Action : int { Lock = 0, Unlock = 1, Smelt = 2 };

struct Pace {
    double delay{1.0};       // seconds between two requests
    std::size_t batch{1};    // items per smelt request; lock requests carry one item
    double timeout{12.0};    // seconds to wait for a reply, and for a smelt to leave the bag
};

// One action over a fixed list of guids, one request in flight. Every item is read again right
// before its request, including a request sent again after "too frequent", and dropped when the
// predicate refuses it now. A lock counts once the server answers 0 (the game then updates the
// item itself); a smelt counts once its items have left the bag. A smelt that is answered but
// never leaves the bag stops the run unconfirmed and is not sent again. A step that keeps failing
// for longer than the reply timeout ends the run.
class Runner final {
public:
    using Allowed = std::function<bool(Runtime&, Object*)>;

    void Begin(Runtime& r, std::uint32_t owner, Kind kind, Action action, std::vector<std::int32_t> guids) {
        Reset(r);
        kind_ = kind; action_ = action; owner_ = owner; guids_ = std::move(guids);
        active_ = true;
    }
    void Tick(Runtime& r, std::uint64_t now, const Pace& pace, const Allowed& allowed) {
        if (!active_) return;
        const auto timeout = static_cast<std::uint64_t>(pace.timeout * 1000.0);
        try {
            Step(r, now, timeout, pace, allowed);
            failingSince_ = 0;
        } catch (...) {
            if (active_) {
                if (failingSince_ == 0) failingSince_ = now;
                else if (now - failingSince_ >= timeout) Finish(r, kUnavailable);
            }
            throw;
        }
    }
    // Stops between requests. Items of a sent smelt that have already left the bag count; true when
    // a sent request may still be processed, so the bag changes after the run has stopped.
    bool Cancel(Runtime& r) noexcept {
        if (!active_) return false;
        const bool pending = state_ != State::Pausing;
        try {
            if (pending && action_ == Action::Smelt)
                if (auto* manager = Manager(r, kind_)) done_ += static_cast<int>(flight_.size() - Remaining(r, manager));
        } catch (...) {}
        Finish(r, kCancelled);
        return pending;
    }
    void Reset(Runtime& r) noexcept {
        inbox_.Reset(r);
        Clear();
    }
    // Forgets the run without touching the game; the reply inbox's handles are released apart.
    void Clear() noexcept {
        guids_.clear(); flight_.clear();
        next_ = 0; done_ = 0; skipped_ = 0; code_ = 0; busy_ = 0;
        resume_ = 0; deadline_ = 0; failingSince_ = 0; owner_ = 0;
        state_ = State::Pausing; active_ = false; finished_ = false;
    }
    // Outside the Game domain: frees the inbox's GC handles through the service and forgets the run.
    bool ReleaseHandles(const CabbirdIl2CppServiceV2* service) noexcept {
        const bool released = inbox_.Release(service);
        Clear();
        return released;
    }
    bool HasHandles() const noexcept { return inbox_.Active(); }

    bool Active() const noexcept { return active_; }
    bool Finished() const noexcept { return finished_; }
    Kind GetKind() const noexcept { return kind_; }
    Action GetAction() const noexcept { return action_; }
    int Total() const noexcept { return static_cast<int>(guids_.size()); }
    int Done() const noexcept { return done_; }
    int Skipped() const noexcept { return skipped_; }
    std::int32_t Code() const noexcept { return code_; }

private:
    enum class State { Pausing, Waiting, Confirming };
    void Step(Runtime& r, std::uint64_t now, std::uint64_t timeout, const Pace& pace, const Allowed& allowed) {
        if (inventory::Owner(r) != owner_) { Finish(r, kAccountChanged); return; }
        auto* manager = Manager(r, kind_);
        if (!manager) { Finish(r, kUnavailable); return; }
        if (state_ == State::Waiting) {
            const auto reply = inbox_.Poll(r);
            if (!reply) {
                if (now >= deadline_) {
                    if (action_ == Action::Smelt) done_ += static_cast<int>(flight_.size() - Remaining(r, manager));
                    Finish(r, kNoReply);
                }
                return;
            }
            inbox_.Reset(r);
            if (reply->code == 0 && action_ == Action::Smelt) {
                state_ = State::Confirming; deadline_ = now + timeout;
            } else if (reply->code == 0) {
                Settle(r, now, pace);
            } else if (reply->code == kTooFrequent && busy_ < 3) {
                // Keep the same flight and wait longer; it is checked again before it is resent.
                ++busy_;
                state_ = State::Pausing;
                resume_ = now + static_cast<std::uint64_t>(pace.delay * 1000.0) * (2ULL << busy_);
            } else {
                Finish(r, reply->code);
            }
            return;
        }
        if (state_ == State::Confirming) {
            // getAccessory / getsoulessenceItem return null once the bag update removed the item.
            const auto remaining = Remaining(r, manager);
            if (remaining == 0) Settle(r, now, pace);
            else if (now >= deadline_) { done_ += static_cast<int>(flight_.size() - remaining); Finish(r, kUnconfirmed); }
            return;
        }
        if (now < resume_) return;
        const auto check = [&](std::int32_t guid) {
            auto* item = Find(r, manager, kind_, guid);
            return item && allowed(r, item);
        };
        if (!flight_.empty()) {
            // A flight held back by "too frequent": the player may have changed it meanwhile.
            std::vector<std::int32_t> kept;
            for (const auto guid : flight_) {
                if (check(guid)) kept.push_back(guid);
                else ++skipped_;
            }
            flight_ = std::move(kept);
            if (flight_.empty()) busy_ = 0;
        }
        if (flight_.empty()) {
            const auto batch = action_ == Action::Smelt ? std::max<std::size_t>(1, pace.batch) : 1;
            while (next_ < guids_.size() && flight_.size() < batch) {
                const auto guid = guids_[next_];
                if (check(guid)) flight_.push_back(guid);
                else ++skipped_;
                ++next_;
            }
            if (flight_.empty()) { Finish(r, 0); return; }
        }
        Send(r, manager, now, timeout);
    }
    std::size_t Remaining(Runtime& r, Object* manager) const {
        std::size_t remaining{};
        for (const auto guid : flight_) remaining += Find(r, manager, kind_, guid) ? 1 : 0;
        return remaining;
    }
    void Settle(Runtime& r, std::uint64_t now, const Pace& pace) {
        done_ += static_cast<int>(flight_.size());
        flight_.clear(); busy_ = 0;
        if (next_ >= guids_.size()) { Finish(r, 0); return; }   // nothing left to wait for
        state_ = State::Pausing;
        resume_ = now + static_cast<std::uint64_t>(pace.delay * 1000.0);
    }
    void Finish(Runtime& r, std::int32_t code) noexcept {
        inbox_.Reset(r);
        flight_.clear();
        code_ = code; active_ = false; finished_ = true; state_ = State::Pausing;
    }
    void Send(Runtime& r, Object* manager, std::uint64_t now, std::uint64_t timeout) {
        try {
            // Install the inbox before invoking: the game may answer synchronously.
            inbox_.Create(r);
            state_ = State::Waiting; deadline_ = now + timeout;
            auto* callback = inbox_.Callback(r);
            if (action_ != Action::Smelt) {
                bool lock = action_ == Action::Lock;
                if (kind_ == Kind::Accessory) {
                    auto guid = flight_.front();
                    inventory::Call(r, manager, "req_setLockAccessory", "System.Void",
                        {"System.Int32", "System.Boolean", kCallback}, {&guid, &lock, callback});
                } else {
                    auto guid = static_cast<std::uint32_t>(flight_.front());
                    inventory::Call(r, manager, "req_lockSoulEssence", "System.Void",
                        {"System.UInt32", "System.Boolean", kCallback}, {&guid, &lock, callback});
                }
            } else if (kind_ == Kind::Accessory) {
                // The first argument names a home building in the protocol, but the game never
                // writes it into the request; its own smelt page passes 1.
                std::int32_t building = 1;
                inventory::Call(r, manager, "req_CSProtoAccessorySmeltOrnament", "System.Void",
                    {"System.Int32", "System.UInt32[]", kCallback}, {&building, UIntArray(r, flight_), callback});
            } else {
                inventory::Call(r, manager, "req_decomposeSoulEssence", "System.Void",
                    {"System.UInt32[]", kCallback}, {UIntArray(r, flight_), callback});
            }
        } catch (...) { Finish(r, kSendFailed); throw; }
    }

    ReplyInbox inbox_;
    Kind kind_{Kind::Accessory};
    Action action_{Action::Lock};
    std::uint32_t owner_{};
    std::vector<std::int32_t> guids_, flight_;
    std::size_t next_{};
    int done_{}, skipped_{}, busy_{};
    std::int32_t code_{};
    std::uint64_t resume_{}, deadline_{}, failingSince_{};
    State state_{State::Pausing};
    bool active_{}, finished_{};
};

} // namespace equiphelper::game
