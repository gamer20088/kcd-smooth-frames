// Exactness of the edge clamp's split fill (renderer/clamp_rects.h): the rectangles must cover exactly the pixels
// the former single scissor rectangle covered minus the sub-rect (where its pixel shader discarded), with no overlap.
//   cl /std:c++20 /EHsc /I..\..\src ..\..\tests\clamp_rects_test.cpp
#include <cstdio>
#include <vector>

#include "renderer/clamp_rects.h"
#include "renderer/screen_size_fix.h"

// The main lighting's tiles: enough for the engine's whole-pixel viewport, never a whole spare tile, and hands off when
// the dispatch is not the full size's or the scale is 1.
static int tiles() {
    using kc::screen_size_fix::tiled_groups;
    int fail = 0;
    for (UINT size = 480; size <= 4320; ++size)
        for (float s : {2.0f / 3, 0.58f, 0.5f, 1.0f / 3}) {
            const UINT px = UINT(float(size) * s), full = (size + 7) / 8;  // the engine's viewport
            const float scale = float(px) / float(size);
            const UINT n = tiled_groups(full, float(size), scale);
            fail += n * 8 < px || (n - 1) * 8 >= px || n > full;
            fail += tiled_groups(full, float(size), 1.0f) != full || tiled_groups(full + 1, float(size), scale) != full + 1;
        }
    fail += tiled_groups(320, 2560, 1704.0f / 2560) != 213 || tiled_groups(180, 1440, 960.0f / 1440) != 120;
    printf(fail ? "lighting tiles: %d FAILED\n" : "lighting tiles: all checks passed\n", fail);
    return fail;
}

int main() {
    int fail = tiles();
    long long cases = 0, saved = 0, total = 0;
    for (UINT mw = 1; mw <= 24; ++mw)
        for (UINT mh = 1; mh <= 18; ++mh)
            for (UINT sw = 1; sw <= mw; ++sw)
                for (UINT sh = 1; sh <= mh; ++sh)
                    for (UINT bx = sw; bx <= mw; bx += 3)
                        for (UINT by = sh; by <= mh; by += 2)
                            for (int bottom = 0; bottom < 2; ++bottom) {
                                ++cases;
                                RECT r[2];
                                const UINT n = kc::canary::clamp_rects(mh, sw, sh, bx, by, bottom != 0, r);
                                const UINT top = bottom ? mh - sh : 0;
                                const LONG oy0 = bottom ? LONG(mh - by) : 0, oy1 = bottom ? LONG(mh) : LONG(by);
                                for (UINT y = 0; y < mh; ++y)
                                    for (UINT x = 0; x < mw; ++x) {
                                        const bool in_old = LONG(x) < LONG(bx) && LONG(y) >= oy0 && LONG(y) < oy1;
                                        const bool in_sub = x < sw && y >= top && y < top + sh;
                                        const bool want = in_old && !in_sub;
                                        int hits = 0;
                                        for (UINT i = 0; i < n; ++i)
                                            hits += LONG(x) >= r[i].left && LONG(x) < r[i].right &&
                                                    LONG(y) >= r[i].top && LONG(y) < r[i].bottom;
                                        if (hits != (want ? 1 : 0)) {
                                            if (fail++ < 10)
                                                printf("FAIL mip %ux%u sub %ux%u band %ux%u bottom %d at (%u,%u): %d hits\n",
                                                       mw, mh, sw, sh, bx, by, bottom, x, y, hits);
                                        }
                                        total += in_old;
                                        saved += in_old && in_sub;
                                    }
                            }
    printf(fail ? "clamp_rects_test: %d FAILED\n" : "clamp_rects_test: all checks passed (%lld cases)\n", fail ? fail : (int)cases);
    if (!fail) printf("  pixel shader invocations avoided: %.1f%% of the former scissor area\n", 100.0 * saved / total);
    return fail ? 1 : 0;
}
