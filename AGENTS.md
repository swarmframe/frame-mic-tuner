# Noise Suppression Guidelines

- The `fft-legacy` algorithm is frozen. Change it only at the user's explicit request.
- References to the `fft` algorithm without a version mean `fft-v2`.
- `fft-v2` is the current focus of noise suppression algorithm development. `fft-v3` is experimental and a lower priority for future development. By default, target `fft-v2` for noise suppression algorithm improvements unless the user explicitly mentions `fft-v3`.
- When improving either algorithm, follow the `AGENTS.md` in its own directory. The [fft-v2 guidelines](src/denoise/fft-v2/AGENTS.md) apply to `fft-v2`, and the [fft-v3 guidelines](src/denoise/fft-v3/AGENTS.md) apply to `fft-v3`.

# Audio Pipeline Guidelines

- When reviewing or modifying any audio pipeline code, use [resources/noise-suppression-spec.md](resources/noise-suppression-spec.md) as the authoritative specification and baseline for the review or change.
