#pragma once
#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>
#include <vector>

namespace special_kibo::detail {
struct Position { float x{}, y{}, z{}; };
inline float DistanceSquared(Position a, Position b) noexcept {
    const auto x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
    return x * x + y * y + z * z;
}
// Same greedy coverage and nearest-neighbor ordering, resumed across Game ticks.
// Recompute neighboring scores as points are covered instead of retaining an
// O(n^2) adjacency table. Input and working storage are O(n).
class CoveragePlanner final {
public:
    CoveragePlanner(std::vector<Position> points, float radius, Position origin)
        : points_(std::move(points)), scores_(points_.size(), 1), covered_(points_.size()),
          origin_(origin), radiusSquared_(radius * radius), remaining_(points_.size()) {
        centers_.reserve(points_.size());
        if (points_.empty()) phase_ = Phase::Done;
    }
    bool Step(std::chrono::steady_clock::duration budget = std::chrono::milliseconds(1)) {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        do {
            // Bound the work between clock checks, including dense score updates.
            if (phase_ != Phase::Done) Advance();
        } while (phase_ != Phase::Done && std::chrono::steady_clock::now() < deadline);
        return phase_ == Phase::Done;
    }
    std::vector<Position> TakeCenters() { return std::move(centers_); }

private:
    enum class Phase { Scores, Best, Cover, Decrement, Order, Done };
    Phase phase_{Phase::Scores};
    std::vector<Position> points_, centers_;
    std::vector<std::size_t> scores_;
    std::vector<bool> covered_;
    Position origin_;
    float radiusSquared_{}, distance_{(std::numeric_limits<float>::max)()};
    std::size_t remaining_{}, i_{}, j_{1}, best_{}, point_{}, candidate_{};

    bool Neighbors(std::size_t a, std::size_t b) const noexcept {
        return a == b || DistanceSquared(points_[a], points_[b]) <= radiusSquared_;
    }
    void Advance() {
        switch (phase_) {
        case Phase::Scores: {
            const auto end = (std::min)(j_ + 256, points_.size());
            for (; j_ < end; ++j_) {
                if (Neighbors(i_, j_)) { ++scores_[i_]; ++scores_[j_]; }
            }
            if (j_ == points_.size()) {
                if (++i_ == points_.size()) { i_ = best_ = 0; phase_ = Phase::Best; }
                else j_ = i_ + 1;
            }
            break;
        }
        case Phase::Best: {
            const auto end = (std::min)(i_ + 256, scores_.size());
            for (; i_ < end; ++i_) if (scores_[i_] > scores_[best_]) best_ = i_;
            if (i_ == scores_.size()) {
                centers_.push_back(points_[best_]);
                point_ = 0;
                phase_ = Phase::Cover;
            }
            break;
        }
        case Phase::Cover: {
            const auto end = (std::min)(point_ + 256, points_.size());
            for (; point_ < end; ++point_) {
                if (!covered_[point_] && Neighbors(best_, point_)) {
                    covered_[point_] = true;
                    --remaining_;
                    candidate_ = 0;
                    phase_ = Phase::Decrement;
                    return;
                }
            }
            if (point_ == points_.size()) {
                i_ = best_ = 0;
                if (remaining_) phase_ = Phase::Best;
                else { j_ = 0; phase_ = Phase::Order; }
            }
            break;
        }
        case Phase::Decrement: {
            const auto end = (std::min)(candidate_ + 256, points_.size());
            for (; candidate_ < end; ++candidate_) {
                if (Neighbors(point_, candidate_)) --scores_[candidate_];
            }
            if (candidate_ == points_.size()) { ++point_; phase_ = Phase::Cover; }
            break;
        }
        case Phase::Order: {
            const auto end = (std::min)(j_ + 256, centers_.size());
            for (; j_ < end; ++j_) {
                const auto next = DistanceSquared(origin_, centers_[j_]);
                if (next < distance_) { distance_ = next; best_ = j_; }
            }
            if (j_ == centers_.size()) {
                std::swap(centers_[i_], centers_[best_]);
                origin_ = centers_[i_];
                if (++i_ == centers_.size()) phase_ = Phase::Done;
                else {
                    j_ = best_ = i_;
                    distance_ = (std::numeric_limits<float>::max)();
                }
            }
            break;
        }
        case Phase::Done: break;
        }
    }
};
} // namespace special_kibo::detail
