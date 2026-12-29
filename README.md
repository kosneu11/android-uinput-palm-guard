# android-uinput-palm-guard

Zero-overhead native Linux/Android C daemon (`evdev` `EVIOCGRAB` + `/dev/uinput`) for real-time touchscreen edge palm rejection using a 16-slot Multitouch Type B finite-state machine.

## Problem & Motivation

Modern borderless smartphones with thin bezels frequently register unintended palm/thenar contacts along screen edges while holding the device one-handed. Stock OEM edge-rejection filters often either introduce perceptible latency on edge-navigation gestures or break custom side-edge gesture panels when disabled.

`palmguard` solves this at the Linux kernel input layer:
- **0 ms latency on edge gestures:** edge contacts are forwarded immediately so side-swipe launchers and back gestures stay responsive.
- **Instant multi-contact palm cancellation:** as soon as a real finger touches the main screen area, 1..N stationary edge contacts are cleanly canceled via `ABS_MT_TOOL_TYPE = MT_TOOL_PALM` followed by `ABS_MT_TRACKING_ID = -1`, delivering the active finger as a clean primary pointer (`ACTION_DOWN`, pointer 0) without accidental pinch-to-zoom.
- **Zero CPU in idle:** event-driven `poll()` loop consumes 0% CPU when the touchscreen is idle.
- **No ghost pointers:** maintains an isolated virtual slot table (`phys_id -> virt_id`) and cleanly releases all virtual contacts and `EVIOCGRAB` on `SIGTERM`/`SIGINT`.

## Architecture

```mermaid
flowchart LR
    HW["Physical Touchscreen<br/>/dev/input/eventX"] -->|"ioctl(EVIOCGRAB)"| FSM["palmguard (Pure C)<br/>16-Slot MT Type B FSM<br/>poll() · SIGHUP reload"]
    FSM -->|"/dev/uinput<br/>(touchpanel_palm)"| AFW["Android InputReader<br/>/ InputFlinger"]
    CFG["config<br/>(SIGHUP hot-reload)"] -.-> FSM
```

### 4-State Per-Slot Finite-State Machine

Each of the 16 multitouch hardware slots (`MAX_SLOTS = 16`) transitions independently while coordinating with active central slots:

```mermaid
stateDiagram-v2
    [*] --> ST_IDLE
    ST_IDLE --> ST_ACTIVE : Touch in main zone
    ST_IDLE --> ST_EDGE_CAND : Touch in edge zone (no active center finger)
    ST_IDLE --> ST_SUPPRESSED : Touch on narrow edge while center finger active OR major/width >= palm threshold
    ST_EDGE_CAND --> ST_ACTIVE : Moves inward past commit_margin_px (real edge swipe)
    ST_EDGE_CAND --> ST_SUPPRESSED : Stationary edge contact canceled (MT_TOOL_PALM -> TRACKING_ID=-1) when center finger arrives
    ST_ACTIVE --> ST_IDLE : Finger lifted (TRACKING_ID=-1)
    ST_EDGE_CAND --> ST_IDLE : Edge contact lifted
    ST_SUPPRESSED --> ST_IDLE : Physical contact lifted
```

## Key Technical Features

- **Exact virtual device cloning:** copies physical `EV_ABS` axis ranges, fuzz/flat/resolution, `EV_KEY` capabilities, and `INPUT_PROP_DIRECT` onto `/dev/uinput`, adding `ABS_MT_TOOL_TYPE` (`MT_TOOL_FINGER` / `MT_TOOL_PALM`) support.
- **Keyboard-aware edge heuristics:** configurable lower-screen keyboard region (`kb_y_min_px`, `kb_edge_inner_px`, `kb_max_hold_ms`) so rapid edge key taps near the bottom corners are preserved.
- **Hot configuration reload:** `kill -HUP <pid>` reloads thresholds without dropping `EVIOCGRAB` or interrupting touch input.
- **Bounded self-rotating log:** rotates log file automatically at 200 KB (`MAX_LOG_BYTES`).
- **Built-in unit test harness:** `./palmguard --self-test` verifies core FSM transitions and virtual event emission in-memory without touching `/dev/input` or `/dev/uinput`.

## Project Structure

```text
android-uinput-palm-guard/
├── src/
│   └── palmguard.c          # Native C daemon + built-in --self-test (~1,390 LOC)
├── magisk/
│   ├── module.prop          # Magisk module metadata
│   ├── service.sh           # Boot/start/stop/reload/status service wrapper
│   └── config.example       # Sample tunable thresholds
├── Makefile                 # Linux host & Android NDK build targets
├── build.sh                 # Portable NDK / Termux clang build script
└── LICENSE                  # MIT License
```

## Configuration (`magisk/config.example`)

All geometric parameters are specified in logical screen pixels; sub-pixel sensor scaling is auto-detected from `EVIOCGABS`:

| Parameter | Default | Description |
|---|---:|---|
| `enabled` | `1` | Master toggle (`0` = transparent passthrough) |
| `edge_zone_px` | `110` | Outer edge candidate zone width |
| `narrow_edge_px` | `65` | Strict border zone suppressed when a center finger is already active |
| `commit_margin_px` | `20` | Inward travel distance that promotes `ST_EDGE_CAND` to `ST_ACTIVE` |
| `kb_y_min_px` | `1850` | Y-threshold for keyboard zone edge tolerance |
| `kb_edge_inner_px` | `35` | Narrower edge band inside the keyboard region |
| `kb_max_hold_ms` | `120` | Maximum hold duration for edge key taps |
| `palm_major_thd` | `28` | `ABS_MT_TOUCH_MAJOR` threshold for immediate palm classification |
| `palm_width_thd` | `28` | `ABS_MT_WIDTH_MAJOR` threshold for immediate palm classification |
| `debug` | `0` | Verbose FSM transition logging |

## Build & Usage

### Cross-compile for Android (`arm64-v8a`, NDK)
```bash
export ANDROID_NDK_HOME=/path/to/android-ndk
./build.sh
# Binary written to build/palmguard
```

### Build & run built-in FSM self-tests on Linux
```bash
make test
```

### Runtime CLI
```bash
palmguard [--self-test] [--dev touchpanel] [--config /path/to/config] [--log /path/to/palmguard.log]
```

### Magisk Module Management (on rooted Android device)
```sh
sh /data/adb/modules/palmguard/service.sh status
sh /data/adb/modules/palmguard/service.sh reload
sh /data/adb/modules/palmguard/service.sh stop
```

## License

MIT License. See [LICENSE](LICENSE).
