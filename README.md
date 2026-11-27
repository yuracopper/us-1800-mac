# TASCAM US-1800 Native Driver Suite (macOS Apple Silicon & Linux)

<p align="center">
  <img src="https://img.shields.io/badge/Platform-macOS%20Apple%20Silicon%20(M1--M4)%20%7C%20Intel-black?style=for-the-badge&logo=apple" alt="Platform" />
  <img src="https://img.shields.io/badge/Architecture-CoreAudio%20HAL%20Plugin%20%2B%20IOKit-blue?style=for-the-badge" alt="Architecture" />
  <img src="https://img.shields.io/badge/Latency-13.5--14.1ms%20RTL-blue?style=for-the-badge" alt="Latency" />
  <img src="https://img.shields.io/badge/Channels-16%20In%20%2F%204%20Out-orange?style=for-the-badge" alt="Channels" />
  <img src="https://img.shields.io/badge/SIP-Enabled%20(No%20Kext%20Required)-brightgreen?style=for-the-badge" alt="SIP" />
  <img src="https://img.shields.io/badge/License-MIT%20%2F%20GPLv2-lightgrey?style=for-the-badge" alt="License" />
</p>

<p align="center">
  <img src="docs/console_preview.png" alt="TASCAM US-1800 Pro Audio Control Console" width="880" style="border-radius: 8px; box-shadow: 0 8px 24px rgba(0,0,0,0.5);" />
</p>

---

## Overview

The **TASCAM US-1800** is a legendary 16-input / 4-output rackmount USB 2.0 audio interface renowned for its high-headroom microphone preamplifiers and reliable analog circuitry. Official vendor driver support ended when Apple deprecated legacy 32-bit kernel extensions (`.kext`) and transitioned the Mac platform to Apple Silicon (M1/M2/M3/M4).

This project is a **modern, ground-up native driver suite** written in C and Objective-C based on clean-room reverse engineering of the device protocol. Operating entirely in userspace via **Apple IOKit** and a **CoreAudio AudioServerPlugIn HAL driver**, it requires **no kernel extensions and no SIP (System Integrity Protection) disabling**, delivering professional studio stability with ultra-low physical latency.

---

## Key Features

* **Full Native Apple Silicon (ARM64) & Intel (x86_64) Support:**
  * Tested and optimized for macOS 12 (Monterey), 13 (Ventura), 14 (Sonoma), 15 (Sequoia), and newer.
* **Direct macOS CoreAudio Integration:**
  * Appears as a native audio device `TASCAM US-1800` across macOS Sound Preferences, Audio MIDI Setup, and all DAWs (Logic Pro, Studio One, Reaper, Ableton Live, Cubase, FL Studio, Pro Tools, Bitwig).
* **16 Capture Inputs & 4 Playback Outputs (Full-Duplex):**
  * **Channels 1–8:** Front-panel XLR Mic/Line preamps with switchable +48V phantom power.
  * **Channels 9–10:** Front-panel 1/4" Instrument (Hi-Z Guitar/Bass) and Line inputs.
  * **Channels 11–14:** Rear-panel balanced 1/4" TRS Line inputs.
  * **Channels 15–16:** Coaxial S/PDIF digital input (RCA).
  * **Outputs 1–2:** Main Monitor stereo outputs and front-panel Headphone out.
  * **Outputs 3–4:** Independent balanced Line outputs 3 & 4 (auxiliary/cue).
