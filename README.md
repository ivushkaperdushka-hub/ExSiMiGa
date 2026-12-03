# ExSiMiGa — Extremely Simplistic Midi Gate

A **headless CLAP** audio effect: it opens when it receives MIDI and closes when
the MIDI stops. No GUI, no distracting controls — just like the Airwindows
plugins. It is meant to be an invisible utility you drop on a track and automate.

* Works on **Windows** and **Linux** from the same C source.
* **No interface.** The host shows only the automatable parameters.
* **Automatable** Attack, Release and Invert.

## What it does

- As soon as a **note-on** arrives, the gate opens (audio passes).
- While **any** note is held, the gate stays open.
- When the **last note is released**, the gate closes, shaped by the **Release**
  time — i.e. it cuts the signal as sharp as you've set the decay.
- The **sustain pedal (CC 64)** is honored: notes held under sustain keep the
  gate open until the pedal is released.
- **Invert** flips the open/closed state, so the gate instead *passes audio when
  no MIDI is playing* and mutes while notes are held.

The gate is sample-accurate (note events are applied at their exact sample offset)
and a tiny minimum time-constant is enforced so that even at **0 ms** it is
click-free — fast, but without pops or other artefacts.

## Parameters (all automatable)

| Param   | Range        | Default | Description |
|---------|--------------|---------|-------------|
| Attack  | 0 – 2000 ms  | 0 ms    | Open ramp when MIDI starts. |
| Release | 0 – 2000 ms  | 0 ms    | Close ramp ("decay") when MIDI stops. |
| Invert  | Off / On     | Off     | Flip open/closed state. |

Set Attack/Release to `0` for the sharpest, snappiest gating.

## Building

The plugin has **no dependencies** beyond the CLAP headers, which are vendored in
`clap/include`. You only need CMake and a C compiler.

```sh
# Linux (gcc)
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
# -> build/ExSiMiGa.clap

# Windows (MSVC, "x64 Native Tools Command Prompt")
cmake -B build
cmake --build build --config Release
# -> build/Release/ExSiMiGa.clap

# Windows (MinGW)
cmake -B build -G "MinGW Makefiles"
cmake --build build
```

### Installing the plugin

Copy `ExSiMiGa.clap` to a CLAP folder:

- **Linux:** `~/.clap` or `/usr/lib/clap`
- **Windows:** `%COMMONPROGRAMFILES%\CLAP`

Then rescan plugins in your CLAP host (e.g. Bitwig Studio, REAPER, Waveform,
FL Studio, etc.).

## Usage

1. Insert ExSiMiGa on an audio track (e.g. a drum bus or a synth you want to
   gate from another source).
2. Route a MIDI source into the plugin's note input.
3. Play MIDI: the audio opens; stop MIDI: it cuts off.
4. Automate **Attack / Release / Invert** from the host's parameter list, or draw
   them as automation lanes.

## Source layout

```
src/exsimiga.c     The entire plugin (single, dependency-free C file)
clap/include/      Vendored CLAP SDK headers (MIT licensed, see clap/LICENSE)
CMakeLists.txt     Cross-platform build
```

## License

Plugin code: public domain / MIT (do whatever you want with it).
Vendored CLAP headers: MIT — see `clap/LICENSE`.
