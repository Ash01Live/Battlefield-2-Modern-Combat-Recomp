// Hooks for default.xbe. A strong definition replaces the recompiled function at that address; __imp__sub_X reaches
// the original, for example:
//
// X86_EXTERN_FUNC(__imp__sub_00012345);
// X86_FUNC(sub_00012345) {
//     __imp__sub_00012345(ctx, base);  // the original
// }

#include <algorithm>
#include <cctype>
#include <chrono>
#include <string>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/ext.h"
#include "xdk/d3d8.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

// FATX cluster size of the Xbox hard disk's partitions: 16 KiB
constexpr uint32_t kFatxClusterSize = 0x4000;

}  // namespace

// XAPI's cluster size of the volume a file handle is on (stdcall, one argument: the handle). It references the
// handle's file object, asks IoQueryVolumeInformation for the file system's name, and for "FATX" reads the cluster
// size from FileObject->DeviceObject's volume extension (+0x1C). The runtime's file objects have no Xbox device
// object behind them, so the read went to address 0x0000000A. Every volume the game sees is a FATX partition with
// 16 KiB clusters, which is the answer the original gives on a console.
X86_FUNC(sub_000160C8) { Return(ctx, kFatxClusterSize, 1); }

// The game's own frame buffers and depth surface, which it hands to Direct3D_CreateDevice, are attached to the device
// by patches/sdk-frame-buffers.patch.

// The view's field of view, from the settings file's fov_percent (src/common/game_info.cpp).
// 0x00152840 hands the render camera its fov each frame (camera->vtable[4](fov)): the camera manager's
// ([0x451498]+0x30) plus an offset ([0x451444]). The setting widens it as a zoom would, in tangent space, so 100 is
// the game's own view and every other value keeps the picture undistorted. The gun has a projection of its own.
namespace game {
extern uint32_t g_fov_percent;
extern uint64_t g_camera_ms;
}

namespace {
float g_view_fov = 0;  // the game's own fov for the view this frame, before the settings widen it
}

// zoomed in: the game narrows the view's fov for the sights and the scope, whether held or toggled
// Zoomed in: a play camera's fov (each camera's projection and frustum, radians) narrowed below 85% of the
// widest it has had, on a camera still in use this last tenth of a second. The view's base fov (CameraFov) settles
// once on spawning, so it can't tell; the cameras' own fovs are what the sights and the scope narrow.
struct CamFov {
    uint32_t cam = 0;
    float widest = 0, now = 0, logged = 0;
    double seen = 0;
};
CamFov g_cam_fov[16];

double NowSeconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void NoteCamFov(uint32_t cam, float fov, const char* where) {
    if (!(fov > 0.05f && fov < 3.1f)) return;
    CamFov* c = nullptr;
    for (auto& e : g_cam_fov)
        if (e.cam == cam || !e.cam) {
            c = &e;
            break;
        }
    if (!c) return;
    c->cam = cam;
    c->now = fov;
    c->widest = std::max(c->widest, fov);
    c->seen = NowSeconds();
    static int lines = 0;
    if (lines < 80 && std::fabs(fov - c->logged) > c->logged * 0.05f) {
        LOGR("mouse: camera %08X fov %f (widest %f) from %s", cam, fov, c->widest, where), lines++;
        c->logged = fov;
    }
}

bool ViewZoomed() {
    double now = NowSeconds();
    static bool was = false;
    bool zoomed = false;
    for (auto& e : g_cam_fov)
        if (e.cam && now - e.seen < 0.1 && e.widest >= 1.0f && e.now < e.widest * 0.85f) zoomed = true;
    static int lines = 0;
    if (zoomed != was && lines < 40) LOGR("mouse: zoomed %s", zoomed ? "in" : "out"), lines++;
    was = zoomed;
    return zoomed;
}

