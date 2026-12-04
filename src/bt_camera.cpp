// Analog Camera, Modern style (0.9.89): DK64's Modern Camera (patches/sound_options_patches.c in
// the DK64 port, modern_camera_input / modern_camera_frame_inner), made for Tooie. The goal
// there was a camera that handles like Super Mario Odyssey's; this follows it closely:
//  - the right stick turns and tilts with a short acceleration and a soft centre (fine control
//    near the middle of the stick, full speed at the edge), and coasts to a stop;
//  - tilting moves the camera's HEIGHT: up raises it over Banjo (further out, then coming in
//    over him), down lowers it, and near the ground it comes in closer and closer, down to just
//    above the ground near Banjo, looking up; it slows near both ends;
//  - the view frames the ground Banjo stands on: jumping doesn't move it, high jumps lift it by
//    half, landing on a ledge eases the whole view up; swimming, flying and long falls follow;
//  - the focus trails Banjo slightly and leans a little the way he runs; at speed the camera
//    pulls out a little, and it rises running downhill and drops running uphill;
//  - after a while without touching the stick it drifts back behind Banjo as he runs (never
//    while he runs towards the camera), and slowly back to the usual height;
//  - the game's centre-camera button swings it behind Banjo (like DK64's L), then keeps behind
//    him until the stick is turned;
//  - it keeps out of walls, floors, ceilings and slopes: traced against the level's collision
//    (the area's collision list, as the bottom screen's map reads it), blocked it comes in at
//    once and eases back out;
//  - handing over to and from the game's camera (cutscenes, first person, fixed cameras) blends
//    over about half a second instead of cutting.
// Tooie's units are about 6x DK64's (the game's camera sits ~900 out and ~360 up; DK64's 150
// and 55), so DK64's distances are scaled by kS.
//
// The camera is computed once per game frame, the first time the viewport setter runs in that
// frame (tooie_own_camera in recomp_api.cpp), and applied again on its later calls.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <chrono>

#ifdef __ANDROID__
#include <android/log.h>

extern "C" int bt_analog_camera_stick(float* x, float* y, int* sensitivity);   // src/android_config.cpp
extern "C" int bt_right_stick_is_buttons(void);                                // src/main.cpp (Z held)

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kDeg = kPi / 180.0f;
constexpr float kS = 6.0f;                     // Tooie units per DK64 unit
constexpr float kLowest = 6.0f * kS;           // the lowest the camera goes: just above the ground
constexpr float kUsualHeight = 55.0f * kS;     // the usual height above the framed ground
constexpr float kTop = 250.0f * kS;            // the highest (nearly over Banjo)
constexpr float kFocusUp = 20.0f * kS;         // the focus: this far above the framed ground
constexpr float kHeadUp = 20.0f * kS;          // traces start at Banjo's head

// ---- guest memory ---------------------------------------------------------------------------
inline bool in_ram(uint32_t a, uint32_t n = 4) {
    return a >= 0x80000000u && a < 0x80800000u && n <= 0x80800000u - a;
}
inline uint32_t u32(const uint8_t* rdram, uint32_t a) {
    return *reinterpret_cast<const uint32_t*>(rdram + (a - 0x80000000u));
}
inline uint16_t u16(const uint8_t* rdram, uint32_t a) {
    return *reinterpret_cast<const uint16_t*>(rdram + ((a - 0x80000000u) ^ 2u));
}
inline int16_t s16(const uint8_t* rdram, uint32_t a) {
    return static_cast<int16_t>(u16(rdram, a));
}
inline float f32(const uint8_t* rdram, uint32_t a) {
    const uint32_t w = u32(rdram, a);
    float f;
    std::memcpy(&f, &w, 4);
    return f;
}
inline void set_f32(uint8_t* rdram, uint32_t a, float f) {
    uint32_t w;
    std::memcpy(&w, &f, 4);
    *reinterpret_cast<uint32_t*>(rdram + (a - 0x80000000u)) = w;
}

float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
float smooth(float t) { t = clampf(t, 0.0f, 1.0f); return t * t * (3.0f - 2.0f * t); }
float wrap180(float a) {
    a = std::fmod(a + 180.0f, 360.0f);
    if (a < 0.0f) a += 360.0f;
    return a - 180.0f;
}
float wrap360(float a) {
    a = std::fmod(a, 360.0f);
    return a < 0.0f ? a + 360.0f : a;
}
// Fine control near the centre of the stick, full speed at the edge (DK64's mc_curve).
float curve(float v) { return 0.35f * v + 0.65f * v * std::fabs(v); }
float deadzone(float v) {
    constexpr float dz = 0.15f;
    if (v > dz) return (v - dz) / (1.0f - dz);
    if (v < -dz) return (v + dz) / (1.0f - dz);
    return 0.0f;
}

