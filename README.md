<h1><img src="./assets/app-icon.png" alt="Frame Mic Tuner Defender Dragon Edition icon" width="120" align="absmiddle"> Frame Mic Tuner Defender Dragon Edition</h1>

A SteamVR dashboard panel for the Steam Frame that switches the headset microphone's echo cancellation and noise filter while you're wearing it. Turn echo cancellation off when you use earphones, so quiet sounds like mouth noises come through clearly, and back on when you use the Frame's speakers, so their sound doesn't leak into your mic. A built-in voice check records a few seconds of what apps actually hear, so you can compare settings on the spot.

[简体中文](README.sc.md)

| Simple Mode (presets) | Advanced Mode |
|---|---|
| ![The Simple Mode tab](docs/panel-en-quick.png) | ![The Advanced Mode tab](docs/panel-en-fine.png) |

## What it does

- **Settings for each output**: the panel remembers the Frame mic settings (echo cancellation and its auto gain, which noise filter and its strength) separately for each audio output: the Frame's speakers, USB-C earphones or adapters, Bluetooth headphones. When the output changes (for example you plug in earphones and they become the output), the app puts that output's settings on by itself, even with the panel closed, and the panel says "<output> connected, so its saved settings are on" with **Undo**. An output it hasn't seen before starts from the **Frame speakers** preset if it is the Frame's speakers, and from **Earphones / headphones** otherwise.
- **Output and Mic**: the **Output** button at the top lists the connected outputs and the ones you used before. There you can **Play sound here** (makes it the default output, the same setting as SteamVR's audio settings), pick any output to see and change its settings ahead of time, or **Forget** one you don't use any more. The list scrolls with the controller stick or by dragging. **Mic** picks which mic apps use. Echo cancellation and noise suppression only work on the Frame's built-in mic, so with another mic the panel says so and offers **Use the built-in mic**.
- **Stop cut-off** (in the output list): some USB-C earphone adapters (seen with the AB13X) switch their amplifier off after about a second of silence, so the first moment of the next sound is lost. With this on, the app keeps playing an inaudible 5 Hz tone to that output while it runs, so the adapter stays on. It's on for AB13X adapters and off for every other output; you may hear a faint hiss when it's quiet, and it uses a little battery.
- **Two tabs**. **Simple Mode** has presets for earphones and Frame speakers. **Advanced Mode** lets you switch echo cancellation and auto gain and choose **Off**, **Built-in RNN**, **FFT-Legacy**, **FFT-v2**, **FFT-Experimental**, or **XiphRNN** from the noise filter dropdown. The panel opens on the tab you used last.
- **Signal path**: shows whether an app is using the mic and which filters the sound actually goes through (mic → EQ → echo cancellation → noise suppression or steady noise → apps), read from the live PipeWire links. **Auto gain** hangs under the echo cancellation step, because it runs inside it; on the Advanced Mode tab, a line under the switches says it only works while echo cancellation is on.
- **Mute**: the header shows "In use", "Not in use" or a red "Muted" (muted from Steam, `wpctl`, an aux button or anywhere else), and a **Mute** / **Unmute** button right next to it.
- **Voice check**: records up to 10 seconds of the final sound apps receive, keeps the last 5 recordings in the panel, and plays them through the current output. Each clip can be exported as a WAV.
- **Updates** (top right) shows the running version, checks for releases and installs updates from this repository. A pink dot indicates an available update or an update result.
- English and Simplified Chinese UI. Text and controls meet WCAG 2.x AA contrast.

Why this is needed: while an app uses the mic, SteamOS runs it through EQ, echo cancellation and noise suppression. Echo cancellation strongly reduces small sounds, and noise suppression silences anything that doesn't sound like a voice. With earphones there is no speaker sound to cancel, so turning echo cancellation off lets more of your voice through. Noise suppression also removes breath and whispers (measured on a Frame: breaths 10–55 dB lower even at its mildest setting), so **FFT-Legacy** only takes out the steady background (about 20 dB at the default strength) and leaves them alone (they lost 0–1.4 dB). SteamOS's echo cancellation also has automatic gain control built in, so your voice reaches apps louder on the Frame's speakers than on earphones (about 6 dB when measured at a normal speaking level; it depends on how loud you speak), and apps like VRChat need a different mic volume for each; with **Auto gain** off you keep echo cancellation for the Frame's speakers and your voice is about as loud as with earphones.

## Requirements

- A Steam Frame with Developer Mode on and SSH access (Settings > System > Developer Mode, then set a password under Developer). Choose a strong password: with SSH on, anyone on your network who knows it can log in to the headset.
- SteamVR on the headset. Building from source (see below) needs cmake, ninja, g++, pkg-config and the cairo, FreeType, Fontconfig, PipeWire and Vulkan development files, which already come with SteamOS; a downloaded release doesn't need any of them.

## Manual installation

If you have the upstream Frame Mic Tuner installed, run `./install.sh --uninstall` from an upstream release or source checkout. Use the same user and XDG directories as the upstream install, then restart the headset before installing Dragon Mic. [Upstream uninstall instructions](https://github.com/sasaken1102r/frame-mic-tuner#install-from-a-pc)

### Install a release package

Download `frame-mic-tuner-<version>.tar.gz` from [this project's Releases](https://github.com/swarmframe/frame-mic-tuner/releases). In a terminal on your computer, go to the download directory, set the headset IP and release version, then copy the package to the headset:

```sh
frame_ip='headset IP address'
version='x.y.z'
scp "frame-mic-tuner-$version.tar.gz" "steamos@$frame_ip:"
ssh "steamos@$frame_ip"
```

On the headset, set `version` to the version you just downloaded and run:

```sh
version='x.y.z'
tar -xzf "frame-mic-tuner-$version.tar.gz"
cd frame-mic-tuner
./install.sh
```

### Build and install from source

Run these commands in a terminal or SSH session on the headset:

```sh
git clone https://github.com/swarmframe/frame-mic-tuner.git
cd frame-mic-tuner
./install.sh
```

Restart the headset once so WirePlumber loads the configuration. Installation writes to your home directory and requires no sudo.

To update manually, run `./install.sh` from the new release, or run `git pull --ff-only origin main && ./install.sh` in your clone of this repository. The Dragon Mic **Updates** screen uses this project's GitHub Releases.

What gets installed:

- the app, a launcher entry for the dashboard's **+** (launch a program) list, and its icons
- a systemd user unit for starting it together with SteamVR (not enabled unless you turn it on; see below)
- a WirePlumber script and config (`contrib/wireplumber/`) that replace SteamOS's microphone tracker with one whose echo cancellation (and its auto gain) and noise suppression can be switched. It behaves like the original otherwise.
- the update script (`~/.local/share/frame-mic-tuner/frame-update.sh`, from `vendor/frame-updater/`), used by **Updates**
- LADSPA plugins in `~/.local/lib/frame-mic-tuner/` and their PipeWire configuration. The `frame-mic-tuner-denoise.service` user service hosts them and the echo canceller without auto gain. The noise filters run together only while handing off to a new algorithm.

## Manual uninstall

Uninstall performs a full cleanup by default and requires no `--purge` flag. A successful uninstall removes app-owned files and state created during installation, updates, and use, including leftovers from older versions. Reinstalling starts with fresh app settings.

Run the installed uninstaller on the headset:

```sh
~/.local/bin/frame-mic-tuner-uninstall
```

From an extracted release or source checkout you can also run `./uninstall.py` or `./install.sh --uninstall`. Run as the installing user without sudo.

The script stops the panel, filters and updater, then removes services, autostart, launchers, installed files, app configuration, runtime files, update logs and private caches. It restarts PipeWire and WirePlumber and also restarts the PulseAudio compatibility service if it was running. SteamOS's current default input and output preferences stay in place. The script removes app-owned entries in WirePlumber state, restores the native microphone policy and waits for the default input and output to appear. It restores the voice filter sensitivity and hold time captured at install if the running SteamOS version still exposes those controls. Active games and streams may briefly lose audio.

During the reload, uninstall temporarily stops the PulseAudio socket and compatibility service so reconnecting clients cannot start the service early. It brings back PipeWire and WirePlumber and restores the previous PulseAudio states. If the reload fails or is interrupted, it attempts to recover system audio and keeps the recovery record for a retry.

Uninstall restores the previous mute state for microphones changed through the app. A connected microphone can be restored directly. For a disconnected microphone, the script can restore an exact WirePlumber route or source entry that still contains the app's last mute value. If there is no safe match, it prints the device name and finishes without changing its current state. Verification must pass before the installed uninstaller, its recovery record and the files listed in the extracted package manifest are removed.

Update files and private caches are stored under `~/.cache/frame-mic-tuner/` by default and removed on uninstall. The system journal and crash dumps follow system retention rules. Source checkouts, manual builds, downloaded archives and explicitly exported files are kept.

## Usage

1. Open the SteamVR dashboard, press **+** (launch a program) and choose **Dragon Mic**. Select the dragon icon at the bottom of the dashboard to open the panel. Launching it again while it's running just opens the panel.
2. The **Output** button shows the output you're listening on. On the **Simple Mode** tab, under "When listening on <output>", choose **Earphones / headphones** or **Frame speakers**. These are presets: they set echo cancellation and noise suppression to the recommended values (the chips on each card show them); the noise filter strength stays as it is. The app remembers the choice for that output, so the next time the output comes back it switches by itself. For finer control, switch to the **Advanced Mode** tab; if your settings then match neither preset, the Simple Mode tab says "Using custom settings".
   - **Off** bypasses noise suppression. **Built-in RNN** uses the SteamOS voice filter. **FFT-Legacy** preserves the previous FFT algorithm and saved settings. **FFT-v2** adapts to changes in background noise faster while protecting sustained sounds and quiet attacks. **FFT-Experimental** is available to try for stronger fan suppression. It can cut off the start of a whisper or quiet low voices. If you previously chose FFT-v3, this filter takes its place. Switch back to **FFT-v2** at any time. **XiphRNN** uses a separate Xiph RNNoise model without an additional voice gate.
   - With **Built-in RNN**, drag the **Strictness** and **Hold** sliders to tune it. SteamOS's defaults are 23% and 500 ms; **Default** brings them back. With Noise filter off they are shown grey and have no effect.
   - **FFT-Legacy**, **FFT-v2**, and **FFT-Experimental** share one saved **Strength** value per output (0–40 dB, default 20 dB). FFT-v2 can increase attenuation automatically for confirmed low-frequency background noise. Higher settings also increase the base attenuation when the background is harder to identify. Restart the headset after upgrading to load the new modes.
   - You can switch algorithms while a game or voice check keeps the built-in mic open. The current algorithm keeps processing while the next one warms up. FFT and XiphRNN crossfade inside the shared filter. Switching to or from **Built-in RNN** changes the upstream source of the same public mic after the new path starts delivering audio. SteamOS runs the RNN. Turning off auto gain still uses the app’s separate echo canceller. While Off is selected, the running built-in mic path keeps one denoiser warm so it can take over when you enable noise suppression. If the requested algorithm is unavailable, capture uses a healthy denoiser.
   - **Auto gain** (next to Echo cancel) is the automatic gain control inside SteamOS's echo cancellation. SteamOS enables it by default. Both Simple Mode presets preserve the current output's gain setting. Off, the app uses its own copy of the same echo canceller with automatic gain control turned off, so it doesn't raise your voice by itself. It only exists inside echo cancellation, so it is greyed out while Echo cancel is off. Right after installing it is greyed out until you restart the headset once.
   - The FFT modes aim to preserve breaths and whispers. At the default strength, **FFT-Legacy** can attenuate sustained tones and takes several seconds to adapt when a fan gets louder.
   - SteamOS resets the Strictness and Hold values whenever its audio restarts (for example after a reboot), and the FFT strength goes back to 20 dB when its service restarts. The app saves your values for each output and applies them again when it starts and when the output changes, so they only stick while the app is running. Turn on **Start with SteamVR** if you want them all the time. Without the app, SteamOS's defaults are used.
   - After the app switched the settings by itself, the Simple Mode tab says "<output> connected, so its saved settings are on". **Undo** puts back what was on before and remembers that for this output instead.
3. **Output** (top left): opens "Choose the output". Press a row to show that output's settings (you can change the settings of an output that isn't connected now; they are used when it comes back). **Play sound here** makes that output the default, as SteamVR's audio settings do. **Forget** deletes the remembered settings of an output that isn't connected. **Stop cut-off** (every row except the Frame's speakers) switches the inaudible tone for that output. Scroll with the stick or by dragging.
4. **Mic** (next to Output): **Use this mic** picks the mic apps record from. With anything other than the Frame's built-in mic, echo cancellation and noise suppression don't apply, and the settings card offers **Use the built-in mic**.
5. **Mute** / **Unmute** (top, next to the status): mutes or unmutes the default mic at once, without asking.
6. **Voice check**: press **Record**, say something, and press **Stop** (it stops by itself after 10 seconds). Switch the setting, record again, and use ▶ on each row to compare. Select **Export** on a row to save the clip as a WAV. Recording stops as soon as you close the panel.
7. **Start with SteamVR** (bottom row): turn it on to have the app start automatically with SteamVR from now on. You can also enable it with `./install.sh --autostart`.
8. **Language**: the panel uses Simplified Chinese when Steam is set to Chinese and English otherwise. Use the menu at the bottom left to change the language.
9. **Quit**: press it twice, or hover over the dragon icon in the dashboard and choose Close.
10. **Updates** (top right; **← Mic settings** goes back). **This app** shows the running version. **Check now** looks for a newer release right away (this works even if **Check for updates** is off).
    - When one is available, the box gets an accent-colored border and says "Version X is available". Press **Update**; it asks "Update to X?" with **Cancel** and **Update** (the question goes away by itself after 3 seconds). Press **Update** again to start. The box then shows the progress ("Updating: Downloading", and so on).
    - The panel stays open and keeps running the old version while it installs. When it says "X is installed. Quit and start the app again to use it", press **Quit** twice and start the app again from **+** (or restart SteamVR), then **Close** the message if it's still shown. If the new version changed the WirePlumber script, restart the headset too (the box reminds you, and the update log says whether it changed).
    - If it says "This version can't be installed from here" (the release has no `SHA256SUMS` or no package), update by hand as described under [Manual installation](#manual-installation); the box shows the release page.
    - If the update fails, the box gets a red border, says why and that nothing was changed, and offers **Try again** and **Close**. If only the check fails (for example with no network), just the text turns red and **Check now** stays.
    - **Check for updates** on / off: off stops the daily check (see Privacy).

The settings are also available from SSH:

```sh
wpctl settings --save frame-mic.echo-cancel false        # earphones: echo cancellation off
wpctl settings --save frame-mic.echo-cancel true         # speaker: echo cancellation on (default)
wpctl settings frame-mic.noise-mode 6                   # select FFT-Experimental
wpctl settings --save frame-mic.noise-mode               # save the current mode
wpctl settings --save frame-mic.auto-gain false          # echo cancellation without automatic gain control (default: true)
wpctl settings --save frame-mic.keep-warm false         # let the built-in mic sleep between apps (default: true)
~/.local/bin/frame-mic-tuner --print                     # current values, mic in use, signal path, outputs and their saved settings
```

The noise mode values are `1` Off, `2` Built-in RNN, `3` FFT-Legacy, `4` FFT-v2, `5` XiphRNN, and `6` FFT-Experimental. Value `0` reads the earlier `frame-mic.noise-suppression` and `frame-mic.steady-noise` settings, with FFT-Legacy taking precedence when both are on.

A change made this way (or by an aux button) is noticed while the panel is open, or at the latest when the output changes, and is remembered for the current output.

The filter service keeps one capture stream running through the selected built-in mic filters, including while an external mic is selected. External microphones capture directly. Voice check, local games, and Steam Remote Play can share the already-running built-in source. Disabling prewarming or stopping the filter service releases the warm stream. Continuous capture and filtering use power even when no game is listening. For the shortest PCVR push-to-talk startup, the streaming connection and the game's capture should stay open while push-to-talk gates transmission. A game or host that starts capturing on the key press still has its own stream startup time.

The filter service prewarms the microphone in the background as soon as the audio services are ready. SteamVR follows SteamOS's startup order. Once warm, games can reuse the same processing path across microphone toggles without warming the algorithm again. The microphone follows the existing system route while the filter host starts. Once the host provides its silence node, the built-in mic delivers silence if the selected denoiser is still warming up. Voice check connects to the built-in mic in advance and keeps the same stream while the panel is open, discarding samples outside recordings. Bluetooth headsets and other external microphones connect when recording starts and disconnect when recording ends. A game that pauses a connected capture stream keeps its current filters for immediate resume.

## Troubleshooting

- **The panel says "Mic switch is not installed"**: the WirePlumber script isn't loaded yet. Run `./install.sh`, then restart the headset.
- **Autostart buttons are grey**: the systemd unit isn't installed. Run `./install.sh`.
- **New noise modes are greyed out**. Restart the headset to load the installed WirePlumber configuration.
- **"Noise filter unavailable"**. Check `systemctl --user status frame-mic-tuner-denoise.service`. A failed switch keeps the running denoiser when it is healthy. If noise suppression is enabled and no healthy algorithm is available, the built-in mic delivers silence while the existing recording connection waits for recovery. Select Off to use the built-in mic without noise suppression.
- **Auto gain is greyed out ("Restart the Frame to switch Auto gain")**: restart the headset once after installing.
- **"Echo cancel unavailable. Auto gain stays off."** The mic temporarily skips echo cancellation, so others may hear your speakers. You can switch echo cancellation and auto gain while a game holds the mic open. Auto gain is inactive while echo cancellation is off. Turning echo cancellation back on uses the current output’s saved gain setting. Gain stays off through filter changes, failover and recovery if you turned it off.
- **Recordings are silent, or others can't hear you at all**: check the microphone volume in the headset's mixer (read only; this is safe):
  ```sh
  amixer -c 0 cget name='VA_DEC0 Volume'
  amixer -c 0 cget name='VA_DEC1 Volume'
  ```
  Both should say `values=96`. If they say `0`, the microphone is effectively muted. This app never touches the mixer, but it has been seen dropping to 0 on its own. To set them back (at your own risk; note the current values and the `max=` shown by `cget` first, and use the value your headset normally has, 96 on ours):
  ```sh
  amixer -c 0 cset name='VA_DEC0 Volume' 96
  amixer -c 0 cset name='VA_DEC1 Volume' 96
  ```
- **No sound at all in SteamVR or Steam Link after PipeWire or WirePlumber was restarted**: restart SteamVR on the headset (or reconnect Steam Link). The sound comes back.
- **No sound at all after a SteamOS update**: When WirePlumber reports that the current tracker failed to load, the startup guard temporarily retries with the SteamOS policy. A fresh boot tries the installed policy again. Run `./uninstall.py` over SSH if the problem persists. If the uninstaller is unavailable, remove the drop-in and then restart the headset:
  ```sh
  rm ~/.config/wireplumber/wireplumber.conf.d/90-frame-mic.conf
  ```
- **"In use" while you're not talking in any app**: any app that records audio counts, including screen or audio recorders. The internal warm stream does not count as an application recording.
- **Dragon Mic is missing from the + list**: restart the headset once after installing.
- **The dragon icon is missing from the dashboard although the app is running**: SteamVR can lose the app's dashboard panel (for example when the dashboard itself restarts). The app checks every 3 seconds and recreates the panel by itself, so wait a few seconds and open the dashboard again. Launching the app again from **+** also checks and recreates it before opening the panel. If it still doesn't come back, the log (`journalctl --user -u frame-mic-tuner -f` when it runs as a service) says why (the log is in Japanese; look for lines starting with "自己修復", which means "self-repair"); quitting the app and starting it again fixes it too.
- Logs: `journalctl --user -u frame-mic-tuner -f` when it runs as a service. To see the log of a manual run, quit the app and start `~/.local/bin/frame-mic-tuner` from SSH.
- **The update check fails, or "Update" doesn't do anything**: `~/.cache/frame-mic-tuner/update.log` has the details, and `~/.cache/frame-mic-tuner/update-check.json` / `update-state.json` the last raw answer. Turning **Check for updates** off (or `update_check: false` in the settings file) stops the automatic daily check without removing **Check now** / **Update**.
- **The settings didn't switch when I plugged in earphones**: the app only follows the *default* output. If SteamVR keeps playing through the Frame's speakers, press **Play sound here** on the earphones in **Output** (or choose them in SteamVR's audio settings). Outputs that aren't real devices (filters, virtual outputs) are ignored.
- **The start of sounds is cut off with USB-C earphones**: turn on **Stop cut-off** for that output in **Output**. If it doesn't help, it doesn't work for that adapter, so turn it off again.

## Collect diagnostics from a computer

Run `just logs` in the repository on your computer with Python 3 and OpenSSH installed. Enter the Steam Frame IP on the first run, then enter the `steamos` user's password at the OpenSSH prompt. The IP is saved to `temp/steam-frame-ip` after a successful collection. Run `just logs <new-ip>` to change it.

Each run saves a bundle under `temp/logs/<UTC timestamp>/` with application and audio service logs, the PipeWire graph, WirePlumber settings, a sample of live audio node statistics, app configuration and install state, and previously exported WAVs in `recordings/`. See `manifest.json` for the collection results. To diagnose a live route, reproduce the issue and run the command while the microphone is still in use. The bundle is streamed over SSH without writing temporary files on the headset.

For dropouts or device switches, run `just logs "" 20` to reuse the saved IP and sample for 20 seconds. When sampling starts, run a voice check, keep a call open or switch devices in the headset. `audio/live/timeline.json` lists UTC timestamps, active capture streams, default devices and processing settings. Compare it with the timestamped `pw-top.txt`, full graphs and `journal.txt` in the same directory. Sampling reads audio stack state. WAVs still come from recordings you export manually.

Start with `diagnostics/summary.json` for service status, the tracker's readiness flag, and the warnings observed during the collection window. `diagnostics/events.txt` lists up to 2,000 app-specific events from the past seven days of accessible journal history. A verified route confirms that active recording streams reach the built-in microphone through any selected custom filters. For a voice check, use the overlay PID and clip ID to follow the recording through playback and WAV export. Export events include the WAV filename.

For dropouts under load, check the actual thread priority in `filters.scheduling`. A value of `realtime=0` means the audio thread was running without real-time scheduling when sampled. Compare the host with PipeWire in `system/audio-threads.txt`, then check `system/resources/` for CPU throttling, memory pressure and OOM counters. See `journal/audio-memory.txt` for accessible memory events. Check `manifest.json` and the corresponding `.stderr` files for collection errors.

After uninstalling, run `just check-clean` on your computer. It shares `temp/steam-frame-ip` with `just logs` and accepts `just check-clean <new-ip>`. The read-only SSH check inspects installation files, downloaded releases, source checkouts, processes, autostart, systemd units, WirePlumber files and settings, and the live PipeWire graph. It checks failed system and user services and sockets, compares audio service state and restart counters during the audit, and verifies the native audio files in use against the installed SteamOS package database. It probes the PulseAudio endpoint when the compatibility service is already running. Exit code `0` means the inspected scope passed, `1` means a remnant or health problem was found, and `2` means verification was incomplete.

If the filesystem check encounters a permission error, the command opens another SSH connection and uses `sudo` on the headset to recheck the affected paths. The terminal may prompt for the SSH or `sudo` password. Paths still inaccessible appear as `UNVERIFIED`. Audio checks run in the `steamos` user session.

Pass an `app/restore.json` collected with `just logs` before uninstalling the same installation on the same headset. Use `just check-clean "" temp/logs/<timestamp>/app/restore.json` to keep the cached IP. The companion snapshots supply earlier service states and configured routes, and the restoration record supplies VAD and mute values. The audit checks the audio service stop and start history from the collection time. A third argument can set the exact time just before uninstall began, such as `just check-clean "" path/to/restore.json "2026-12-24 04:40:00"` in the headset's time zone. Missing reference data or journal coverage appears as `UNVERIFIED`. The filesystem scope includes known installation and configuration paths, recorded custom paths, the headset user's home and common software locations. SteamOS manages shared log retention.

## Privacy

- Voice check recordings stay in memory until the app quits. Manually exported 48 kHz mono WAVs go to `~/.local/share/frame-mic-tuner/recordings/`. Filenames include the verified noise filter, the test audio number, the output at the start of recording, and `simple` if Simple Mode was open. If the input or noise mode changes, or the route cannot be verified throughout the clip, the filename uses `mic-unknown` and `ns-unknown`. When available, `ns-setting-<mode>` records the setting selected at the start. If only echo cancellation changes or cannot be confirmed, the filename uses `ec-unknown` and `agc-unknown`. The headset keeps the 20 most recent exports and removes them on uninstall.
- While it records, the panel shows "● Recording". Recording stops as soon as you close the panel.
- The internal warm stream returns its PipeWire buffers immediately. It keeps no recording or replay history and sends no audio. System microphone mute still applies to the public mic used by apps.
- The microphone may pick up the voices of people around you. Keep that in mind before recording.
- To pick the default language it reads the `language` line of Steam's `~/.steam/registry.vdf` once at startup (read only).
- The app has no telemetry. Its network use is the update check:
  - **When**: while the app runs, it asks GitHub at startup if its last answer is more than 24 hours old, and after that about once a day (an hour later after a failed check). **Check now** asks right away. Turn **Check for updates** off in **Updates** (or set `update_check: false` in the settings file) to stop the automatic check; then it only connects when you press **Check now** or **Update**.
  - **What it sends**: one HTTPS request for the latest `swarmframe/frame-mic-tuner` release to `api.github.com`, with no account, ID or usage data. Like any web request, GitHub sees your IP address and the User-Agent of `curl`. Your recordings, settings and logs are never sent.
  - **What it receives**: the latest release's version number, its page and the names and links of its files. The answer is kept in `~/.cache/frame-mic-tuner/update-check.json`.
  - **Only when you press Update and confirm**, it also downloads that release's package and `SHA256SUMS` from `github.com` / `*.githubusercontent.com`.
- Files include `~/.config/frame-mic-tuner/config.json`, `~/.cache/frame-mic-tuner/` for update data, and a PID lock in `$XDG_RUNTIME_DIR`. The local recovery record at `~/.local/state/frame-mic-tuner/restore.json` holds audio settings needed for uninstall. The active and previous release files live under `~/.local/state/frame-mic-tuner/installations/`.

## Disclaimer

- Use at your own risk. This project was made with Claude Opus 5.5, an AI model. I've tested it on my own Steam Frame, but I can't take responsibility for what happens on yours, so please read the code and check it yourself before you run it. The software comes with no warranty (see [LICENSE](LICENSE)).
- What it changes: the WirePlumber settings `frame-mic.echo-cancel`, `frame-mic.auto-gain` and `frame-mic.noise-mode` (older trackers use the two legacy noise settings) (through `wpctl settings`), the noise suppressor's two live parameters "VAD Threshold (%)" and "VAD Grace Period (ms)" and the steady-noise remover's "Strength (dB)" (through `pw-cli set-param`; they go back to their defaults when the audio or that service restarts), and WirePlumber's configuration in your home directory, where it replaces SteamOS's microphone tracker with its own script. The install also adds a systemd user service, `frame-mic-tuner-denoise.service`, that always runs a separate small PipeWire process with the noise plugins from `~/.local/lib/frame-mic-tuner/` and the echo canceller without auto gain (removed by `./install.sh --uninstall`). When you press **Play sound here**, **Use this mic** / **Use the built-in mic** or **Mute** / **Unmute**, it changes the default output, the default mic or its mute (through `wpctl set-default` / `wpctl set-mute`, like SteamVR's audio settings do). While **Stop cut-off** is on for the current output, it plays an inaudible 5 Hz tone to that output (an audio stream named "Frame Mic Tuner keep-awake"). Apart from that it only enables or disables its own systemd user unit when you ask it to and, when you update from the panel, runs the new release's `install.sh` in a short-lived systemd user unit (`frame-mic-tuner-update`).
- Installation leaves PipeWire and WirePlumber running. Uninstall reloads them to restore the native audio policy in the same command. Both run without root and leave `/etc` and the ALSA mixer alone.
- **Update**: downloads the latest `swarmframe/frame-mic-tuner` release's `.tar.gz` and `SHA256SUMS` from GitHub over HTTPS (only to GitHub's own hosts), checks the hash, and only then extracts it into `~/.cache/frame-mic-tuner/update/` and runs its `install.sh`. The installer preserves the current SteamVR autostart setting. It stages the release files and retains the previous release. If service activation fails, the installer restores the previous files, service configuration and autostart links. After an abrupt interruption, the next run of the installer completes that recovery before continuing. It refuses a release with no `SHA256SUMS`, a hash mismatch, or an archive containing an absolute path, `..`, a link or a special file; nothing is changed if any of that happens. The download is deleted afterwards. `SHA256SUMS` is a checksum published in the same release, not a signature: it catches a corrupted or incomplete download, but not a release that was replaced on GitHub. The running app isn't restarted: quit it and start it again to use the new version. See [frame-update.sh's own notes](vendor/frame-updater/frame-update.sh) for the exact steps.
- A SteamOS update can change how the microphone filters are set up. If that happens, the switches may stop working until this project is updated. The WirePlumber journal records tracker load failures and any retry with the SteamOS policy (see Troubleshooting). `./uninstall.py` removes the replacement and reloads SteamOS audio.
- This is an unofficial project with no affiliation with or endorsement from Valve Corporation. Steam, Steam Frame, SteamOS, SteamVR and Steam Link are trademarks and/or registered trademarks of Valve Corporation in the U.S. and/or other countries. The names are used here only to say what this works with.

## Development

Build on the headset:

```sh
cmake -G Ninja -S . -B build && ninja -C build
./build/frame-mic-tuner --help
```

Useful options that don't need SteamVR: `--print`, `--set-ns-vad N` / `--set-ns-grace N` (apply a noise filter strength right away without saving it), `--set-steady on|off` and `--set-steady-db N` (switch FFT-Legacy or apply FFT strength right away; the strength isn't saved), `--set-gain on|off` (switch the echo canceller's Auto gain), `--dump-png PATH` (render the panel, with `--fake-*` states for screenshots, such as `--fake-output`, `--fake-switched`, `--fake-external-mic`, `--fake-steady on`, `--fake-steady-missing`, `--fake-gain off`, `--fake-gain-missing`, `--fake-denoise-stopped`, `--fake-update STATE`, and `--view` / `--overlay` for the other screens), `--test-record 3` (record 3 seconds and play them back), `--contrast-report` (WCAG contrast of every color pair) and `--version`. Design notes, how the switch script works and test results are in [docs/DEVELOPMENT.ja.md](docs/DEVELOPMENT.ja.md) (Japanese).

Release builds keep the compiler's speed optimization and enable link-time optimization when supported, plus removal of unused code and data. After building, `ctest --test-dir build --output-on-failure` runs the existing `--self-test`, the exhaustive pixel-conversion tests and the steady-noise remover's tests (`tests/denoise_test.cpp`) without SteamVR or audio hardware. `./build/rgba-test --benchmark` also compares conversion timing with the previous algorithm. Tests are not included in release packages; configure with `-DBUILD_TESTING=OFF` to skip building them.

### Releasing

On macOS or Linux with Docker and `just` installed, run `just build`. It uses the same Linux ARM64 container as GitHub Actions, runs the C++ and Python tests, and writes `dist/frame-mic-tuner-<version>.tar.gz` and `dist/SHA256SUMS`. Copy the archive to the Steam Frame, extract it, and run `./install.sh` inside the extracted directory. The panel updater also needs `SHA256SUMS` attached to the release.

Run `just up-version major`, `just up-version minor`, or `just up-version patch` to bump the app version in the root `VERSION` file. The default is `patch`. Add a `## x.y.z (YYYY-MM-DD)` section with release changes to `CHANGELOG.md` and commit both files. Run **Build Release** manually in GitHub Actions with `version` set to the value in `VERSION`. The workflow validates the version and the changelog in the archive, then publishes both files with `vx.y.z` as the tag, title, and release notes. Select `prerelease` for a testing release, which GitHub excludes from latest-release checks.

## License

MIT. See [LICENSE](LICENSE). Licenses for bundled dependencies and icons are listed in [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md). Changes are listed in [CHANGELOG.md](CHANGELOG.md).

## Acknowledgments

This project is derived from [the original Frame Mic Tuner repository](https://github.com/sasaken1102r/frame-mic-tuner). Thanks to the original author for their work.

<details>
<summary>MIT license and copyright notice</summary>

```text
MIT License

Copyright (c) 2026 sasaken1102r

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

</details>