void CameraFov(X86Context& ctx, uint8_t*) {
    // the play camera is set: src/common/game_info.cpp switches the controller to its play layout
    game::g_camera_ms = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
    float fov;
    std::memcpy(&fov, HostPtr(ctx.esp), 4);
    if (std::fabs(fov - g_view_fov) > 1.0f) {
        static int lines = 0;
        if (lines < 20) LOGR("mouse: view fov %f", fov), lines++;
    }
    g_view_fov = fov;
    static int logged = 0;
    if (logged < 2) LOGE("camera: fov %f", fov), logged++;  // the game's unit, for a degrees setting later
    float k = std::clamp<uint32_t>(game::g_fov_percent, 50, 200) / 100.0f;
    // Ultrawide: the game culls to its own view, so the camera is widened by the share the window shows more than
    // 16:9; the renderer grows the world back by as much (gpu::g_world_scale), which keeps the game's height
    float uw = gpu::g_ultrawide && gpu::g_squeeze > 0 && gpu::g_squeeze < 1 ? 1 / gpu::g_squeeze : 1.0f;
    gpu::g_world_scale = uw;
    k *= uw;
    if (!(fov > 0)) return;
    // degrees above a half turn in radians
    float half = fov > 3.2f ? fov * 3.14159265f / 360.0f : fov * 0.5f;
    float wide = std::atan(std::tan(half) * k);
    // SSAO's projection (patches/sdk-zzzz-ssao.patch): the view's height as drawn, the world grown back by uw
    gpu::g_view_tan.store(std::tan(wide) / uw, std::memory_order_relaxed);
    if (k == 1) return;
    fov = fov > 3.2f ? wide * 360.0f / 3.14159265f : wide * 2.0f;
    if (fov < 170.0f) std::memcpy(HostPtr(ctx.esp), &fov, 4);
}

// HUD markers over the world (enemy icons, objective distances): the camera's projection of a world point into the
// HUD's 512x448 space, centred (thiscall: camera, world point, out x y z). Ultrawide draws the HUD as 4:3 art and the
// scene as 16:9 (patches/sdk-ultrawide.patch), so a marker's offset from the centre grows by 16:9 over 4:3 to stay on
// what it marks.
X86_EXTERN_FUNC(__imp__sub_00116630);
X86_FUNC(sub_00116630) {
    uint32_t out = R32(ctx.esp + 8);
    __imp__sub_00116630(ctx, base);
    float x, y;
    std::memcpy(&x, HostPtr(out), 4);
    std::memcpy(&y, HostPtr(out + 4), 4);
    // Across: the world is drawn at the window's full width (its squeeze undone by g_world_scale), the HUD as 4:3
    // art in the middle. Down: the camera is widened by g_world_scale both ways and the world grown back by as much.
    if (gpu::g_ultrawide && app::Widescreen() && gpu::g_squeeze > 0) {
        x *= (4.0f / 3.0f) / gpu::g_squeeze;
        y *= gpu::g_world_scale;
        std::memcpy(HostPtr(out), &x, 4);
        std::memcpy(HostPtr(out + 4), &y, 4);
    }
}

