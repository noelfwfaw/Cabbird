#pragma once

// Elemental Stone Furnace (元素石炉) particle auto-balancer:
// - Reads conversion recipes from TDProducts + TDProductsMaterialGroup (currency type 10 -> 10)
//   and live balances + caps from HomeStore / ParticleStore.
// - Never converts rare particles (Light/Dark) into common particles (1:1 loss).
// - Balances same-tier spreads first (Common<->Common 3:1, Rare<->Rare 3:1), optionally converts
//   excess Common -> Rare (10:1) when toggled, and guards against storage-cap overflow.
#include "cabbird/plugin_support/xlua_values.hpp"
#include "mill_native.hpp"
#include "workshop_native.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cabbird::plugins::element_furnace {
using Clock = std::chrono::steady_clock;
using native::Object;
using native::Runtime;

constexpr std::int32_t kCurrencyType = 10;
constexpr int kDefaultMinSpread = 20;
constexpr std::size_t kMaxGroupTableRows = 10000;

struct ParticleOption {
    int selectId{};
    int srcCurrency{};
    int cost{};
};

struct ParticleRecipe {
    int recipeId{};
    int dstCurrency{};
    int yield{1};
    int slotLimit{500};
    bool rare{};
    std::vector<ParticleOption> options;
};

struct ParticleStatus {
    int currency{};
    std::string name;
    int have{};
    int cap{};
    int queued{};
    bool rare{};
    bool atMax{false};
};

struct BalanceStep {
    int recipeId{};
    int selectId{};
    int srcCurrency{};
    int dstCurrency{};
    int cost{};
    int units{};
    int yield{1};
};

struct TickResult {
    enum class Outcome { Idle, Sent, Wait, Full, NoSite };
    Outcome outcome{Outcome::Idle};
    int collected{};
    int sentUnits{};
    int sentSrc{};
    int sentDst{};
    int confirmedUnits{};
    int confirmedSrc{};
    int confirmedDst{};
    int refusedSrc{};
    int refusedDst{};
    home_schedule::Wake wake;
};

// Pure planner shared between live runtime and unit tests.
inline std::optional<BalanceStep> PlanBalance(const std::vector<ParticleRecipe>& recipes,
                                              const std::vector<ParticleStatus>& statuses,
                                              bool allowCommonToRare,
                                              int minSpread = kDefaultMinSpread) {
    if (recipes.empty() || statuses.empty()) return std::nullopt;
    std::map<int, const ParticleStatus*> statusByCur;
    std::map<int, bool> isRare;
    for (const auto& s : statuses) {
        statusByCur[s.currency] = &s;
        if (s.rare) isRare[s.currency] = true;
    }
    for (const auto& r : recipes) {
        if (r.rare) isRare[r.dstCurrency] = true;
        for (const auto& opt : r.options) {
            // High exchange ratio (e.g. 10:1) marks destination as rare and sources as common.
            if (opt.cost >= 6) isRare[r.dstCurrency] = true;
        }
    }

    auto rareOf = [&](int cur) -> bool {
        const auto it = isRare.find(cur);
        return it != isRare.end() && it->second;
    };

    // Tier 1: Same-tier equilibrium (Common <-> Common, Rare <-> Rare).
    // Tier 2: Common -> Rare (when allowCommonToRare is enabled).
    struct Candidate {
        int tier{};     // 1 = same-tier, 2 = common->rare, 3 = cap overflow rescue
        int score{};    // higher is higher priority
        int effDst{};   // lower is better
        BalanceStep step;
    };
    std::optional<Candidate> best;
    const auto consider = [&](const Candidate& c) {
        if (c.step.units <= 0) return;
        if (!best) { best = c; return; }
        if (c.tier != best->tier) {
            if (c.tier < best->tier) best = c;
            return;
        }
        if (c.score != best->score) {
            if (c.score > best->score) best = c;
            return;
        }
        if (c.effDst != best->effDst) {
            if (c.effDst < best->effDst) best = c;
            return;
        }
        if (c.step.dstCurrency != best->step.dstCurrency) {
            if (c.step.dstCurrency < best->step.dstCurrency) best = c;
            return;
        }
        if (c.step.srcCurrency < best->step.srcCurrency) best = c;
    };

    for (const auto& rec : recipes) {
        if (rec.yield <= 0 || rec.slotLimit <= 0) continue;
        const auto dstIt = statusByCur.find(rec.dstCurrency);
        if (dstIt == statusByCur.end()) continue;
        const auto& dst = *dstIt->second;
        if (dst.atMax) continue;
        const int effDst = dst.have + dst.queued;
        const bool usableCap = dst.cap > 0 && dst.have < dst.cap;
        const int headroom = usableCap ? std::max(0, dst.cap - effDst) : INT32_MAX;
        if (headroom < rec.yield) continue;
        const bool dstRare = rareOf(rec.dstCurrency);

        for (const auto& opt : rec.options) {
            if (opt.cost <= 0 || opt.srcCurrency <= 0 || opt.srcCurrency == rec.dstCurrency) continue;
            const auto srcIt = statusByCur.find(opt.srcCurrency);
            if (srcIt == statusByCur.end()) continue;
            const auto& src = *srcIt->second;
            const int effSrc = src.have;
            if (effSrc < opt.cost) continue;
            const bool srcRare = rareOf(opt.srcCurrency);

            // Never convert rare particles into common particles (1:1 loss).
            if (srcRare && !dstRare) continue;

            const int maxByStock = effSrc / opt.cost;
            const int maxByHeadroom = headroom == INT32_MAX ? rec.slotLimit : (headroom / rec.yield);
            const int hardCap = std::min({maxByStock, maxByHeadroom, rec.slotLimit});
            if (hardCap <= 0) continue;

            const int diff = effSrc - effDst;
            if (srcRare == dstRare) {
                const int threshold = std::max(opt.cost + rec.yield, minSpread);
                if (diff >= threshold) {
                    const int units = std::min(hardCap, diff / (opt.cost + rec.yield));
                    if (units > 0) {
                        consider({1, diff, effDst,
                                  {rec.recipeId, opt.selectId, opt.srcCurrency, rec.dstCurrency, opt.cost, units, rec.yield}});
                        continue;
                    }
                }
            } else if (!srcRare && dstRare && allowCommonToRare) {
                const int threshold = std::max(opt.cost + rec.yield, minSpread);
                if (diff >= threshold) {
                    const int units = std::min(hardCap, diff / (opt.cost + rec.yield));
                    if (units > 0) {
                        consider({2, diff, effDst,
                                  {rec.recipeId, opt.selectId, opt.srcCurrency, rec.dstCurrency, opt.cost, units, rec.yield}});
                        continue;
                    }
                }
            }

            // Tier 3: Source is at cap or approaching its known cap — drain excess into lowest destination with headroom.
            const bool srcUsableCap = src.cap > 0 && src.have < src.cap;
            int needUnits = 0;
            if (src.atMax) {
                needUnits = std::max(1, (30 + opt.cost - 1) / opt.cost);
            } else if (srcUsableCap) {
                const int margin = std::max(30, opt.cost * 3);
                const int softCap = std::max(0, src.cap - margin);
                if (effSrc >= softCap) {
                    const int excess = effSrc - softCap;
                    needUnits = std::max(1, (excess + opt.cost - 1) / opt.cost);
                }
            }
            if (needUnits > 0) {
                const int units = std::min(hardCap, needUnits);
                if (units > 0) {
                    // Prefer same-tier target before cross-tier overflow.
                    const int tierBoost = (srcRare == dstRare ? 1000000 : 0) - effDst;
                    consider({3, tierBoost, effDst,
                              {rec.recipeId, opt.selectId, opt.srcCurrency, rec.dstCurrency, opt.cost, units, rec.yield}});
                }
            }
        }
    }

    return best ? std::optional<BalanceStep>(best->step) : std::nullopt;
}

