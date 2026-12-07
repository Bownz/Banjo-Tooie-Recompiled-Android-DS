// Analog Camera, Modern style (0.9.89): DK64's Modern Camera (patches/sound_options_patches.c in
// the DK64 port, modern_camera_input / modern_camera_frame_inner), made for Tooie. The goal
// there was a camera that handles like Super Mario Odyssey's; this follows it closely:
//  - the right stick turns and tilts with a short acceleration and a soft centre (fine control
//    near the middle of the stick, full speed at the edge), and coasts to a stop;
//  - tilting moves the camera's HEIGHT, the Odyssey way round (0.9.93): down raises it over
//    Banjo, up lowers it, and near the ground it comes in closer and closer, down to just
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
#include <atomic>

#ifdef __ANDROID__
#include <android/log.h>

extern "C" int bt_analog_camera_stick(float* x, float* y, int* sensitivity);   // src/android_config.cpp
extern "C" int bt_right_stick_is_buttons(void);                                // src/main.cpp (Z held)
extern "C" int bt_camera_assist(void);                                         // src/android_config.cpp
extern "C" int bt_camera_distance_mode(void);                                  // 0 Steady, 1 Game's
extern "C" int bt_prop_draws(void* out, int max);                              // src/recomp_api.cpp

namespace {

constexpr float kPi = 3.14159265f;
constexpr float kDeg = kPi / 180.0f;
constexpr float kS = 6.0f;                     // Tooie units per DK64 unit
constexpr float kLowest = 6.0f * kS;           // the lowest the camera goes: just above the ground
// 0.9.91 (user, 4 Dec: "the distance from the camera just doesn't seem right or consistent"):
// the camera keeps one distance from the point it looks at, and the stick's up/down moves it
// round an arc (an angle above that point), instead of DK64's height-decides-the-distance.
constexpr float kDistance = 950.0f;            // eye to focus: the game's usual camera (~900 out, ~360 up)
constexpr float kUsualElev = 15.0f;            // degrees above the focus (the game's usual)
constexpr float kTopElev = 72.0f;              // the highest: nearly over Banjo
constexpr float kFloatLowElev = -40.0f;        // swimming/flying: this far below him
constexpr float kClosest = 0.35f;              // on the ground, down further comes in to this
constexpr float kFocusUp = 20.0f * kS;         // the focus: this far above the framed ground
constexpr float kHeadUp = 20.0f * kS;          // traces start at Banjo's head
constexpr float kCamRoom = 55.0f;              // the camera keeps this clear of surfaces (near plane ~35-42)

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

// ---- Banjo's movement state (0.9.105) ---------------------------------------------------------
// Tooie keeps Banjo-Kazooie's "bs" state machine. The current player is slot u32 0x801354DC of
// the player table at 0x80135490; that player's state block is u32 at +0x120 and the current state
// id is u32 at block+4 (func_8009E7C8 sets the next one). The game's own state table at 0x80117F38
// (12 bytes per state, from id 1: u16 id, u16 group, u32 flags, then the handler) gives each state
// a group, and the handlers name them (their overlays: bsbswim, bsbfly, bsclimb, ...):
//   0 Banjo & Kazooie on foot (stand, walk, jump, ...)   1 the bee        2 hanging from a ledge
//   5 first person   8 Talon Trot / Kazooie's stilts   9 flying   A climbing   B swimming
//   C swimming (Mumbo)   F the submarine   ...
// Facing: f32 degrees at player + 0x3F4 (0 = +z, 90 = +x), reversed during Talon Trot.
enum : uint32_t {
    kGroupOnFoot = 0x0, kGroupBee = 0x1, kGroupLedge = 0x2, kGroupFirstPerson = 0x5,
    kGroupMumbo = 0x6, kGroupTalonTrot = 0x8, kGroupFly = 0x9, kGroupClimb = 0xA, kGroupSwim = 0xB,
    kGroupDetonator = 0xC, kGroupVan = 0xD, kGroupSub = 0xF, kGroupTRexSmall = 0x10, kGroupTRexBig = 0x11,
    kGroupSnowball = 0x16,
};
struct PlayerState {
    bool valid = false;
    uint32_t state = 0, group = 0, flags = 0;
    bool facing_valid = false;
    float facing = 0.0f;
    // The state's flags (table +4): bit 0 paddling on the water's surface (bsswim, bskazpaddle:
    // these are group 0), bit 1 under water (bsbswim) (0.9.113).
    bool surface() const { return valid && (flags & 1u) != 0; }
    bool swimming() const { return valid && (group == kGroupSwim || group == kGroupSub || (flags & 3u) != 0); }
    // How big the character is, for where the camera looks (0.9.113). The groups are the forms:
    // 0 Banjo & Kazooie, 1 bee, 3 Stony, 6 Mumbo, 0xC Detonator, 0xD Van, 0xF submarine,
    // 0x10 / 0x11 T-Rex small / big, 0x12-0x14 Banjo alone, 0x15 washer, 0x16 snowball.
    float size() const {
        if (!valid) return 1.0f;
        switch (group) {
            case kGroupTRexBig: return 2.6f;
            case kGroupVan: return 1.3f;
            case 0x3: return 1.2f;   // Stony
            case kGroupSnowball: return 1.3f;
            case 0x1: return 0.8f;   // the bee
            default: return 1.0f;
        }
    }
    // The bee's flying states are its bsbeefly ones (139-141, 192).
    bool flying() const { return valid && (group == kGroupFly || (group == kGroupBee && ((state >= 139 && state <= 141) || state == 192))); }
    bool climbing() const { return valid && group == kGroupClimb; }
    bool hanging() const { return valid && group == kGroupLedge; }
};
PlayerState read_player(const uint8_t* rdram) {
    PlayerState p;
    const uint32_t idx = u32(rdram, 0x801354DCu);
    if (idx >= 8u) return p;
    const uint32_t player = u32(rdram, 0x80135490u + idx * 4u);
    if (!in_ram(player, 0x400)) return p;
    const uint32_t block = u32(rdram, player + 0x120u);
    if (!in_ram(block, 8)) return p;
    const uint32_t state = u32(rdram, block + 4u);
    if (state == 0u || state > 400u) return p;
    const uint32_t entry = u32(rdram, 0x80117F38u + (state - 1u) * 12u + 4u);
    if ((entry >> 16) != state) return p;   // not the table we know
    p.valid = true;
    p.state = state;
    p.group = entry & 0xFFFFu;
    p.flags = u32(rdram, 0x80117F38u + (state - 1u) * 12u + 8u);
    const float f = f32(rdram, player + 0x3F4u);
    if (std::isfinite(f) && f >= -720.0f && f <= 720.0f) {
        p.facing = f;
        p.facing_valid = true;
    }
    return p;
}

// The nearest live enemy within range of Banjo, from the game's actor table (u32 at 0x80136EE0:
// record size 0x9C, first, end; +0x04 position, +0x10 the overlay's entry stub that says what it
// is, +0x66 bit 0x40 in use). The same enemy stubs as the bottom screen's map (map_render.cpp;
// bt-android-actors.md).
bool nearest_enemy(const uint8_t* rdram, const float banjo[3], float range, float& ox, float& oz) {
    static const uint32_t kEnemyStubs[] = {
        0x800865D8u, 0x80085F48u, 0x80085F50u, 0x80086648u, 0x80085CA8u, 0x80085CB0u, 0x80085C98u,
        0x80085D60u, 0x800865C8u, 0x800860C8u, 0x800860D0u, 0x800860D8u, 0x80086650u, 0x80085F38u,
        0x80085F40u, 0x80086DD0u, 0x80086DD8u, 0x80086DE0u, 0x80087410u, 0x80086F60u, 0x80086F68u,
        0x80085F28u, 0x80085F30u, 0x80086F20u, 0x80086F28u, 0x80086D90u, 0x80086D98u, 0x80086F00u,
        0x80085CC8u, 0x80086968u, 0x80086DB8u, 0x800872C0u, 0x800872C8u,
    };
    const uint32_t h = u32(rdram, 0x80136EE0u);
    if (!in_ram(h, 12) || u32(rdram, h) != 0x9Cu) return false;
    const uint32_t first = u32(rdram, h + 4), end = u32(rdram, h + 8);
    if (end <= first || (end - first) % 0x9Cu != 0 || (end - first) / 0x9Cu > 4000u || !in_ram(first, end - first)) return false;
    float best = range * range;
    bool found = false;
    for (uint32_t a = first; a < end; a += 0x9Cu) {
        if ((u16(rdram, a + 0x66) & 0x40) == 0) continue;
        const uint32_t stub = u32(rdram, a + 0x10);
        bool enemy = false;
        for (uint32_t e : kEnemyStubs) if (e == stub) { enemy = true; break; }
        if (!enemy) continue;
        const float x = f32(rdram, a + 4), y = f32(rdram, a + 8), z = f32(rdram, a + 12);
        if (!std::isfinite(x) || !std::isfinite(z) || std::fabs(y - banjo[1]) > 600.0f) continue;
        const float dx = x - banjo[0], dz = z - banjo[2], d2 = dx * dx + dz * dz;
        if (d2 < best && d2 > 60.0f * 60.0f) { best = d2; ox = x; oz = z; found = true; }
    }
    return found;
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

// The lowest angle that keeps the camera kLowest above the framed ground at distance d.
float min_elev(float d) {
    const float sn = clampf((kLowest - kFocusUp) / std::max(d, 1.0f), -0.94f, 0.94f);
    return std::asin(sn) / kDeg;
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

// A triangle from three points; false if it's degenerate.
bool make_tri(const float p[3][3], Tri& tr) {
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
    if (!(len > 1e-3f)) return false;
    tr.ny = std::fabs(ny / len);
    return true;
}

// Props (0.9.106): objects drawn this frame that have their own collision (recomp_api.cpp's
// draw hook lists them, with position, rotation and scale).
struct PropDraw { float pos[3]; float rot[3]; float scale; uint32_t model; };
struct Prop { float lo[3], hi[3]; int first, count; };

struct Collision {
    uint32_t key = 0;
    std::vector<Tri> ptris;      // props' triangles, in the world
    std::vector<Prop> props;
    uint32_t generation = 0;     // goes up when the area's collision changes (a new area)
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
        ++generation;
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
            if (!make_tri(p, tr)) continue;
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

    // This frame's props near Banjo, into the world (Banjo-Kazooie's model order: scale, then
    // roll (z), pitch (x), yaw (y), then the position).
    void updateProps(const uint8_t* rdram, const float banjo[3]) {
        ptris.clear();
        props.clear();
        PropDraw draws[256];
        const int n = bt_prop_draws(draws, 256);
        for (int i = 0; i < n && ptris.size() < 6000; i++) {
            const PropDraw& d = draws[i];
            const float dx = d.pos[0] - banjo[0], dz = d.pos[2] - banjo[2];
            if (dx * dx + dz * dz > 3500.0f * 3500.0f || std::fabs(d.pos[1] - banjo[1]) > 3500.0f) continue;
            const uint32_t model = d.model;
            if (!in_ram(model, 0x20) || u32(rdram, model) != 0xBu) continue;
            const uint32_t col = model + u32(rdram, model + 0x1C);
            const uint32_t vtx = model + u32(rdram, model + 0x10);
            if (!in_ram(col, 0x18) || !in_ram(vtx, 0x18)) continue;
            const int geo = s16(rdram, col + 0x10);
            const int count = u16(rdram, col + 0x14);
            const int nv = u16(rdram, vtx + 0x14);
            if (geo < 0 || count <= 0 || count > 3000 || nv <= 0) continue;
            const uint32_t list = col + 0x18 + uint32_t(geo) * 4;
            if (!in_ram(list, uint32_t(count) * 12) || !in_ram(vtx + 0x18, uint32_t(nv) * 16)) continue;
            const float sy = std::sin(d.rot[1] * kDeg), cy = std::cos(d.rot[1] * kDeg);
            const float sx = std::sin(d.rot[0] * kDeg), cx = std::cos(d.rot[0] * kDeg);
            const float sz = std::sin(d.rot[2] * kDeg), cz = std::cos(d.rot[2] * kDeg);
            auto place = [&](float x, float y, float z, float* o) {
                x *= d.scale; y *= d.scale; z *= d.scale;
                float x1 = x * cz - y * sz, y1 = x * sz + y * cz;           // roll
                float y2 = y1 * cx - z * sx, z2 = y1 * sx + z * cx;         // pitch
                float x3 = x1 * cy + z2 * sy, z3 = -x1 * sy + z2 * cy;      // yaw
                o[0] = x3 + d.pos[0]; o[1] = y2 + d.pos[1]; o[2] = z3 + d.pos[2];
            };
            Prop pr;
            pr.first = int(ptris.size());
            for (int c = 0; c < 3; c++) { pr.lo[c] = 1e30f; pr.hi[c] = -1e30f; }
            for (int t = 0; t < count; t++) {
                const uint32_t a = list + 12u * t;
                if (u32(rdram, a + 8) & kInvisible) continue;
                float p[3][3];
                bool ok = true;
                for (int c = 0; c < 3; c++) {
                    const int vi = u16(rdram, a + 2 * c);
                    if (vi >= nv) { ok = false; break; }
                    const uint32_t v = vtx + 0x18 + 16u * uint32_t(vi);
                    place(s16(rdram, v), s16(rdram, v + 2), s16(rdram, v + 4), p[c]);
                }
                Tri tr;
                if (!ok || !make_tri(p, tr)) continue;
                for (int c = 0; c < 3; c++) {
                    pr.lo[c] = std::min(pr.lo[c], tr.lo[c]);
                    pr.hi[c] = std::max(pr.hi[c], tr.hi[c]);
                }
                ptris.push_back(tr);
            }
            pr.count = int(ptris.size()) - pr.first;
            if (pr.count > 0) props.push_back(pr);
        }
        if (g_prop_logs < 20 && !props.empty() && props.size() != g_prop_logged) {
            g_prop_logged = props.size();
            ++g_prop_logs;
            __android_log_print(ANDROID_LOG_INFO, "BTCamera", "props: %zu near Banjo, %zu triangles", props.size(), ptris.size());
        }
    }
    size_t g_prop_logged = 0;
    int g_prop_logs = 0;

    // Calls f(tri) for each prop triangle whose prop's box is within r of the box [lo, hi].
    template <typename F> void forProps(const float lo[3], const float hi[3], float r, F f) const {
        for (const Prop& pr : props) {
            if (pr.hi[0] < lo[0] - r || pr.lo[0] > hi[0] + r || pr.hi[1] < lo[1] - r || pr.lo[1] > hi[1] + r ||
                pr.hi[2] < lo[2] - r || pr.lo[2] > hi[2] + r) continue;
            for (int i = pr.first; i < pr.first + pr.count; i++) f(ptris[i]);
        }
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
        auto consider = [&](const Tri& tr) {
            if (tr.ny < 0.25f || x < tr.lo[0] || x > tr.hi[0] || z < tr.lo[2] || z > tr.hi[2] || tr.lo[1] > y) return;
            // Barycentric in x/z.
            const float d = tr.e1[0] * tr.e2[2] - tr.e2[0] * tr.e1[2];
            if (std::fabs(d) < 1e-6f) return;
            const float px = x - tr.v0[0], pz = z - tr.v0[2];
            const float u = (px * tr.e2[2] - tr.e2[0] * pz) / d;
            const float v = (tr.e1[0] * pz - px * tr.e1[2]) / d;
            if (u < -1e-4f || v < -1e-4f || u + v > 1.0001f) return;
            const float hy = tr.v0[1] + u * tr.e1[1] + v * tr.e2[1];
            if (hy <= y && hy > best) {
                best = hy;
                found = true;
            }
        };
        for (int t : cells[size_t(cz) * w + cx]) consider(tris[t]);
        {
            const float lo[3] = { x, -1e30f, z }, hi[3] = { x, y, z };
            forProps(lo, hi, 0.0f, consider);
        }
        if (found) out = best;
        return found;
    }

    // Moves p out of every surface within r of it (a few passes); true if it moved.
    bool pushOut(float p[3], float r) {
        if (!ready()) return false;
        bool moved = false;
        for (int pass = 0; pass < 3; pass++) {
            int a, b, c, d;
            cellRange(p[0] - r, p[0] + r, p[2] - r, p[2] + r, a, b, c, d);
            if (++stampNow == 0) {
                std::fill(stamp.begin(), stamp.end(), 0u);
                stampNow = 1;
            }
            float push[3] = { 0.0f, 0.0f, 0.0f };
            float deepest = 0.0f;
            auto add = [&](const Tri& tr) {
                if (p[0] < tr.lo[0] - r || p[0] > tr.hi[0] + r || p[1] < tr.lo[1] - r || p[1] > tr.hi[1] + r ||
                    p[2] < tr.lo[2] - r || p[2] > tr.hi[2] + r) return;
                float q[3];
                closest(tr, p, q);
                const float dx = p[0] - q[0], dy = p[1] - q[1], dz = p[2] - q[2];
                const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (dist >= r || dist < 1e-3f) return;
                const float k = (r - dist) / dist;
                // The deepest surface's push, plus the others' along what's left.
                if (r - dist > deepest) deepest = r - dist;
                push[0] += dx * k;
                push[1] += dy * k;
                push[2] += dz * k;
            };
            for (int z = c; z <= d; z++) {
                for (int x = a; x <= b; x++) {
                    for (int t : cells[size_t(z) * w + x]) {
                        if (stamp[t] == stampNow) continue;
                        stamp[t] = stampNow;
                        add(tris[t]);
                    }
                }
            }
            forProps(p, p, r, add);
            const float len = std::sqrt(push[0] * push[0] + push[1] * push[1] + push[2] * push[2]);
            if (len < 0.5f) break;
            const float scale = len > deepest ? deepest / len : 1.0f;   // never more than the deepest
            for (int i = 0; i < 3; i++) p[i] += push[i] * scale;
            moved = true;
        }
        return moved;
    }

    // The closest point of triangle tr to p (Ericson, Real-Time Collision Detection 5.1.5).
    static void closest(const Tri& tr, const float p[3], float out[3]) {
        const float* a = tr.v0;
        const float ab[3] = { tr.e1[0], tr.e1[1], tr.e1[2] }, ac[3] = { tr.e2[0], tr.e2[1], tr.e2[2] };
        auto dot = [](const float* u, const float* v) { return u[0] * v[0] + u[1] * v[1] + u[2] * v[2]; };
        auto at = [&](float v, float w) {
            for (int i = 0; i < 3; i++) out[i] = a[i] + ab[i] * v + ac[i] * w;
        };
        const float ap[3] = { p[0] - a[0], p[1] - a[1], p[2] - a[2] };
        const float d1 = dot(ab, ap), d2 = dot(ac, ap);
        if (d1 <= 0.0f && d2 <= 0.0f) { at(0, 0); return; }
        const float bp[3] = { ap[0] - ab[0], ap[1] - ab[1], ap[2] - ab[2] };
        const float d3 = dot(ab, bp), d4 = dot(ac, bp);
        if (d3 >= 0.0f && d4 <= d3) { at(1, 0); return; }
        const float vc = d1 * d4 - d3 * d2;
        if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) { at(d1 / (d1 - d3), 0); return; }
        const float cp[3] = { ap[0] - ac[0], ap[1] - ac[1], ap[2] - ac[2] };
        const float d5 = dot(ab, cp), d6 = dot(ac, cp);
        if (d6 >= 0.0f && d5 <= d6) { at(0, 1); return; }
        const float vb = d5 * d2 - d1 * d6;
        if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) { at(0, d2 / (d2 - d6)); return; }
        const float va = d3 * d6 - d5 * d4;
        if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
            const float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
            at(1.0f - w, w);
            return;
        }
        const float den = 1.0f / (va + vb + vc);
        at(vb * den, vc * den);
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
        auto hit = [&](const Tri& tr) {
                    if (tr.hi[0] < xlo || tr.lo[0] > xhi || tr.hi[1] < ylo || tr.lo[1] > yhi ||
                        tr.hi[2] < zlo || tr.lo[2] > zhi) return;
                    // Moller-Trumbore, both sides.
                    const float h0 = dir[1] * tr.e2[2] - dir[2] * tr.e2[1];
                    const float h1 = dir[2] * tr.e2[0] - dir[0] * tr.e2[2];
                    const float h2 = dir[0] * tr.e2[1] - dir[1] * tr.e2[0];
                    const float det = tr.e1[0] * h0 + tr.e1[1] * h1 + tr.e1[2] * h2;
                    if (std::fabs(det) < 1e-6f) return;
                    const float inv = 1.0f / det;
                    const float s0 = p[0] - tr.v0[0], s1 = p[1] - tr.v0[1], s2 = p[2] - tr.v0[2];
                    const float u = (s0 * h0 + s1 * h1 + s2 * h2) * inv;
                    if (u < 0.0f || u > 1.0f) return;
                    const float q0 = s1 * tr.e1[2] - s2 * tr.e1[1];
                    const float q1 = s2 * tr.e1[0] - s0 * tr.e1[2];
                    const float q2 = s0 * tr.e1[1] - s1 * tr.e1[0];
                    const float v = (dir[0] * q0 + dir[1] * q1 + dir[2] * q2) * inv;
                    if (v < 0.0f || u + v > 1.0f) return;
                    const float tt = (tr.e2[0] * q0 + tr.e2[1] * q1 + tr.e2[2] * q2) * inv;
                    if (tt >= 0.0f && tt <= 1.0f && tt < best) best = tt;
        };
        for (int z = c; z <= d; z++) {
            for (int x = a; x <= b; x++) {
                for (int t : cells[size_t(z) * w + x]) {
                    if (stamp[t] == stampNow) continue;
                    stamp[t] = stampNow;
                    hit(tris[t]);
                }
            }
        }
        {
            const float lo[3] = { xlo, ylo, zlo }, hi[3] = { xhi, yhi, zhi };
            forProps(lo, hi, 0.0f, hit);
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
float g_elev = kUsualElev;       // the camera's angle above the focus (degrees)
float g_close = 1.0f;            // on the ground, how far in it's come (kClosest .. 1)
float g_base = kDistance;        // eye to focus; starts at the game's in a new area, eases to kDistance
bool g_base_hold = false;        // a new area's starting view: kept until Banjo moves or the stick is used
// Camera Distance: Game's (0.9.101). The game keeps running its own camera underneath ours, with
// its own distance and height for each place (far in the open, close and low in tunnels and
// corridors). Ours takes its distance and angle from that, smoothed, and keeps only the turning,
// plus the player's own tilt as an offset on top. (User, 4 Dec, two videos of the hedge tunnel:
// with the Analog Camera off the game's camera comes down and in smoothly before the tunnel;
// ours stayed out until the walls pushed it in.)
bool g_game_valid = false;
float g_game_dist = kDistance, g_game_elev = kUsualElev;
float usual_elev() { return (bt_camera_distance_mode() == 1 && g_game_valid) ? g_game_elev : kUsualElev; }
uint32_t g_seen_generation = 0;
bool g_area_fresh = true;        // a new area: start from the game's camera
uint32_t g_fresh_wait = 0;       // frames waited for the game's camera to settle in a new area
bool g_waiting = false;          // ...and this frame too: the game's camera is shown
float g_reach = 1.0f;            // how far out along the line the camera is
int g_blocked_frames = 0;
float g_idle = 0.0f;
bool g_recentering = false, g_follow_strong = false;
float g_recenter_step = 0.0f;   // in 30 fps frames
float g_recenter_from = 0.0f, g_recenter_turn = 0.0f, g_recenter_elev = 0.0f, g_recenter_close = 1.0f;
bool g_stick_locked = false;     // Z + right stick made C buttons: ignore it until it's centred

bool g_focus_valid = false;
float g_focus[3] = {};
float g_ground_y = 0.0f, g_frame_y = 0.0f, g_frame_speed = 0.0f;
float g_air_frames = 0.0f;      // in 30 fps frames
bool g_floating = false;
float g_lead = 0.0f;
// Camera assists (0.9.97, user 4 Dec: "in modern games they still have some automatic movement to
// a degree ... to help with walking through tunnels or walking up/down a hill"). Offsets on top of
// the player's own angle and distance, eased in and out, paused while the stick is in use.
float g_hands_off = 0.0f;        // 1/60 s since the right stick was last used
float g_auto_elev = 0.0f;        // degrees added to the player's angle
float g_auto_dist = 1.0f;        // times the player's distance
float g_slope_ahead = 0.0f;      // rise per unit run of the ground ahead of Banjo
float g_tight = 0.0f;            // 0..1: a tunnel, a low ceiling, walls close round the camera
float g_swing = 0.0f;            // degrees a frame the camera slides round an obstruction
float g_guide = 0.0f;            // 0..0.75: how far towards the game's own camera (tight spaces)

float g_banjo_last[3] = {};
bool g_banjo_last_valid = false;
float g_speed = 0.0f;            // horizontal, units a second
float g_heading = 0.0f;          // the way Banjo last ran (degrees, same convention as the yaw)
bool g_heading_valid = false;
float g_water_y = 0.0f, g_water_left = 0.0f;   // the water's surface, roughly (0.9.106)
bool g_water_valid = false;
float g_water_shift = 0.0f;
float g_vspeed = 0.0f;           // vertical, units a second (smoothed)
float g_focus_up = kFocusUp;     // the focus height above the ground, for the form Banjo is in (0.9.113)
// How much of a 30 fps game frame this frame is (0.9.116): the game's own frame divisor / 2, so
// 1 at 30 fps (unchanged), 1.5 at 20, 0.5 at 60 (Video > Game Frame Rate). The DK64-derived
// per-frame steps below are scaled by it, so the camera behaves the same at any game rate.
float g_fs = 1.0f;
float pf(float k) { return 1.0f - std::pow(1.0f - k, g_fs); }   // a per-30fps-frame blend, for this frame
PlayerState g_player;            // Banjo's movement state this frame (0.9.105)
std::atomic<bool> g_first_person{ false };   // read by the input thread (src/main.cpp)
uint32_t g_logged_state = 0;
int g_state_logs = 0;

bool g_eye_valid = false;
float g_eye[3] = {};             // ours, smoothed
float g_weight = 0.0f;           // 0 = the game's camera, 1 = ours (smooth(g_blend))
float g_blend = 0.0f;            // 0..1, moved at a steady rate (0.9.100: an eased hand-over)
bool g_launch_follow = false;    // a new area started with Banjo in the air (a silo): frame him, not the ground
float g_launch_top = 0.0f;       // ...and while he's down inside something (the silo pipe), its top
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
    (void)gamePitch;
    const auto now = std::chrono::steady_clock::now();
    float dt = g_time_valid ? std::chrono::duration<float>(now - g_last_time).count() : 1.0f / 30.0f;
    g_last_time = now;
    g_time_valid = true;
    // 0.9.129: the game's own delta for this frame (0x8012C760, what Banjo moves by), not the
    // time between our calls. Game frames don't run at even times on the phone (presents 14 and
    // 25 ms apart), so the clock made the camera go a little too far one frame and too short
    // the next while Banjo moved evenly: the judder when moving and turning, gone with Analog
    // Camera off (user, 6 Dec, at Game Frame Rate 60).
    {
        const uint32_t w = u32(rdram, 0x8012C760u);
        float game_dt;
        std::memcpy(&game_dt, &w, 4);
        if (std::isfinite(game_dt) && game_dt > 0.004f && game_dt < 0.11f) dt = game_dt;
    }
    dt = clampf(dt, 1.0f / 120.0f, 1.0f / 10.0f);
    const float dt60 = dt * 60.0f;   // DK64's frame delta units
    g_fs = clampf(dt * 30.0f, 0.25f, 2.0f);   // was the divisor x 0.5: the same at steady rates

    g_col.update(rdram);
    g_col.updateProps(rdram, banjo);

    // What Banjo is doing (0.9.105): swimming, flying, climbing, ... from the game's own state.
    g_player = read_player(rdram);
    g_first_person.store(g_player.valid && g_player.group == kGroupFirstPerson);
    if (g_player.valid && (g_player.state != g_logged_state) && g_state_logs < 200) {
        g_logged_state = g_player.state;
        ++g_state_logs;
        __android_log_print(ANDROID_LOG_INFO, "BTCamera", "state %u group %X facing %.0f (frame %u)",
                            g_player.state, g_player.group, g_player.facing, g_frame);
    }

    // Banjo's speed and the way he's running.
    if (g_banjo_last_valid) {
        const float mx = banjo[0] - g_banjo_last[0], mz = banjo[2] - g_banjo_last[2];
        const float moved = std::sqrt(mx * mx + mz * mz);
        g_speed = (moved > 1500.0f) ? 0.0f : moved / dt;
        const float my = banjo[1] - g_banjo_last[1];
        g_vspeed += (((moved > 1500.0f) ? 0.0f : my / dt) - g_vspeed) * clampf(0.2f * dt60, 0.0f, 1.0f);
        if (g_speed > 150.0f) {
            g_heading = wrap360(std::atan2(mx, mz) / kDeg);
            g_heading_valid = true;
        } else if (g_player.facing_valid) {
            // Standing still: the way he faces (turned on the spot, or after a cutscene), so the
            // centre-camera button puts the camera behind him. Talon Trot's facing is reversed.
            g_heading = wrap360(g_player.facing + (g_player.group == kGroupTalonTrot ? 180.0f : 0.0f));
            g_heading_valid = true;
        }
        if (moved > 1500.0f) {   // a warp: start the view again, from the game's camera
            g_focus_valid = false;
            g_eye_valid = false;
            g_area_fresh = true;
        }
    }
    std::memcpy(g_banjo_last, banjo, sizeof g_banjo_last);
    g_banjo_last_valid = true;

    // A new area (its collision changed, or Banjo warped): start where the game's own camera
    // starts there (user, 4 Dec), with no blend, and keep that view until Banjo moves or the stick
    // is used; then the distance eases to the usual one.
    if (g_col.generation != g_seen_generation) {
        g_seen_generation = g_col.generation;
        g_area_fresh = true;
    }
    // (0.9.95: copied only when the game's camera is a normal follow camera. Coming out of a warp
    // pad or a silo the game's camera starts right at Banjo's head (60 units, looking up), and
    // 0.9.94 took that, user's glitches 1-2, 4 Dec.)
    g_waiting = false;
    if (active && (g_area_fresh || !g_set_up)) {
        const float dx = gameEye[0] - banjo[0], dz = gameEye[2] - banjo[2];
        const float horiz = std::sqrt(dx * dx + dz * dz);
        // The game's eye as seen from our focus point (Banjo's feet + kFocusUp).
        const float up = gameEye[1] - (banjo[1] + kFocusUp);
        // (0.9.99: and only once Banjo has landed. Out of a silo he's thrown up into the air, and
        // 0.9.98 counted that movement as playing and started ours mid-flight, looking at the
        // ground round the silo with him above the picture: the user's "weird silo angle",
        // 4 Dec video. The game's own silo shot now plays out until he lands.)
        float groundY = 0.0f;
        const bool landed = !g_col.ready() ||
            (g_col.floorBelow(banjo[0], banjo[1] + 30.0f, banjo[2], groundY) && banjo[1] - groundY < 25.0f);
        const bool followView = landed && horiz >= 250.0f && horiz <= 3000.0f && up > -horiz;
        // (0.9.100, user 4 Dec: "Can you move from the games own camera to your camera with the
        // silo thing?": instead of showing the game's silo shot from inside the pipe until Banjo
        // lands, ours starts straight away at the usual view, turned the way the game's camera
        // faces, framing Banjo himself (not the ground) while he's thrown up out of the silo, and
        // blends in from the game's camera over about two thirds of a second.)
        g_yaw = horiz > 50.0f ? wrap360(std::atan2(dx, dz) / kDeg) : gameYaw;
        if (followView) {
            g_base = clampf(std::sqrt(horiz * horiz + up * up), 300.0f, 2500.0f);
            g_elev = clampf(std::atan2(up, std::max(horiz, 1.0f)) / kDeg, kFloatLowElev, kTopElev);
            g_base_hold = true;
            g_blend = 1.0f;          // exactly the game's view: nothing to blend
            g_launch_follow = false;
        } else {
            g_base = kDistance;
            g_elev = kUsualElev;
            g_base_hold = false;
            // (0.9.102: a cut, not a blend. Blending from the game's shot inside the silo pipe
            // went through the pipe, and when the area start was seen twice (the load, then the
            // warp into the pipe) the game's shot came back for a moment: user, 4 Dec video.)
            g_blend = 1.0f;
            g_launch_follow = true;  // until he's out on open ground (see the framing)
        }
        g_close = 1.0f;
        g_game_valid = false;
        g_area_fresh = false;
        g_fresh_wait = 0;
        g_set_up = true;
        reset_view();
    } else if (active && !g_active && g_frame - g_active_frame > 60u) {
        // Back after a cutscene or first person in the same area: turned the way the game's
        // camera faces, at the player's own angle and distance.
        const float dx = gameEye[0] - banjo[0], dz = gameEye[2] - banjo[2];
        const float horiz = std::sqrt(dx * dx + dz * dz);
        g_yaw = horiz > 50.0f ? wrap360(std::atan2(dx, dz) / kDeg) : gameYaw;
        reset_view();
    }
    if (g_waiting) return;
    g_active = active;
    if (active) g_active_frame = g_frame;
    if (!g_set_up) return;

    // ---- the game's own distance and angle (Camera Distance: Game's) ----
    const bool gameMode = bt_camera_distance_mode() == 1;
    if (gameMode && active) {
        const float gx = gameEye[0] - banjo[0], gz = gameEye[2] - banjo[2];
        const float gh = std::sqrt(gx * gx + gz * gz);
        const float gu = gameEye[1] - (banjo[1] + kFocusUp);
        const float gd = std::sqrt(gh * gh + gu * gu);
        if (gd > 250.0f && gd < 2600.0f && gu > -0.6f * gh) {
            const float ge = clampf(std::atan2(gu, std::max(gh, 1.0f)) / kDeg, -20.0f, 60.0f);
            if (!g_game_valid) {
                g_game_dist = gd;
                g_game_elev = ge;
                g_game_valid = true;
            } else {
                // Smoothed over about half a second, so the game's own quick pull-ins (it has
                // walls of its own to dodge at its own angle) don't shake ours.
                const float k = clampf(0.05f * dt60, 0.0f, 1.0f);
                const float before = g_game_elev;
                g_game_dist += (gd - g_game_dist) * k;
                g_game_elev += (ge - g_game_elev) * k;
                g_elev += g_game_elev - before;   // the player's tilt stays an offset on top
            }
        }
        if (g_game_valid) {
            g_base = g_game_dist;
            g_base_hold = false;
        }
    }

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
    const bool freeMove = g_player.swimming() || g_player.flying();
    if (g_recenter_request && active) {
        g_recenter_request = false;
        g_recentering = true;
        g_follow_strong = true;
        g_recenter_step = 0.0f;
        g_recenter_from = g_yaw;
        g_recenter_turn = wrap180(behind_yaw(gameYaw) - g_yaw);
        g_recenter_elev = g_elev;
        g_recenter_close = g_close;
    }
    g_recenter_request = false;
    if (sx != 0.0f || sy != 0.0f) g_hands_off = 0.0f;
    else g_hands_off += dt60;
    if (sx != 0.0f) {
        g_recentering = false;
        g_follow_strong = false;
        g_idle = 0.0f;
    } else {
        g_idle += dt60;
    }
    const float diff = wrap180(behind_yaw(gameYaw) - g_yaw);
    if (g_recentering) {
        // Like Odyssey's recenter: a short ease-in-out (~0.4 s) behind Banjo, at the usual angle.
        g_recenter_step += g_fs;
        const float e = smooth(g_recenter_step / 12.0f);
        g_yaw = g_recenter_from + g_recenter_turn * e;
        g_elev = g_recenter_elev + (usual_elev() - g_recenter_elev) * e;
        g_close = g_recenter_close + (1.0f - g_recenter_close) * e;
        g_yaw_vel = g_tilt_vel = 0.0f;
        yawStep = 0.0f;
        if (g_recenter_step >= 12.0f) g_recentering = false;
    } else if (g_follow_strong) {
        // After recentering: keeps behind Banjo as he runs, until the stick turns the camera.
        const float follow = clampf(g_speed / 600.0f, 0.0f, 1.0f);
        if (follow > 0.02f && std::fabs(diff) < 135.0f) yawStep += diff * 0.035f * follow * dt60;
    } else if (g_idle > 75.0f - 45.0f * std::max(g_tight, freeMove ? 1.0f : 0.0f)) {
        // Gentle follow while running; never while running towards the camera. In a tunnel it
        // starts sooner and keeps behind him more firmly, since there's nothing to see to the
        // sides (0.9.97); swimming and flying too, since he can't be steered well from the side
        // (0.9.105).
        const float follow = clampf(g_speed / 900.0f, 0.0f, 1.0f);
        const float rate = 0.008f + 0.03f * g_tight + (freeMove ? 0.012f : 0.0f);
        if (follow > 0.05f && std::fabs(diff) < 120.0f + 15.0f * g_tight) yawStep += diff * rate * follow * dt60;
        // ...and slowly back to the usual angle and distance (on the ground only).
        if (g_idle > 110.0f && grounded_view && follow > 0.2f) {
            g_elev += (usual_elev() - g_elev) * 0.006f * follow * dt60;
            g_close += (1.0f - g_close) * 0.006f * follow * dt60;
        }
    }
    // Enemies (0.9.111, with Camera Assist): when one is close and off to the side, the camera
    // turns slowly until it's within 35 degrees of the middle of the view, so a fight stays on
    // screen. Never one behind the camera, never while the stick is in use or recentering.
    if (bt_camera_assist() && active && !g_recentering && g_hands_off > 20.0f) {
        float ex, ez;
        if (nearest_enemy(rdram, banjo, 900.0f, ex, ez)) {
            const float bearing = wrap360(std::atan2(ex - banjo[0], ez - banjo[2]) / kDeg);
            const float d = wrap180(bearing - wrap360(g_yaw + yawStep + 180.0f));
            if (std::fabs(d) > 35.0f && std::fabs(d) < 130.0f) {
                yawStep -= (d > 0.0f ? -1.0f : 1.0f) * (std::fabs(d) - 35.0f) * 0.03f * dt60;
            }
        }
    }
    g_yaw = wrap360(g_yaw + yawStep);

    // Tilting, Odyssey's way round (0.9.93): stick up looks up, so the camera swings DOWN round
    // Banjo; stick down looks down, so it swings up over him (stick y is +1 for down). At the
    // ground, up further brings it in along the ground, and down first takes it back out. The
    // distance stays the same everywhere else. (0.9.88-0.9.92 had it the other way round.)
    const float tiltPerTick = (30.0f + 20.0f * float(sensitivity)) / 60.0f;   // 90 deg/s at 3
    g_tilt_vel += (curve(sy) * tiltPerTick - g_tilt_vel) * (sy == 0.0f ? blend * 0.35f : blend * 0.7f);
    if (sy == 0.0f && std::fabs(g_tilt_vel) < 0.01f) g_tilt_vel = 0.0f;
    float tilt = g_tilt_vel * dt60;
    if (tilt > 0.0f && g_elev > kTopElev - 12.0f) {   // slows near the top, like Odyssey
        tilt *= 0.12f + 0.88f * smooth((kTopElev - g_elev) / 12.0f);
    }
    if (!g_recentering && tilt != 0.0f) {
        const float lowest = g_floating ? kFloatLowElev : min_elev(g_base * g_close);
        if (tilt < 0.0f) {
            if (g_elev + tilt > lowest) {
                g_elev += tilt;
            } else if (!g_floating) {
                // On the ground: in along it (about as fast as the swing).
                g_close = std::max(kClosest, g_close * std::exp2(tilt / 45.0f));
                g_elev = min_elev(g_base * g_close);
            } else {
                g_elev = lowest;
            }
        } else if (g_close < 0.999f) {
            g_close = std::min(1.0f, g_close * std::exp2(tilt / 45.0f));
            g_elev = std::max(g_elev, min_elev(g_base * g_close));
        } else {
            g_elev = std::min(g_elev + tilt, kTopElev);
        }
    }
    // A new area's view holds until Banjo moves or the stick is used; then the distance eases to
    // the usual one (over about a second).
    if (g_base_hold && (sx != 0.0f || sy != 0.0f || g_speed > 150.0f)) g_base_hold = false;
    if (!g_base_hold && !(gameMode && g_game_valid)) g_base += (kDistance - g_base) * clampf(0.05f * dt60, 0.0f, 1.0f);

    // ---- framing: the ground Banjo stands on ----
    const float kongY = banjo[1];
    float floorY = 0.0f;
    const bool haveFloor = g_col.floorBelow(banjo[0], kongY + 30.0f, banjo[2], floorY);
    bool onGround = haveFloor ? (kongY - floorY) < 25.0f : true;
    if (!haveFloor) floorY = kongY;
    // The game's state says it outright (0.9.105): swimming, flying and climbing follow Banjo
    // up and down at once (before, the view waited 45 frames off the ground to decide); hanging
    // from a ledge counts as standing there.
    const bool followFree = g_player.swimming() || g_player.flying() || g_player.climbing();
    if (g_player.hanging()) {
        onGround = true;
        floorY = kongY;
    }
    g_air_frames = onGround ? 0.0f : g_air_frames + g_fs;
    if (followFree) g_air_frames = std::max(g_air_frames, 46.0f);
    g_floating = g_air_frames > 45;
    if (!g_floating) {   // landed: back above the ground
        const float lowest = min_elev(g_base * g_close);
        if (g_elev < lowest) g_elev += (lowest - g_elev) * pf(0.15f);
    }
    // Coming out of a silo: while Banjo is down inside the pipe (a surface above him at his x/z),
    // frame the top of it, so the camera waits outside in the open and he pops up into view;
    // done once he's on open ground (0.9.102).
    bool insideSomething = false;
    if (g_launch_follow) {
        float top;
        insideSomething = g_col.floorBelow(banjo[0], kongY + 1500.0f, banjo[2], top) && top > kongY + 60.0f;
        g_launch_top = insideSomething ? top : kongY;
        if (onGround && !insideSomething && g_air_frames == 0.0f) g_launch_follow = false;
    }
    if (!g_focus_valid || g_floating || g_launch_follow) {
        g_ground_y = g_launch_follow ? std::max(kongY, g_launch_top) : kongY;
    } else if (g_air_frames == 0.0f) {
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
    } else if (g_floating || g_launch_follow) {
        g_frame_y += (g_ground_y - g_frame_y) * pf(0.3f);
        g_frame_speed = 0.0f;
    } else {
        // Landing on a higher or lower ledge, the whole view eases to the new height.
        const float gap = frameTarget - g_frame_y;
        float top = 8.0f * kS;
        if (g_air_frames > 0 && gap > 30.0f * kS) top = 8.0f * kS + (gap - 30.0f * kS) * 0.3f;
        g_frame_speed += (gap * 0.16f - g_frame_speed) * pf((gap > 30.0f * kS && g_air_frames > 0) ? 0.5f : 0.25f);
        g_frame_speed = clampf(g_frame_speed, -8.0f * kS, top);
        g_frame_y += g_frame_speed * g_fs;
        if (std::fabs(gap) < 3.0f && std::fabs(g_frame_speed) < 3.0f) {
            g_frame_y = frameTarget;
            g_frame_speed = 0.0f;
        }
        if (g_air_frames == 0.0f && g_frame_y < g_ground_y - 40.0f * kS) {
            g_frame_y += ((g_ground_y - 40.0f * kS) - g_frame_y) * pf(0.35f);
        }
    }

    // ---- focus: trails Banjo slightly, leans the way he runs ----
    g_focus_up += (kFocusUp * g_player.size() - g_focus_up) * clampf(0.05f * dt60, 0.0f, 1.0f);
    const float wantFocusY = g_frame_y + g_focus_up;
    if (!g_focus_valid || std::fabs(g_ground_y - g_frame_y) > 300.0f * kS ||
        std::fabs(banjo[0] - g_focus[0]) > 150.0f * kS || std::fabs(banjo[2] - g_focus[2]) > 150.0f * kS) {
        g_frame_y = g_ground_y;
        g_frame_speed = 0.0f;
        g_focus[0] = banjo[0];
        g_focus[1] = g_frame_y + g_focus_up;
        g_focus[2] = banjo[2];
        g_focus_valid = true;
        g_reach = 1.0f;
        g_eye_valid = false;
    } else {
        const bool running = g_air_frames == 0.0f && g_speed > 300.0f;
        const float want = running ? 14.0f * kS * clampf(g_speed / 900.0f, 0.0f, 1.0f) : 0.0f;
        g_lead += (want - g_lead) * pf(0.035f);
        const float hx = g_heading_valid ? std::sin(g_heading * kDeg) : 0.0f;
        const float hz = g_heading_valid ? std::cos(g_heading * kDeg) : 0.0f;
        g_focus[0] += ((banjo[0] + hx * g_lead) - g_focus[0]) * pf(0.35f);
        g_focus[1] = wantFocusY;
        g_focus[2] += ((banjo[2] + hz * g_lead) - g_focus[2]) * pf(0.35f);
    }

    // ---- assists (0.9.97): what a modern camera does on its own, on top of the player's
    // angle and distance, easing in and out; held while the stick is in use and for half a
    // second after, so they never fight the player ----
    const bool assist = bt_camera_assist() && g_hands_off > 30.0f && !g_recentering && !g_floating && active;
    {
        // Hills: the ground 300 ahead of Banjo the way he's running. Uphill the camera drops a
        // little to look up the slope; downhill it rises to see down it.
        float wantSlope = 0.0f;
        if (g_air_frames == 0.0f && g_speed > 200.0f && g_heading_valid && haveFloor) {
            const float ax = banjo[0] + std::sin(g_heading * kDeg) * 300.0f;
            const float az = banjo[2] + std::cos(g_heading * kDeg) * 300.0f;
            float ay;
            if (g_col.floorBelow(ax, kongY + 400.0f, az, ay) && std::fabs(ay - floorY) < 600.0f) {
                wantSlope = clampf((ay - floorY) / 300.0f, -1.2f, 1.2f);
            }
        }
        g_slope_ahead += (wantSlope - g_slope_ahead) * clampf(0.04f * dt60, 0.0f, 1.0f);

        // Tight spaces: a ceiling within 450 above Banjo's head, or the camera kept in by walls
        // (reach under 0.6) for a while.
        float wantTight = 0.0f;
        {
            const float head[3] = { banjo[0], kongY + kHeadUp, banjo[2] };
            const float up[3] = { banjo[0], kongY + kHeadUp + 450.0f, banjo[2] };
            if (g_col.trace(head, up) <= 1.0f) wantTight = 1.0f;
            if (g_reach < 0.6f && g_blocked_frames < 20) wantTight = std::max(wantTight, 0.7f);
        }
        g_tight += (wantTight - g_tight) * clampf((wantTight > g_tight ? 0.05f : 0.02f) * dt60, 0.0f, 1.0f);

        // What they add up to: on a hill up to +/-14 degrees (more down a slope, which needs
        // it); in a tunnel, low behind Banjo (about 4 degrees) and 30% closer.
        float targetElev = 0.0f, targetDist = 1.0f;
        if (assist) {
            targetElev = clampf(g_slope_ahead > 0.0f ? -g_slope_ahead * 12.0f : -g_slope_ahead * 18.0f, -10.0f, 14.0f);
            if (g_tight > 0.01f && !(gameMode && g_game_valid)) {   // with Game's distance, the game does this
                const float low = 4.0f - g_elev;   // brings the player's angle to about 4 degrees
                targetElev = targetElev * (1.0f - g_tight) + std::min(low, targetElev) * g_tight;
                targetDist = 1.0f - 0.3f * g_tight;
            }
        }
        // Swimming and flying (0.9.105): diving, the camera rises to look down the way he's
        // going; climbing up, it drops to look up; level, it keeps the player's angle.
        const bool assistFree = bt_camera_assist() && g_hands_off > 30.0f && !g_recentering && active && freeMove;
        if (assistFree) {
            const float total = std::sqrt(g_speed * g_speed + g_vspeed * g_vspeed);
            if (total > 200.0f) {
                const float pitch = std::atan2(g_vspeed, std::max(g_speed, 1.0f)) / kDeg;   // + up
                targetElev = clampf(-pitch * 0.5f, -20.0f, 25.0f);
            }
        }
        // Eases in over about a second, out a little faster once the stick takes over.
        const float k = clampf(((assist || assistFree) ? 0.035f : 0.06f) * dt60, 0.0f, 1.0f);
        g_auto_elev += (targetElev - g_auto_elev) * k;
        g_auto_dist += (targetDist - g_auto_dist) * k;
    }
    const float useElev = clampf(g_elev + g_auto_elev, g_floating ? std::min(g_elev, kFloatLowElev) : std::min(g_elev, min_elev(g_base * g_close * g_auto_dist)), kTopElev);

    // ---- where the camera wants to be: on its arc round the focus ----
    float radius = g_base * g_close * g_auto_dist;
    // Steady distance with a big form (the T-Rex, the Van): further out with it (0.9.113; with
    // Game's distance the game's own camera already does this).
    if (!(gameMode && g_game_valid) && g_focus_up > kFocusUp) radius *= 0.6f + 0.4f * (g_focus_up / kFocusUp);
    const float horizD = radius * std::cos(useElev * kDeg);
    const float sy0 = std::sin(g_yaw * kDeg), cy0 = std::cos(g_yaw * kDeg);
    float want[3] = { g_focus[0] + sy0 * horizD, g_focus[1] + radius * std::sin(useElev * kDeg),
                      g_focus[2] + cy0 * horizD };

    // In tight spaces, lean on the game's own camera (0.9.100, user 4 Dec: "For the tunnel etc
    // does the game give any info that the games camera system was using before for that
    // tunnel?"). The game keeps running its own camera underneath ours every frame (its tunnel
    // and corridor set-ups, its own collision), and we see where it would put the eye. In a
    // tunnel ours moves most of the way to it (up to 75%, with Camera Assist), so it rides the
    // tunnel the way the game's does instead of being pushed about by the walls. Not while the
    // stick is in use, and only when the game's eye is a sensible follow position.
    {
        const float gdx = gameEye[0] - banjo[0], gdy = gameEye[1] - kongY, gdz = gameEye[2] - banjo[2];
        const float gd = std::sqrt(gdx * gdx + gdy * gdy + gdz * gdz);
        const bool sensible = gd > 200.0f && gd < 1600.0f && gdy > -150.0f;
        const float wantGuide = (assist && sensible && !(gameMode && g_game_valid)) ? 0.75f * g_tight : 0.0f;
        g_guide += (wantGuide - g_guide) * clampf(0.04f * dt60, 0.0f, 1.0f);
        if (g_guide > 0.001f) {
            for (int i = 0; i < 3; i++) want[i] += (gameEye[i] - want[i]) * g_guide;
        }
    }

    // Blocked: look 25 degrees either way; if one side is clearly more open, slide round towards
    // it (up to 1.2 degrees a frame, eased; 0.9.98), like a modern camera easing out from behind a pillar or a
    // tunnel bend. Never while the player is turning it.
    {
        float wantSwing = 0.0f;
        if (assist && g_reach < 0.75f) {
            const float start0[3] = { banjo[0], kongY + kHeadUp, banjo[2] };
            float open[2];
            for (int side = 0; side < 2; side++) {
                const float a = (g_yaw + (side ? 25.0f : -25.0f)) * kDeg;
                const float alt[3] = { g_focus[0] + std::sin(a) * horizD, want[1], g_focus[2] + std::cos(a) * horizD };
                open[side] = std::min(1.0f, g_col.trace(start0, alt));
            }
            const float best = std::max(open[0], open[1]);
            if (best > g_reach + 0.2f && std::fabs(open[0] - open[1]) > 0.15f) {
                wantSwing = (open[1] > open[0] ? 1.2f : -1.2f) * clampf((best - g_reach) * 2.0f, 0.0f, 1.0f);
            }
        }
        g_swing += (wantSwing - g_swing) * clampf(0.08f * dt60, 0.0f, 1.0f);
        if (std::fabs(g_swing) > 0.01f) g_yaw = wrap360(g_yaw + g_swing * dt60 * 0.5f);
    }

    // ---- collision: traced from Banjo's head out (0.9.98, user 4 Dec "can you make all of this
    // smoother", a video through the hedge tunnel to Bottles' house): a thick line (the centre and
    // four lines 40 out round it at the camera end), so a wall comes into it gradually instead of
    // flicking in and out as a thin line grazes it; blocked, it comes in quickly but smoothly
    // (never past the surface itself), and eases back out once it's been clear for a moment ----
    // (Out of a silo, from the top of the pipe while he's inside it, not from inside.)
    const float start[3] = { banjo[0], (g_launch_follow ? std::max(kongY, g_launch_top) : kongY) + kHeadUp, banjo[2] };
    const float line[3] = { want[0] - start[0], want[1] - start[1], want[2] - start[2] };
    const float length = std::max(1.0f, std::sqrt(line[0] * line[0] + line[1] * line[1] + line[2] * line[2]));
    const float hitCentre = g_col.trace(start, want);
    float hit = hitCentre;
    {
        // Sideways (horizontal, across the line) and up (across both).
        float side[3] = { line[2], 0.0f, -line[0] };
        const float sl = std::max(1.0f, std::sqrt(side[0] * side[0] + side[2] * side[2]));
        side[0] /= sl;
        side[2] /= sl;
        float upv[3] = { side[1] * line[2] - side[2] * line[1], side[2] * line[0] - side[0] * line[2],
                         side[0] * line[1] - side[1] * line[0] };
        const float ul = std::max(1.0f, std::sqrt(upv[0] * upv[0] + upv[1] * upv[1] + upv[2] * upv[2]));
        for (int i = 0; i < 3; i++) upv[i] /= ul;
        constexpr float kThick = 40.0f;
        for (int k = 0; k < 4; k++) {
            const float* dir = (k < 2) ? side : upv;
            const float sgn = (k & 1) ? -kThick : kThick;
            const float end[3] = { want[0] + dir[0] * sgn, want[1] + dir[1] * sgn, want[2] + dir[2] * sgn };
            hit = std::min(hit, g_col.trace(start, end));
        }
    }
    float reach = 1.0f;
    if (hit <= 1.0f) reach = hit - kCamRoom / length;
    reach = clampf(reach, 40.0f / length, 1.0f);
    if (reach < g_reach - 0.001f) {
        g_blocked_frames = 0;
        g_reach += (reach - g_reach) * clampf(0.45f * dt60, 0.0f, 1.0f);
        // ...but never past the surface the centre line meets.
        if (hitCentre <= 1.0f) g_reach = std::min(g_reach, std::max(reach, hitCentre - 15.0f / length));
    } else {
        g_blocked_frames++;
        if (g_blocked_frames > 6) g_reach += (reach - g_reach) * clampf(0.05f * dt60, 0.0f, 1.0f);
    }
    const float cam[3] = { start[0] + line[0] * g_reach, start[1] + line[1] * g_reach, start[2] + line[2] * g_reach };

    // A light smoothing of where the camera goes (0.9.98: always on, except for big jumps; 0.9.97
    // turned it off whenever a wall pushed the camera in, which is when it jumped most).
    if (!g_eye_valid || std::fabs(cam[0] - g_eye[0]) > 600.0f || std::fabs(cam[1] - g_eye[1]) > 600.0f ||
        std::fabs(cam[2] - g_eye[2]) > 600.0f) {
        std::memcpy(g_eye, cam, sizeof g_eye);
        g_eye_valid = true;
    } else {
        // A little heavier in tight spaces, where the walls move it most.
        const float k = clampf((0.5f - 0.2f * g_tight) * dt60, 0.0f, 1.0f);
        for (int i = 0; i < 3; i++) g_eye[i] += (cam[i] - g_eye[i]) * k;
    }
    // Then, on what's shown (not on the smoothed position, so it doesn't jerk the smoothing):
    float shown[3] = { g_eye[0], g_eye[1], g_eye[2] };
    // A floor or slope under the camera keeps it at least kLowest above, unless lifting it would
    // take it through something (0.9.92: 0.9.91 also counted a ceiling just above the camera as
    // a floor and lifted it through the roof of a hedge tunnel).
    {
        float fy;
        if (g_col.floorBelow(shown[0], shown[1], shown[2], fy) && shown[1] < fy + kLowest) {
            const float up[3] = { shown[0], fy + kLowest, shown[2] };
            if (g_col.trace(shown, up) > 1.0f) shown[1] = up[1];
        }
    }
    // Keep kCamRoom clear of every surface round it, so the near plane can't cut into a wall
    // the line from Banjo only grazed, a tunnel roof or a house's eaves (0.9.92: glitches 1 and
    // 2 showed the camera inside the hedge and inside the tree house).
    g_col.pushOut(shown, kCamRoom);
    // The water's surface (0.9.106): with the eye right at it, the picture flips between the
    // underwater tint and the open air as it bobs. The surface isn't in the game's player data,
    // so it's taken as the highest Banjo has been while swimming (paddling on top); the eye
    // keeps clear of it on Banjo's side.
    if (g_player.surface()) {
        g_water_y = banjo[1];   // paddling on top: the surface is right here (0.9.113)
        g_water_valid = true;
        g_water_left = 0.0f;
    } else if (g_player.swimming()) {
        if (!g_water_valid || banjo[1] > g_water_y) g_water_y = banjo[1];
        g_water_valid = true;
        g_water_left = 0.0f;
    } else if (g_water_valid) {
        g_water_left += dt60;
        if (g_water_left > 120.0f) g_water_valid = false;
    }
    {
        float want = 0.0f;   // how far to move the eye up (+) or down (-), eased in and out
        if (g_water_valid && g_player.swimming()) {
            const float surface = g_water_y + 20.0f;
            const bool under = banjo[1] < surface - 120.0f;
            const float band = 70.0f;
            float to[3] = { shown[0], shown[1], shown[2] };
            if (under && shown[1] > surface - band) to[1] = surface - band;
            else if (!under && shown[1] < surface + band) to[1] = surface + band;
            if (to[1] != shown[1] && g_col.trace(shown, to) > 1.0f) want = to[1] - shown[1];
        }
        g_water_shift += (want - g_water_shift) * clampf(0.25f * dt60, 0.0f, 1.0f);
        if (std::fabs(g_water_shift) > 0.5f) {
            float to[3] = { shown[0], shown[1] + g_water_shift, shown[2] };
            if (g_col.trace(shown, to) > 1.0f) shown[1] = to[1];
        }
    }
    std::memcpy(g_out_eye, shown, sizeof g_out_eye);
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
extern "C" int bt_player_first_person(void) { return g_first_person.load() ? 1 : 0; }

// Every game frame, from tooie_rt64_begin_frame (0.9.119). The camera's own update only runs
// while the game places its follow camera, which first person doesn't, so 0.9.112's flag never
// turned on there.
extern "C" void bt_camera_frame_begin(uint8_t* rdram) {
    const PlayerState p = read_player(rdram);
    // 0.9.122: the C-Up view doesn't use the bsfirstp states: the 07:00 log (user marks before,
    // during, after) has Banjo in state 152 (bsstand.12, a held stand) the whole time, and of
    // everything in RAM that differed only during it, the word at 0x80136F64 (by Banjo's
    // position) went 0 -> 4 -> 0. State 152 alone is also the level-entry stand, so both.
    const uint32_t view = u32(rdram, 0x80136F64u);
    const bool cup_view = p.valid && p.state == 152u && view == 4u;
    g_first_person.store(p.valid && (p.group == kGroupFirstPerson || cup_view));
    static uint32_t last_view = ~0u;
    static int view_logged = 0;
    if (view != last_view && view_logged < 200) {
        view_logged++;
        last_view = view;
        __android_log_print(ANDROID_LOG_INFO, "BTState", "word 0x80136F64 now %u (state %u)%s", view, p.state,
                            cup_view ? ": C-Up view, right stick aims" : "");
    }
    // 0.9.121: every change of Banjo's move state, to see what the C-Up egg view is (the right
    // stick still didn't aim there in 0.9.119-120; user, 5 Dec).
    static uint32_t last_state = ~0u;
    static int logged = 0;
    const uint32_t now = p.valid ? p.state : 0u;
    if (now != last_state && logged < 400) {
        logged++;
        last_state = now;
        const uint32_t idx = u32(rdram, 0x801354DCu);
        __android_log_print(ANDROID_LOG_INFO, "BTState", "state %u group 0x%x flags 0x%x%s (slot %u)",
                            p.state, p.group, p.flags, p.valid ? "" : " (not read)", idx);
    }
}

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
        // (0.9.100: a steady, eased ramp, about two thirds of a second each way, instead of 0.2 of
        // the gap a frame, which lurched at the start and crept at the end.)
        {
            static auto last = std::chrono::steady_clock::now();
            const auto now = std::chrono::steady_clock::now();
            const float dtb = clampf(std::chrono::duration<float>(now - last).count(), 0.0f, 0.1f);
            last = now;
            g_blend = clampf(g_blend + (active && !g_waiting ? dtb : -dtb) / 0.65f, 0.0f, 1.0f);
        }
        g_weight = smooth(g_blend);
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
extern "C" void bt_camera_frame_begin(uint8_t*) {}
extern "C" void bt_camera_place(uint8_t*, uint32_t) {}

#endif
