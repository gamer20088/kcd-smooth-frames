#pragma once
#include <d3d11.h>

#include <cstdint>

// The camera's reprojection matrix in double precision.
//
// The engine builds mReprojection = inverse(view projection) * previous view projection in single precision, with the
// camera kilometres from the map's origin. The result is not the identity for a camera at rest: near surfaces get up to
// a few pixels of false motion every frame and DLSS averages their detail away (found by mrtaxerman, kcd1-dlss 2.0.1).
// CPostAA::Render reads the current view and unjittered projection from two statics; we read the same ones, keep our
// own copy of the last frame's, and build the matrix in double.
//
// Nothing is taken on trust: the engine's own matrix is read back for the first frames in which the camera moves, and
// ours is used only after it has agreed with it. Until then, and on any doubt, the engine's matrix stays.
namespace kc::camera_motion {

// Render thread, once per source frame.
void on_present();
// Render thread, at the TAA draw. A constant buffer with the matrix at register 0, row major; null = use the engine's.
ID3D11Buffer* matrix(ID3D11DeviceContext* ctx, ID3D11Buffer* engine, UINT offset, bool row_major, UINT w, UINT h);
// metres = near_z() / depth (reversed Z); 0 = unknown.
float near_z();

// What the camera's position did since the last frame, after matrix().
enum class Step {
    Unknown,  // no two frames in a row to compare
    InPlace,  // turned (or stood) where it was: every motion vector is real, however large
    Moves,    // neither: walking, riding, falling
    Jumped,   // faster than anything in the game moves: a cut or a teleport, the old picture is worth nothing
};
Step step();
// The rule, for the tests. moved: metres; seconds: the longest of the last few frames; turned: degrees; zoom: new over
// old projection scale. Dialogue cuts in game: 1.1-1.7 m with 42-135 degrees, often with a hitch.
Step classify(double moved, double seconds, double turned = 0, double zoom = 1);
// Position of the camera of a view matrix (row vectors).
void position(const float* view, double out[3]);

struct Status {
    bool verified = false, rejected = false;
    uint64_t used = 0, at_rest = 0;
};
const Status& status();

// The mathematics, for the tests. Row vector (u, v, depth, 1) * out = previous (u, v, _, 1) * w.
bool build(const float* view, const float* proj, const float* prev_view, const float* prev_proj, float* out);

}  // namespace kc::camera_motion
