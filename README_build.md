# LoneEcho_bhaptics: building and development

Based on [LoneEcho2_bhaptics](https://github.com/floh-bhaptics/LoneEcho2_bhaptics).

## Workspace events

Create these in the bHaptics portal **in lowercase**. The code uses CamelCase and lowercases before calling the SDK. The
third parameter of `registryAndInit` is always an empty string.

| Event | When | Notes |
|---|---|---|
| `heartbeat` | once, when connected to the bHaptics Player | |
| `grab_l`, `grab_r` | the hand grabs something | intensity 0.7 to 1.0, following the game's own controller vibration |
| `pushoff_l`, `pushoff_r` | letting go while moving yourself | |
| `thruster_l`, `thruster_r` | hand thruster on | loop, stopped at once when the thruster stops |
| `boost`, `brake` | back boost, brake | |
| `bump` | the body hits something | design it for the **front**; rotated toward the hit (angleX, offsetY), intensity from the game |
| `bumpdown` | the same, moving mostly downwards | not rotated |
| `toolequip_l/_r`, `toolunequip_l/_r` | cutter or scanner taken out / put away | |
| `scanner_l`, `scanner_r` | scanning | loop |
| `cutterbeam_l/_r` | the cutter beam is on | loop, light |
| `cuttercut_l/_r` | the beam is cutting something | loop, stronger, on top of the beam |
| `damage` | touching active biomass | keep it short (up to 200 ms) |
| `sporedamage` | hurt by spores | |
| `cystburst` | a cyst bursts and pushes the player away | |
| `radiation` | the Geiger value is 10 or more | loop; intensity 0.25 (10) to 1.0 (10000) in seven steps |
| `dialogping` | the player is asked something | the game plays a sound and buzzes the left controller three times (0.4 s) |
| `dialogopen_l`, `dialogopen_r` | the dialog menu opens, for an answer or an object with a label | the hand is the one that pressed X / A last |
| `death` | the player dies | the log shows the cause |
| `lamptrigger` | not used yet | the headlamp's sound ids are not known yet |

**Not confirmed in the game yet:** boost, brake, `cuttercut_*`, spores, cysts, radiation, and `dialogopen_r`. Touching active
biomass kills at once, so `death` follows `damage` immediately.

Either tool can be on either wrist. Its events don't tell the hand; the button that was pressed for it does
(`delegate_OnPressStarted`, four sources in `effects.cpp`), and if none was seen, the controller vibration.

AppId / ApiKey: `src/config.h`. `[bHaptics]` in the ini overrides them.

## Building

Visual Studio with the C++ workload, open `LoneEcho_bhaptics.sln`, build `Release|x64`. The post-build step writes
`bin\Release\LoneEcho_bhaptics.zip` and, if `LeGameDir` contains the game, copies the mod there.

## How it works

- `winmm.dll` next to `loneecho.exe` is loaded before the game's code. All winmm calls go on to the real DLL (`stubs.asm`).
- `main.cpp` finds the functions to hook at start-up, without fixed addresses:
  - The game fires every named event through two functions with the 64-bit name hash in rdx. They are found as the call that
    follows the code loading `delegate_Killed` / `event_sound_player_collision`.
  - The kill function is found by its text "You have died from %s to the %s.". The cause is a number here.
  - The function that sets sound parameters is found through `R14_Radiation_Geiger`: that parameter is the player's radiation.
  - Wwise's `PostEvent` and `SetListenerPosition` (the head) are found by their first bytes. This exe doesn't export them.
  - `ovr_*` functions (controller vibration, X and A) are wrapped when the game asks `GetProcAddress` for them.
- The dialog has no events with known names: `on_sound` recognizes it by the Wwise ids of its sounds.
- `effects.cpp` decides what to play. A new effect usually is one more `case symbol("...")` in `on_event`.
- With `[General] DebugLog=1` the log lists every event, sound, radiation change and controller vibration. Each build
  overwrites the ini in the game folder, so set it in `config\LoneEcho_bhaptics.ini`, and back to 0 for a release.

Written for loneecho.exe timestamp `5E87A5F2` (3 April 2020).

## Credits

- [le2-mod-engine](https://github.com/kotorvr/le2-mod-engine) by kotorvr (MIT): winmm pass-through and import hook.
- [echo-symbols](https://github.com/Dualgame/echo-symbols): the name hash.
- [MinHook](https://github.com/TsudaKageyu/minhook) (BSD 2-clause).
