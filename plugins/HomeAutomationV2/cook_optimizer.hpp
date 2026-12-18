#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <utility>
#include <vector>

namespace cabbird::plugins::production::cooking {
using Units = std::int64_t;

// One column per ingredient combination. Rows are shared bag items and finite recipe quotas.
struct Choice {
    double value{};
    std::vector<std::pair<std::size_t, int>> needs;
};

struct Allocation {
    std::vector<Units> units;
    double value{};
    bool limited{};
};

namespace detail {
constexpr double eps = 1e-8;
using Row = std::vector<double>;

// Dictionary form: each basic variable is rhs - row * nonbasic. Row 0 is expected sales.
struct Tableau {
    std::vector<Row> rows;
    std::vector<std::size_t> basic, nonbasic;

    std::size_t Pivot(std::size_t i, std::size_t j) {
        std::size_t touched = 1;
        auto& pivot = rows[i];
        const double inv = 1.0 / pivot[j];
        pivot[j] = 1;
        for (auto& x : pivot) x *= inv;
        for (auto& row : rows) {
            if (&row == &pivot || std::abs(row[j]) < 1e-12) continue;
            ++touched;
            const double scale = row[j];
            row[j] = 0;
            for (std::size_t k = 0; k < row.size(); ++k) row[k] -= scale * pivot[k];
        }
        std::swap(basic[i], nonbasic[j]);
        return (touched + 1) * nonbasic.size() + rows.size();
    }

    // Start primal-feasible at zero. Branch bounds preserve dual feasibility instead.
    bool Solve(bool branch, std::size_t& budget) {
        for (;;) {
            std::size_t i = 0, j = 0;
            if (!branch) {
                for (std::size_t k = 1; k < nonbasic.size(); ++k)
                    if (rows[0][k] < -eps && (!j || rows[0][k] < rows[0][j])) j = k;
                if (!j) return true;
                for (std::size_t k = 1; k < rows.size(); ++k)
                    if (rows[k][j] > eps && (!i || rows[k][0] / rows[k][j] < rows[i][0] / rows[i][j])) i = k;
            } else {
                for (std::size_t k = 1; k < rows.size(); ++k)
                    if (rows[k][0] < -eps && (!i || rows[k][0] < rows[i][0])) i = k;
                if (!i) return true;
                for (std::size_t k = 1; k < nonbasic.size(); ++k)
                    if (rows[i][k] < -eps && (!j || rows[0][k] / -rows[i][k] < rows[0][j] / -rows[i][j])) j = k;
            }
            if (!i || !j) return false;
            if (!budget) return false;
            budget -= std::min(budget, Pivot(i, j));
        }
    }
};
} // namespace detail

// Maximize total expected sales, not the price of the next dish. Keep a feasible whole-batch
// incumbent if a large menu exhausts the game-thread work budget.
inline Allocation Allocate(const std::vector<Choice>& choices, const std::vector<Units>& capacity) {
    using namespace detail;
    Allocation best;
    const auto n = choices.size(), m = capacity.size();
    if (!n) return best;
    const auto consider = [&](std::vector<Units> units) {
        auto left = capacity;
        double value = 0;
        for (std::size_t j = 0; j < n; ++j) {
            if (!units[j]) continue;
            for (auto [i, per] : choices[j].needs)
                if ((left[i] -= units[j] * per) < 0) return;
        }
        for (std::size_t j = 0; j < n; ++j) {
            Units extra = INT32_MAX;
            for (auto [i, per] : choices[j].needs) extra = std::min(extra, left[i] / per);
            for (auto [i, per] : choices[j].needs) left[i] -= extra * per;
            units[j] += extra;
            value += choices[j].value * static_cast<double>(units[j]);
        }
        if (value > best.value || best.units.empty()) {
            best.units = std::move(units);
            best.value = value;
        }
    };
    consider(std::vector<Units>(n));
    if (n == 1) return best;

    Tableau root;
    root.rows.assign(m + 1, Row(n + 1));
    root.basic.resize(m + 1);
    root.nonbasic.resize(n + 1);
    std::iota(root.basic.begin(), root.basic.end(), n);
    std::iota(root.nonbasic.begin(), root.nonbasic.end(), 0);
    std::vector<int> divisor(m);
    for (std::size_t j = 0; j < n; ++j) {
        root.rows[0][j + 1] = -choices[j].value;
        for (auto [i, per] : choices[j].needs) {
            root.rows[i + 1][j + 1] = per;
            divisor[i] = std::gcd(divisor[i], per);
        }
    }
    for (std::size_t i = 0; i < m; ++i) {
        const int d = std::max(1, divisor[i]);
        auto& row = root.rows[i + 1];
        for (auto& x : row) x /= d;
        row[0] = static_cast<double>(capacity[i] / d);
    }

    std::size_t budget = 3000000;
    const auto search = [&](auto&& self, Tableau& t, int depth) -> void {
        const bool solved = t.Solve(depth != 0, budget);
        if (!solved) {
            if (budget) return; // Infeasible branch.
            best.limited = true;
            if (depth) return; // Only the root stays primal-feasible while pivoting.
        }
        if (solved && t.rows[0][0] <= best.value + eps) return;
        std::vector<Units> units(n);
        std::size_t split = 0;
        double largest = eps;
        for (std::size_t i = 1; i < t.rows.size(); ++i) {
            if (t.basic[i] > n) continue;
            const double x = std::max(0.0, t.rows[i][0]);
            units[t.basic[i] - 1] = static_cast<Units>(std::floor(x + eps));
            const double distance = std::abs(x - std::round(x));
            if (distance > largest) { largest = distance; split = i; }
        }
        consider(std::move(units));
        if (!solved || !split || t.rows[0][0] <= best.value + eps) return;
        if (depth >= 16) { best.limited = true; return; }
        const double x = t.rows[split][0];
        for (bool upper : {true, false}) {
            if (t.rows[0][0] <= best.value + eps) break;
            const auto copyCost = 3 * t.rows.size() * t.nonbasic.size();
            if (budget <= copyCost) { best.limited = true; break; }
            budget -= copyCost;
            Tableau child = t;
            child.basic.push_back(n + t.rows.size());
            auto& bound = child.rows.emplace_back(t.rows[split]);
            if (upper) for (auto& a : bound) a = -a;
            bound[0] = upper ? std::floor(x) - x : x - std::ceil(x);
            self(self, child, depth + 1);
        }
    };
    search(search, root, 0);
    return best;
}
} // namespace cabbird::plugins::production::cooking
