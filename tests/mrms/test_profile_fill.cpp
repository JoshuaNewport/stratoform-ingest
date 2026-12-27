// Precipitation-type grid helpers (#109): smooth gap fill of scattered HRRR
// points and the near-Euclidean range used for HRRR coverage.
#include "sci/mrms/ProfileFill.h"

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

using sci::mrms::chamferDistance;
using sci::mrms::fillGapsSmooth;

int main() {
    constexpr int16_t kMissing = INT16_MIN;
    {
        // Two real points on one row, 4 cells apart: the cells between them
        // vary steadily from one value to the other instead of jumping at the
        // midpoint, and the real points keep their values.
        const long ni = 9, nj = 1;
        std::vector<int16_t> f(ni * nj, kMissing);
        f[2] = 0;
        f[6] = 40;
        const size_t filled = fillGapsSmooth(f, kMissing, ni, nj, 4);
        assert(f[2] == 0 && f[6] == 40);
        for (int c = 2; c < 6; ++c) assert(f[c] != kMissing && f[c] <= f[c + 1]);
        assert(f[4] == 20);
        assert(f[3] > 0 && f[3] < 20 && f[5] > 20 && f[5] < 40);
        // Reach is four cells: cell 7 and 8 are within 4 of cell 6; nothing is
        // beyond the grid here, so every cell is filled.
        assert(filled == 7);
    }
    {
        // Beyond the radius a cell stays missing.
        const long ni = 12, nj = 1;
        std::vector<int16_t> f(ni * nj, kMissing);
        f[0] = 10;
        fillGapsSmooth(f, kMissing, ni, nj, 4);
        for (int c = 1; c <= 4; ++c) assert(f[c] == 10);
        for (int c = 5; c < 12; ++c) assert(f[c] == kMissing);
    }
    {
        // 2-D: a lone point fills a square of radius 4 with its own value;
        // averaging never invents a value outside the real range.
        const long ni = 15, nj = 15;
        std::vector<int16_t> f(ni * nj, kMissing);
        f[7 * ni + 7] = -55;
        f[7 * ni + 10] = 25;
        fillGapsSmooth(f, kMissing, ni, nj, 4);
        for (size_t i = 0; i < f.size(); ++i) {
            if (f[i] == kMissing) continue;
            assert(f[i] >= -55 && f[i] <= 25);
        }
        assert(f[3 * ni + 3] == -55);  // 4 cells from the first point only
        assert(f[2 * ni + 3] == kMissing);
        // Dewpoint below temperature stays below after the same fill.
        std::vector<int16_t> t(ni * nj, kMissing), d(ni * nj, kMissing);
        t[7 * ni + 7] = 10;  d[7 * ni + 7] = 5;
        t[7 * ni + 10] = 30; d[7 * ni + 10] = -20;
        fillGapsSmooth(t, kMissing, ni, nj, 4);
        fillGapsSmooth(d, kMissing, ni, nj, 4);
        for (size_t i = 0; i < t.size(); ++i) {
            if (t[i] == kMissing) continue;
            assert(d[i] != kMissing && d[i] <= t[i]);
        }
    }
    {
        // Nothing to fill: unchanged.
        std::vector<int16_t> f(4, kMissing);
        assert(fillGapsSmooth(f, kMissing, 2, 2, 4) == 0);
    }
    {
        // Chamfer distance from one seed: 3 per orthogonal cell, 4 per
        // diagonal; a 25-cell range is round, not square.
        const long ni = 61, nj = 61;
        std::vector<uint8_t> seed(ni * nj, 0);
        seed[30 * ni + 30] = 1;
        const std::vector<uint16_t> d = chamferDistance(seed, ni, nj);
        assert(d[30 * ni + 30] == 0);
        assert(d[30 * ni + 31] == 3);
        assert(d[31 * ni + 31] == 4);
        assert(d[30 * ni + 55] == 75);           // 25 cells east: in a 75-unit range
        assert(d[55 * ni + 55] == 100);          // 25 cells diagonal: outside it
        assert(d[48 * ni + 48] == 72);           // ~25.5 cells diagonal: inside
        // Chebyshev would give every square corner the same distance as the
        // edge midpoint; chamfer does not.
        assert(d[30 * ni + 55] < d[55 * ni + 55]);
        std::vector<uint8_t> none(4, 0);
        const std::vector<uint16_t> far = chamferDistance(none, 2, 2);
        for (uint16_t v : far) assert(v == sci::mrms::kChamferInfinite);
    }
    std::cout << "test_profile_fill: OK" << std::endl;
    return EXIT_SUCCESS;
}