// Culling: the camera's frustum planes (0x00118AF0 and 0x00119250, thiscall camera) come from tan(fov / 2), the fov
// in radians at camera+8. Ultrawide shows more at the sides than the game's own view, so for these two the fov is
// widened by the same share: what the frustum keeps then covers the window, the picture is untouched.
namespace {
uint32_t g_cams[16];
int g_cam_count = 0;
struct WiderFrustum {
    uint32_t cam;
    float fov;
    explicit WiderFrustum(uint32_t c) : cam(c) {
        std::memcpy(&fov, HostPtr(cam + 8), 4);
        NoteCamFov(cam, fov, "frustum");
        float k = gpu::g_ultrawide && gpu::g_squeeze < 1 ? 1 / gpu::g_squeeze : 1;
        if (k == 1 || !(fov > 0 && fov < 3.0f)) return;
        float wide = 2 * std::atan(std::tan(fov / 2) * k);
        std::memcpy(HostPtr(cam + 8), &wide, 4);
    }
    ~WiderFrustum() { std::memcpy(HostPtr(cam + 8), &fov, 4); }
};
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00118AF0);
X86_FUNC(sub_00118AF0) {
    WiderFrustum w(ctx.ecx);
    __imp__sub_00118AF0(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_00119250);
X86_FUNC(sub_00119250) {
    WiderFrustum w(ctx.ecx);
    __imp__sub_00119250(ctx, base);
}

// Finding the gun's camera: every camera that sets its projection (0x001185C0, thiscall camera, fov in degrees,
// ...) is logged once with its fov and caller. The view's comes through 0x00152840 each frame.
X86_EXTERN_FUNC(__imp__sub_001185C0);
X86_FUNC(sub_001185C0) {
    uint32_t* seen = g_cams;
    int& n = g_cam_count;
    uint32_t cam = ctx.ecx, from = R32(ctx.esp);
    bool known = false;
    for (int i = 0; i < n; i++) known |= seen[i] == cam;
    if (!known && n < 16) {
        seen[n++] = cam;
        float fov, a2, a3, a4;
        std::memcpy(&fov, HostPtr(ctx.esp + 4), 4);
        std::memcpy(&a2, HostPtr(ctx.esp + 8), 4);
        std::memcpy(&a3, HostPtr(ctx.esp + 12), 4);
        std::memcpy(&a4, HostPtr(ctx.esp + 16), 4);
        LOGE("camera %d: %08X fov %f args %f %f %f from %08X", n, cam, fov, a2, a3, a4, from);
    }
    {
        float deg;
        std::memcpy(&deg, HostPtr(ctx.esp + 4), 4);
        NoteCamFov(cam, deg * 3.14159265f / 180.0f, "projection");
    }
    {
        // the play camera's near and far planes (its far plane hundreds of units out), for SSAO
        float near_, far_;
        std::memcpy(&near_, HostPtr(ctx.esp + 12), 4);
        std::memcpy(&far_, HostPtr(ctx.esp + 16), 4);
        if (far_ >= 100.0f && near_ > 0.0f && near_ < far_) {
            gpu::g_view_near.store(near_, std::memory_order_relaxed);
            gpu::g_view_far.store(far_, std::memory_order_relaxed);
        }
    }
    __imp__sub_001185C0(ctx, base);
}

// The 2D quad builders (menus, the mission briefing: 0x001FCC90 and four like it) refill one vertex buffer of
// four vertices for every quad, without a lock the library would see. On the console each draw has been read by
// then; here the render thread reads vertex memory later, so every quad of a screen took the last one's texture
// coordinates: the briefing's map, sampled with the text layer's pixel coordinates, came out one flat colour.
// Before the refill, the draws queued so far are read.
void BeforeQuadRefill(X86Context&, uint8_t*) { d3d::FinishQueuedDraws(); }

// Startup intros, off with skip_intro = true (src/common/game_info.cpp). The boot sequence (0x0001BCD0) shows the
// legal screen, a blank screen and the RenderWare screen through 0x00019200 (thiscall, the .sux name or null), each a
// busy wait of 3 seconds, and plays EAbrand.mpc, DICE.mpc and attract.mpc through the movie player.
namespace game {
extern bool g_skip_intro;
}

namespace {

double Seconds() {
    using clock = std::chrono::steady_clock;
    static const clock::time_point start = clock::now();
    return std::chrono::duration<double>(clock::now() - start).count();
}

// an MSVC std::string: its text inline at +4 below 16 characters of capacity (+0x18), else a pointer there
std::string GuestString(uint32_t s) {
    uint32_t cap = R32(s + 0x18), size = R32(s + 0x14);
    uint32_t text = cap >= 16 ? R32(s + 4) : s + 4;
    if (!text || size > 260) return {};
    return std::string(reinterpret_cast<const char*>(HostPtr(text)), size);
}

bool EndsWith(const std::string& s, const char* tail) {
    size_t n = std::strlen(tail);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; i++)
        if (std::tolower(uint8_t(s[s.size() - n + i])) != std::tolower(uint8_t(tail[i]))) return false;
    return true;
}

}  // namespace

// the boot sequence's screens; nothing else calls it
X86_EXTERN_FUNC(__imp__sub_00019200);
X86_FUNC(sub_00019200) {
    if (game::g_skip_intro) {
        LOGR("intro: screen skipped at %.1fs", Seconds());
        Return(ctx, 0, 1);
        return;
    }
    __imp__sub_00019200(ctx, base);
}

// The movie player (thiscall: std::string name, three flags; returns al, 0 when the movie did not play, which is
// also its own answer when movies are off)
X86_EXTERN_FUNC(__imp__sub_0025E090);
X86_FUNC(sub_0025E090) {
    std::string name = GuestString(R32(ctx.esp + 4));
    static bool attract_seen = false;
    bool intro = EndsWith(name, "EAbrand.mpc") || EndsWith(name, "DICE.mpc") ||
                 (!attract_seen && EndsWith(name, "attract.mpc"));
    if (EndsWith(name, "attract.mpc")) attract_seen = true;
    if (game::g_skip_intro && intro) {
        LOGR("movie: %s skipped at %.1fs", name.c_str(), Seconds());
        Return(ctx, 0, 4);
        return;
    }
    LOGR("movie: %s at %.1fs", name.c_str(), Seconds());
    __imp__sub_0025E090(ctx, base);
    LOGR("movie: %s done at %.1fs", name.c_str(), Seconds());
}