// ---- the level's collision --------------------------------------------------------------------
// The area's collision list (see bt-android-map.md; android/jni/map_render.cpp reads the same):
// the map model's header is at *0x801285BC, its vertex list at model + header[0x10]; the
// collision list at *0x801285B0: s16 min[3], max[3] (cells), y_stride, z_stride, geo_count,
// cell_size, tri_count, pad; geo_count u16 (first, count) cells; then tri_count triangles of
// 12 bytes: u16 vertex index[3], s16 ?, u32 flags (0x01000000: the invisible boundary shell).
// Each triangle is listed in one cell only, so it's re-gridded here (by its bounds) once per area.
constexpr uint32_t kCollisionPtr = 0x801285B0u;
constexpr uint32_t kModelPtr = 0x801285BCu;
constexpr uint32_t kInvisible = 0x01000000u;

struct Tri {
    float v0[3], e1[3], e2[3];
    float ny;              // the unit normal's y (either way up)
    float lo[3], hi[3];
};

struct Collision {
    uint32_t key = 0;
    std::vector<Tri> tris;
    std::vector<std::vector<int>> cells;
    std::vector<uint32_t> stamp;
    uint32_t stampNow = 0;
    float x0 = 0.0f, z0 = 0.0f, cell = 600.0f;
    int w = 0, h = 0;

    bool ready() const { return !tris.empty() && w > 0 && h > 0; }

    void cellRange(float xa, float xb, float za, float zb, int& cx0, int& cx1, int& cz0, int& cz1) const {
        cx0 = std::max(0, int(std::floor((std::min(xa, xb) - x0) / cell)));
        cx1 = std::min(w - 1, int(std::floor((std::max(xa, xb) - x0) / cell)));
        cz0 = std::max(0, int(std::floor((std::min(za, zb) - z0) / cell)));
        cz1 = std::min(h - 1, int(std::floor((std::max(za, zb) - z0) / cell)));
    }

    void update(const uint8_t* rdram) {
        const uint32_t model = u32(rdram, kModelPtr);
        const uint32_t col = u32(rdram, kCollisionPtr);
        if (!in_ram(model, 0x20) || !in_ram(col, 0x18)) {
            clear();
            return;
        }
        const uint32_t vtx = model + u32(rdram, model + 0x10);
        if (!in_ram(vtx, 0x18)) {
            clear();
            return;
        }
        // Which area: its lists' addresses and the collision header (a new area can load at
        // the same addresses).
        uint32_t k = col * 2654435761u ^ vtx;
        for (uint32_t o = 0; o < 0x18; o += 4) k = (k ^ u32(rdram, col + o)) * 16777619u;
        if (k == key) return;
        key = k;
        tris.clear();
        cells.clear();
        w = h = 0;
        const int geo = s16(rdram, col + 0x10);
        const int count = u16(rdram, col + 0x14);
        if (geo <= 0 || count <= 0) return;
        const uint32_t list = col + 0x18 + uint32_t(geo) * 4;
        if (!in_ram(list, uint32_t(count) * 12)) return;
        tris.reserve(count);
        float lo[2] = { 1e30f, 1e30f }, hi[2] = { -1e30f, -1e30f };
        for (int t = 0; t < count; t++) {
            const uint32_t a = list + 12u * t;
            if (u32(rdram, a + 8) & kInvisible) continue;
            float p[3][3];
            bool ok = true;
            for (int c = 0; c < 3; c++) {
                const uint32_t i = u16(rdram, a + 2 * c);
                const uint32_t v = vtx + 0x18 + 16u * i;
                if (i >= 0x8000u || !in_ram(v, 16)) { ok = false; break; }
                p[c][0] = s16(rdram, v);
                p[c][1] = s16(rdram, v + 2);
                p[c][2] = s16(rdram, v + 4);
            }
            if (!ok) continue;
            Tri tr;
            for (int c = 0; c < 3; c++) {
                tr.v0[c] = p[0][c];
                tr.e1[c] = p[1][c] - p[0][c];
                tr.e2[c] = p[2][c] - p[0][c];
                tr.lo[c] = std::min({ p[0][c], p[1][c], p[2][c] });
                tr.hi[c] = std::max({ p[0][c], p[1][c], p[2][c] });
            }
            const float nx = tr.e1[1] * tr.e2[2] - tr.e1[2] * tr.e2[1];
            const float ny = tr.e1[2] * tr.e2[0] - tr.e1[0] * tr.e2[2];
            const float nz = tr.e1[0] * tr.e2[1] - tr.e1[1] * tr.e2[0];
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (!(len > 1e-3f)) continue;
            tr.ny = std::fabs(ny / len);
            lo[0] = std::min(lo[0], tr.lo[0]); hi[0] = std::max(hi[0], tr.hi[0]);
            lo[1] = std::min(lo[1], tr.lo[2]); hi[1] = std::max(hi[1], tr.hi[2]);
            tris.push_back(tr);
        }
        if (tris.empty()) return;
        cell = 600.0f;
        while (((hi[0] - lo[0]) / cell + 1.0f) * ((hi[1] - lo[1]) / cell + 1.0f) > 40000.0f) cell *= 2.0f;
        x0 = lo[0];
        z0 = lo[1];
        w = int((hi[0] - lo[0]) / cell) + 1;
        h = int((hi[1] - lo[1]) / cell) + 1;
        cells.assign(size_t(w) * h, {});
        for (int t = 0; t < int(tris.size()); t++) {
            int a, b, c, d;
            cellRange(tris[t].lo[0], tris[t].hi[0], tris[t].lo[2], tris[t].hi[2], a, b, c, d);
            for (int z = c; z <= d; z++)
                for (int x = a; x <= b; x++) cells[size_t(z) * w + x].push_back(t);
        }
        stamp.assign(tris.size(), 0);
        stampNow = 0;
        __android_log_print(ANDROID_LOG_INFO, "BTCamera", "collision: %zu triangles, %dx%d cells of %.0f",
                            tris.size(), w, h, cell);
    }