inline std::optional<std::array<int, 3>> ParseTripleInts(const std::vector<std::int32_t>& ints) {
    if (ints.size() < 3 || ints[0] <= 0 || ints[1] <= 0 || ints[2] <= 0) return std::nullopt;
    return std::array<int, 3>{ints[0], ints[1], ints[2]};
}

inline void AppendIntTokenList(std::string_view text, std::vector<int>& out) {
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && text[i] != '-' && (text[i] < '0' || text[i] > '9')) ++i;
        if (i >= text.size()) break;
        const bool neg = text[i] == '-';
        if (neg) ++i;
        std::int64_t val = 0;
        bool hasDigit = false;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            hasDigit = true;
            if (val <= INT32_MAX) val = val * 10 + (text[i] - '0');
            ++i;
        }
        if (hasDigit && !neg && val > 0 && val <= INT32_MAX) out.push_back(static_cast<int>(val));
    }
}

inline std::vector<mill::Building> Furnaces(Runtime& r, std::int32_t groupId) {
    if (groupId <= 0) return {};
    return workshop::Buildings(r, {groupId});
}

class CurrencyReader {
public:
    CurrencyReader(Runtime& r, Object* productModule) : r_(r), module_(productModule) {
        try {
            lua_.emplace(r_);
            auto* stores = lua_->Get(lua_->GetGlobal("L_StoreManager"), "_stores");
            auto* ps = lua_->Get(stores, "L_PlayerStore");
            if (lua_->IsTable(ps)) playerStore_ = ps;
            else lastErr_ = "L_PlayerStore not table";
        } catch (const std::exception& e) {
            lua_.reset();
            lastErr_ = e.what();
        } catch (...) {
            lua_.reset();
            lastErr_ = "lua init failed";
        }
    }

    int Balance(std::int32_t currencyId) {
        if (currencyId <= 0) return 0;
        if (lua_ && playerStore_) {
            try {
                const auto res = lua_->CallMethod(playerStore_, "getCurrencyNum", {lua_->Box<std::int32_t>(currencyId)});
                if (!res.empty() && res.front()) {
                    const double val = lua_->Number(res.front());
                    if (std::isfinite(val)) {
                        usedLua_ = true;
                        return static_cast<int>(std::clamp<double>(val, 0.0, static_cast<double>(INT32_MAX)));
                    }
                }
            } catch (const std::exception& e) {
                if (lastErr_.empty()) lastErr_ = e.what();
            } catch (...) {
                if (lastErr_.empty()) lastErr_ = "lua balance failed";
            }
        }
        if (module_) {
            try {
                std::int32_t itemType = kCurrencyType;
                std::int32_t id = currencyId;
                if (const auto* m = r_.TryMethod(r_.Api().v1.il2cpp_object_get_class(module_),
                                                 "GetItemNum", "System.Int32", {"System.Int32", "System.Int32"})) {
                    usedCs_ = true;
                    return std::max(0, r_.Value<std::int32_t>(r_.Invoke(m, module_, {&itemType, &id})));
                }
            } catch (const std::exception& e) {
                if (lastErr_.empty()) lastErr_ = e.what();
            } catch (...) {}
        }
        return 0;
    }

    int Cap(std::int32_t currencyId) {
        if (currencyId <= 0 || !lua_ || !playerStore_) return 0;
        for (const char* method : {"getCurrencyMaxNum", "getCurrencyUpperLimit", "getCurrencyLimit"}) {
            try {
                Object* fn = lua_->Get(playerStore_, method);
                if (!lua_->IsFunction(fn)) continue;
                const auto res = lua_->CallMethod(playerStore_, method, {lua_->Box<std::int32_t>(currencyId)});
                if (!res.empty() && res.front()) {
                    const double val = lua_->Number(res.front());
                    if (std::isfinite(val) && val > 0.0)
                        return static_cast<int>(std::clamp<double>(val, 0.0, static_cast<double>(INT32_MAX)));
                }
            } catch (...) {}
        }
        return 0;
    }