// The front end's state machine (0x0001D600, one state's work a frame, events queued by 0x0001BC90) enters a state
// here (thiscall: the state). Logged with the time, to find where the HQ briefing waits after the level has loaded.
X86_EXTERN_FUNC(__imp__sub_0001BF10);
X86_FUNC(sub_0001BF10) {
    uint32_t from = R32(ctx.ecx + 0x7C), to = R32(ctx.esp + 4);
    if (from != to) LOGR("flow: state %u -> %u at %.1fs", from, to, Seconds());
    __imp__sub_0001BF10(ctx, base);
}

// Mouse aim. The player's input mapping (0x0034FC00) fills the player's controls through 0x0027B4B0 each frame;
// the player's look (0x0002E4D0, thiscall on the player's entity: controls at +0x58, soldier at +0x38) turns the
// soldier by the stick's rates. The soldier's orientation lives in its current state object (soldier +0x188
// indexed by 0x00283F80(soldier +0x174), then +4): yaw +0x24, pitch +0x28 radians, set through 0x00056E10
// (thiscall: yaw, pitch), the game's own setter, which also passes them on. The mouse adds its turn there, before
// the look runs, so the view turns one to one with the mouse: no rate, no dead zone, no curve, no weapon sway from a
// stick, and the stick still works alongside. Right turns the yaw up, down tilts the pitch down.
namespace game {
bool TakeMouse(float& yaw, float& pitch, bool aiming);
bool MouseRight();
}

X86_EXTERN_FUNC(sub_00283F80);
X86_EXTERN_FUNC(sub_00056E10);

