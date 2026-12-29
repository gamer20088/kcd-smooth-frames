#pragma once

// DLSS below full resolution after a failed frame: the scene goes to full resolution, and since most failures pass
// (a window or resolution change), DLSS is tried again after a while, a few times.
namespace kc::taa_dlss {

class SrFallback {
public:
    static constexpr int kRetryFrames = 120, kRetries = 3, kProvenFrames = 600;
    void fail(float scale) { failed_ = true, scale_ = scale, good_ = 0; }
    void reset() { *this = {}; }
    bool blocks(float scale) const { return failed_ && scale_ == scale; }
    // After every frame DLSS finished; true: DLSS below full resolution is tried again from now on.
    bool good_frame(bool below_full) {
        if (failed_) {
            if (retries_ >= kRetries || ++good_ < kRetryFrames)
                return false;
            failed_ = false;
            good_ = 0;
            ++retries_;
            return true;
        }
        if (retries_ && below_full && ++good_ >= kProvenFrames)
            retries_ = good_ = 0;
        return false;
    }

private:
    bool failed_ = false;
    float scale_ = 1.0f;
    int good_ = 0, retries_ = 0;
};

}  // namespace kc::taa_dlss
