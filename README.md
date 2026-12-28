# LoneEcho_bhaptics

bHaptics support for **Lone Echo** (PC VR, Oculus store version).

## Installation

1. Download the latest release: [LoneEcho_bhaptics.zip](https://github.com/floh-bhaptics/LoneEcho_bhaptics/releases/latest/download/LoneEcho_bhaptics.zip)
2. Unzip it into your game folder `ready-at-dawn-lone-echo`, for example
   `C:\Program Files\Oculus\Software\Software\ready-at-dawn-lone-echo\`.
   You should then have `winmm.dll` and a folder `LoneEcho_bhaptics` next to `bin\win7\loneecho.exe`.
3. Start the bHaptics Player, then the game. One heartbeat tells you that the mod is connected.

## Settings

`bin\win7\LoneEcho_bhaptics\LoneEcho_bhaptics.ini` lets you change the strength of each group of effects. If something
doesn't work, `LoneEcho_bhaptics.log` in the same folder shows what happened.

## Help testing

Cutter, scanner, biomass, spores, cysts, radiation, boost and brake are built in, but not tested in the game yet. If one of
them is missing, wrong or on the wrong hand: set `DebugLog=1` in the ini, play that part again, quit the game and send me
the log before you start it again (each start overwrites it).

## Uninstall

Delete `winmm.dll` and the `LoneEcho_bhaptics` folder from `bin\win7`.

## Effects

Grabbing, pushing off, hand thrusters, boost and brake, bumping into things (with direction), cutter, scanner, biomass,
spores, bursting cysts, radiation, being asked a question, opening the dialog menu, death.
