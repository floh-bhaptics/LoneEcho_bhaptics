#pragma once
// Turns what the hooks see into bHaptics events. All of these are called on the game's threads and return at once.
#include <cstdint>

namespace lebh::effects {

struct Vec { float x, y, z; };
struct Pose { Vec front, top, position; };  // Wwise's AkListenerPosition

void on_event(uint64_t event, uint64_t source);     // the game's event bus
void on_kill(uint64_t cause, const char* cause_name);
void on_head(const Pose& pose);                     // the sound listener, every frame
void on_sound(uint32_t id);                         // a Wwise event is posted
void on_radiation(float value);                     // the Geiger counter, every frame
void on_menu_button(int hand);                      // X (left) or A (right) is pressed
void on_rumble(int hand, float level);              // 0 left, 1 right; the game's controller vibration, every frame

void tick();  // the mod's own thread, every ~10 ms

}  // namespace lebh::effects
