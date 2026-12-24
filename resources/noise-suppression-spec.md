# Noise Suppression Baseline and Guidelines

## End-to-end readiness

Prewarm the entire audio stack so noise suppression is ready whenever the user speaks. The baseline is **zero delay, zero fallback, and noise suppression on 100% of speech**. Once the path is ready, process every utterance from its first sound. Opening, closing, or reopening the microphone must have zero effect on delay. Every time the microphone opens, noise suppression must already be ready. Never cut off the first sound of an utterance.

## In-game microphone use

Support both ways games use the microphone:

- **Push-to-talk.** A game may open and close the microphone on every key press and release. Even when the player toggles capture rapidly and speaks immediately, every utterance must be processed with zero delay and zero fallback.
- **Continuous capture.** A game may open the microphone once and keep it open until the player exits. Speech must be processed continuously with zero delay and zero fallback. An algorithm change must take effect while that same microphone session is still open. Waiting for the microphone to reopen can postpone the change until the game exits.

If the game starts before noise suppression, a startup warm-up of **a few seconds** is acceptable. As soon as noise suppression is ready, it must take effect in the running game. From then on, every utterance must be processed in full, with zero delay and zero fallback.

## Switching algorithms

The user can switch noise suppression algorithms at any time. Start warming the selected algorithm immediately and put it into use as quickly as possible. A warm-up of **a few seconds** is acceptable for the switch. Keep speech flowing through the current algorithm during preparation, then hand off smoothly to the new one.

The handoff must work while the microphone is closed, opening and closing repeatedly, or held open continuously. Once warm, the new algorithm must be ready for every utterance, even after the microphone closes and reopens. Switching must be safe and reliable, with proper cleanup and no memory leaks.

## Voice Check

If the user changes the algorithm in Voice Check while using the built-in microphone, prepare the new algorithm as soon as it is selected. The next press of **Record** must start recording immediately with the selected algorithm already processing audio. The recording must start with the user's first sound and have zero startup delay, zero startup silence, and zero fallback. The first few seconds must already be denoised.

## Bluetooth and external microphones

External microphones, including Bluetooth microphones, are expected to use direct capture and bypass this noise suppression path. Account for interactions when switching between the built-in and an external microphone, and when using the built-in microphone with an external playback device. Consider these scenarios across game capture, push-to-talk, continuous capture, algorithm switches, and Voice Check.

Consider how microphone capture interacts with playback on the same device. For example, using a Bluetooth headset's microphone can lower its playback bitrate and make the audio sound muffled. Account for these interactions when preparing the audio path and handling transitions.

## Edge cases and fallback

For any edge case, start by asking what can be prepared in advance so the path is already ready when speech arrives. If a gap is truly unavoidable, make it as short as possible and try a smooth handoff first.

Reserve fallback for actual failures, such as an unavailable service or a processing error. Use fallback or silence only as a last resort and keep either as brief as possible. Prepare ahead of time wherever possible so neither is needed.

## Performance and reliability

Keep the audio path low-latency, performant, efficient, robust, and reliable. Follow audio management best practices. Keep memory use and threading safe, and prevent memory leaks, stuck threads, and orphaned threads. Use extra memory where it meaningfully reduces latency. Avoid prewarming everything indiscriminately and consuming excessive memory.

Never leave the microphone permanently silent, even after a failed switch. A failure must never leave noise suppression permanently unavailable or prevent subsequent switches from succeeding.