    std::string SourceTag() const {
        if (usedLua_ && usedCs_) return "lua+cs";
        if (usedLua_) return "lua";
        if (usedCs_) return "cs";
        return lastErr_.empty() ? "none" : ("none(" + lastErr_ + ")");
    }

private:
    Runtime& r_;
    Object* module_{};
    std::optional<xlua::Values> lua_;
    Object* playerStore_{};
    bool usedLua_{};
    bool usedCs_{};
    std::string lastErr_;
};

inline int CurrencyBalance(Runtime& r, Object* productModule, std::int32_t currencyId) {
    return CurrencyReader(r, productModule).Balance(currencyId);
}

struct CurrencyCapInfo {
    int cap{};
    int upper{};
    int hold{};
    bool atMax{};
};

inline CurrencyCapInfo ReadCurrencyCap(Runtime& r, Object* store, Object* particleStore, CurrencyReader& reader,
                                       std::int32_t currencyId, int have) {
    CurrencyCapInfo info;
    if (currencyId <= 0) return info;
    if (particleStore) {
        try {
            if (const auto* m = r.TryMethod(r.Api().v1.il2cpp_object_get_class(particleStore),
                                            "IsElementCurrencyAtMax", "System.Boolean", {"System.Int32"})) {
                std::int32_t id = currencyId;
                info.atMax = r.Value<bool>(r.Invoke(m, particleStore, {&id}));
            }
        } catch (...) {}
    }
    if (store) {
        try {
            std::int32_t id = currencyId;
            if (const auto* m = r.TryMethod(r.Api().v1.il2cpp_object_get_class(store),
                                            "GetElementUpperLimit", "System.Int32", {"System.Int32"})) {
                info.upper = std::max(0, r.Value<std::int32_t>(r.Invoke(m, store, {&id})));
            }
        } catch (...) {}
    }
    try {
        if (auto* row = mill::Row(r, "TDCurrency", currencyId)) {
            info.hold = std::max(0, mill::Int(r, row, "get_holdLimit"));
        }
    } catch (...) {}

    const int luaCap = reader.Cap(currencyId);
    int rawCap = 0;
    if (luaCap > 0) {
        rawCap = luaCap;
    } else if (info.hold > 0 && info.upper > 0 && info.upper < info.hold) {
        rawCap = static_cast<int>(std::min<std::int64_t>(INT32_MAX, static_cast<std::int64_t>(info.hold) + info.upper));
    } else {
        rawCap = std::max(info.upper, info.hold);
    }
    // HomeStore.GetElementUpperLimit may report only a partial/building bonus while the true cap is higher.
    info.cap = (!info.atMax && rawCap > 0 && have >= rawCap) ? 0 : rawCap;
    return info;
}

inline int CurrencyCap(Runtime& r, Object* store, std::int32_t currencyId) {
    CurrencyReader reader(r, nullptr);
    Object* particleStore{};
    if (store) {
        try {
            particleStore = mill::Call(r, store, "get_ParticleStoreModule", "Lens.Gameplay.UI.Home.HomeStoreModule_ParticleStore");
        } catch (...) {}
    }
    return ReadCurrencyCap(r, store, particleStore, reader, currencyId, 0).cap;
}

inline std::string CurrencyName(Runtime& r, std::int32_t currencyId) {
    if (currencyId <= 0) return {};
    try {
        if (auto* row = mill::Row(r, "TDCurrency", currencyId)) {
            if (auto* name = mill::Call(r, row, "get_name", "Lens.Gameplay.Modules.BigWorld.Config.LangString")) {
                const auto text = mill::Text(r, mill::Call(r, name, "get_value", "System.String"));
                if (!text.empty()) return text;
            }
        }
    } catch (...) {}
    return std::to_string(currencyId);
}

inline std::string DescribeObjectGetters(Runtime& r, Object* obj) {
    if (!obj) return "null";
    const auto& api = r.Api();
    auto* cls = api.v1.il2cpp_object_get_class(obj);
    void* iter = nullptr;
    std::string out;
    while (const auto* method = api.v1.il2cpp_class_get_methods(cls, &iter)) {
        if (api.il2cpp_method_get_class(method) != cls) continue;
        std::uint32_t impl{};
        if (api.v1.il2cpp_method_get_flags(method, &impl) & 0x10U) continue;
        if (api.v1.il2cpp_method_get_param_count(method) != 0) continue;
        const char* rawName = api.v1.il2cpp_method_get_name(method);
        if (!rawName) continue;
        std::string_view mname(rawName);
        if (!mname.starts_with("get_")) continue;
        if (!out.empty()) out += ',';
        out += std::string(mname.substr(4)) + ":" + r.TypeName(api.v1.il2cpp_method_get_return_type(method));
    }
    return out;
}

inline std::vector<int> ExtractInts(Runtime& r, Object* val, int depth = 0) {
    std::vector<int> out;
    if (!val || depth > 2) return out;
    const auto tname = r.TypeName(val);
    if (tname == "System.String") {
        AppendIntTokenList(mill::Text(r, val), out);
        return out;
    }
    if (tname == "System.Int32") {
        const int v = r.Value<std::int32_t>(val);
        if (v > 0) out.push_back(v);
        return out;
    }
    if (tname == "System.UInt32") {
        const auto v = r.Value<std::uint32_t>(val);
        if (v > 0 && v <= INT32_MAX) out.push_back(static_cast<int>(v));
        return out;
    }
    if (tname == "System.Collections.Generic.List<System.Int32>" || tname == "System.Int32[]") {
        for (const int v : r.Ints(val, 64)) {
            if (v > 0) out.push_back(v);
        }
        return out;
    }
    if (tname.starts_with("System.Collections.") || tname.ends_with("[]")) {
        for (Object* elem : r.Items(val, 64)) {
            auto sub = ExtractInts(r, elem, depth + 1);
            out.insert(out.end(), sub.begin(), sub.end());
        }
    }
    return out;
}