    void clear() {
        if (key == 0) return;
        key = 0;
        tris.clear();
        cells.clear();
        w = h = 0;
    }

    // The highest surface at (x, z) at or below y (floors, roofs, slopes: anything not a wall).
    bool floorBelow(float x, float y, float z, float& out) const {
        if (!ready()) return false;
        const int cx = int(std::floor((x - x0) / cell)), cz = int(std::floor((z - z0) / cell));
        if (cx < 0 || cz < 0 || cx >= w || cz >= h) return false;
        bool found = false;
        float best = -1e30f;
        for (int t : cells[size_t(cz) * w + cx]) {
            const Tri& tr = tris[t];
            if (tr.ny < 0.25f || x < tr.lo[0] || x > tr.hi[0] || z < tr.lo[2] || z > tr.hi[2] || tr.lo[1] > y) continue;
            // Barycentric in x/z.
            const float d = tr.e1[0] * tr.e2[2] - tr.e2[0] * tr.e1[2];
            if (std::fabs(d) < 1e-6f) continue;
            const float px = x - tr.v0[0], pz = z - tr.v0[2];
            const float u = (px * tr.e2[2] - tr.e2[0] * pz) / d;
            const float v = (tr.e1[0] * pz - px * tr.e1[2]) / d;
            if (u < -1e-4f || v < -1e-4f || u + v > 1.0001f) continue;
            const float hy = tr.v0[1] + u * tr.e1[1] + v * tr.e2[1];
            if (hy <= y && hy > best) {
                best = hy;
                found = true;
            }
        }
        if (found) out = best;
        return found;
    }

    // The first surface on the segment p -> q: its fraction along it, or 2 when it's clear.
    float trace(const float p[3], const float q[3]) {
        if (!ready()) return 2.0f;
        const float dir[3] = { q[0] - p[0], q[1] - p[1], q[2] - p[2] };
        int a, b, c, d;
        cellRange(p[0], q[0], p[2], q[2], a, b, c, d);
        if (++stampNow == 0) {
            std::fill(stamp.begin(), stamp.end(), 0u);
            stampNow = 1;
        }
        const float ylo = std::min(p[1], q[1]), yhi = std::max(p[1], q[1]);
        const float xlo = std::min(p[0], q[0]), xhi = std::max(p[0], q[0]);
        const float zlo = std::min(p[2], q[2]), zhi = std::max(p[2], q[2]);
        float best = 2.0f;
        for (int z = c; z <= d; z++) {
            for (int x = a; x <= b; x++) {
                for (int t : cells[size_t(z) * w + x]) {
                    if (stamp[t] == stampNow) continue;
                    stamp[t] = stampNow;
                    const Tri& tr = tris[t];
                    if (tr.hi[0] < xlo || tr.lo[0] > xhi || tr.hi[1] < ylo || tr.lo[1] > yhi ||
                        tr.hi[2] < zlo || tr.lo[2] > zhi) continue;
                    // Moller-Trumbore, both sides.
                    const float h0 = dir[1] * tr.e2[2] - dir[2] * tr.e2[1];
                    const float h1 = dir[2] * tr.e2[0] - dir[0] * tr.e2[2];
                    const float h2 = dir[0] * tr.e2[1] - dir[1] * tr.e2[0];
                    const float det = tr.e1[0] * h0 + tr.e1[1] * h1 + tr.e1[2] * h2;
                    if (std::fabs(det) < 1e-6f) continue;
                    const float inv = 1.0f / det;
                    const float s0 = p[0] - tr.v0[0], s1 = p[1] - tr.v0[1], s2 = p[2] - tr.v0[2];
                    const float u = (s0 * h0 + s1 * h1 + s2 * h2) * inv;
                    if (u < 0.0f || u > 1.0f) continue;
                    const float q0 = s1 * tr.e1[2] - s2 * tr.e1[1];
                    const float q1 = s2 * tr.e1[0] - s0 * tr.e1[2];
                    const float q2 = s0 * tr.e1[1] - s1 * tr.e1[0];
                    const float v = (dir[0] * q0 + dir[1] * q1 + dir[2] * q2) * inv;
                    if (v < 0.0f || u + v > 1.0f) continue;
                    const float tt = (tr.e2[0] * q0 + tr.e2[1] * q1 + tr.e2[2] * q2) * inv;
                    if (tt >= 0.0f && tt <= 1.0f && tt < best) best = tt;
                }
            }
        }
        return best;
    }
};