namespace {

float F32(uint32_t va) {
    float f;
    std::memcpy(&f, HostPtr(va), 4);
    return f;
}
uint32_t U32(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

uint32_t g_player_controls = 0;  // the controls the player's mapping fills

// a thiscall into guest code from a hook, the registers kept as they were
uint32_t GuestThiscall(X86Context& ctx, uint8_t* base, void (*fn)(X86Context&, uint8_t*), uint32_t self,
                       std::initializer_list<uint32_t> args) {
    X86Context keep = ctx;
    for (auto p = args.end(); p != args.begin();) {
        ctx.esp -= 4;
        W32(ctx.esp, *--p);
    }
    ctx.esp -= 4;
    W32(ctx.esp, 0xFFFFFFF0u);
    ctx.ecx = self;
    fn(ctx, base);
    uint32_t r = ctx.eax;
    ctx = keep;
    return r;
}

bool Live(uint32_t va) { return va >= 0x10000 && mem::IsCommitted(va) && mem::IsCommitted(va + 0x200); }

}  // namespace

// the player's controls, from the mapping's channel sets
X86_EXTERN_FUNC(__imp__sub_0027B4B0);
X86_FUNC(sub_0027B4B0) {
    uint32_t ret = R32(ctx.esp);
    if (ret == 0x34FCAC || ret == 0x34FCC2) g_player_controls = ctx.ecx;
    __imp__sub_0027B4B0(ctx, base);
}

// Zoomed is the game's own: its view narrowed (ViewZoomed), so toggled aim counts as much as held.
// In the scope the game sways the aim, moving the soldier's pitch (and yaw) a little every frame; against a mouse
// that reads as the view drifting the wrong way. While aiming, firing too (the kick goes with the drift), the
// orientation is held where the mouse left it: each frame starts from the angles written the frame before.
namespace game {
bool MouseLeft();
bool MouseCaptured();
extern bool g_weapon_recoil;
extern bool g_cheat_health, g_cheat_ammo, g_cheat_clock, g_cheat_countdown, g_cheat_vehicle, g_cheat_boost, g_cheat_style, g_cheat_accuracy;
}

// Infinite health: the game's own invulnerability, which the mission scripts' setinvulnerable turns on. It is a mask
// of damage kinds at +0x68 of the soldier's controlling entity (setter 0x0002C900, the vtable's +0x30); the scripts
// set every bit. The player's entity gets every bit while the cheat is on and its own mask back when it goes off.
namespace {
struct Invulnerable {
    const char* what;
    uint32_t entity = 0, saved = 0;
    void Apply(bool on, uint32_t e) {
        if (on) {
            if (entity != e) {
                entity = e;
                saved = R32(e + 0x68);
            }
            W32(e + 0x68, 0xFFFFFFFFu);
        } else if (entity) {
            if (entity == e) W32(e + 0x68, saved);
            entity = 0;
        }
    }
};
Invulnerable g_god{"infinite health"};
void CheatHealth(uint32_t entity) { g_god.Apply(game::g_cheat_health, entity); }
}  // namespace

// Freeze mission timer, the score's clock: the results screen's missionTimeScore (0x002662D0) reads the mission's
// seconds from [0x00495754]->vtable[0]() (thiscall, the game mode), whose +8 is the clock and the clock's +4 the time
// (0x000BEE80). While the cheat is on, the time is held where it was when it began; a new mission's clock, or a lower
// time, starts holding afresh.
namespace {
uint32_t g_clock = 0;
float g_clock_held = 0;
void CheatMissionClock(X86Context& ctx) {
    uint32_t game = R32(0x495754);
    if (!game::g_cheat_clock || !Live(game) || !Live(R32(game))) {
        g_clock = 0;
        return;
    }
    uint32_t keep = ctx.ecx;
    ctx.ecx = game;
    uint32_t mode = CallGuest(ctx, R32(R32(game)), {});
    ctx.ecx = keep;
    uint32_t clock = mode && Live(mode) ? R32(mode + 8) : 0;
    if (!clock || !Live(clock)) return;
    float now = F32(clock + 4);
    if (clock != g_clock || now < g_clock_held) {
        g_clock = clock;
        g_clock_held = now;
    } else if (now != g_clock_held) {
        W32(clock + 4, U32(g_clock_held));
    }
}
}  // namespace

// The mission's end: 0x00267150 (cdecl, the mission's score) commits the results. The time the stars score is the
// ScoringManager's ([0x00438AB4]) +0x590, sampled from the same clock (+0x5C4) in 0x00265410, copied into the player's
// record ([[0x00438AAC] + 0x10], +0x94) and held there against the mission's thresholds (+0x15E two stars, +0x15C
// one, 0x00267000). The per-frame hold above only runs while the player looks, so the clock can creep between the
// last held frame and the results: with the cheat on the held time is put in both places here, before the commit.
// The star parts are logged: score rating, time, accuracy (0x002664F0), style (0x00265360), casualties.
// Style is the mission's pace: once a minute of the clock (0x002652F0, up to 60) the ScoringManager rates the minute
// 0-2 from a counter at +0x498, into a list at +0x4A0 (count +0x49C, -1 before the first). 0x00265360 averages it and
// scales by 1.5: 2 or more is two stars, 1 one. A frozen clock never reaches a new minute, so the list stays empty
// and style scores nothing. The full style cheat makes the list one minute rated 2 (3.0, both stars).
// Accuracy (0x00266410) averages hits/shots over the weapon kinds fired, 27 of { shots, hits, ... } 0x14 apart from
// +0x228; its star needs that x100 at the mission's limit (record +0x178). The accuracy cheat makes every kind's
// hits its shots (kind 0 one for one if nothing was fired): 100%.
// The music engine's pass over its channels (0x0016BA5A, cdecl, one argument: stop rather than pause) runs on its own
// thread: for each of its four players that is live ([0x00452560 + 4n], 0x0016CED3) it walks entries +0x40..+0x9C of the
// channel table at [0x00452570] and calls the stream at +0x12C of each (vtable +8 with the argument set, else +0x14).
// It reads the table afresh for every entry with no check that it is there, and the table is emptied while it runs
// (its caller at 0x0016D204 clears it right after; the main thread rebuilds it at a mission's start): on a PC's
// parallel threads it read [0 + 0x44] and crashed. It is done here the same way, the table checked before each entry.
X86_FUNC(sub_0016BA5A) {
    uint32_t stop = R32(ctx.esp + 4);
    for (uint32_t n = 0; n < 4; ++n) {
        if (!R32(0x452560 + 4 * n)) continue;
        if (!CallGuest(ctx, 0x16CED3, {n, 0xFFFFFFFFu})) continue;
        for (uint32_t at = 0x40; at < 0xA0; at += 4) {
            uint32_t table = R32(0x452570);
            if (!table || !mem::IsCommitted(table) || !mem::IsCommitted(table + 0x9C)) break;
            uint32_t entry = R32(table + at);
            if (!entry || !mem::IsCommitted(entry) || !mem::IsCommitted(entry + 0x12C)) continue;
            uint32_t stream = R32(entry + 0x12C);
            if (!stream || !mem::IsCommitted(stream)) continue;
            uint32_t vtable = R32(stream);
            if (!vtable || !mem::IsCommitted(vtable + 0x14)) continue;
            uint32_t keep = ctx.ecx;
            ctx.ecx = stream;
            CallGuest(ctx, R32(vtable + (stop ? 8 : 0x14)), {});
            ctx.ecx = keep;
        }
    }
    Return(ctx, 0, 0);
}

X86_EXTERN_FUNC(__imp__sub_00267150);
X86_FUNC(sub_00267150) {
    uint32_t sm = R32(0x438AB4);
    bool scoring = sm >= 0x10000 && mem::IsCommitted(sm) && mem::IsCommitted(sm + 0x5C8);
    uint32_t clock = scoring ? R32(sm + 0x5C4) : 0;
    if (clock && !Live(clock)) clock = 0;
    if (scoring) {
        LOGR("score: mission time %.1f, clock %.1f, cheat %d held %.1f (%s clock)", F32(sm + 0x590),
             clock ? F32(clock + 4) : -1.0f, int(game::g_cheat_clock), g_clock_held,
             clock && clock == g_clock ? "same" : "other");
        if (game::g_cheat_clock) {
            // the results screen's time bar runs from the time up to the limits; held near nothing it has nowhere to
            // run and awards no stars, so the time scored is half the mission's two-star limit (60 s without one)
            uint32_t st = R32(0x438AAC);
            uint32_t r = st && mem::IsCommitted(st + 0x14) ? R32(st + 0x10) : 0;
            unsigned limit = r && mem::IsCommitted(r) && mem::IsCommitted(r + 0x180)
                                 ? unsigned(*static_cast<uint16_t*>(HostPtr(r + 0x15E)))
                                 : 0;
            float held = limit ? limit * 0.5f : 60.0f;
            W32(sm + 0x590, U32(held));
            if (clock) W32(clock + 4, U32(held));
        }
    }
    if (scoring && game::g_cheat_accuracy) {
        bool fired = false;
        for (int i = 0; i < 27; ++i) {
            uint32_t e = sm + 0x228 + i * 0x14;
            if (R32(e)) W32(e + 4, R32(e)), fired = true;
        }
        if (!fired) W32(sm + 0x228, 1), W32(sm + 0x22C, 1);
    }
    if (scoring && game::g_cheat_style) {
        W32(sm + 0x49C, 1);
        W32(sm + 0x4A0, 2);
    }
    __imp__sub_00267150(ctx, base);
    uint32_t stats = R32(0x438AAC);
    uint32_t rec = stats && mem::IsCommitted(stats + 0x14) ? R32(stats + 0x10) : 0;
    if (scoring && rec && mem::IsCommitted(rec) && mem::IsCommitted(rec + 0x180)) {
        int minutes = int(R32(sm + 0x49C));
        LOGR("score: time %.1f s (2 stars at <= %u, 1 at <= %u), style minutes %d, casualties %d (limits %u/%u)",
             F32(rec + 0x94), unsigned(*static_cast<uint16_t*>(HostPtr(rec + 0x15E))),
             unsigned(*static_cast<uint16_t*>(HostPtr(rec + 0x15C))), minutes, int(R32(sm)),
             unsigned(*static_cast<uint16_t*>(HostPtr(rec + 0x160))),
             unsigned(*static_cast<uint16_t*>(HostPtr(rec + 0x162))));
        // accuracy (0x00266410): per weapon kind, 27 of { shots, hits, ... } 0x14 apart from +0x228, averaged hits/shots
        std::string kinds;
        for (int i = 0; i < 27; ++i) {
            uint32_t e = sm + 0x228 + i * 0x14;
            if (R32(e)) kinds += " " + std::to_string(i) + ":" + std::to_string(R32(e + 4)) + "/" + std::to_string(R32(e));
        }
        LOGR("score: accuracy limit %u%%, hits/shots by kind:%s", unsigned(*static_cast<uint16_t*>(HostPtr(rec + 0x178))),
             kinds.c_str());
    }
}

X86_EXTERN_FUNC(__imp__sub_0002E4D0);
X86_FUNC(sub_0002E4D0) {
    static uint32_t held_state = 0;
    static float held_yaw = 0, held_pitch = 0;
    uint32_t entity = ctx.ecx;
    if (g_player_controls && Live(entity) && R32(entity + 0x58) == g_player_controls) {
        // the player's soldier is looking: playing, for the HUD layout (patches/sdk-zz-hud-layout.patch)
        gpu::g_hud_play_ms.store(uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count()),
                                 std::memory_order_relaxed);
        float turn = 0, tilt = 0;
        bool aiming = ViewZoomed() || game::MouseRight(), moved = game::TakeMouse(turn, tilt, aiming);
        // held only while the right stick rests (channels 5 and 6), so the stick turns the scope as before
        bool stick = std::fabs(F32(g_player_controls + 4 + 4 * 5)) > 0.01f ||
                     std::fabs(F32(g_player_controls + 4 + 4 * 6)) > 0.01f;
        bool steady = aiming && !stick && game::MouseCaptured();  // firing too: the drift and the kick
        uint32_t soldier = R32(entity + 0x38);
        uint32_t state = 0;
        if ((moved || steady) && Live(soldier)) {
            uint32_t idx = GuestThiscall(ctx, base, sub_00283F80, R32(soldier + 0x174), {});
            uint32_t list = R32(soldier + 0x188);
            uint32_t slot = list ? R32(list + idx * 4) : 0;
            state = slot && Live(slot) ? R32(slot + 4) : 0;
            if (state && !Live(state)) state = 0;
        }
        if (state) {
            constexpr float kPi = 3.14159265f, kLimit = 1.45f;
            bool hold = steady && state == held_state;
            float yaw = hold ? held_yaw : F32(state + 0x24), pitch = hold ? held_pitch : F32(state + 0x28);
            // weapon recoil on: while firing the game's kick up comes through (the gun follows it), its sway and its
            // settling back down do not, so small mouse moves stay true
            if (hold && game::g_weapon_recoil && game::MouseLeft()) pitch += std::max(F32(state + 0x28) - held_pitch, 0.0f);
            yaw = std::remainder(yaw + turn, 2 * kPi);
            pitch = std::clamp(pitch - tilt, -kLimit, kLimit);
            GuestThiscall(ctx, base, sub_00056E10, soldier, {U32(yaw), U32(pitch)});
            held_yaw = F32(state + 0x24), held_pitch = F32(state + 0x28);
        }
        held_state = steady ? state : 0;
        CheatHealth(entity);
        CheatMissionClock(ctx);
    }
    __imp__sub_0002E4D0(ctx, base);
}

