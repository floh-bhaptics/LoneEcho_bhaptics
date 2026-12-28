#include "effects.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>

#include "config.h"
#include "haptics.h"
#include "log.h"
#include "symbol.h"

namespace lebh::effects {
namespace {

constexpr ULONGLONG kRumbleWaitMs = 70;    // the game's vibration for a grab or bump follows 15-35 ms after the event
constexpr int kLoopPauseMs = 0;            // playLoop's interval is the pause between two repetitions, not their distance
constexpr int kLoopMax = 150;              // 30 s with 200 ms patterns: ends a loop should a stop event ever be missed
constexpr float kDownShare = 0.75f;        // a bump moving down at least this directly (about 49 degrees) is a BumpDown
constexpr float kMinFall = 1.0f;           // m/s: slower stops may be the player crouching for real
constexpr float kMinRadiation = 10.0f;     // the game's Geiger value; 1 is where it starts to hurt (very slowly), 10000 the most
constexpr ULONGLONG kRadiationGoneMs = 500; // reported every frame: silent for this long means the level is gone or paused
constexpr ULONGLONG kEquipMs = 3000;        // a tool is out 0.5-0.7 s after its button is pressed
constexpr ULONGLONG kFindHandMs = 200;      // the game's vibration for a tool in use follows 15-50 ms after the event
constexpr float kMaxOffsetY = 0.3f;        // further, and the pattern is shifted off the vest

SRWLOCK g_lock = SRWLOCK_INIT;
struct Guard {
    Guard() { AcquireSRWLockExclusive(&g_lock); }
    ~Guard() { ReleaseSRWLockExclusive(&g_lock); }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
};

// Everything below is guarded by g_lock.
struct Pending {
    ULONGLONG since = 0;  // 0: none
    float angle = 0, y = 0;
    bool down = false;
};
Pending g_grab[2], g_bump;
ULONGLONG g_push_time[2], g_boost_time, g_brake_time, g_death_time, g_bump_time, g_stop_time, g_silence_time;
ULONGLONG g_damage_time, g_spore_time, g_cyst_time, g_ping_time, g_dialog_time;
ULONGLONG g_menu_button[2];
bool g_thruster[2];
// Either tool can be on either wrist. The tools' events don't tell which: the button that was pressed for it does.
struct Tool {
    int hand;               // 0 left, 1 right
    bool sure = false;      // false: taken out without a button we saw; the vibration tells once it is used
    int pressed = 0;
    ULONGLONG press_time = 0, use_time = 0;
};
Tool g_cutter{1}, g_scanner{0};
float g_rumble[2];
bool g_beam = false, g_cutting = false, g_scanning = false;
int g_radiation = 0;                          // step of the running loop, 0: none
ULONGLONG g_radiation_seen, g_radiation_changed;

struct Sample { double time; Vec p; };
Sample g_path[64];
int g_path_next = 0;
Pose g_head{};
bool g_have_head = false;
Vec g_up{0, 1, 0};      // slow average of the head's up: the way the body stands
bool g_holding[2];

double seconds() {
    static const double period = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return 1.0 / static_cast<double>(f.QuadPart); }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * period;
}

float dot(const Vec& a, const Vec& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

Vec cross(const Vec& a, const Vec& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

bool normalize(Vec& v) {
    const float n = std::sqrt(dot(v, v));
    if (n < 0.2f) return false;
    v = {v.x / n, v.y / n, v.z / n};
    return true;
}

// The body's axes: upright, turned the way the head looks. Not the head's own axes: looking down while sinking to the
// floor would make that a bump from the front.
void body_axes(Vec& right, Vec& up, Vec& front) {
    up = g_up;
    if (!normalize(up) || up.y > 0.7f) up = {0, 1, 0};
    right = cross(g_head.top, g_head.front);
    const float lean = dot(right, up);
    right = {right.x - lean * up.x, right.y - lean * up.y, right.z - lean * up.z};
    if (!normalize(right)) right = cross(g_head.top, g_head.front);
    front = cross(right, up);
}

const char* by_hand(int hand, const char* left, const char* right) { return hand == 0 ? left : right; }

bool cooldown(ULONGLONG& last, ULONGLONG ms) {
    const ULONGLONG now = GetTickCount64();
    if (last != 0 && now - last < ms) return false;
    last = now;
    return true;
}

// The game's vibration goes from about 0.03 (a careful touch) to 1. Lifted, so that light grabs are still felt.
float from_rumble(float level) { return std::clamp(0.25f + 0.75f * std::sqrt(level), 0.25f, 1.0f); }

// Grabs vary less: most of them vibrate very weakly (0.02 to 0.35), which would hardly be felt.
float grab_from_rumble(float level) { return std::clamp(0.7f + 0.3f * std::sqrt(level), 0.7f, 1.0f); }

// Where a bump hit the body: the way the head was moving just before it. bHaptics turns counter-clockwise: 90 is left.
void bump_direction(Pending& bump) {
    float &angle = bump.angle, &y = bump.y;
    angle = y = 0;
    bump.down = false;
    if (!g_have_head) return;
    const double now = seconds();
    const Sample *newest = nullptr, *oldest = nullptr;
    for (const Sample& s : g_path) {
        const double age = now - s.time;
        if (s.time == 0 || age < 0.02 || age > 0.20) continue;
        if (!newest || s.time > newest->time) newest = &s;
        if (!oldest || s.time < oldest->time) oldest = &s;
    }
    if (!newest || newest->time - oldest->time < 0.03) return;
    const float dt = static_cast<float>(newest->time - oldest->time);
    const Vec v{(newest->p.x - oldest->p.x) / dt, (newest->p.y - oldest->p.y) / dt, (newest->p.z - oldest->p.z) / dt};
    const float speed = std::sqrt(dot(v, v));
    Vec r, t, f;
    body_axes(r, t, f);
    const float right = dot(v, r), front = dot(v, f), up = dot(v, t);
    log::debug("bump: speed %.2f m/s, right %.2f, front %.2f, up %.2f", speed, right, front, up);
    if (speed < 0.15f || speed > 40.0f) return;  // standing still, or a teleport / level change
    if (up < -kDownShare * speed) {
        bump.down = true;
        return;
    }
    y = std::clamp(0.5f * up / speed, -kMaxOffsetY, kMaxOffsetY);
    if (std::sqrt(right * right + front * front) < 0.1f * speed) return;  // straight up or down: no side
    angle = std::atan2(-right, front) * 57.29578f;
    if (g_config.angle_invert) angle = -angle;
    angle = std::fmod(angle + g_config.angle_offset + 720.0f, 360.0f);
}

// The game reports most bumps, but only some of those onto the feet. So a fall that ends at once, with both hands free, is a
// BumpDown too.
void find_missed_bump() {
    const double now = seconds();
    const Sample *s[3] = {};  // the newest, one ~40 ms old, one ~90 ms old
    for (const Sample& p : g_path) {
        const double age = now - p.time;
        if (p.time == 0 || age > 0.11) continue;
        if (!s[0] || p.time > s[0]->time) s[0] = &p;
        if (age >= 0.035 && (!s[1] || p.time > s[1]->time)) s[1] = &p;
        if (age >= 0.085 && (!s[2] || p.time > s[2]->time)) s[2] = &p;
    }
    if (!s[0] || !s[1] || !s[2] || s[1] == s[2] || s[0] == s[1]) return;
    const auto velocity = [](const Sample& a, const Sample& b) {
        const float dt = static_cast<float>(b.time - a.time);
        return Vec{(b.p.x - a.p.x) / dt, (b.p.y - a.p.y) / dt, (b.p.z - a.p.z) / dt};
    };
    const Vec before = velocity(*s[2], *s[1]), after = velocity(*s[1], *s[0]);
    const float fast = std::sqrt(dot(before, before));
    if (fast < kMinFall || fast > 20.0f || dot(before, after) > 0.3f * fast * fast) return;
    if (g_holding[0] || g_holding[1]) return;
    if (g_bump_time != 0 && GetTickCount64() - g_bump_time < 250) return;
    Vec r, u, f;
    body_axes(r, u, f);
    if (dot(before, u) > -kDownShare * fast) return;
    if (!cooldown(g_stop_time, 500)) return;
    log::debug("unreported landing: speed %.2f m/s, up %.2f", fast, dot(before, u));
    g_bump_time = GetTickCount64();  // should the game report it after all, it isn't played twice
    haptics::play("BumpDown", std::clamp(0.5f * fast, 0.4f, 1.0f) * g_config.impact);
}

void play_grab(int hand, float intensity) {
    g_grab[hand].since = 0;
    haptics::play(by_hand(hand, "Grab_L", "Grab_R"), intensity * g_config.hands);
}

void play_bump(float intensity) {
    g_bump.since = 0;
    if (g_bump.down) haptics::play("BumpDown", intensity * g_config.impact);
    else haptics::play("Bump", intensity * g_config.impact, 1.0f, g_bump.angle, g_bump.y);
}

void push(int hand) {
    if (cooldown(g_push_time[hand], 100)) haptics::play(by_hand(hand, "PushOff_L", "PushOff_R"), 0.7f * g_config.movement);
}

void thruster(int hand, bool on) {
    const char* name = by_hand(hand, "Thruster_L", "Thruster_R");
    if (on && !g_thruster[hand]) haptics::play_loop(name, 0.6f * g_config.thrusters, kLoopPauseMs, kLoopMax);
    if (!on && g_thruster[hand]) haptics::stop(name);
    g_thruster[hand] = on;
}

void cutter(bool beam, bool cutting) {
    const char* beam_name = by_hand(g_cutter.hand, "CutterBeam_L", "CutterBeam_R");
    const char* cut_name = by_hand(g_cutter.hand, "CutterCut_L", "CutterCut_R");
    cutting = cutting && beam;
    if (beam && !g_beam) haptics::play_loop(beam_name, 0.5f * g_config.tools, kLoopPauseMs, kLoopMax);
    if (!beam && g_beam) haptics::stop(beam_name);
    if (cutting && !g_cutting) haptics::play_loop(cut_name, 0.9f * g_config.tools, kLoopPauseMs, kLoopMax);
    if (!cutting && g_cutting) haptics::stop(cut_name);
    g_beam = beam;
    g_cutting = cutting;
}

void scanner(bool on) {
    const char* name = by_hand(g_scanner.hand, "Scanner_L", "Scanner_R");
    if (on && !g_scanning) haptics::play_loop(name, 0.6f * g_config.tools, kLoopPauseMs, kLoopMax);
    if (!on && g_scanning) haptics::stop(name);
    g_scanning = on;
}

void press_tool(Tool& tool, int hand) {
    tool.pressed = hand;
    tool.press_time = GetTickCount64();
}

void equip(Tool& tool, bool on) {
    if (on) {
        tool.sure = tool.press_time != 0 && GetTickCount64() - tool.press_time < kEquipMs;
        if (tool.sure) tool.hand = tool.pressed;
    }
    haptics::play(on ? by_hand(tool.hand, "ToolEquip_L", "ToolEquip_R") : by_hand(tool.hand, "ToolUnequip_L", "ToolUnequip_R"),
                  0.7f * g_config.tools);
}

// Only for a tool whose button we didn't see: in use, and only the other hand vibrates.
bool in_other_hand(const Tool& tool, int hand) {
    return !tool.sure && hand != tool.hand && g_rumble[tool.hand] < 0.01f && GetTickCount64() - tool.use_time < kFindHandMs;
}

void find_tool_hand(int hand) {
    if (g_beam && in_other_hand(g_cutter, hand)) {
        const bool cutting = g_cutting;
        cutter(false, false);
        g_cutter.hand = hand;
        g_cutter.sure = true;
        cutter(true, cutting);
    }
    if (g_scanning && in_other_hand(g_scanner, hand)) {
        scanner(false);
        g_scanner.hand = hand;
        g_scanner.sure = true;
        scanner(true);
    }
}

// A running loop keeps its strength, so a clearly different dose starts it again. Steps 1 to 7 are half powers of ten.
void radiation(int step) {
    if (step == g_radiation) return;
    if (g_radiation != 0) haptics::stop("Radiation");
    if (step != 0) haptics::play_loop("Radiation", (0.25f + 0.125f * (step - 1)) * g_config.radiation, kLoopPauseMs, kLoopMax);
    g_radiation = step;
    g_radiation_changed = GetTickCount64();
}

void silence() {
    g_beam = g_cutting = g_thruster[0] = g_thruster[1] = false;
    g_scanning = false;
    g_radiation = 0;
    g_grab[0].since = g_grab[1].since = g_bump.since = 0;
    g_stop_time = GetTickCount64();  // the pause stops the player at once: no bump
    g_silence_time = GetTickCount64();
    haptics::stop_all();
}

}  // namespace

void on_event(uint64_t event, uint64_t source) {
    switch (event) {
        case symbol("event_sound_hand_grab_left"): { Guard g; g_holding[0] = true; g_grab[0].since = GetTickCount64(); break; }
        case symbol("event_sound_hand_grab_right"): { Guard g; g_holding[1] = true; g_grab[1].since = GetTickCount64(); break; }
        case symbol("event_sound_hand_open_left"): { Guard g; g_holding[0] = false; break; }
        case symbol("event_sound_hand_open_right"): { Guard g; g_holding[1] = false; break; }
        // Letting go while pulling or pushing yourself along; a plain release only fires event_sound_hand_open_*.
        case symbol("event_sound_hand_push_left"): { Guard g; push(0); break; }
        case symbol("event_sound_hand_push_right"): { Guard g; push(1); break; }
        case symbol("event_sound_player_collision"): {
            Guard g;
            if (!cooldown(g_bump_time, 100)) break;
            bump_direction(g_bump);
            g_bump.since = GetTickCount64();
            break;
        }
        case symbol("IronManStartLeftEvent"): { Guard g; thruster(0, true); break; }
        case symbol("IronManStopLeftEvent"): { Guard g; thruster(0, false); break; }
        case symbol("IronManStartRightEvent"): { Guard g; thruster(1, true); break; }
        case symbol("IronManStopRightEvent"): { Guard g; thruster(1, false); break; }
        // Spores of a burst cyst. Should the game report a touch with it, that isn't played as well.
        case symbol("SporeDamage"): {
            Guard g;
            if (cooldown(g_spore_time, 300)) haptics::play("SporeDamage", 1.0f * g_config.damage);
            g_damage_time = GetTickCount64();
            break;
        }
        case symbol("delegate_TouchedActiveCreep"): {
            Guard g;
            if (cooldown(g_damage_time, 180)) haptics::play("Damage", 0.8f * g_config.damage);
            break;
        }
        case symbol("delegate_OnCystPushedPlayer"): {
            Guard g;
            if (cooldown(g_cyst_time, 300)) haptics::play("CystBurst", 1.0f * g_config.damage);
            break;
        }
        // Both the event and its sound, whichever comes first.
        case symbol("delegate_BoostOn"):
        case symbol("event_sound_player_boost"): {
            Guard g;
            if (cooldown(g_boost_time, 300)) haptics::play("Boost", 1.0f * g_config.movement);
            break;
        }
        case symbol("event_sound_player_brake"): {
            Guard g;
            if (cooldown(g_brake_time, 300)) haptics::play("Brake", 0.8f * g_config.movement);
            break;
        }
        // Every button in the game has this event. The four on the wrists have no name we know, only these numbers.
        case symbol("delegate_OnPressStarted"): {
            Guard g;
            if (source == 0xc6f16c4e518f8f40u) press_tool(g_cutter, 0);
            if (source == 0x8c868de496fdf07au) press_tool(g_cutter, 1);
            if (source == 0x7797e0545dcf5fb0u) press_tool(g_scanner, 0);
            if (source == 0xda44a0797fc702b4u) press_tool(g_scanner, 1);
            break;
        }
        case symbol("event_sound_cutter_equip"): { Guard g; equip(g_cutter, true); break; }
        case symbol("event_sound_cutter_unequip"): { Guard g; cutter(false, false); equip(g_cutter, false); break; }
        case symbol("delegate_ScannerEquipped"): { Guard g; equip(g_scanner, true); break; }
        case symbol("delegate_ScannerUnequipped"): { Guard g; scanner(false); equip(g_scanner, false); break; }
        case symbol("ScanStarted"): { Guard g; g_scanner.use_time = GetTickCount64(); scanner(true); break; }
        case symbol("ScanReleased"): { Guard g; scanner(false); break; }
        case symbol("event_sound_cutter_beam_start"): { Guard g; g_cutter.use_time = GetTickCount64(); cutter(true, false); break; }
        case symbol("event_sound_cutter_beam_stop"): { Guard g; cutter(false, false); break; }
        case symbol("CutterFireStart"): { Guard g; cutter(true, true); break; }
        case symbol("CutterFireStop"): { Guard g; cutter(g_beam, false); break; }
        case symbol("pause_ready"):
        case symbol("MenuQuit"): { Guard g; silence(); break; }
        default: break;
    }
}

void on_kill(uint64_t cause, const char* cause_name) {
    Guard g;
    // Called every frame for as long as the player is dead (seen: 3.5 s), so only a call after a pause is a new death.
    const ULONGLONG now = GetTickCount64(), before = g_death_time;
    g_death_time = g_silence_time = now;
    if (before != 0 && now - before < 1000) return;
    log::info("player killed, cause %llu %s", static_cast<unsigned long long>(cause), cause_name);
    silence();
    haptics::play("Death", 1.0f * g_config.death);
}

void on_head(const Pose& pose) {
    Guard g;
    g_head = pose;
    g_have_head = true;
    g_path[g_path_next] = {seconds(), pose.position};
    g_path_next = (g_path_next + 1) % 64;
    constexpr float k = 0.0005f;  // about 20 s at 90 frames per second
    g_up = {g_up.x + k * (pose.top.x - g_up.x), g_up.y + k * (pose.top.y - g_up.y), g_up.z + k * (pose.top.z - g_up.z)};
    find_missed_bump();
}

// Things that have no event with a name we know, only a sound.
void on_sound(uint32_t id) {
    switch (id) {
        case 0xac365785u: {  // the player is asked something: the choices are there, the game buzzes the left controller
            Guard g;
            if (cooldown(g_ping_time, 500)) haptics::play("DialogPing", 1.0f * g_config.dialog);
            break;
        }
        case 0xcd76905au: {  // the dialog menu opens, for an answer or for an object with a label
            Guard g;
            const int hand = g_menu_button[1] > g_menu_button[0] ? 1 : 0;
            if (cooldown(g_dialog_time, 300))
                haptics::play(by_hand(hand, "DialogOpen_L", "DialogOpen_R"), 0.8f * g_config.dialog);
            break;
        }
        default: break;  // the headlamp (LampTrigger) is still missing: its sounds are not known yet
    }
}

void on_menu_button(int hand) {
    log::debug("button %s", hand == 0 ? "X" : "A");
    Guard g;
    g_menu_button[hand] = GetTickCount64();
}

void on_radiation(float value) {
    Guard g;
    const ULONGLONG now = GetTickCount64();
    g_radiation_seen = now;
    const float exact = value > 1.0f ? 2.0f * std::log10(value) - 1.0f : 0.0f;  // 1 at 10, 7 at 10000
    if (g_radiation == 0) {
        if (g_silence_time != 0 && now - g_silence_time < 2000) return;  // just died or paused
        if (value >= kMinRadiation) radiation(std::clamp(static_cast<int>(exact), 1, 7));
        return;
    }
    // Only when well past the edge of the step, and not too often: standing on an edge must not make it stutter.
    if (now - g_radiation_changed < 400) return;
    if (exact < 0.75f) radiation(0);
    else if (exact < g_radiation - 0.25f || exact >= g_radiation + 1.25f) radiation(std::clamp(static_cast<int>(exact), 1, 7));
}

void on_rumble(int hand, float level) {
    if (log::debug_on()) {
        static std::atomic<float> last[2] = {0.0f, 0.0f};
        const float old = last[hand].load();
        if (std::fabs(level - old) > 0.1f || (level < 0.01f) != (old < 0.01f)) {
            last[hand] = level;
            log::debug("vibration %s %.2f", hand == 0 ? "left" : "right", level);
        }
    }
    Guard g;
    g_rumble[hand] = level;
    if (level < 0.01f) return;
    find_tool_hand(hand);
    if (g_grab[hand].since != 0) play_grab(hand, grab_from_rumble(level));
    if (g_bump.since != 0) play_bump(from_rumble(level));
}

void tick() {
    Guard g;
    const ULONGLONG now = GetTickCount64();
    for (int hand = 0; hand < 2; ++hand)
        if (g_grab[hand].since != 0 && now - g_grab[hand].since > kRumbleWaitMs) play_grab(hand, 0.8f);
    if (g_radiation != 0 && now - g_radiation_seen > kRadiationGoneMs) radiation(0);
    if (g_bump.since != 0 && now - g_bump.since > kRumbleWaitMs) play_bump(0.4f);
}

}  // namespace lebh::effects
