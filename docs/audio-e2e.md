# Audio E2E test matrix

Run `just e2e` from the repository root to run all 16 suites in the running ARM64 container named `frame-channel-lab`. To use a different container or run a subset, pass the container name followed by the suite names.

```sh
just e2e
just e2e frame-channel-lab panel
just e2e frame-channel-lab live compat
just e2e frame-channel-lab stress stress-compat
just e2e frame-channel-lab core devices restart roaming repairs idle missing-rnn
just e2e frame-channel-lab fault-ec fault-live fault-rnn-compat fault-fft-compat
```

Each invocation builds the app, plugins and test driver from the working tree and copies the current WirePlumber policy into the container. Suites run sequentially. Each gets its own temporary home directory, PipeWire socket and settings.

The runner saves standard output to `build/audio-results.XXXXXX/run.log`. Low-level diagnostics go to standard error in the terminal. Successful runs that include `live` or `compat` also produce `matrix.csv` with one row per verified recording. The report generator rejects duplicate rows, missing cases and missing switch directions for the selected suites.

## Requirements

- **Host** — Docker, just and Python 3.
- **Container** — A `nobody` user, Python 3, a C++17 compiler, tar, dbus-run-session, the app's runtime libraries, PipeWire 1.6.8 and WirePlumber 0.5.18. The audio stack must include pw-cat, audiotestsrc, filter-chain and the WebRTC echo cancellation module. The runner expects the audio libraries under `/usr/local` and checks both versions. The stock trixie image needs an audio stack upgrade.

To test an unpacked release, run the following command from the checkout as an unprivileged user inside the container. The OpenVR runtime library must be available. Use the test build for the full suite.

```sh
dbus-run-session -- python3 -uB tests/pipewire_startup.py /path/to/frame-mic-tuner core
```

## Panel coverage

The `panel` suite uses the production renderer, button coordinates, pointer presses and releases, slider drags, command worker, device synchronization and recording code. `LabOverlay` replaces SteamVR texture submission and input transport. Enabling `FRAME_MIC_AUDIO_LAB` builds a separate driver. The release executable has no test entry point.

The script reads `PanelAction` from `src/mic_panel.h` and excludes `None`. It looks up each action in the presented layout, sends pointer events and checks for missing actions at the end. The current count of 46 measures action coverage. The checks below verify the resulting behavior.

| Scenario | Checks |
| --- | --- |
| Simple and advanced modes | Switch tabs, apply headphone and speaker presets, preserve an explicit AGC-off preference and restore the tab after restart. |
| Echo cancellation (EC), automatic gain control (AGC) and noise suppression | Toggle EC and AGC, select all six modes, verify saved settings and active links, then adjust and reset the VAD threshold, grace period and FFT strength. |
| Mute | Check the default input's mute state after muting and unmuting. The core suite also checks PCM during mute and after recovery. |
| Outputs | Edit an inactive profile without changing the active route. Switch to USB and Bluetooth, apply profiles, undo a switch while preserving AGC-off, forget a disconnected device and close the picker. |
| Keep awake | Verify the stream targets the USB output, stays active while the panel is hidden and disconnects when disabled. |
| Inputs | Connect directly to USB and Bluetooth microphones only during voice checks. Verify recorded audio and restore noise suppression on return to the built-in microphone. |
| Voice check | Start recording immediately after a mode change. Stop manually, hide the panel or let the 10-second limit expire. Check the recorded mode and signal. |
| History | Keep the latest five clips, start and stop playback, delete a playing clip and clear in-memory history on restart. |
| WAV export | Check mode, EC, AGC, microphone, output and clip number in the filename. Verify 48 kHz mono 16-bit PCM, frame count and signal at the start. Switch a shared recording from system RNN to XiphRNN and check for `mic-unknown`, `ns-unknown` and the original `ns-setting`. Keep the latest 20 exports and preserve unrelated files. |
| Language, autostart and quit | Switch from English to Simplified Chinese and back, verify saved preferences, enable and disable a simulated user service, then confirm quit with a second click and check the exit code. |
| Updates | Open the update page, check now, cancel and confirm installation, retry and dismiss a simulated failure, toggle automatic checks and return to settings. Temporary scripts simulate network requests and installation. |

## Recording matrix