// Infinite ammo: a weapon's ammo (vtable 0x003FE78C) fires through 0x00277AF0 (thiscall, the shot), which records the
// shooter's id at +0x90; the local player's is at 0x00444728. After the player's shot the clip (+0x54) is filled to the
// magazine's size (+0x9C, -1 for weapons without one) and the game's own infinite-ammo bit (+0x68 & 8, the scripts'
// activateinfiniteammo) keeps the reserve full on a reload. The weapons that bit was put on by the cheat are kept, and
// with the cheat off each loses it again at its next shot, so its reserve runs down as before.
namespace {
std::vector<uint32_t> g_ammo_marked;
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00277AF0);
X86_FUNC(sub_00277AF0) {
    uint32_t ammo = ctx.ecx;
    __imp__sub_00277AF0(ctx, base);
    if (!Live(ammo)) return;
    auto marked = std::find(g_ammo_marked.begin(), g_ammo_marked.end(), ammo);
    uint8_t& flags = *static_cast<uint8_t*>(HostPtr(ammo + 0x68));
    if (!game::g_cheat_ammo || R32(ammo + 0x90) != R32(0x444728)) {
        if (!game::g_cheat_ammo && marked != g_ammo_marked.end()) {
            flags &= ~8;
            g_ammo_marked.erase(marked);
        }
        return;
    }
    int32_t size = int32_t(R32(ammo + 0x9C));
    if (size > 0) W32(ammo + 0x54, uint32_t(size));
    if (!(flags & 8)) {
        flags |= 8;
        if (marked == g_ammo_marked.end()) g_ammo_marked.push_back(ammo);
    }
}