inline std::vector<int> ReadMaterialSelectGroups(Runtime& r, Object* productRow, std::string* diag = nullptr) {
    if (!productRow) return {};
    const auto& api = r.Api();
    auto* cls = api.v1.il2cpp_object_get_class(productRow);

    std::string scanned;
    const auto tryMethod = [&](const native::MethodInfo* method, std::string_view mname) -> std::vector<int> {
        try {
            const auto retName = r.TypeName(api.v1.il2cpp_method_get_return_type(method));
            if (diag) {
                if (!scanned.empty()) scanned += ',';
                scanned += std::string(mname) + ":" + retName;
            }
            Object* val = r.Invoke(method, productRow);
            auto groups = ExtractInts(r, val);
            if (!groups.empty()) return groups;
        } catch (const std::exception& e) {
            if (diag) {
                if (!scanned.empty()) scanned += ',';
                scanned += std::string(mname) + "!err:" + e.what();
            }
        } catch (...) {}
        return {};
    };

    // Pass 1: exact get_materialSelect across any return type (String, Int32, List<Int32>, Int32[], etc.).
    void* iter = nullptr;
    while (const auto* method = api.v1.il2cpp_class_get_methods(cls, &iter)) {
        if (api.il2cpp_method_get_class(method) != cls) continue;
        std::uint32_t impl{};
        if (api.v1.il2cpp_method_get_flags(method, &impl) & 0x10U) continue;
        if (api.v1.il2cpp_method_get_param_count(method) != 0) continue;
        const char* rawName = api.v1.il2cpp_method_get_name(method);
        if (!rawName || std::string_view(rawName) != "get_materialSelect") continue;
        if (auto groups = tryMethod(method, rawName); !groups.empty()) return groups;
    }

    // Pass 2: fallback scan of any non-VStr get_* containing "select".
    iter = nullptr;
    while (const auto* method = api.v1.il2cpp_class_get_methods(cls, &iter)) {
        if (api.il2cpp_method_get_class(method) != cls) continue;
        std::uint32_t impl{};
        if (api.v1.il2cpp_method_get_flags(method, &impl) & 0x10U) continue;
        if (api.v1.il2cpp_method_get_param_count(method) != 0) continue;
        const char* rawName = api.v1.il2cpp_method_get_name(method);
        if (!rawName) continue;
        std::string_view mname(rawName);
        if (!mname.starts_with("get_") || mname.ends_with("VStr") || mname == "get_materialSelect") continue;
        std::string lower(mname);
        for (char& c : lower) {
            if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        }
        if (lower.find("select") == std::string::npos) continue;
        if (auto groups = tryMethod(method, mname); !groups.empty()) return groups;
    }

    if (diag && !scanned.empty() && diag->empty()) *diag = "sel[" + scanned + "]";
    return {};
}

inline std::vector<std::array<int, 3>> ReadTypedTriples(Runtime& r, Object* row, std::string_view getterName) {
    if (!row) return {};
    const auto& api = r.Api();
    auto* cls = api.v1.il2cpp_object_get_class(row);

    const native::MethodInfo* chosen{};
    const native::MethodInfo* vstrFallback{};
    const native::MethodInfo* fuzzyFallback{};
    void* iter = nullptr;
    while (const auto* method = api.v1.il2cpp_class_get_methods(cls, &iter)) {
        if (api.il2cpp_method_get_class(method) != cls) continue;
        std::uint32_t impl{};
        if (api.v1.il2cpp_method_get_flags(method, &impl) & 0x10U) continue;
        if (api.v1.il2cpp_method_get_param_count(method) != 0) continue;
        const char* rawName = api.v1.il2cpp_method_get_name(method);
        if (!rawName) continue;
        std::string_view mname(rawName);
        if (mname == getterName) {
            chosen = method;
            break;
        }
        if (mname == std::string(getterName) + "VStr") {
            vstrFallback = method;
            continue;
        }
        if (!fuzzyFallback && mname.starts_with("get_") && !mname.ends_with("VStr")) {
            std::string lower(mname);
            for (char& c : lower) {
                if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            }
            if (lower.find("material") != std::string::npos && lower.find("group") == std::string::npos) {
                fuzzyFallback = method;
            }
        }
    }

    const auto* method = chosen ? chosen : (vstrFallback ? vstrFallback : fuzzyFallback);
    if (!method) return {};
    Object* val = r.Invoke(method, row);
    if (!val) return {};
    const auto tname = r.TypeName(val);
    if (tname == "System.String") return workshop::TypedItemCounts(mill::Text(r, val));

    std::vector<std::array<int, 3>> out;
    if (tname == "System.Collections.Generic.List<System.Int32>" || tname == "System.Int32[]") {
        if (auto t = ParseTripleInts(r.Ints(val, 16))) out.push_back(*t);
        return out;
    }
    if (tname.starts_with("System.Collections.") || tname.ends_with("[]")) {
        for (Object* elem : r.Items(val, 32)) {
            if (!elem) continue;
            const auto innerName = r.TypeName(elem);
            if (innerName == "System.String") {
                const auto parsed = workshop::TypedItemCounts(mill::Text(r, elem));
                out.insert(out.end(), parsed.begin(), parsed.end());
            } else if (auto t = ParseTripleInts(r.Ints(elem, 16))) {
                out.push_back(*t);
            }
        }
    }
    return out;
}

