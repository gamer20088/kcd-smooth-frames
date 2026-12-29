#include "renderer/sr_fallback.h"

#include <cstdio>

using kc::taa_dlss::SrFallback;
static int g_failures;
#define CHECK(c) do { if (!(c)) { ++g_failures; printf("FAILED line %d: %s\n", __LINE__, #c); } } while (0)

static int frames_until_retry(SrFallback& f) {
    for (int i = 1; i <= 5000; ++i)
        if (f.good_frame(false))
            return i;
    return 0;
}

int main() {
    SrFallback f;
    CHECK(!f.blocks(0.5f) && !f.good_frame(true));
    f.fail(0.5f);
    CHECK(f.blocks(0.5f) && !f.blocks(0.58f));
    CHECK(frames_until_retry(f) == SrFallback::kRetryFrames && !f.blocks(0.5f));
    for (int i = 1; i < SrFallback::kRetries; ++i) {
        f.fail(0.5f);
        CHECK(frames_until_retry(f) == SrFallback::kRetryFrames);
    }
    f.fail(0.5f);  // it keeps failing: stays at full resolution
    CHECK(frames_until_retry(f) == 0 && f.blocks(0.5f));
    f.reset();  // the player picked a setting
    CHECK(!f.blocks(0.5f));
    f.fail(0.5f);
    CHECK(frames_until_retry(f) == SrFallback::kRetryFrames);
    for (int i = 0; i < SrFallback::kProvenFrames; ++i)
        CHECK(!f.good_frame(true));
    for (int i = 0; i < SrFallback::kRetries; ++i) {  // worked for a while: all tries again
        f.fail(0.5f);
        CHECK(frames_until_retry(f) == SrFallback::kRetryFrames);
    }
    f.fail(0.5f);
    for (int i = 0; i < 50; ++i)
        f.good_frame(false);
    f.reset();
    f.fail(0.5f);  // failures between good frames start the wait again
    for (int i = 0; i < SrFallback::kRetryFrames - 1; ++i)
        CHECK(!f.good_frame(false));
    f.fail(0.5f);
    CHECK(frames_until_retry(f) == SrFallback::kRetryFrames);
    printf("sr_fallback_test: %d failures\n", g_failures);
    return g_failures != 0;
}
