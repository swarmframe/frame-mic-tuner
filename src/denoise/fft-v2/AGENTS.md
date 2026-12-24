# FFT-v2 denoising requirements

Every FFT-v2 algorithm or tuning change must satisfy both audio quality goals below. Evaluate the goals together and fix regressions in either one before accepting a change.

## Scope

These requirements apply only when modifying FFT-v2 code under `src/denoise/fft-v2/`, including its subdirectories. In a change that spans multiple versions, apply them only to the FFT-v2 portion.

## Industry-leading noise suppression for home VR

Aim for the best noise suppression available for home VR. Suppress computer fans, white noise, air purifiers, and other common household background noise, including fan noise from the VR headset itself, close to the microphone. Preserve the clarity, timbre, and dynamics of the original voice during ordinary speech. Keep the output clean and natural across speech levels and during pauses.

## High-fidelity whispers and quiet mouth sounds

Treat soft speech, whispers, gentle exhalations, lip licking, and sucking sounds as intentional audio that users rely on for intimate interactions in VR. Preserve their quiet dynamics and fine detail. Keep suppressing the noise floor while these sounds are present, including when they overlap with fan noise. The result should sound like a clean, close-up ASMR recording, with the speaker quietly and clearly audible beside the listener's ear.

## Evaluating changes

Compare proposed changes with the current FFT-v2 baseline on representative home VR audio. Listen to noise alone, ordinary speech, and the quiet sounds above in clean conditions and over background noise. Check transitions into and out of quiet sounds for lost detail or the noise floor coming back. Judge both residual noise and the fidelity of the intended sound in the same clips.

Explore heuristics, dynamic adaptation, and continual learning where they can improve both goals. Consider designs that learn from the changing input, continually recalibrate, and refine their priors over time. Explore beyond the current FFT-v2 design and pursue substantial gains. Aim for at least tenfold improvement where a meaningful metric can capture it, while continuing to verify both noise suppression and sound fidelity.

## Efficiency and benchmark requirements

Improve processing efficiency whenever possible. Every FFT-v2 change must at least match the previous FFT-v2 version's processing efficiency.

For every FFT-v2 change, run the full benchmark suite against both the proposed change and the previous FFT-v2 version under the same conditions. Accept the change only if at least one benchmark metric improves and every other metric matches or improves on the previous version.