inline int ReadRowInt(Runtime& r, native::ClassInfo* cls, Object* row,
                      std::initializer_list<std::string_view> names, int fallback = 0) {
    for (const auto name : names) {
        if (const auto* m = r.TryMethod(cls, name, "System.Int32"))
            return r.Value<std::int32_t>(r.Invoke(m, row));
        if (const auto* mu = r.TryMethod(cls, name, "System.UInt32")) {
            const auto v = r.Value<std::uint32_t>(r.Invoke(mu, row));
            if (v <= INT32_MAX) return static_cast<int>(v);
        }
    }
    return fallback;
}

inline std::map<int, std::vector<ParticleOption>> ReadMaterialGroups(Runtime& r, std::string* diag = nullptr) {
    std::map<int, std::vector<ParticleOption>> byGroup;
    std::size_t validRows = 0;
    std::string firstSample;
    try {
        constexpr auto kTable = "Azur.Gameplay.Table.TDProductsMaterialGroupTable";
        const auto* getInst = r.Method(kTable, "GetInstance", "@ref", {"System.Boolean"}, true);
        bool create = false;
        Object* instance = r.Invoke(getInst, nullptr, {&create});
        if (!instance) {
            create = true;
            instance = r.Invoke(getInst, nullptr, {&create});
        }
        if (!instance) {
            if (diag) *diag = "materialGroupTable=null";
            return byGroup;
        }
        auto* instCls = r.Api().v1.il2cpp_object_get_class(instance);

        const auto processRow = [&](Object* row, int keyHint) {
            if (!row) return;
            auto* rowCls = r.Api().v1.il2cpp_object_get_class(row);
            if (r.TryField(rowCls, "rowOffset", "System.Int32") &&
                r.Read<std::int32_t>(row, "rowOffset", "System.Int32") <= 0)
                return;
            ++validRows;
            if (firstSample.empty()) firstSample = DescribeObjectGetters(r, row);

            const int selectId = ReadRowInt(r, rowCls, row, {"get_Id", "get_id"}, keyHint);
            const int groupId = ReadRowInt(r, rowCls, row, {"get_materialGroupId", "get_groupId", "get_materialGroup"});
            if (selectId <= 0 || groupId <= 0) return;

            const auto entries = ReadTypedTriples(r, row, "get_material");
            if (entries.size() != 1) return;
            const auto& e = entries.front();
            if (e[0] == kCurrencyType && e[1] > 0 && e[2] > 0)
                byGroup[groupId].push_back({selectId, e[1], e[2]});
        };

        if (const auto* keysEnumMethod = r.TryMethod(instCls, "GetKeysEnumerator", "@value")) {
            Object* keys = r.Invoke(keysEnumMethod, instance);
            if (!keys) {
                if (diag) *diag = "materialGroupKeys=null";
                return byGroup;
            }
            auto* keysCls = r.Api().v1.il2cpp_object_get_class(keys);
            const auto* next = r.Method(keysCls, "MoveNext", "System.Boolean");
            const auto* current = r.Method(keysCls, "get_Current", "System.Int32");
            const auto* getData = r.Method(kTable, "GetData", "@value", {"System.Int32", "System.Boolean"}, true);
            bool falseFlag = false;
            for (std::size_t seen = 0; seen < kMaxGroupTableRows && r.Value<bool>(r.Invoke(next, keys)); ++seen) {
                std::int32_t rowKey = r.Value<std::int32_t>(r.Invoke(current, keys));
                processRow(r.Invoke(getData, nullptr, {&rowKey, &falseFlag}), rowKey);
            }
        } else if (const auto* enumMethod = r.TryMethod(instCls, "GetEnumerator", "@value")) {
            Object* enumerator = r.Invoke(enumMethod, instance);
            if (!enumerator) {
                if (diag) *diag = "materialGroupEnum=null";
                return byGroup;
            }
            auto* enumCls = r.Api().v1.il2cpp_object_get_class(enumerator);
            const auto* next = r.Method(enumCls, "MoveNext", "System.Boolean");
            const auto* current = r.Method(enumCls, "get_Current", "@value");
            for (std::size_t seen = 0; seen < kMaxGroupTableRows && r.Value<bool>(r.Invoke(next, enumerator)); ++seen) {
                Object* pair = r.Invoke(current, enumerator);
                if (!pair) continue;
                auto* pairCls = r.Api().v1.il2cpp_object_get_class(pair);
                const int rowKey = r.Value<std::int32_t>(r.Invoke(r.Method(pairCls, "get_Key", "System.Int32"), pair));
                Object* row = r.Invoke(r.Method(pairCls, "get_Value", "@value"), pair);
                processRow(row, rowKey);
            }
        } else if (diag) {
            *diag = "materialGroupNoEnumerator";
            return byGroup;
        }

        if (byGroup.empty() && diag) {
            *diag = "grpRows=" + std::to_string(validRows) + " sample=[" + firstSample + "]";
        }
    } catch (const std::exception& e) {
        if (diag) *diag = std::string("grpErr=") + e.what();
    } catch (...) {
        if (diag) *diag = "grpErr=unknown";
    }
    return byGroup;
}