Collision g_col;

// ---- camera state ------------------------------------------------------------------------------
uint32_t g_frame = 0;            // game frames (bt_camera_new_frame)
uint32_t g_allowed_frame = 0;    // the last frame the game let the camera turn
uint32_t g_done_frame = ~0u;     // the frame the camera was last computed
uint32_t g_active_frame = 0;     // the last frame ours was in charge
bool g_active = false;
bool g_set_up = false;
bool g_recenter_request = false;

float g_yaw = 0.0f;              // direction from Banjo to the camera (0 = +z, 90 = +x)
float g_yaw_vel = 0.0f, g_tilt_vel = 0.0f;
float g_height = kUsualHeight;   // above the framed ground (below 0: under Banjo, floating only)
float g_distance = 900.0f;       // the usual horizontal distance (from the game's camera)
float g_reach = 1.0f;            // how far out along the line the camera is
int g_blocked_frames = 0;
float g_idle = 0.0f;
bool g_recentering = false, g_follow_strong = false;
int g_recenter_step = 0;
float g_recenter_from = 0.0f, g_recenter_turn = 0.0f, g_recenter_height = 0.0f;
bool g_stick_locked = false;     // Z + right stick made C buttons: ignore it until it's centred

bool g_focus_valid = false;
float g_focus[3] = {};
float g_ground_y = 0.0f, g_frame_y = 0.0f, g_frame_speed = 0.0f;
int g_air_frames = 0;
bool g_floating = false;
float g_lead = 0.0f, g_pull = 0.0f, g_run_tilt = 0.0f, g_slope = 0.0f;
float g_last_floor = 0.0f;

float g_banjo_last[3] = {};
bool g_banjo_last_valid = false;
float g_speed = 0.0f;            // horizontal, units a second
float g_heading = 0.0f;          // the way Banjo last ran (degrees, same convention as the yaw)
bool g_heading_valid = false;

bool g_eye_valid = false;
float g_eye[3] = {};             // ours, smoothed
float g_weight = 0.0f;           // 0 = the game's camera, 1 = ours
float g_out_eye[3] = {}, g_out_focus[3] = {};   // ours this frame (kept while blending out)
bool g_out_valid = false;

std::chrono::steady_clock::time_point g_last_time;
bool g_time_valid = false;

void reset_view() {
    g_yaw_vel = g_tilt_vel = 0.0f;
    g_recentering = g_follow_strong = false;
    g_idle = 0.0f;
    g_focus_valid = false;
    g_eye_valid = false;
    g_reach = 1.0f;
    g_air_frames = 0;
}

// The "behind Banjo" yaw: the way he last ran, else the game's own camera.
float behind_yaw(float gameYaw) {
    return g_heading_valid ? wrap360(g_heading + 180.0f) : gameYaw;
}

// The game's camera this call: its eye and a focus on its line of sight, as far out as Banjo.
void game_view(const float eye[3], float yaw, float pitch, const float banjo[3], float focus[3]) {
    float down = 360.0f - pitch;
    if (down > 180.0f) down -= 360.0f;
    const float dx = eye[0] - banjo[0], dy = eye[1] - banjo[1], dz = eye[2] - banjo[2];
    const float d = std::max(50.0f, std::sqrt(dx * dx + dy * dy + dz * dz));
    const float cd = std::cos(down * kDeg);
    focus[0] = eye[0] - std::sin(yaw * kDeg) * cd * d;
    focus[1] = eye[1] - std::sin(down * kDeg) * d;
    focus[2] = eye[2] - std::cos(yaw * kDeg) * cd * d;
}