Both `live` (shared filter) and `compat` (independent filters) run the table below. For each mode, the test cycles through the four EC/AGC states in both directions, changing one switch at a time. This produces **96 recordings** across two hosts, six modes, four settings and two directions.

Each cell identifies the expected upstream source before noise suppression. With EC off, the app must retain the AGC preference and report AGC as inactive in the recording.

| Noise mode | EC off, AGC off | EC off, AGC on | EC on, AGC off | EC on, AGC on |
| --- | --- | --- | --- | --- |
| Off | EQ | EQ | Independent EC | System EC |
| System RNN | EQ | EQ | Independent EC | System EC |
| FFT-Legacy | EQ | EQ | Independent EC | System EC |
| FFT-v2 | EQ | EQ | Independent EC | System EC |
| XiphRNN | EQ | EQ | Independent EC | System EC |
| FFT-Experimental | EQ | EQ | Independent EC | System EC |

A simulated game keeps its capture stream open throughout the matrix. The driver selects each mode through the app's mode writer and changes the switches through the CLI. It reads back persistent settings and checks active links, route readiness and fresh game PCM.

The same `VoiceCheck` instance records about 405 ms per case. Each new clip must report the expected noise mode, EC and AGC, contain at least 14,400 frames, peak above −100 dBFS and start with fewer than 48 consecutive zero samples. The CSV includes the measured values.

The shared path must match the requested generation and active mode. The compatibility path uses separate filters and connects directly to EQ or EC when noise suppression is off. Both hosts must use the native `ns_source` for system RNN. With EC enabled, the source must be `echo_cancel_source` when AGC is on and `frame_mic_ec_source` when AGC is off.

## Other suites

| Suite | Scenarios and assertions |
| --- | --- |
| `core` | Start a game before the filter host. Test host restart, graph tag reset, interrupted metadata reads, false success from wpctl, single-channel repair, invalid channel configuration, mute and parameter readback. Select each mode while capture is closed, reopen twice and check the first and last 50 ms. Exercise recording, playback and external microphone bypass. |
| `stress`, `stress-compat` | Change EC or AGC during filter handoff and verify 16 recordings. Run 64 rapid push-to-talk cycles across FFT-v2, system RNN and all four switch states. Check initial audio and warm-up generation. Perform 100 consecutive writes per host. |
| `devices` | For FFT-v2 and system RNN with AGC on and off, switch through Bluetooth, speaker, USB and speaker. Verify 16 recordings, EC routing and game audio. |
| `roaming` | Follow five default input/output pairs with one game stream. Remove the active USB and Bluetooth microphones in turn. Check fallback to the built-in microphone, FFT-v2 recovery and fresh game audio. |
| `repairs` | Disconnect alternating stereo channels 10 times. Verify that the original ports return and the last 100 ms contain identical, non-silent left and right samples. |
| `restart` | Register Legacy last, switch modes 25 times in quick succession and keep the game connected across a filter restart. Verify that AGC stays off, audio resumes and legacy CLI switches leave other modes active. |
| `idle` | Disable prewarming and verify a passive probe before and after a cold game start. Check game audio and restore prewarming. Test all four combinations of the legacy noise suppression and steady noise switches in mode 0. |
| `missing-rnn` | Omit the system RNN module. Selecting it must report an error, game audio must continue and recording must work after switching back to FFT-v2. |
| `fault-ec` | Block independent EC input temporarily. Verify bypass and continued audio, allow recovery while idle and reopen capture. |
| `fault-live` | Block shared noise filter input temporarily. Check bypass and recovery of the selected mode. |
| `fault-rnn-compat`, `fault-fft-compat` | Block system RNN or independent FFT-v2 input temporarily. Check fallback and recovery while the game holds the microphone. All four fault suites sample the graph to check that the system gain path stays out of the route. |

## Simulation limits

The system RNN fixture is a pass-through plugin with parameter controls. Synthetic vowels expose routing failures and audio dropouts. They cannot measure Valve model quality, acoustic echo reduction or actual gain. The continuous signal can drive passive nodes, so the idle test cannot establish hardware sleep.

Virtual USB and Bluetooth nodes do not reproduce physical hotplug timing, call-profile bitrate changes or radio interference. SteamVR controllers, Vulkan presentation, real systemd startup and online upgrades require separate validation.

Sampled checks cannot rule out latency, brief gaps between observations or long-term resource leaks. Audio timing depends on host scheduling. Run one suite at a time on a given machine.
