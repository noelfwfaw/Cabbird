#pragma once
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include <memory>

namespace special_kibo {
enum class ScanPhase { Idle, Preparing, Scanning, Suspended, Complete, Partial, Cancelled,
                       MapChanged, Failed, NoPoints, ControlTimeout, CleanupPending,
                       Queued, RequestFailed };
struct ScanSnapshot {
    ScanPhase phase{};
    std::int32_t map{};
    std::size_t completed{}, total{}, unresolved{};
    bool Busy() const noexcept {
        return phase == ScanPhase::Preparing || phase == ScanPhase::Scanning || phase == ScanPhase::Suspended ||
               phase == ScanPhase::Queued || phase == ScanPhase::CleanupPending;
    }
};
class MapScan final {
public:
    MapScan(const cabbird::sdk::Host&, const cabbird::sdk::Localizer&);
    ~MapScan();
    // Game domain only. Stop preserves the map latch and never schedules another visit.
    // Automatic only gates new map visits; manual bypasses the completed-map latch.
    void Tick(const cabbird::sdk::il2cpp::Context&, bool automatic, bool manual = false,
              bool markersReady = true) noexcept;
    void Cancel(const cabbird::sdk::il2cpp::Context&) noexcept;
    [[nodiscard]] ScanSnapshot Snapshot() const noexcept;
    CabbirdStatusV1 Cleanup(const cabbird::sdk::il2cpp::Context&) noexcept;
    [[nodiscard]] bool Stopped() const noexcept;
    [[nodiscard]] bool InProgress() const noexcept;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace special_kibo