inline std::vector<ParticleRecipe> ReadRecipes(Runtime& r, const std::vector<mill::Building>& furnaces,
                                               std::string* diag = nullptr) {
    std::vector<ParticleRecipe> result;
    if (furnaces.empty()) {
        if (diag) *diag = "furnaces=0";
        return result;
    }
    auto* store = mill::Store(r);
    auto* module = mill::Products(r, store);
    Object* particleStore{};
    try {
        particleStore = mill::Call(r, store, "get_ParticleStoreModule", "Lens.Gameplay.UI.Home.HomeStoreModule_ParticleStore");
    } catch (...) {}

    int pageItems = 0, locked = 0, reward10 = 0, nonElement = 0, hasFixed = 0, noSelect = 0, noGroup = 0;
    int firstReward10Id = 0;
    std::string selectDiag, groupsDiag;
    bool groupsLoaded = false;
    std::map<int, std::vector<ParticleOption>> groups;
    std::set<int> seen;
    for (const auto& f : furnaces) {
        for (auto* config : workshop::PageList(r, module, f.id, -1)) {
            ++pageItems;
            if (!config || r.Read<bool>(config, "IsFood", "System.Boolean")) continue;
            if (r.Read<bool>(config, "IsLock", "System.Boolean")) {
                ++locked;
                continue;
            }
            std::int32_t id = r.Read<std::int32_t>(config, "Id", "System.Int32");
            if (id <= 0 || !seen.insert(id).second) continue;

            const auto reward = workshop::TypedEntries(r, id, "get_rewardId");
            if (reward.size() != 1) continue;
            if (reward.front()[0] != kCurrencyType || reward.front()[1] <= 0 || reward.front()[2] <= 0) continue;
            ++reward10;
            if (!firstReward10Id) firstReward10Id = id;
            std::int32_t dstCur = reward.front()[1];

            if (particleStore) {
                try {
                    if (!r.Value<bool>(mill::Call(r, particleStore, "IsElementCurrency", "System.Boolean",
                                                  {"System.Int32"}, {&dstCur}))) {
                        ++nonElement;
                        continue;
                    }
                } catch (...) {}
            }

            // Require no extra fixed materials (pure particle-to-particle conversions).
            if (!workshop::TypedEntries(r, id, "get_material").empty()) {
                ++hasFixed;
                continue;
            }

            auto* row = mill::Row(r, "TDProducts", id);
            const auto selectGroups = ReadMaterialSelectGroups(r, row, diag ? &selectDiag : nullptr);
            if (selectGroups.size() != 1) {
                ++noSelect;
                continue;
            }

            if (!groupsLoaded) {
                groups = ReadMaterialGroups(r, diag ? &groupsDiag : nullptr);
                groupsLoaded = true;
            }
            const auto git = groups.find(selectGroups.front());
            if (git == groups.end() || git->second.empty()) {
                ++noGroup;
                continue;
            }

            int slotLimit = 0;
            try {
                slotLimit = r.Value<std::int32_t>(mill::Call(r, module, "GetMaxCanProductNum",
                                                             "System.Int32", {"System.Int32"}, {&id}));
            } catch (...) {}
            if (slotLimit <= 0 && row) slotLimit = mill::Int(r, row, "get_numberLimit");
            if (slotLimit <= 0) slotLimit = 500;

            bool rare = false;
            for (const auto& opt : git->second) {
                if (opt.cost >= 6) rare = true;
            }
            result.push_back({id, dstCur, reward.front()[2], slotLimit, rare, git->second});
        }
    }
    if (result.empty() && diag) {
        *diag = "furnaces=" + std::to_string(furnaces.size()) +
                " page=" + std::to_string(pageItems) +
                " locked=" + std::to_string(locked) +
                " r10=" + std::to_string(reward10) +
                " nonElem=" + std::to_string(nonElement) +
                " fixed=" + std::to_string(hasFixed) +
                " noSel=" + std::to_string(noSelect) +
                " noGrp=" + std::to_string(noGroup) +
                " groups=" + std::to_string(groups.size());
        if (firstReward10Id > 0) {
            *diag += " sample=" + std::to_string(firstReward10Id) +
                     "(" + workshop::DescribeProductGetters(r, firstReward10Id) + ")";
        }
        if (!selectDiag.empty()) *diag += " " + selectDiag;
        if (!groupsDiag.empty()) *diag += " " + groupsDiag;
    }
    std::sort(result.begin(), result.end(), [](const ParticleRecipe& a, const ParticleRecipe& b) {
        return a.dstCurrency < b.dstCurrency;
    });
    return result;
}

inline std::vector<ParticleStatus> ReadStatuses(Runtime& r, const std::vector<mill::Building>& furnaces,
                                                const std::vector<ParticleRecipe>& recipes,
                                                CurrencyReader& reader,
                                                std::string* capDiag = nullptr) {
    std::vector<ParticleStatus> result;
    if (recipes.empty()) return result;
    auto* store = mill::Store(r);
    Object* particleStore{};
    try {
        particleStore = mill::Call(r, store, "get_ParticleStoreModule", "Lens.Gameplay.UI.Home.HomeStoreModule_ParticleStore");
    } catch (...) {}

    std::map<int, int> yieldByRecipe, dstByRecipe;
    std::map<int, bool> rareByCur;
    std::set<int> currencies;
    for (const auto& rec : recipes) {
        dstByRecipe[rec.recipeId] = rec.dstCurrency;
        yieldByRecipe[rec.recipeId] = std::max(1, rec.yield);
        if (rec.rare) rareByCur[rec.dstCurrency] = true;
        currencies.insert(rec.dstCurrency);
        for (const auto& opt : rec.options) {
            if (opt.srcCurrency > 0) currencies.insert(opt.srcCurrency);
        }
    }

    std::map<int, int> queuedByCur;
    for (const auto& f : furnaces) {
        for (auto* entry : mill::QueueItems(r, f.data)) {
            const int pid = static_cast<int>(r.Read<std::uint32_t>(entry, "productId", "System.UInt32"));
            const auto dit = dstByRecipe.find(pid);
            if (dit == dstByRecipe.end()) continue;
            const auto total = static_cast<std::int64_t>(r.Read<std::uint32_t>(entry, "totalCount", "System.UInt32"));
            const auto done = static_cast<std::int64_t>(r.Read<std::uint32_t>(entry, "finishCount", "System.UInt32"));
            const auto units = (total + done) * yieldByRecipe[pid];
            queuedByCur[dit->second] = static_cast<int>(std::min<std::int64_t>(INT32_MAX, queuedByCur[dit->second] + units));
        }
    }

    bool firstCapLogged = false;
    for (const int cur : currencies) {
        const int have = reader.Balance(cur);
        const auto capInfo = ReadCurrencyCap(r, store, particleStore, reader, cur, have);
        if (capDiag && !firstCapLogged) {
            firstCapLogged = true;
            *capDiag = "upper=" + std::to_string(capInfo.upper) +
                       " hold=" + std::to_string(capInfo.hold) +
                       " atMax=" + std::to_string(capInfo.atMax ? 1 : 0);
        }
        result.push_back({cur, CurrencyName(r, cur), have, capInfo.cap, queuedByCur[cur], rareByCur[cur], capInfo.atMax});
    }
    std::sort(result.begin(), result.end(), [](const ParticleStatus& a, const ParticleStatus& b) {
        if (a.rare != b.rare) return !a.rare;  // common first, rare at end
        return a.currency < b.currency;
    });
    return result;
}

