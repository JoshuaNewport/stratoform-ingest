/**
 * test_grid_block.cpp - block maximum of native MRMS cells per output cell
 * and the precip-type gate across grids of different geometry (GridBlock.h).
 */

#include "sci/mrms/GridBlock.h"

#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>

using namespace sci::mrms;

namespace {
bool valid(double v) { return v > -99.0; }
}

int main() {
    // A 0.01 deg grid, 6x6 cells, first point 50 N / 230 E (GRIB 0..360).
    BlockGeom g;
    g.ni = 6; g.nj = 6; g.latFirst = 50.0; g.lonFirst = 230.0; g.di = 0.01; g.dj = 0.01;
    std::vector<double> v(36, -99.0);              // no echo
    v[1 * 6 + 3] = 62.0;                           // a one-pixel core at row 1, col 3
    v[0 * 6 + 2] = 20.0;

    assert(cellsPerOutput(0.02, 0.01) == 2);
    assert(cellsPerOutput(0.01, 0.01) == 1);
    assert(cellsPerOutput(0.02, 0.0) == 1);

    double out = 0;
    // Output cell 1 (0.02 deg grid) has its NW native cell at row 0, col 2:
    // the block is rows 0-1, cols 2-3, which holds the core.
    assert(blockMax(v, g, 50.0, 230.02, 2, valid, out) && out == 62.0);
    // Point sampling (one cell) would have seen 20 dBZ there.
    assert(blockMax(v, g, 50.0, 230.02, 1, valid, out) && out == 20.0);
    // A block with only -99 holds nothing valid.
    assert(!blockMax(v, g, 49.96, 230.0, 2, valid, out));
    // Outside the grid.
    assert(!blockMax(v, g, 51.0, 230.0, 2, valid, out));
    assert(!blockMax(v, g, 50.0, 229.0, 2, valid, out));
    // Partly outside: the inside cells still count.
    assert(blockMax(v, g, 50.01, 230.02, 2, valid, out) && out == 20.0);

    // A second grid (PrecipFlag on another domain): one row further north and
    // two columns further west. The same lat/lon reaches the same cells.
    BlockGeom h = g;
    h.ni = 8; h.nj = 7; h.latFirst = 50.01; h.lonFirst = 229.98;
    assert(!sameGeometry(g, h));
    assert(sameGeometry(g, g));
    std::vector<double> w(56, -99.0);
    w[2 * 8 + 5] = 62.0;                           // the core again, in h's indexing
    assert(blockMax(w, h, 50.0, 230.02, 2, valid, out) && out == 62.0);
    // Indexing h with g's row/col (the old bug) would miss it.
    assert(w[1 * 8 + 3] < -98.0);

    std::cout << "grid block: ok" << std::endl;
    return 0;
}
