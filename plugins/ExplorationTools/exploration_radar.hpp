#pragma once
#include "exploration_report.hpp"
#include "cabbird/plugin_support/native_reply.hpp"

namespace exploration {
class Radar final {
public:
    bool Owned() const noexcept { return reply_.Active(); }
    void Start(Access& a) {
        auto code = a.r.Enum("Protocal.ProtoID.CSProtoIDType", "CSProtoWorldObjSearch");
        native::RequireUnpooledReply(a.r, code);
        reply_.Reset(a.r); rows_ = Json::array(); error_.clear(); scene_ = a.Scene(); started_ = GetTickCount64(); ++sequence_;
        auto* request = a.r.New("Protocal.Cs.CSWorldObjSearchReq");
        a.Set(request, "searchType", a.Box<std::uint32_t>(static_cast<std::uint32_t>(a.r.Enum("Protocal.Cs.WorldObjSearchType", "WostPetSpecial"))));
        a.Set(request, "attributeFilter", a.Box<std::uint32_t>(0));
        a.Set(request, "searchCount", a.Box<std::uint32_t>(30));
        a.Set(request, "searchRange", a.Box<std::uint32_t>(500000));
        auto channel = a.r.Enum("Lens.Framework.Managers.NetChannel", "Main"); bool mask = false;
        reply_.Create(a.r);
        try {
            a.r.Invoke(a.r.Method("Azur.Gameplay.Core.Net.NetManager", "SendMessage", "System.Void",
                {"Protocal.ProtoID.CSProtoIDType", "ProtoBuf.IExtensible", "Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Boolean", "Lens.Framework.Managers.NetChannel"}, true),
                nullptr, {&code, request, reply_.Callback(a.r), &mask, &channel});
        } catch (...) { reply_.Reset(a.r); throw; }
    }
    void Poll(Access& a) {
        if (!reply_.Active()) return;
        if (a.Scene() != scene_) { reply_.Reset(a.r); rows_ = Json::array(); error_ = "Radar search belongs to a previous world"; return; }
        const auto response = reply_.Poll(a.r);
        if (!response) {
            if (GetTickCount64() - started_ >= 4200) { error_ = "Radar search timed out"; reply_.Reset(a.r); }
            return;
        }
        try {
            Require(response->code == 0, "Radar search was rejected by the game");
            Require(response->payload && a.r.Is(response->payload, a.r.Class("Protocal.Cs.SCWorldObjSearchRsp")), "Radar response type is incompatible");
            Json rows = Json::array(); std::size_t index{};
            for (auto* value : a.Items(a.Get(response->payload, "results"))) {
                auto* position = a.Get(value, "pos"); if (!position) continue;
                auto* converted = a.r.Invoke(a.r.Method("ProtoHelper", "ToClientPos", "UnityEngine.Vector3", {"Protocal.Cs.Position"}, true), nullptr, {position});
                const auto point = a.Position(converted); Require(Finite(point), "Radar target position is not finite");
                const int pet = a.Int(a.Get(value, "petId")); auto* row = pet > 0 ? a.Table("TDPetTable", pet) : nullptr;
                const auto id = -static_cast<std::int64_t>(sequence_ * 100000 + ++index);
                rows.push_back({{"id", id}, {"object_id", a.Int(a.Get(value, "objId"))}, {"name", row ? a.Name(row) : std::string{}},
                    {"source", "radar"}, {"group", 5}, {"rare", true}, {"special_type", a.Int(a.Get(value, "specialType"))},
                    {"completed", false}, {"active", true}, {"area_id", Area(a, point)}, {"x", point.x}, {"y", point.y}, {"z", point.z}});
            }
            rows_ = std::move(rows); reply_.Reset(a.r);
        } catch (...) { reply_.Reset(a.r); throw; }
    }
    // includeLive: whether the living kibo and monsters of the scene go into the returned
    // rows. liveOut, when given, still receives every living row so a caller can borrow
    // positions from them. Only rows that are actually returned take part in the
    // proximity de-duplication against the radar rows: with includeLive off, a radar row is
    // never swallowed by a live row that the caller is about to discard.
    Json Items(Access& a, Targets& targets, bool includeLive = true, Json* liveOut = nullptr) {
        Poll(a); Json result = Json::array(); Json living = Json::array();
        // Neither listing nor borrowing live rows means the scene scan has nothing to do.
        if (includeLive || liveOut) for (auto& target : targets.Live(a, true)) {
            if (includeLive) target.area = Area(a, target.position);
            auto row = TargetJson(target);
            if (liveOut && includeLive) result.push_back(row);
            if (liveOut) living.push_back(std::move(row));
            else result.push_back(std::move(row));
        }
        if (liveOut) *liveOut = std::move(living);
        if (scene_ == a.Scene()) for (const auto& row : rows_) {
            bool duplicate{};
            const Vec3 point{row.at("x").get<float>(), row.at("y").get<float>(), row.at("z").get<float>()};
            if (includeLive) for (const auto& live : result)
                if (Distance(point, {live.at("x").get<float>(), live.at("y").get<float>(), live.at("z").get<float>()}) < 25) { duplicate = true; break; }
            if (!duplicate) result.push_back(row);
        }
        return result;
    }
    Vec3 PositionFor(Access& a, std::int64_t id) const {
        Require(scene_ == a.Scene(), "Radar target belongs to a previous search world");
        for (const auto& row : rows_) if (row.at("id").get<std::int64_t>() == id) return {row.at("x").get<float>(), row.at("y").get<float>(), row.at("z").get<float>()};
        throw std::runtime_error("Radar target expired; refresh the search");
    }
    std::string_view Error() const noexcept { return error_; }
    void Stop(native::Runtime& r) noexcept { reply_.Reset(r); rows_.clear(); }
private:
    static int Area(Access& a, Vec3 point) {
        auto* manager = a.Static("Lens.Gameplay.Modules.Azur.AzurWorld", "WorldMapMgr");
        int scene = a.Scene(); const auto* method = a.r.Method(a.r.Api().v1.il2cpp_object_get_class(manager), "GetItemAreaIdWithPos", "System.Int32", {"System.Int32", "UnityEngine.Vector3"});
        return Report::PrimaryArea(a,scene,a.r.Value<std::int32_t>(a.r.Invoke(method, manager, {&scene, &point})));
    }
    native::ReplyInbox reply_;
    Json rows_ = Json::array();
    int scene_{};
    std::uint64_t sequence_{};
    ULONGLONG started_{};
    std::string error_;
};
} // namespace exploration