inline std::vector<ParticleStatus> ReadStatuses(Runtime& r, const std::vector<mill::Building>& furnaces,
                                                const std::vector<ParticleRecipe>& recipes,
                                                std::string* diag = nullptr) {
    CurrencyReader reader(r, mill::Products(r, mill::Store(r)));
    auto res = ReadStatuses(r, furnaces, recipes, reader);
    if (diag) *diag = reader.SourceTag();
    return res;
}

class Controller {
public:
    bool HasPending() const noexcept { return pending_.has_value(); }
    std::uint32_t PendingBuilding() const noexcept { return pending_ ? pending_->guid : 0; }
    void ClearPending() noexcept { pending_.reset(); }
    void Reset() { pending_.reset(); refused_.clear(); cooldown_.clear(); collecting_.clear(); }

    std::pair<int, int> RejectPending() {
        if (!pending_) return {0, 0};
        const auto res = std::make_pair(pending_->step.srcCurrency, pending_->step.dstCurrency);
        refused_.insert({pending_->step.recipeId, pending_->step.selectId});
        cooldown_.erase({pending_->step.recipeId, pending_->step.selectId});
        pending_.reset();
        return res;
    }

    TickResult Tick(Runtime& r, std::int32_t groupId, bool collect, bool allowCommonToRare, double confirmWait,
                    std::string* diag = nullptr, std::uint32_t reservedBuilding = 0) {
        TickResult result;
        const auto furnaces = Furnaces(r, groupId);
        if (furnaces.empty()) {
            result.outcome = TickResult::Outcome::NoSite;
            if (diag) *diag = "no furnace for groupId=" + std::to_string(groupId);
            return result;
        }
        auto* module = mill::Products(r, mill::Store(r));
        CurrencyReader reader(r, module);
        const auto now = mill::ServerNow(r);
        if (collect && !pending_) result.collected = Collect(r, module, furnaces, now, confirmWait);

        if (pending_) {
            const bool accepted = mill::OrderAccepted(
                r, furnaces, pending_->guid, pending_->step.recipeId,
                pending_->prior, pending_->totalUnits, pending_->queueCount, pending_->step.units);
            const int afterSrc = reader.Balance(pending_->step.srcCurrency);
            if (accepted || afterSrc <= pending_->beforeSrc - std::max(1, pending_->step.cost)) {
                result.confirmedUnits = pending_->step.units;
                result.confirmedSrc = pending_->step.srcCurrency;
                result.confirmedDst = pending_->step.dstCurrency;
                if (diag) {
                    *diag = "confirmed recipe=" + std::to_string(pending_->step.recipeId) +
                            " " + std::to_string(pending_->step.srcCurrency) + "->" +
                            std::to_string(pending_->step.dstCurrency) + " x" + std::to_string(pending_->step.units) +
                            (accepted ? " (queue)" : " (bal)");
                }
                pending_.reset();
                result.outcome = TickResult::Outcome::Wait;
                return result;
            }
            if (std::chrono::duration<double>(Clock::now() - pending_->sent).count() < confirmWait) {
                result.outcome = TickResult::Outcome::Wait;
                return result;
            }
            const std::pair<int, int> key{pending_->step.recipeId, pending_->step.selectId};
            result.refusedSrc = pending_->step.srcCurrency;
            result.refusedDst = pending_->step.dstCurrency;
            if (diag) {
                *diag = "timeout recipe=" + std::to_string(pending_->step.recipeId) +
                        " sel=" + std::to_string(pending_->step.selectId) +
                        " " + std::to_string(pending_->step.srcCurrency) + "->" +
                        std::to_string(pending_->step.dstCurrency) + " x" + std::to_string(pending_->step.units);
            }
            cooldown_[key] = Clock::now() + std::chrono::seconds(60);
            pending_.reset();
            result.outcome = TickResult::Outcome::Wait;
            return result;
        }
        if (result.collected > 0) {
            result.outcome = TickResult::Outcome::Wait;
            return result;
        }

        // Pick furnace with free slot and lightest queue load.
        std::size_t bestIdx = furnaces.size();
        int bestLeft = INT32_MAX, bestQueued = INT32_MAX;
        int bestQ = 0, bestMax = 0;
        for (std::size_t i = 0; i < furnaces.size(); ++i) {
            const int reserved = (reservedBuilding != 0 && furnaces[i].guid == reservedBuilding) ? 1 : 0;
            const int q = static_cast<int>(mill::QueueItems(r, furnaces[i].data).size()) + reserved;
            const int mx = workshop::MaxQueue(r, module, furnaces[i].id);
            if (q >= mx || !mill::QueueAvailable(r, module, furnaces[i].guid)) continue;
            const int left = mill::Progress(r, furnaces[i].data, now).left;
            if (bestIdx == furnaces.size() || std::tie(left, q) < std::tie(bestLeft, bestQueued)) {
                bestIdx = i;
                bestLeft = left;
                bestQueued = q;
                bestQ = q;
                bestMax = mx;
            }
        }
        if (bestIdx == furnaces.size()) {
            result.outcome = TickResult::Outcome::Full;
            result.wake = mill::NextWake(r, furnaces, now, collect, false, confirmWait, collecting_);
            if (diag) *diag = "furnaces full (" + std::to_string(furnaces.size()) + ")";
            return result;
        }

        std::string recipesDiag, capDiag;
        auto recipes = ReadRecipes(r, furnaces, &recipesDiag);
        const auto statuses = ReadStatuses(r, furnaces, recipes, reader, &capDiag);
        const auto steadyNow = Clock::now();
        std::size_t totalOpts = 0;
        for (auto& rec : recipes) {
            std::erase_if(rec.options, [&](const ParticleOption& opt) {
                const std::pair<int, int> key{rec.recipeId, opt.selectId};
                return refused_.contains(key) || (cooldown_.contains(key) && steadyNow < cooldown_.at(key));
            });
            totalOpts += rec.options.size();
        }
        const auto step = PlanBalance(recipes, statuses, allowCommonToRare);
        if (!step) {
            result.outcome = TickResult::Outcome::Idle;
            result.wake = mill::NextWake(r, furnaces, now, collect, false, confirmWait, collecting_);
            if (diag) {
                if (recipes.empty()) {
                    *diag = recipesDiag;
                } else {
                    std::string line = "idle src=" + reader.SourceTag() +
                                       (capDiag.empty() ? std::string{} : " " + capDiag) +
                                       " recipes=" + std::to_string(recipes.size()) +
                                       " opts=" + std::to_string(totalOpts) + " cur=[";
                    for (std::size_t i = 0; i < statuses.size(); ++i) {
                        if (i > 0) line += ',';
                        line += std::to_string(statuses[i].currency) + ":" + std::to_string(statuses[i].have) +
                                "/" + std::to_string(statuses[i].cap);
                        if (statuses[i].queued > 0) line += "+" + std::to_string(statuses[i].queued);
                        if (statuses[i].atMax) line += "!";
                    }
                    line += ']';
                    *diag = std::move(line);
                }
            }
            return result;
        }

        const auto& target = furnaces[bestIdx];
        const int beforeSrc = reader.Balance(step->srcCurrency);
        const auto prior = mill::QueuedUnits(r, target.data, step->recipeId);
        const auto totalUnits = mill::TotalQueuedUnits(r, target.data);
        const auto queueCount = static_cast<std::int64_t>(mill::QueueItems(r, target.data).size());

        auto guid = target.guid;
        auto recipeId = static_cast<std::uint32_t>(step->recipeId);
        auto count = static_cast<std::uint32_t>(step->units);
        r.Invoke(r.Method(mill::ProductModule, "ReqNormalProductStart", "System.Void",
            {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32[]", "System.Action<System.Int32>"}),
            module, {&guid, &recipeId, &count, workshop::UIntArray(r, {step->selectId}), nullptr});

        pending_ = Pending{*step, target.guid, beforeSrc, prior, totalUnits, queueCount, Clock::now()};
        result.sentUnits = step->units;
        result.sentSrc = step->srcCurrency;
        result.sentDst = step->dstCurrency;
        result.outcome = TickResult::Outcome::Sent;
        if (diag) {
            *diag = "sent recipe=" + std::to_string(step->recipeId) +
                    " sel=" + std::to_string(step->selectId) +
                    " " + std::to_string(step->srcCurrency) + "(" + std::to_string(beforeSrc) + ")->" +
                    std::to_string(step->dstCurrency) + " x" + std::to_string(step->units) +
                    " q=" + std::to_string(bestQ) + "/" + std::to_string(bestMax) +
                    (capDiag.empty() ? std::string{} : " " + capDiag);
        }
        return result;
    }

private:
    struct Pending {
        BalanceStep step;
        std::uint32_t guid{};
        int beforeSrc{};
        std::int64_t prior{}, totalUnits{}, queueCount{};
        Clock::time_point sent{};
    };

    static bool ExceedsCap(Runtime& r, Object* module, std::uint32_t guid) {
        try {
            if (const auto* m = r.TryMethod(r.Api().v1.il2cpp_object_get_class(module),
                                            "CheckElementCurrencyExceed", "System.Boolean", {"System.UInt32"})) {
                auto g = guid;
                return r.Value<bool>(r.Invoke(m, module, {&g}));
            }
        } catch (...) {}
        return false;
    }

    int Collect(Runtime& r, Object* module, const std::vector<mill::Building>& furnaces, double now, double confirmWait) {
        int collected{};
        for (const auto& f : furnaces) {
            const auto queue = mill::Progress(r, f.data, now);
            if (queue.left != 0 || queue.done <= 0) continue;
            try {
                if (!r.Value<bool>(mill::Call(r, f.data, "CanReward", "System.Boolean"))) continue;
            } catch (...) { continue; }
            if (ExceedsCap(r, module, f.guid)) continue;
            if (const auto it = collecting_.find(f.guid);
                it != collecting_.end() && std::chrono::duration<double>(Clock::now() - it->second).count() < confirmWait)
                continue;
            collecting_[f.guid] = Clock::now();
            auto guid = f.guid;
            r.Invoke(r.Method(mill::ProductModule, "ReqProductFinish", "System.Void",
                {"System.UInt32", "System.Action<System.Int32,Protocal.Cs.SCProductFinish>"}), module, {&guid, nullptr});
            ++collected;
        }
        return collected;
    }

    std::optional<Pending> pending_;
    std::set<std::pair<int, int>> refused_;
    std::map<std::pair<int, int>, Clock::time_point> cooldown_;
    std::map<std::uint32_t, Clock::time_point> collecting_;
};
} // namespace cabbird::plugins::element_furnace
