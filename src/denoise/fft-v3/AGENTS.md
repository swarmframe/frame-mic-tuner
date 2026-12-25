# FFT-v3 denoising requirements

Every FFT-v3 algorithm or tuning change must satisfy both audio quality goals below. Evaluate the goals together and fix regressions in either goal that exceed the benchmark limits before accepting a change.

## Scope

These requirements apply only when modifying FFT-v3 code under `src/denoise/fft-v3/`, including its subdirectories. In a change that spans multiple versions, apply them only to the FFT-v3 portion.

## Future algorithm direction

The current FFT approach has reached the point where further tuning is unlikely to yield substantial improvements. FFT-experimental (v3) will retire the FFT-based denoiser entirely and replace it with a new, FFT-free algorithm. Treat this as a breaking redesign and build the denoising pipeline from scratch. Evaluate the replacement against the quality goals, thresholds, and benchmarks below and the repository-wide baseline.

## Industry-leading noise suppression for home VR

FFT-v3 must deliver industry-leading noise suppression for home VR. Suppress computer fans, white noise, air purifiers, and other common household background noise, including fan noise from the VR headset itself, close to the microphone. Preserve the clarity, timbre, and dynamics of the original voice during ordinary speech. Keep the output clean and natural across speech levels and during pauses.

## High-fidelity whispers and quiet mouth sounds

You must treat soft speech, whispers, gentle and sustained exhalations, lip licking, and sucking sounds as intentional audio that users rely on for intimate interactions in VR. Preserve their quiet dynamics and fine detail. Keep suppressing the noise floor while these sounds are present, including when they overlap with fan noise. The result must sound like a clean, close-up ASMR recording, with the speaker quietly and clearly audible beside the listener's ear.

## Required quality thresholds

FFT-v3 must meet every applicable threshold below while satisfying both audio quality goals. The lower end of each attenuation range is the required minimum.

| Scenario | Required result |
| --- | ---: |
| Computer fan alone during pauses | 35–40 dB attenuation |
| Background noise overlapping foreground at −6 dB input SNR | 18–20 dB attenuation with one mic, 22–28 dB with two |
| Whisper loss in the mid band | ≤ 0.7 dB |
| Weak breath loss in the mid band | ≤ 2.5 dB |

## Current FFT implementation requirements

- You must validate two-microphone separation offline before changing the audio chain. Check microphone spacing, interchannel coherence, and gain differences. Where the channels provide usable separation, use both before mono mixing and estimate separate interchannel transfer responses for the mouth and the headset fan. Preserve the mouth response, steer a null toward the fan, and use interchannel coherence to estimate room noise. Preserve the existing EQ response and keep echo cancellation stable. Use the mono path when the channels are effectively identical.
- You must maintain long-term profiles for multiple noise states, including their spectra, variation, and harmonics. Update profiles only on high-confidence noise-only segments, freeze updates when exhalation is suspected, and keep profiles through digital silence for fast matching when input resumes. If fan speed is available, pass it from the host through a control port and keep file I/O off the real-time audio thread.
- You must use one foreground presence probability and one a priori SNR estimate per frequency bin. Estimate how much of the signal known noise explains. Use the unexplained component and the existing detectors as evidence for foreground presence. Replace maximum-of-gains protection with this unified decision. Use distinct temporal priors for speech, whispers, sustained exhalations, and mouth transients. Judge sustained exhalations by onset, spectral change, and noise memory without a fixed cutoff.
- You must remove deterministic noise such as motor harmonics, tonal whine, and mains hum before updating the residual noise spectrum and calculating gain. Consolidate motor harmonic tracking around one shared rotational-frequency estimate.
- You must evaluate multiframe Wiener filtering or MVDR using adjacent-frame correlation. Test long windows for harmonics and short windows for mouth transients. Benchmark both 50% and 75% overlap for audio quality and processing cost.
- You must keep the residual noise floor low and steady around whispers before deepening attenuation during pauses.
- If you experiment with a small neural model, you must keep it in a separate experimental mode and limit its outputs to foreground probabilities or a small set of filter coefficients. Its training data must label whispers, exhalations, lip licking, and sucking sounds as foreground.

## Evaluating changes

You must judge residual noise and the fidelity of the intended sound in the same clips. Evaluate noise alone, ordinary speech, and quiet foreground sounds in clean conditions and over background noise. Check transitions into and out of quiet sounds for lost detail or the noise floor coming back. Evaluate lip licking separately. Measure how strongly residual noise follows the whisper envelope. Keep speakers, rooms, and devices disjoint between tuning and held-out evaluation. Before claiming industry-leading performance, you must compare against pre-change FFT-v3, XiphRNN, and representative commercial systems in blind listening.

## Efficiency and benchmark requirements

Every FFT-v3 algorithm or tuning change must at least match pre-change FFT-v3 processing efficiency within the benchmark limits. In the current FFT implementation, use a real-input FFT and schedule pitch correlation and low-frequency scans on different hops. On the target headset, measure average, P99, and worst processing time per hop or equivalent processing unit.

For every FFT-v3 algorithm or tuning change, you must run the full benchmark suite on the candidate, pre-change FFT-v3, and the frozen `fft-v2-baseline` under the same conditions. Use pre-change FFT-v3 for regression decisions. Set a very small non-inferiority margin for each metric before running the benchmarks. Compute paired confidence intervals for differences between the candidate and pre-change FFT-v3 using the same clips or matched runs.

Accept the change only if it meets the required quality thresholds, at least one benchmark metric improves, and every metric's confidence interval rules out a regression beyond its non-inferiority margin.

> You may use real-world feedback to improve the algorithm. If you need data, you may use simulation, including parameterized spatial simulation for dual-microphone input.