* **Low-Latency Userspace Engine (Zero Cumulative Drift):**
  * Hardware CoreAudio buffer sizes from **16 to 2048 samples**.
  * Real measured physical round-trip latency (RTL @ 44.1 kHz, Oblique RTL Utility): **~13.5–14.5 ms** in `Ultra-Low (Live)` mode (on par with the legacy Windows 8 kernel ASIO driver's ~12–14 ms).
  * Three live-switchable engine profiles:
    * **`Ultra-Low (Live)` (~13.5–14.5 ms RTL):** `8 ms` USB Isochronous queue + `~2.0 ms` playback trough + `~1.1 ms` capture cushion. Best for light tracking (`<20%` CPU); heavy plugin loads (`30%+` DAW CPU at 64-sample buffer) may show rare clicks from tight userspace scheduling headroom.
    * **`Balanced (Studio)` (~16.5–17.5 ms RTL):** Doubles ring margins (`~4.0 ms` playback / `~2.2 ms` capture) — recommended when mixing/monitoring with heavy plugins at 64–128 samples.
    * **`Safe (Heavy Mix)` (~22.5–24.0 ms RTL):** `~8.7 ms` playback / `~3.6 ms` capture cushions for large CPU-bound sessions.
* **Smoothed Hardware Feedback PLL & Zero-Creep PI-ASRC (Endpoint 0x81):**
  * Floating-point smoothed `EP 0x81` feedback tracking eliminates integer truncation bias, while a windowed-trough PI linear ASRC on both playback and capture rings keeps latency pinned permanently (no gradual drift creep across long sessions or repeated restarts).
* **24-Bit PCM Engine with Transient ASRC Lock:**
  * Direct `Float32 <-> S24_3LE` 24-bit PCM transfer when clocks match, with transparent micro-rate interpolation (`±0.4%` max) only when compensating host-to-hardware quartz drift or scheduler bursts.
* **CoreAudio HAL Heartbeat Watchdog & Hotplug Auto-Recovery:**
  * A `1.5-second` SHM heartbeat monitor notifies macOS immediately when hardware detaches, while IOKit hotplug auto-recovery reinitializes streams cleanly when reconnected.
* **Spaces & App Nap Immunity:**
  * The streaming daemon runs under `QOS_CLASS_USER_INTERACTIVE` with a Mach real-time time-constraint policy and an `8 ms` Isochronous transfer queue with multi-attempt frame-number recovery (`0xe00002c2` / `0xe00002ee` safe) for stable playback across macOS UI/Spaces transitions.
* **Native Pro Audio Control Console (`TASCAM US-1800.app`):**
  * Lightweight Cocoa/AppKit application featuring:
    * 16-channel LED bridge with peak hold and clip overload warning LEDs;
    * Real-time monospace dBFS level readouts;
    * Master Monitor stereo output meters;
    * Live buffer size and latency profile switcher;
    * Integrated 440 Hz reference tone generator;
    * One-click shortcuts to Audio MIDI Setup and macOS Sound Settings.
* **Linux ALSA Driver:**
  * An ALSA kernel module implementation is also included in `tascam-us1800/linux-driver/`.

---

## Installation (macOS)

### Option 1: One-Click GUI Install (Recommended)

1. Connect your **TASCAM US-1800** to your Mac via USB.
2. Double-click **`Install_Driver.command`** (or **`Установить_драйвер.command`**) in the project folder.
3. Enter your Mac administrator password when prompted in the Terminal window.
4. The installer compiles the latest native binaries for your Mac architecture, installs the HAL plugin, starts the background service, and opens macOS Sound Settings.
5. Select **TASCAM US-1800** as your default Input and Output device!

### Option 2: From Terminal

```bash
git clone https://github.com/yuracopper/us-1800-mac.git
cd us-1800-mac
./Install_Driver.command
```

---

## Control Console

To open the control panel, double-click **`TASCAM US-1800.app`** in the root of the repository or on your Desktop:

* **Buffer Size Selector:** Choose between 16, 32, 64, 128, 256, 512, 1024, or 2048 samples.
* **Latency Profiles & Real Measured Latency (44.1 kHz):**
  * **Ultra-Low (Live):** **~13.5–14.5 ms** measured RTL (minimum stable userspace margin; best under light CPU load `<20%`).
  * **Balanced (Studio):** **~16.5–17.5 ms** RTL (recommended for 64–128 buffer DAW work at 30%+ CPU with plugins).
  * **Safe (Heavy Mix):** **~22.5–24.0 ms** RTL (conservative safety margin for heavy projects).
  * *Hardware note:* Even with legacy Windows 8 kernel ASIO drivers, the US-1800 sits around **12–14 ms** due to Bulk `EP 0x86` input packetization, hardware conversion latency, and USB Isochronous framing. On Apple Silicon userspace (`IOKit` + `AudioServerPlugIn`), cutting the USB queue below `8 ms` (`~11–12 ms` RTL) down to `4–5 ms` (`~7–8 ms`) starves the hardware DAC FIFO during macOS scheduling jitter and triggers USB disconnects.
* **Meters:** Monitor incoming signals on all 16 inputs and master stereo outputs with sample-accurate peak hold.
* **Reference Tone:** Play a clean 440 Hz sine wave to verify signal routing through your monitors and headphones.

---

## Driver Architecture

```
  ┌────────────────────────────────────────────────────────┐
  │        DAW Applications (Logic, Studio One, etc.)       │
  └───────────────────────────┬────────────────────────────┘
                              │ CoreAudio API (Float32 PCM)
                              ▼
  ┌────────────────────────────────────────────────────────┐
  │  TASCAM_US1800.driver (CoreAudio HAL Plugin in coreaudiod) │
  │  - ZeroTimeStamp host clock synchronization             │
  │  - 1.5s Heartbeat watchdog & hotplug status sync        │
  │  - StartIO epoch sync & PI-ASRC capture cushion control │
  └───────────────────────────┬────────────────────────────┘
                              │ Lock-Free Shared Memory Ring (/tascam_us1800_shm)
                              ▼
  ┌────────────────────────────────────────────────────────┐
  │       tascam_live_engine (Userspace Real-Time Daemon)   │
  │  - Mach Real-Time Priority (QoS USER_INTERACTIVE)       │
  │  - Floating-point PLL sync via Feedback EP 0x81         │
  │  - Windowed trough PI-ASRC anti-creep servo             │
  │  - 16-channel bit-slice capture decoder (Bulk EP 0x86)  │
  │  - 8ms Isochronous transfer queue with auto-resync      │
  └───────────────────────────┬────────────────────────────┘
                              │ Apple IOKit USB (EP 0x02, EP 0x86, EP 0x81)
                              ▼
  ┌────────────────────────────────────────────────────────┐
  │              TASCAM US-1800 USB Audio Device           │
  └────────────────────────────────────────────────────────┘
```

---

## Repository Structure

```text
├── Install_Driver.command               # One-click installer (English)
├── Установить_драйвер.command           # One-click installer (Russian)
├── TASCAM US-1800.app                   # Native Pro Audio Control Console application
├── docs/
│   └── console_preview.png              # Control Console screenshot
└── tascam-us1800/
    ├── mac-driver/                      # macOS native driver sources & tools
    │   ├── tascam_live_engine.c         # High-speed IOKit USB hardware engine
    │   ├── tascam_hal_plugin.c          # CoreAudio AudioServerPlugIn HAL driver
    │   ├── tascam_console_native.m      # Native AppKit control console source code
    │   ├── tascam_shm.h                 # Lock-free shared memory ring buffer definitions
    │   ├── build.sh                     # Compilation script for ARM64 / x86_64
    │   ├── install_hal_driver.sh        # System installation and LaunchDaemon setup script
    │   ├── monitor.c                    # Hardware clock drift and stream monitor utility
    │   └── TASCAM_US1800.driver/        # CoreAudio HAL driver bundle
    └── linux-driver/                    # Linux ALSA kernel module driver
        ├── us1800.c                     # Device probe and ALSA interface registration
        ├── us1800_playback.c            # Audio playback with feedback endpoint support
        ├── us1800_capture.c             # 16-channel capture via Bulk EP 0x86
        └── Makefile                     # Linux kernel build file
```

---

## System Requirements

* **macOS:** macOS 12 (Monterey), macOS 13 (Ventura), macOS 14 (Sonoma), macOS 15 (Sequoia), or later.
* **Hardware:** Apple Silicon (M1, M1 Pro/Max/Ultra, M2, M3, M4) or Intel (x86_64).
* **SIP:** Enabled (disabling System Integrity Protection is **not** required).
* **Connection:** USB 2.0 direct connection or via a quality powered USB hub.

---

## License

This project is licensed under the **MIT / GPLv2** licenses. Developed with passion for musicians, audio engineers, and owners of classic TASCAM studio hardware.