// Once a game frame: input, framing, placement, collision.
void compute(uint8_t* rdram, const float banjo[3], const float gameEye[3], float gameYaw, float gamePitch, bool active) {
    const auto now = std::chrono::steady_clock::now();
    float dt = g_time_valid ? std::chrono::duration<float>(now - g_last_time).count() : 1.0f / 30.0f;
    g_last_time = now;
    g_time_valid = true;
    dt = clampf(dt, 1.0f / 120.0f, 1.0f / 10.0f);
    const float dt60 = dt * 60.0f;   // DK64's frame delta units

    g_col.update(rdram);

    // Banjo's speed and the way he's running.
    if (g_banjo_last_valid) {
        const float mx = banjo[0] - g_banjo_last[0], mz = banjo[2] - g_banjo_last[2];
        const float moved = std::sqrt(mx * mx + mz * mz);
        g_speed = (moved > 1500.0f) ? 0.0f : moved / dt;
        if (g_speed > 150.0f) {
            g_heading = wrap360(std::atan2(mx, mz) / kDeg);
            g_heading_valid = true;
        }
        if (moved > 1500.0f) {   // a warp: start the view again
            g_focus_valid = false;
            g_eye_valid = false;
        }
    }
    std::memcpy(g_banjo_last, banjo, sizeof g_banjo_last);
    g_banjo_last_valid = true;

    // Taking over after the game's camera was in charge for a while (a cutscene, a new area,
    // first person...): start from where the game's camera is, so walking forward goes where the
    // game meant and the hand-over blend has little to do. A short gap (a jump, a quick move the
    // game keeps the camera for) keeps everything as it was.
    if (active && !g_active) {
        if (!g_set_up || g_frame - g_active_frame > 60u) {
            const float dx = gameEye[0] - banjo[0], dz = gameEye[2] - banjo[2];
            const float horiz = std::sqrt(dx * dx + dz * dz);
            if (horiz > 50.0f) g_yaw = wrap360(std::atan2(dx, dz) / kDeg);
            else g_yaw = gameYaw;
            g_distance = clampf(horiz, 600.0f, 1100.0f);
            if (!g_set_up) g_height = kUsualHeight;
            g_set_up = true;
            reset_view();
        }
    }
    g_active = active;
    if (active) g_active_frame = g_frame;
    if (!g_set_up) return;

    // ---- input ----
    float sx = 0.0f, sy = 0.0f;
    int sensitivity = 3;
    bt_analog_camera_stick(&sx, &sy, &sensitivity);
    sensitivity = std::clamp(sensitivity, 1, 5);
    if (bt_right_stick_is_buttons()) g_stick_locked = true;
    if (g_stick_locked) {
        if (std::hypot(sx, sy) < 0.3f && !bt_right_stick_is_buttons()) g_stick_locked = false;
        sx = sy = 0.0f;
    }
    if (!active) sx = sy = 0.0f;
    sx = deadzone(sx);
    sy = deadzone(sy);
    const float blend = clampf(0.3f * dt60, 0.0f, 1.0f);

    // Turning: ease the speed towards the stick's (a short acceleration); letting go, it coasts
    // to a stop over a few frames.
    const float maxDegPerTick = (60.0f + 40.0f * float(sensitivity)) / 60.0f;   // 180 deg/s at 3
    g_yaw_vel += (curve(sx) * maxDegPerTick - g_yaw_vel) * (sx == 0.0f ? blend * 0.5f : blend);
    if (sx == 0.0f && std::fabs(g_yaw_vel) < 0.02f) g_yaw_vel = 0.0f;
    float yawStep = g_yaw_vel * dt60;

    const bool grounded_view = !g_floating;
    if (g_recenter_request && active) {
        g_recenter_request = false;
        g_recentering = true;
        g_follow_strong = true;
        g_recenter_step = 0;
        g_recenter_from = g_yaw;
        g_recenter_turn = wrap180(behind_yaw(gameYaw) - g_yaw);
        g_recenter_height = g_height;
    }
    g_recenter_request = false;
    if (sx != 0.0f) {
        g_recentering = false;
        g_follow_strong = false;
        g_idle = 0.0f;
    } else {
        g_idle += dt60;
    }
    const float diff = wrap180(behind_yaw(gameYaw) - g_yaw);
    if (g_recentering) {
        // Like Odyssey's recenter: a short ease-in-out (~0.4 s) behind Banjo, at the usual height.
        g_recenter_step++;
        const float e = smooth(float(g_recenter_step) / 12.0f);
        g_yaw = g_recenter_from + g_recenter_turn * e;
        g_height = g_recenter_height + (kUsualHeight - g_recenter_height) * e;
        g_yaw_vel = g_tilt_vel = 0.0f;
        yawStep = 0.0f;
        if (g_recenter_step >= 12) g_recentering = false;
    } else if (g_follow_strong) {
        // After recentering: keeps behind Banjo as he runs, until the stick turns the camera.
        const float follow = clampf(g_speed / 600.0f, 0.0f, 1.0f);
        if (follow > 0.02f && std::fabs(diff) < 135.0f) yawStep += diff * 0.035f * follow * dt60;
    } else if (g_idle > 75.0f) {
        // Gentle follow while running; never while running towards the camera.
        const float follow = clampf(g_speed / 900.0f, 0.0f, 1.0f);
        if (follow > 0.05f && std::fabs(diff) < 120.0f) yawStep += diff * 0.008f * follow * dt60;
        // ...and slowly back to the usual height (on the ground only).
        if (g_idle > 110.0f && grounded_view && follow > 0.2f) {
            g_height += (kUsualHeight - g_height) * 0.006f * follow * dt60;
        }
    }
    g_yaw = wrap360(g_yaw + yawStep);

    // Tilting: up raises the camera, down lowers it (stick y is +1 for down).
    const float tiltPerTick = float(sensitivity + 1) * kS;
    g_tilt_vel += (-curve(sy) * tiltPerTick - g_tilt_vel) * (sy == 0.0f ? blend * 0.35f : blend * 0.7f);
    if (sy == 0.0f && std::fabs(g_tilt_vel) < 0.3f) g_tilt_vel = 0.0f;
    float tilt = g_tilt_vel * dt60;
    // Resistance near the ends, like Odyssey.
    if (tilt < 0.0f && g_height < 70.0f * kS && !g_floating) {
        const float r = clampf((g_height - kLowest) / (70.0f * kS - kLowest), 0.0f, 1.0f);
        tilt *= 0.12f + 0.88f * smooth(r);
    } else if (tilt > 0.0f && g_height > kTop - 60.0f * kS) {
        const float r = clampf((kTop - g_height) / (60.0f * kS), 0.0f, 1.0f);
        tilt *= 0.12f + 0.88f * smooth(r);
    }
    if (!g_recentering) {
        const float lowest = g_floating ? -150.0f * kS : kLowest;
        if (tilt < 0.0f) {
            g_height = (g_height + tilt < lowest) ? std::min(g_height, lowest) : g_height + tilt;
        } else {
            g_height = clampf(g_height + tilt, -150.0f * kS, kTop);
        }
    }

    // ---- framing: the ground Banjo stands on ----
    const float kongY = banjo[1];
    float floorY = 0.0f;
    const bool haveFloor = g_col.floorBelow(banjo[0], kongY + 30.0f, banjo[2], floorY);
    const bool onGround = haveFloor ? (kongY - floorY) < 25.0f : true;
    if (!haveFloor) floorY = kongY;
    g_air_frames = onGround ? 0 : g_air_frames + 1;
    g_floating = g_air_frames > 45;
    if (!g_floating && g_height < kLowest) g_height += (kLowest - g_height) * 0.15f;   // landed: back up
    if (!g_focus_valid || g_floating) {
        g_ground_y = kongY;
    } else if (g_air_frames == 0) {
        if (std::fabs(floorY - g_ground_y) >= 3.0f * kS) g_ground_y = floorY;
    } else if (kongY < g_ground_y) {
        g_ground_y = kongY;
    }
    // A normal jump doesn't move the view; higher ones lift it by half the extra height; over a
    // higher ledge it starts rising towards it; launched high, Banjo stays in view.
    float frameTarget = g_ground_y;
    if (g_air_frames > 0 && g_air_frames <= 45 && kongY > g_ground_y + 30.0f * kS) {
        frameTarget = g_ground_y + (kongY - g_ground_y - 30.0f * kS) * 0.5f;
    }
    if (g_air_frames > 0 && g_air_frames <= 45 && haveFloor && floorY > g_ground_y + 3.0f * kS &&
        floorY < g_ground_y + 300.0f * kS) {
        frameTarget = std::max(frameTarget, g_ground_y + (floorY - g_ground_y) * 0.7f);
    }
    if (g_air_frames > 0 && kongY > frameTarget + 70.0f * kS) frameTarget = kongY - 70.0f * kS;
    if (!g_focus_valid) {
        g_frame_y = g_ground_y;
        g_frame_speed = 0.0f;
    } else if (g_floating) {
        g_frame_y += (g_ground_y - g_frame_y) * 0.3f;
        g_frame_speed = 0.0f;
    } else {
        // Landing on a higher or lower ledge, the whole view eases to the new height.
        const float gap = frameTarget - g_frame_y;
        float top = 8.0f * kS;
        if (g_air_frames > 0 && gap > 30.0f * kS) top = 8.0f * kS + (gap - 30.0f * kS) * 0.3f;
        g_frame_speed += (gap * 0.16f - g_frame_speed) * ((gap > 30.0f * kS && g_air_frames > 0) ? 0.5f : 0.25f);
        g_frame_speed = clampf(g_frame_speed, -8.0f * kS, top);
        g_frame_y += g_frame_speed;
        if (std::fabs(gap) < 3.0f && std::fabs(g_frame_speed) < 3.0f) {
            g_frame_y = frameTarget;
            g_frame_speed = 0.0f;
        }
        if (g_air_frames == 0 && g_frame_y < g_ground_y - 40.0f * kS) {
            g_frame_y += ((g_ground_y - 40.0f * kS) - g_frame_y) * 0.35f;
        }
    }

    // ---- focus: trails Banjo slightly, leans the way he runs ----
    const float wantFocusY = g_frame_y + kFocusUp;
    if (!g_focus_valid || std::fabs(g_ground_y - g_frame_y) > 300.0f * kS ||
        std::fabs(banjo[0] - g_focus[0]) > 150.0f * kS || std::fabs(banjo[2] - g_focus[2]) > 150.0f * kS) {
        g_frame_y = g_ground_y;
        g_frame_speed = 0.0f;
        g_focus[0] = banjo[0];
        g_focus[1] = g_frame_y + kFocusUp;
        g_focus[2] = banjo[2];
        g_focus_valid = true;
        g_reach = 1.0f;
        g_eye_valid = false;
    } else {
        const bool running = g_air_frames == 0 && g_speed > 300.0f;
        const float want = running ? 14.0f * kS * clampf(g_speed / 900.0f, 0.0f, 1.0f) : 0.0f;
        g_lead += (want - g_lead) * 0.035f;
        const float hx = g_heading_valid ? std::sin(g_heading * kDeg) : 0.0f;
        const float hz = g_heading_valid ? std::cos(g_heading * kDeg) : 0.0f;
        g_focus[0] += ((banjo[0] + hx * g_lead) - g_focus[0]) * 0.35f;
        g_focus[1] = wantFocusY;
        g_focus[2] += ((banjo[2] + hz * g_lead) - g_focus[2]) * 0.35f;
    }

    // ---- where the camera wants to be ----
    // High, a little further out (and over the top it comes in over Banjo); tilted down towards
    // the ground it comes in closer and closer, down to just above the ground near him.
    float distance;
    if (g_height >= 40.0f * kS) {
        distance = g_distance * (0.85f + 0.3f * clampf((g_height - 40.0f * kS) / (160.0f * kS), 0.0f, 1.0f));
        distance *= 1.0f - 0.65f * smooth((g_height - 150.0f * kS) / (100.0f * kS));
    } else if (g_floating) {
        distance = g_distance * 0.85f;
    } else {
        const float r = clampf((g_height - kLowest) / (40.0f * kS - kLowest), 0.0f, 1.0f);
        distance = g_distance * (0.45f + 0.40f * smooth(r));
    }
    // Running: pulls out a little at speed; rises running downhill, drops running uphill.
    {
        float wantPull = 0.0f, wantTilt = 0.0f;
        if (g_air_frames == 0 && g_speed > 300.0f) {
            wantPull = 0.08f * clampf((g_speed - 600.0f) / 600.0f, 0.0f, 1.0f);
            const float moved = g_speed * dt;
            if (moved > 3.0f && moved < 240.0f && haveFloor) {
                g_slope += (clampf((floorY - g_last_floor) / moved, -1.0f, 1.0f) - g_slope) * 0.1f;
            }
            wantTilt = clampf(g_slope < 0.0f ? -g_slope * 50.0f * kS : -g_slope * 24.0f * kS, -12.0f * kS, 25.0f * kS);
        } else {
            g_slope *= 0.9f;
        }
        g_last_floor = floorY;
        g_pull += (wantPull - g_pull) * 0.03f;
        g_run_tilt += (wantTilt - g_run_tilt) * 0.03f;
        distance *= 1.0f + g_pull;
    }
    const float sy0 = std::sin(g_yaw * kDeg), cy0 = std::cos(g_yaw * kDeg);
    const float want[3] = { g_focus[0] + sy0 * distance, g_frame_y + g_height + g_run_tilt, g_focus[2] + cy0 * distance };

    // ---- collision: traced from Banjo's head out; blocked, it comes in at once (a little short
    // of the surface), and eases back out once it's been clear for a moment ----
    const float start[3] = { banjo[0], kongY + kHeadUp, banjo[2] };
    const float line[3] = { want[0] - start[0], want[1] - start[1], want[2] - start[2] };
    const float length = std::max(1.0f, std::sqrt(line[0] * line[0] + line[1] * line[1] + line[2] * line[2]));
    float reach = 1.0f;
    const float hit = g_col.trace(start, want);
    if (hit <= 1.0f) reach = hit - 30.0f / length;
    reach = clampf(reach, 40.0f / length, 1.0f);
    if (reach < g_reach - 0.001f) {
        g_blocked_frames = 0;
        g_reach += (reach - g_reach) * 0.5f;
        g_reach = std::min(g_reach, reach + 36.0f / length);
    } else {
        g_blocked_frames++;
        if (g_blocked_frames > 8) g_reach += (reach - g_reach) * 0.06f;
    }
    float cam[3] = { start[0] + line[0] * g_reach, start[1] + line[1] * g_reach, start[2] + line[2] * g_reach };
    // A floor or slope under the camera keeps it at least kLowest above.
    {
        float fy;
        if (g_col.floorBelow(cam[0], cam[1] + 60.0f, cam[2], fy) && cam[1] < fy + kLowest) cam[1] = fy + kLowest;
    }

    // A final light smoothing, off when a wall pushes the camera in and for big jumps.
    if (!g_eye_valid || g_blocked_frames == 0 || std::fabs(cam[0] - g_eye[0]) > 600.0f ||
        std::fabs(cam[1] - g_eye[1]) > 600.0f || std::fabs(cam[2] - g_eye[2]) > 600.0f) {
        std::memcpy(g_eye, cam, sizeof g_eye);
        g_eye_valid = true;
    } else {
        for (int i = 0; i < 3; i++) g_eye[i] += (cam[i] - g_eye[i]) * 0.55f;
    }
    std::memcpy(g_out_eye, g_eye, sizeof g_out_eye);
    std::memcpy(g_out_focus, g_focus, sizeof g_out_focus);
    g_out_valid = true;
}

}   // namespace