// Freeze mission timer, the countdown on screen: the scripts' timers (CreateTimer, a list at 0x00445570) count down
// in 0x0007DB40 (thiscall, the frame's seconds): +8 the time left, +0x14 flags (4 stopped, 8 counting up). The HUD's
// objective timer widget, [[[0x00438AA4] + 0x5C0] + 0x30], holds the timer it shows: the objective's at +0x78
// (ObjectiveTimer, 0x001E86D0) and the secondary objective's at +0xB4, shown while +0xAD is set
// (SecondaryObjectiveTimer, 0x001E87A0). Those two are left where they are; the timers the scripts only wait on keep
// running, so the mission's events still come.
namespace {
bool TimerOnScreen(uint32_t timer) {
    uint32_t hud = R32(0x438AA4);
    if (!hud || !mem::IsCommitted(hud + 0x5C0)) return false;
    uint32_t layer = R32(hud + 0x5C0);
    if (!layer || !mem::IsCommitted(layer + 0x30)) return false;
    uint32_t widget = R32(layer + 0x30);
    if (!widget || !mem::IsCommitted(widget + 0xB4)) return false;
    if (R32(widget + 0x78) == timer) return true;
    return *static_cast<uint8_t*>(HostPtr(widget + 0xAD)) && R32(widget + 0xB4) == timer;
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_0007DB40);
X86_FUNC(sub_0007DB40) {
    uint32_t timer = ctx.ecx;
    if (game::g_cheat_countdown && mem::IsCommitted(timer) && mem::IsCommitted(timer + 0x24)) {
        uint8_t flags = *static_cast<uint8_t*>(HostPtr(timer + 0x14));
        if (!(flags & (4 | 8)) && TimerOnScreen(timer)) {
            Return(ctx, 0, 1);
            return;
        }
    }
    __imp__sub_0007DB40(ctx, base);
}

// Infinite vehicle health: the vehicle the player is in is [[0x00444728] + 0x40] (the soldier's controller, its
// vehicle; 0 on foot), a vehicle of vtable 0x003CC8D0. Its health is the float at +0x94, its most the template's
// +0x60 (an unsigned whole number; the template is [vehicle + 0xFC]->vtable[0x1C]()), and it has an invulnerability
// mask of its own at +0x1B4 (-1 refuses all damage: 0x000634D0 bullets and blasts, 0x00063740 collisions). Health
// changes in 0x00062F90 (thiscall on vehicle + 0xC, one argument), each frame. There the player's vehicle gets the mask
// and its health put back to the most; the mask is given back once that vehicle updates with the player out of it, or
// with the cheat off, so no vehicle already gone is ever written to.
namespace {
uint32_t PlayerVehicle() {
    uint32_t ctrl = R32(0x444728);
    if (!ctrl || !Live(ctrl)) return 0;
    uint32_t v = R32(ctrl + 0x40);
    return v && Live(v) && R32(v) == 0x3CC8D0 ? v : 0;
}
uint32_t g_veh = 0, g_veh_mask = 0;
float g_veh_max = 0;
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00062F90);
X86_FUNC(sub_00062F90) {
    uint32_t veh = ctx.ecx - 0xC;
    bool mine = game::g_cheat_vehicle && veh == PlayerVehicle();
    if (g_veh && veh == g_veh && !mine) {
        W32(veh + 0x1B4, g_veh_mask);
        g_veh = 0;
    }
    if (mine) {
        if (veh != g_veh) {
            g_veh = veh;
            g_veh_mask = R32(veh + 0x1B4);
            g_veh_max = 0;
            uint32_t def_holder = R32(veh + 0xFC);
            if (def_holder && Live(def_holder) && Live(R32(def_holder))) {
                uint32_t keep = ctx.ecx;
                ctx.ecx = def_holder;
                uint32_t def = CallGuest(ctx, R32(R32(def_holder) + 0x1C), {});
                ctx.ecx = keep;
                if (def && Live(def)) g_veh_max = float(R32(def + 0x60));
            }
        }
        W32(veh + 0x1B4, 0xFFFFFFFFu);
        if (g_veh_max > 0) W32(veh + 0x94, U32(g_veh_max));
    }
    __imp__sub_00062F90(ctx, base);
    if (mine && g_veh_max > 0) W32(veh + 0x94, U32(g_veh_max));
}

// Enhancement ring always full: the ring round the minimap is [0x00438D0C]'s points (+0, up to the cap at +4, a level
// every 25), which 0x00269C70 (thiscall, the frame's seconds) adds to and lets drain, the drain growing with the timer
// at +0xC. Before each update the points are put at the cap and the timer at minus the frame's time, so nothing drains
// and the game's own level count (+0x14) climbs to the top as it would. The points the ring had when the cheat began
// are kept, and turning it off puts them back (the update sets the level from the points again).
namespace {
uint32_t g_ring = 0;
float g_ring_points = 0;
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00269C70);
X86_FUNC(sub_00269C70) {
    uint32_t ring = ctx.ecx;
    if (!game::g_cheat_boost && g_ring) {
        if (ring == g_ring && Live(ring)) {
            W32(ring, U32(g_ring_points));
            W32(ring + 0xC, 0);
        }
        g_ring = 0;
    }
    if (game::g_cheat_boost && Live(ring) && !*static_cast<uint8_t*>(HostPtr(ring + 0x18))) {
        float cap = F32(ring + 4), dt = F32(ctx.esp + 4);
        if (cap > 0) {
            if (ring != g_ring) g_ring = ring, g_ring_points = F32(ring);
            W32(ring, U32(cap));
            W32(ring + 0xC, U32(-dt));
        }
    }
    __imp__sub_00269C70(ctx, base);
}
