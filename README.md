# simple-audio-chat

A small, zero-dependency, single-executable Windows GUI app that turns your computer's default speakers and microphone into an **open multi-user chat room over near-ultrasonic audio** (`18.0 – 19.5 kHz`, virtually inaudible to adult humans).

No Wi-Fi, no Bluetooth, no LAN, no servers, no installer, and no administrator privileges required — just copy **`simple-audio-chat.exe`** onto any Windows PCs in the same room and run it in-place.

---

## Key Features

- **Near-Ultrasonic by Default (`18.0 – 19.5 kHz`)**: Above typical adult hearing while staying inside the usable bandwidth of standard 44.1 kHz / 48 kHz laptop speakers and microphones. Smooth raised-cosine symbol shaping and single-tone 16-FSK prevent audible clicks and speaker intermodulation distortion (< -115 dB leakage below 15.5 kHz).
- **Heavy Multi-Layer Error Correction**:
  - **PHY Header**: Dual Extended Binary **Golay(24, 12)** ($d_{\min} = 8$) with Soft-Decision Maximum Likelihood decoding + CRC-8.
  - **Payload**: Concatenated **Reed-Solomon over $GF(2^8)$** (12, 16, or 32 parity bytes) + **Rate-1/2 (or 2/3) $K=7$ Soft-Decision Viterbi** + **Bit-Level Matrix Interleaving** + **Cyclic Gray-Coded Tone Hopping** + **CRC-16**.
  - Survives severe noise (`-10` to `-14 dB` fullband SNR), room reverberation, standing-wave frequency notches, loud impulse noise (claps/typing), and PC crystal clock drift.
- **Full-Duplex & Multi-User Room**:
  - Simultaneous continuous WASAPI Shared-Mode capture and render using Windows' default audio output and input devices.
  - Built-in **Adaptive Baseband NLMS Acoustic Echo Cancellation (AEC)** so a node can keep listening even while transmitting.
  - **CSMA/CA (Listen-Before-Talk + random backoff)**, unique session Node IDs, message deduplication, automatic long-message chunking, periodic presence beacons, and **Ping Room** reachability checks.
- **Practical Native Windows GUI**:
  - Editable nickname, selectable frequency band and FEC profile, TX volume slider, live **16-tone ultrasonic spectrum analyzer**, active Room Peers list with SNR, message history (Up/Down arrows), and one-click **Loopback Self-Test** mode for single-PC testing.
- **Portable Single `.exe`**:
  - Statically linked native Win32 C++20 binary (`asInvoker`, no UAC prompt, no DLLs beyond standard Windows system DLLs). Settings are saved to `simple-audio-chat.ini` next to the `.exe` (or `%APPDATA%\simple-audio-chat\` if run from a read-only folder).

---

## Quick Start

### Multi-Computer Room Chat
1. Copy `simple-audio-chat.exe` to two or more Windows computers in the same room/office.
2. Double-click `simple-audio-chat.exe` on each machine.
3. Set your **Nickname** in the top-left box.
4. Keep the default **Band** (`Near-Ultrasonic 18.0-19.5 kHz`) on all machines, set system speaker volume to a normal/moderate level (40–70%), and start typing!
5. Click **Ping Room** to see all reachable computers reply with their signal SNR.

### Testing on a Single PC (Loopback Self-Test)
1. Check **Loopback Self-Test** in the toolbar (this pauses self-echo cancellation and allows your own messages to display when decoded back through your microphone).
2. Make sure your speakers are unmuted and your microphone is enabled.
3. Type a message and press **Enter** — watch the live 16-tone spectrum light up as the ultrasonic audio travels from your speakers through the air into your mic and appears with `[LOOPBACK OK]` and live SNR stats!
4. Uncheck **Loopback Self-Test** when chatting with other computers.

---

## Tips for Best Room Reliability

- **Sample Rate**: Near-ultrasonic audio requires your speaker and mic to run at **44.1 kHz or 48 kHz** (standard for built-in laptop audio, USB mics, and wired speakers). Avoid Bluetooth **Hands-Free (HFP)** headset mics (8–16 kHz), which physically filter out everything above 7 kHz — the app automatically warns you in the chat log if a < 44.1 kHz device is detected.
- **Windows Audio Enhancements**: `simple-audio-chat.exe` automatically requests **WASAPI RAW mode** (`AUDCLNT_STREAMOPTIONS_RAW`) on both microphone and speakers to bypass Windows Audio Enhancements / AI Noise Suppression (shown as `, RAW` in the status bar). If a specific audio driver does not support RAW mode, disable Microphone Audio Enhancements in Windows Sound Settings, or switch all peers to **Compat High (16.5–18.0 kHz)** or **Audible Test (2.0–3.5 kHz)** to diagnose.
- **TX Volume**: Keep **TX Vol** around **50% – 70%** (default `60%`). Driving cheap laptop speakers at 100% can cause mechanical distortion.
- **Longer Range / Noisy Rooms**: Switch **FEC** to **Ultra Long-Range (1/2 Viterbi + RS-32, 40ms)**. Receivers automatically detect and decode all three FEC profiles with zero reconfiguration.

---

## Building from Source

Requires MinGW-w64 `g++` (C++20) and `windres` on `PATH` (tested with MinGW-w64 GCC 13.2 UCRT):

```powershell
.\build.ps1
```

This compiles:
- `simple-audio-chat.exe` — standalone statically linked Windows GUI executable
- `build/modem_tests.exe` — automated FEC, DSP, and acoustic channel simulation test suite (runs automatically as part of `build.ps1`)

A `CMakeLists.txt` is also included for CMake-based builds.

---

## Android / iOS / Web PWA Client (`docs/`)

A 100% wire-compatible **Web / Mobile PWA** lives in [`docs/`](docs/) so Android phones (and iOS, macOS, Linux, and Chromebooks) can join the exact same near-ultrasonic chat room alongside Windows PCs running `simple-audio-chat.exe`.

- **Zero install**: Open the hosted HTTPS URL (GitHub Pages: `https://<username>.github.io/simple-audio-chat/`), tap **Start Audio**, set media volume to ~60–80%, and chat!
- **Works offline**: Tap **Add to Home Screen / Install App** in Android Chrome — once cached, it launches full-screen and runs completely offline (even in Airplane Mode).
- **Raw mic capture**: Automatically requests `{ echoCancellation: false, noiseSuppression: false, autoGainControl: false, sampleRate: 48000 }` and keeps the screen awake via the Wake Lock API.
- **Bit-exact compatibility**: Verified in both directions (`C++ TX → JS RX` and `JS TX → C++ RX`) across all 3 FEC profiles and bands via `node tests/interop_test.js`.

---

## Documentation

- See [PROTOCOL.md](PROTOCOL.md) for the complete wire-level technical specification of **`SAC-MFSK16-FD v1`** (PHY, dual-chirp CFAR sync, Golay + Reed-Solomon + Soft-Viterbi FEC, frame layout, CSMA/CA, and NLMS echo cancellation).
