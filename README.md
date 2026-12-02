# TB Tape Phase (2026 Mac)

Tape phasing as it was done in the 1960s and 70s, with two cassette decks: the
same plugin as [TB-TAPE-PHASE-MOUNTAIN-LION](https://github.com/tonybuzzcock/TB-TAPE-PHASE-MOUNTAIN-LION)
(same sound sample for sample, same panel and presets), for current Macs:

- **CLAP, VST3 and AU**, universal (Apple Silicon + Intel), macOS 11 and later
- for Reaper, FL Studio, Tape16, Logic and other hosts

## How it works

- Both decks play the input around a common 30 ms delay (reported to the host
  as latency). Deck B can run behind deck A or ahead of it and pass straight
  through zero: the through-zero jet.
- **SPEED** on each deck sets the sweep (deck B 0.1 % faster closes the gap by
  1 ms per second). **DRIFT** adds a slow random wander of the motors. The sweep
  slows as the decks meet, so each pass lingers in the jet.
- Each deck has its own **WOW & FLUTTER** and **TAPE AGE**. Deck B is also a
  slightly different machine (level, top end, head bump, head alignment), so the
  jet at zero goes deep but never drops to digital silence.
- **BALANCE**, **POLARITY** (INVERT for the negative sweep), **RELEASE** (re-cue
  both decks from OFFSET), **CUE ON PLAY** (re-cue when the host starts
  playing), **AT END** (HOLD / LOOP / BOUNCE), INPUT, OUTPUT, and **BYPASS** (this
  plugin only, lined up with the latency). Six named presets.
- The panel: two cassette decks whose spools turn while they play, stopping on
  PAUSE and when the host is stopped.

## Install

Actions -> newest green run -> Artifacts -> `TB-TAPE-PHASE-mac`. Unzip, then
follow `INSTALL.txt` inside (copy into `/Library/Audio/Plug-Ins/...`, then the
Terminal lines that clear macOS's download quarantine).

## Build and tests

`cmake -B build && cmake --build build`, then `build/preset_test`,
`build/tapephase_test renders` and `build/clap_host_test "build/plugins/TB Tape Phase.clap"`.
The Mac job also checks universal binaries and minimum macOS 11, runs the panel
test (every control, spools, presets, screenshots to `gui-preview`), auval,
clap-validator and pluginval.
