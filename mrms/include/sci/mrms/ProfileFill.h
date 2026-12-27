#pragma once
/**
 * ProfileFill.h - grid helpers for the precipitation-type consensus.
 *
 * HRRR fields arrive on its native 3 km Lambert grid and are scattered onto
 * the 0.01-degree MRMS grid one native point per cell, so only about one cell
 * in nine to thirteen holds a value. fillGapsSmooth() fills the empty cells
 * with a distance-weighted average of the real points around them (a
 * normalized tent filter), so temperatures vary smoothly between HRRR points
 * instead of forming a mosaic of nearest-point squares. Cells that hold a real
 * value keep it.
 *
 * chamferDistance() is a near-Euclidean distance transform (3-4 chamfer:
 * orthogonal step 3, diagonal step 4, error under 8%). A range measured with
 * it is a rounded octagon, not the square a Chebyshev (max-axis) distance
 * gives.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace sci::mrms {

namespace detail {

// Box sum of half-width h along rows, zero outside the grid.
inline void boxRows(const std::vector<float>& in, std::vector<float>& out, long ni, long nj,
                    long h) {
    for (long row = 0; row < nj; ++row) {
        const size_t base = static_cast<size_t>(row) * static_cast<size_t>(ni);
        double sum = 0.0;
        for (long col = 0; col < std::min(h, ni); ++col) sum += in[base + col];
        for (long col = 0; col < ni; ++col) {
            const long add = col + h;
            if (add < ni) sum += in[base + add];
            const long drop = col - h - 1;
            if (drop >= 0) sum -= in[base + drop];
            out[base + col] = static_cast<float>(sum);
        }
    }
}

// Box sum of half-width h along columns, zero outside the grid. Works a whole
// row at a time so memory is read in order.
inline void boxCols(const std::vector<float>& in, std::vector<float>& out, long ni, long nj,
                    long h) {
    const size_t stride = static_cast<size_t>(ni);
    std::vector<double> sum(stride, 0.0);
    for (long row = 0; row < std::min(h, nj); ++row) {
        const size_t base = static_cast<size_t>(row) * stride;
        for (size_t col = 0; col < stride; ++col) sum[col] += in[base + col];
    }
    for (long row = 0; row < nj; ++row) {
        const long add = row + h;
        if (add < nj) {
            const size_t base = static_cast<size_t>(add) * stride;
            for (size_t col = 0; col < stride; ++col) sum[col] += in[base + col];
        }
        const long drop = row - h - 1;
        if (drop >= 0) {
            const size_t base = static_cast<size_t>(drop) * stride;
            for (size_t col = 0; col < stride; ++col) sum[col] -= in[base + col];
        }
        const size_t base = static_cast<size_t>(row) * stride;
        for (size_t col = 0; col < stride; ++col) out[base + col] = static_cast<float>(sum[col]);
    }
}

// Separable tent filter: two box passes of half-width h per axis give a tent
// whose weight reaches zero at 2h + 1 cells, so it spans +/- 2h cells.
inline void tent(std::vector<float>& data, std::vector<float>& scratch, long ni, long nj,
                 long h) {
    boxRows(data, scratch, ni, nj, h);
    boxRows(scratch, data, ni, nj, h);
    boxCols(data, scratch, ni, nj, h);
    boxCols(scratch, data, ni, nj, h);
}

}  // namespace detail

// Fills cells equal to `missing` with the tent-weighted mean of the real
// values within `radius` cells on each axis (radius is rounded down to an even
// number; 4 reaches four cells). Cells with no real value in reach stay
// missing. Returns the number of cells filled.
inline size_t fillGapsSmooth(std::vector<int16_t>& field, int16_t missing, long ni, long nj,
                             int radius) {
    const size_t count = static_cast<size_t>(ni) * static_cast<size_t>(nj);
    if (ni <= 0 || nj <= 0 || field.size() != count || radius < 2) return 0;
    const long h = radius / 2;
    std::vector<float> value(count, 0.0f);
    std::vector<float> weight(count, 0.0f);
    std::vector<float> scratch(count, 0.0f);
    size_t seeds = 0;
    for (size_t i = 0; i < count; ++i) {
        if (field[i] == missing) continue;
        value[i] = static_cast<float>(field[i]);
        weight[i] = 1.0f;
        ++seeds;
    }
    if (seeds == 0 || seeds == count) return 0;
    detail::tent(value, scratch, ni, nj, h);
    detail::tent(weight, scratch, ni, nj, h);
    size_t filled = 0;
    for (size_t i = 0; i < count; ++i) {
        if (field[i] != missing) continue;
        // Running sums leave float noise where the true weight is zero.
        if (weight[i] < 0.5f) continue;
        const long rounded = std::lround(value[i] / weight[i]);
        const int16_t v = static_cast<int16_t>(
            std::clamp<long>(rounded, INT16_MIN + 1, INT16_MAX));
        field[i] = v == missing ? static_cast<int16_t>(v + 1) : v;
        ++filled;
    }
    return filled;
}

constexpr uint16_t kChamferOrthogonal = 3;
constexpr uint16_t kChamferDiagonal = 4;
constexpr uint16_t kChamferInfinite = 0xFFFF;

// 3-4 chamfer distance (in chamfer units: 3 per orthogonal cell) from every
// cell to the nearest cell where seed[i] != 0. Cells farther than every seed
// stay kChamferInfinite.
inline std::vector<uint16_t> chamferDistance(const std::vector<uint8_t>& seed, long ni, long nj) {
    const size_t count = static_cast<size_t>(ni) * static_cast<size_t>(nj);
    std::vector<uint16_t> distance(count, kChamferInfinite);
    if (ni <= 0 || nj <= 0 || seed.size() != count) return distance;
    for (size_t i = 0; i < count; ++i) {
        if (seed[i] != 0) distance[i] = 0;
    }
    auto relax = [](uint16_t& current, uint16_t neighbor, uint16_t step) {
        if (neighbor == kChamferInfinite) return;
        const uint32_t candidate = static_cast<uint32_t>(neighbor) + step;
        if (candidate < current) current = static_cast<uint16_t>(candidate);
    };
    const size_t stride = static_cast<size_t>(ni);
    for (long row = 0; row < nj; ++row) {
        for (long col = 0; col < ni; ++col) {
            const size_t i = static_cast<size_t>(row) * stride + static_cast<size_t>(col);
            if (row > 0) {
                if (col > 0) relax(distance[i], distance[i - stride - 1], kChamferDiagonal);
                relax(distance[i], distance[i - stride], kChamferOrthogonal);
                if (col < ni - 1) relax(distance[i], distance[i - stride + 1], kChamferDiagonal);
            }
            if (col > 0) relax(distance[i], distance[i - 1], kChamferOrthogonal);
        }
    }
    for (long row = nj - 1; row >= 0; --row) {
        for (long col = ni - 1; col >= 0; --col) {
            const size_t i = static_cast<size_t>(row) * stride + static_cast<size_t>(col);
            if (row < nj - 1) {
                if (col < ni - 1) relax(distance[i], distance[i + stride + 1], kChamferDiagonal);
                relax(distance[i], distance[i + stride], kChamferOrthogonal);
                if (col > 0) relax(distance[i], distance[i + stride - 1], kChamferDiagonal);
            }
            if (col < ni - 1) relax(distance[i], distance[i + 1], kChamferOrthogonal);
        }
    }
    return distance;
}

}  // namespace sci::mrms