extern "C" void bt_camera_new_frame(void) {
    ++g_frame;
}

// func_800A4878 reached its camera-turn check: the game would let the camera turn this frame.
extern "C" void bt_camera_allowed(void) {
    if (g_frame - g_allowed_frame > 1u) {
        __android_log_print(ANDROID_LOG_INFO, "BTCamera", "camera free (frame %u)", g_frame);
    }
    g_allowed_frame = g_frame;
}

// Which of func_800A4878's checks kept the camera from turning (logged when it changes), to
// find the moves the game locks the camera in.
extern "C" void bt_camera_gate(int which) {
    static int last = -1;
    static uint32_t lastFrame = 0;
    if (which != last || g_frame - lastFrame > 300u) {
        __android_log_print(ANDROID_LOG_INFO, "BTCamera", "camera locked by check %d (frame %u)", which, g_frame);
        last = which;
        lastFrame = g_frame;
    }
}

// The game's centre-camera button (func_800A4878 at 0x800A4910): swing behind Banjo.
extern "C" void bt_camera_recenter(void) {
    static uint32_t last = ~0u;
    g_allowed_frame = g_frame;
    if (g_frame - last > 1u) g_recenter_request = true;   // a new press, not held
    last = g_frame;
}

// The viewport setter (func_800CA628) just wrote the game's camera to vp: put ours there.
extern "C" void bt_camera_place(uint8_t* rdram, uint32_t vp) {
    if (!bt_analog_camera_stick(nullptr, nullptr, nullptr)) {
        g_active = false;
        g_weight = 0.0f;
        g_out_valid = false;
        g_set_up = false;
        return;
    }
    if (!in_ram(vp, 0x24)) return;
    const float banjo[3] = { f32(rdram, 0x80136F50u), f32(rdram, 0x80136F54u), f32(rdram, 0x80136F58u) };
    if (!std::isfinite(banjo[0]) || !std::isfinite(banjo[1]) || !std::isfinite(banjo[2])) return;
    const float gameEye[3] = { f32(rdram, vp), f32(rdram, vp + 4), f32(rdram, vp + 8) };
    const float gamePitch = f32(rdram, vp + 0x18), gameYaw = f32(rdram, vp + 0x1C);
    if (!std::isfinite(gameEye[0]) || !std::isfinite(gamePitch) || !std::isfinite(gameYaw)) return;
    const bool active = (g_frame - g_allowed_frame) <= 1u;

    if (g_done_frame != g_frame) {
        g_done_frame = g_frame;
        compute(rdram, banjo, gameEye, gameYaw, gamePitch, active);
        // Hand-over blend with the game's camera (about half a second each way); a warp cuts.
        g_weight += ((active ? 1.0f : 0.0f) - g_weight) * 0.2f;
        if (g_weight < 0.01f) g_weight = 0.0f;
        if (active && g_weight > 0.99f) g_weight = 1.0f;
    }
    if (!g_out_valid || g_weight <= 0.0f) return;

    float eye[3], focus[3];
    if (g_weight >= 1.0f) {
        std::memcpy(eye, g_out_eye, sizeof eye);
        std::memcpy(focus, g_out_focus, sizeof focus);
    } else {
        float gameFocus[3];
        game_view(gameEye, gameYaw, gamePitch, banjo, gameFocus);
        for (int i = 0; i < 3; i++) {
            eye[i] = gameEye[i] + (g_out_eye[i] - gameEye[i]) * g_weight;
            focus[i] = gameFocus[i] + (g_out_focus[i] - gameFocus[i]) * g_weight;
        }
    }
    const float dx = eye[0] - focus[0], dy = eye[1] - focus[1], dz = eye[2] - focus[2];
    const float horiz = std::sqrt(dx * dx + dz * dz);
    if (horiz < 1.0f && std::fabs(dy) < 1.0f) return;
    const float yaw = horiz > 1.0f ? wrap360(std::atan2(dx, dz) / kDeg) : g_yaw;
    const float down = std::atan2(dy, std::max(horiz, 1.0f)) / kDeg;
    set_f32(rdram, vp, eye[0]);
    set_f32(rdram, vp + 4, eye[1]);
    set_f32(rdram, vp + 8, eye[2]);
    set_f32(rdram, vp + 0x18, wrap360(360.0f - down));
    set_f32(rdram, vp + 0x1C, yaw);
}

#else   // not Android: the Analog Camera is an Android setting

extern "C" void bt_camera_new_frame(void) {}
extern "C" void bt_camera_allowed(void) {}
extern "C" void bt_camera_recenter(void) {}
extern "C" void bt_camera_gate(int) {}
extern "C" void bt_camera_place(uint8_t*, uint32_t) {}

#endif
