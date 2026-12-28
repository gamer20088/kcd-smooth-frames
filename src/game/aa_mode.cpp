#include "game/aa_mode.h"

#include <windows.h>

#include "core/log.h"
#include "game/cvars.h"
#include "game/symbols.h"

namespace kc::aa {

const char* name(int mode) {
    static const char* const kNames[] = {"Off", "SMAA 1X", "SMAA 1TX", "SMAA 2TX", "FXAA"};
    return mode >= 0 && mode < kNativeCount ? kNames[mode] : "unknown";
}

bool temporal(int mode) { return mode == Smaa2tx; }

int active() {
    const int* p = sym::ptr<int>(sym::Id::g_AntialiasingModeActive);
    return p ? *p : -1;
}

int update(bool dlss_output, int native) {
    static int requested = -1;      // last mode we asked the engine for
    static ULONGLONG requested_at;  // and when (re-asked after 3 s if the engine did not take it)
    static int seen = -2;           // last active mode observed
    const int act = active();
    if (act < 0)
        return -1;
    int adopted = -1;
    if (seen != -2 && act != seen && act != requested) {
        adopted = act;  // changed by the game itself (its options menu)
        requested = -1;  // an older request no longer counts: ask again at once
        logf("aa: the game switched anti-aliasing to %s", name(act));
    }
    seen = act;
    if (adopted >= 0)
        native = adopted;
    int want = act;
    if (dlss_output)
        want = Smaa2tx;
    else if (native >= 0 && native < kNativeCount)
        want = native;
    const ULONGLONG now = GetTickCount64();
    if (want != act && (want != requested || now - requested_at > 3000)) {
        if (cvars::set_int("r_AntialiasingMode", want)) {
            if (want != requested)
                logf("aa: requesting %s (engine has %s)%s", name(want), name(act),
                     dlss_output ? " underneath DLSS" : "");
            requested = want;
            requested_at = now;
        }
    } else if (want == act) {
        requested = want;
    }
    return adopted;
}

}  // namespace kc::aa
