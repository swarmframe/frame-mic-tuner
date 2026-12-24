# FFT-Experimental Single-Microphone Noise Suppression

Select **FFT-Experimental** from the noise suppression menu in Advanced mode to try it. It uses the original FFT-v3 mode number 6, configuration value `fft-v3`, LADSPA label, and plugin filename. Existing FFT-v3 selections automatically use this implementation. Other modes, the default selection, dual-microphone mixing, EQ, and the echo cancellation pipeline retain their existing behavior.

**Known limitations.** Fan noise can cause the filter to suppress the start of a whisper, and low-frequency airflow noise can attenuate low-pitched speech. Some recordings also show increased distortion when ordinary speech is much louder than the background. Switch back to FFT-v2 if you encounter these issues. If the built-in microphone is recording, the switch takes effect when recording ends.

## Build and listen offline

Run the following commands from the repository root in the project's Linux ARM64 build environment.

```sh
b=build/fft-v3-check
cmake -S . -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=ON
cmake --build "$b"
ctest --test-dir "$b" --output-on-failure
"$b/fft-v3-wav" input.wav output.wav 20
```

For local WAV processing, you can also build the standalone tool with a C++17 compiler on macOS or Linux.

```sh
mkdir -p build/fft-v3-check
c++ -O3 -std=c++17 -Isrc -DFRAME_MIC_FFT_V3 \
  tests/denoise_wav.cpp src/denoise/fft-v3/spectral_denoiser.cpp \
  -o build/fft-v3-check/fft-v3-wav
```

The tool accepts 16-bit PCM WAV input and averages the channels of multichannel files. Choose a separate output path because the tool overwrites any file at that path. The output is mono at the original sample rate and aligned to account for the algorithm's actual latency. At 48 kHz, the window is 1024 samples, the hop is 512 samples, and latency is 1024 samples. The default strength is 20 dB. Set it to 0 dB for bypass.

## Processing pipeline

- The filter stores residual power spectra, variation, harmonics, one-frame phase increments for stable spectral lines, and low-frequency persistence for four noise states. It clears the profiles when the plugin is reactivated. After three seconds of digital silence, it skips the first potentially incomplete input window and compares the average power of the next two windows with all four profiles. New foreground sound can raise energy in some bands, so matching also checks spectral similarity, the number of bins that agree with the profile, and rotor-speed consistency.
- When no full profile exists, the filter provisionally stores its first spectrum if it meets the existing noise-only criteria, the spectrum is stable, and the number of quiet observations reaches half the usual count. A stable rotor speed and high motor confidence can reduce the count to a quarter. The provisional profile does not contribute to current noise learning. The filter verifies it again after silence and requires phase evidence if it contains harmonics. It discards the provisional profile if the match fails or the host reactivates the plugin. The provisional state ends when a full profile is established through normal learning.
- If a few low-frequency spectral lines weaken, the power coverage check can still pass when at least 85% of bins agree with the profile and the squared cosine similarity of the square-root power spectra is at least 0.82. The total power ratio must still be between 0.2 and 5.
- The comparison includes the power of the motor spectral lines already removed in the reference noise power. On resumption, the filter retains the rotor speed only if new evidence supports it and uses the new input to determine absolute phase. If the device does not match, the filter re-estimates from the current frame. The previous version applied a second attenuation to matched bins after computing the gain. This version uses the match to initialize the filter and incorporates onset evidence from the recovery period into the same foreground decision.
- In the first few frames after resumption, the fast envelope compensates for lag in the slow envelope when adjacent bands rise together. Gain decreases more slowly in speech-band bins where current power supports that adjustment, then returns to its usual rate. Each bin still produces a single gain.
- The filter processes mains hum, coherent motor tones, and whine before estimating residual noise. It predicts harmonic phase from the shared rotor speed and checks adjacent and more distant frames to verify stable components. It uses a real-input FFT with 50% overlap and staggers the scans. Very-low-frequency rumble is handled separately after synthesis.
- The filter computes gain for each bin from one foreground probability and one a priori SNR estimate. At onsets, it conditions Wiener shrinkage on foreground presence to reduce repeated attenuation of the same weak onset. Brief mouth transients freeze the estimates. The gain then moves from the previous value toward unity in proportion to the unexplained energy.
- The filter combines the risks associated with low frequencies, the rotor, and stable spectral lines into a single interpolation toward the noise floor. A new unstable spectral peak in the mid band relaxes the low-frequency constraint. The filter still tracks large increases in confirmed noise.
- For bins below 1600 Hz, the filter compares phase increments across three consecutive frames and estimates support for harmonics from amplitude consistency and nonstationary energy. At low frequencies, local unexplained power corrects bias from smoothing across neighboring bins and reduces redundant rotor attenuation. Sustained breath sounds reduce the weight of this correction. Mouth transients reset the phase history.
- At cold start, the filter estimates fluctuations from up to six band-energy windows of about 120 ms each. Fluctuations concentrated in the mid band, or broadband fluctuations accompanied by high-frequency changes, temporarily reduce confidence in the noise estimate and freeze updates to long-term noise profiles. The protection lifts as the background stabilizes. The filter handles recovery of known noise profiles separately from learning the background again.
- When phase across three frames agrees with vocal fold periodicity, the filter preserves more detail in harmonics attributable to speech. Gain reopens more slowly in bins between harmonics when there is no local onset or speech evidence. This keeps the background from rising across the spectrum as soon as a vowel begins.
- For a confirmed motor, the filter sums power below 135 Hz and compares it with the noise profile. A sustained low-frequency rise requires supporting background energy or a concurrent increase in adjacent bands above 1.4 kHz. Speech evidence limits the contribution of airflow, which tapers out over 105–185 Hz. The filter combines it with the risks from the rotor, low frequencies, and stable spectral lines in the same gain interpolation.
- The seven sets of frequency weights are each stored contiguously. Per-frame constants are read outside the bin loop to help the compiler vectorize it. Pitch correlation processes four lag values in parallel, accumulates each lag in the original time order, and processes any remaining lags individually. The real-time thread requires no additional allocations or file reads.

## Headset timing

First verify that the v2 source files match the frozen tag. Provide six raw recordings, each at least 7 seconds long, in mono 48 kHz little-endian float32 format. Use one file per scenario, named `perf-{fan,mouth_fan,voice_pops,voice_purifier,whisper_fan,white_noise}.raw`. Supply these recordings separately from the source checkout.

```sh
git diff --exit-code fft-v2-baseline -- 'src/denoise/fft-v2/*.cpp' 'src/denoise/fft-v2/*.h'
# Extract and build the original v3 separately so it can serve as an independent baseline.
b=build/fft-v3-check
mkdir -p "$b/baseline"
git archive fc7a9ee src/denoise/fft-v3 src/denoise/ladspa.h | tar -x -C "$b/baseline"
c++ -std=c++17 -O3 -DNDEBUG -fPIC -fvisibility=hidden -shared \
  "$b/baseline/src/denoise/fft-v3/ladspa_denoise.cpp" \
  "$b/baseline/src/denoise/fft-v3/spectral_denoiser.cpp" \
  -o "$b/baseline/frame-mic-fft-v3.so"
cd "$b"
./fft-v3-benchmark ./baseline/frame-mic-fft-v3.so ./frame-mic-fft-v2.so \
  ./frame-mic-fft-v3.so /path/to/fixtures > timing.csv
python3 ../../tests/fft_v3_timing.py < timing.csv > timing-ci.csv
```

Each scenario starts with 2 warm-up runs, followed by 15 measured runs in randomized, interleaved order. Each run resets the instance and measures complete 512-sample calls, skipping the first initialization hop. For each scenario, the analysis resamples paired measurements 10,000 times. A positive timing change relative to the original v3 indicates a slowdown. The upper bound of the 95% interval must stay within 3% for the mean, 5% for P99, 10% for the worst hop, and 3% for processing time per second of audio. The analysis script exits with 0 when timing passes, 1 when a metric fails, or 2 when the data is invalid. The candidate must also satisfy all audio quality requirements in [AGENTS.md](AGENTS.md).

If recordings are unavailable, you can run the motor-specific benchmark on its own. The tool generates two stress-test inputs in memory with overlapping low-pitched speech and a motor at either a constant or slowly drifting speed. This mode measures only processing time and reports it separately from the six-scenario benchmark. Full acceptance requires a report for every scenario.

```sh
./fft-v3-benchmark ./baseline/frame-mic-fft-v3.so ./frame-mic-fft-v2.so \
  ./frame-mic-fft-v3.so --rotor > rotor.csv
python3 ../../tests/fft_v3_timing.py --rotor < rotor.csv > rotor-ci.csv
```

## Real-time processing cost

The 50 and 60 Hz mains fundamental filters share the same input and maintain independent recursive states. One pass interleaves the calculations for both fundamentals and writes directly to their respective residual buffers. Each fundamental's power determines whether to run the filters for its higher harmonics. The time order for each spectral line and the subsequent subtraction order are preserved.

Hot loops for bin confidence, local noise estimation, and Wiener gain use floating-point minimum and maximum operations so ARM64 can generate vector clamping instructions. The host entry point still checks for non-finite values, and global fast-math remains disabled. The thresholds, sample window, latency, and gain formula are the same.

The sample-by-sample comparison with the pre-optimization version that already had shared rotor-speed tracking covered six regular scenarios and two motor scenarios. Each platform checked 2,686,976 output samples. All samples matched on macOS. In the Linux ARM64 container, the maximum absolute difference was 3.73 × 10⁻⁹, and the highest root-mean-square difference for any scenario was 8.56 × 10⁻¹¹.

## Shared rotor-speed tracking and repeated attenuation

Phase across three frames and the noise profiles can reduce repeated attenuation. When low-pitched speech overlaps motor and airflow noise, speech can interfere with the motor fundamental. After motor subtraction, low-pitched speech often dominates the residual spectrum and can drive confidence in the existing noise profile to zero. Previously, this could suppress speech along with nearby bins or let the background through.

`updateRotorLock` tracks three bins each for the motor fundamental and the second harmonic. It locks only when both spectral lines are stable and do not overlap. The second harmonic's phase error corrects the shared rotor-speed estimate. Digital silence or reactivation clears the absolute phase. Processing then adapts to the following conditions.

- When low-frequency residual energy is strongly concentrated, the filter blends the shared and existing local predictions according to confidence and performs one subtraction per bin. Attenuation from a removed motor spectral line no longer extends into nearby speech bins.
- A confirmed motor can continue to support the noise estimate, preventing gain from reopening across all bands when low-pitched speech masks the background. Detecting low-pitched speech narrows the frequency range of airflow processing.
- When the foreground ends, the filter releases foreground protection first. It resumes motor prediction after the bins have reacquired both spectral lines. If a rotor-speed change moves the lines out of their original range, the tracker reacquires them. Phase reversals and mouth transients immediately disable the shared prediction.

### Low-pitched speech and airflow

The original v3 comes from `fc7a9ee`, and the frozen v2 comes from `fft-v2-baseline` (`6123471`). Both baselines produced the same results in this round of audio quality comparisons. In the three motor-specific tables below, “Before shared tracking” refers to an earlier candidate that already included interharmonic gain control, airflow protection, and vectorization. The timing comparison uses a later build that already has shared tracking. The tests use a single microphone at 48 kHz, a strength of 20 dB, and an active-segment SNR of −6 dB. Values are clip medians in dB, except for counts and correlation coefficients.

The first retest covers motor frequencies of 141, 188, and 230 Hz and airflow low-pass cutoffs of 62 or 104 Hz, with 12 random seeds per combination. After three seconds of motor noise, airflow and foreground sound start together and last two seconds. The simulated foreground is either band-limited breath noise or a synthetic signal with six harmonics and a fundamental that varies within 109 ± 6 Hz. Passing both criteria requires at least 18 dB of full-band background projection attenuation and no more than 2.5 dB of absolute full-band foreground gain deviation. The 2.5 dB limit for low-pitched speech is an additional check in this benchmark.

| Simulation metric | Original v3 | Before shared tracking | This version |
|---|---:|---:|---:|
| Background attenuation during low-pitched speech | 10.34 | 10.55 | 23.61 |
| Low-pitched speech foreground loss | 4.29 | 3.16 | 1.01 |
| Low-pitched speech clips passing both criteria | 0/72 | 0/72 | 72/72 |
| Background attenuation during quiet breath | 13.61 | 27.23 | 27.44 |
| Quiet breath foreground loss | 2.37 | 0.40 | 0.39 |
| Quiet breath clips passing both criteria | 0/72 | 72/72 | 72/72 |

The analysis groups results by seed, takes the median of the paired differences within each group, and resamples 10,000 times. Relative to the build before shared tracking, background attenuation during low-pitched speech improved by 14.33 dB, with a 95% interval of [13.87, 14.86]. Foreground deviation decreased by 2.26 dB, with an interval of [2.14, 2.42]. These paired differences are distinct from the differences between the column medians.

A separate check measured foreground error energy and pause recovery at a motor frequency of 188 Hz with an 83 Hz cutoff and three seeds. On macOS, 650–970 ms after low-pitched speech ended, background RMS attenuation improved from 13.89–14.41 to 35.03–40.77 dB. The random number implementations on Linux ARM64 and macOS can differ. Both platforms ran the same threshold checks.

### Four additional motor speeds and independent random seeds

This test used motor frequencies of 128.7, 157.4, 206.3, and 249.7 Hz, with independent random phases. Simulated low-pitched speech used center frequencies of 94, 103, 117, and 125 Hz. The test cycled through airflow bandwidths and voice frequencies using 12 seeds held out from development. It also mixed each of 24 existing development-set foreground recordings with each of the four new motor sounds. For recorded clips, passing both criteria requires at least 18 dB of full-band background projection attenuation and absolute foreground gain deviation in the 140–9600 Hz band of no more than 0.7 dB for whispers or 2.5 dB for quiet breathing.

| Metric | Original v3 | Before shared tracking | This version |
|---|---:|---:|---:|
| Simulated low-pitched speech clips passing both criteria | 0/48 | 0/48 | 38/48 |
| Background attenuation during simulated low-pitched speech | 9.17 | 9.87 | 20.72 |
| Full-band SI-SDR of simulated low-pitched speech | −2.74 | −4.39 | 5.33 |
| Simulated quiet breath clips passing both criteria | 0/48 | 48/48 | 48/48 |
| Recorded ordinary speech clips meeting the background attenuation threshold | 0/20 | 0/20 | 18/20 |
| Mid-band SI-SDR of recorded ordinary speech | 4.41 | 0.02 | 9.33 |
| Recorded whisper clips passing both criteria | 0/24 | 16/24 | 22/24 |
| Recorded quiet breath clips passing both criteria | 0/8 | 2/8 | 6/8 |

The quiet breath recordings come from only two sources. Mid-band deviation fell from 1.84 to 1.14 dB, while full-band deviation increased from 3.32 to 7.85 dB. Low-frequency fidelity remains a problem. Whisper background attenuation fell from 22.93 to 22.19 dB. In this group, 10 simulated low-pitched speech clips still failed the criteria.

A band-by-band check of the two quiet breath reference recordings found that the first had 58.07% of its power below 20 Hz and 79.09% below 70 Hz, with its strongest spectral peak at 6.33 Hz. Across the four motor speeds, the median foreground projection gains were −12.86 dB full-band, −1.10 dB after an 80 Hz high-pass filter, and −0.76 dB in the mid band. The second recording had only 1.60% of its power below 70 Hz, with corresponding gains of −1.83, −1.70, and −1.59 dB. The high-pass filter was used only for diagnostics and applied equally to the input reference, background, and output. The full-band and original mid-band criteria still apply. This diagnostic leaves open which low frequencies are noise.

### Independent external recordings mixed with simulated motor noise

The test used six recordings of device background noise outside the development set and mixed each with three whisper and three breath sources. It then added motor harmonics and low-frequency airflow. The three speed conditions below share the same sources, so the rows are statistically dependent. Each row counts how many of 36 whisper and breath clips passed both criteria.

| Rotor-speed condition | Original v3 | Before shared tracking | This version |
|---|---:|---:|---:|
| Constant speed | 0 | 22 | 34 |
| Slow drift of ±0.33 Hz at 0.71 Hz | 0 | 24 | 36 |
| Sudden increase of 6 Hz at foreground onset | 3 | 26 | 27 |

At constant speed, quiet breath mid-band SI-SDR improved from 5.32 to 9.13 dB, and total residual attenuation improved from 11.40 to 15.44 dB. For whispers, background projection attenuation fell from 30.95 to 24.32 dB, while total mid-band residual attenuation rose from 17.19 to 17.50 dB. These metrics can move in different directions because background projection measures only the component aligned with the original noise signal. The smaller foreground deviation came at the cost of some noise attenuation. The improvement with a sudden speed change was small. These results come from offline mixes and still need verification while wearing the headset.

## Recorded audio and recovery after silence

| Development-set metric | Original v3 | This version |
|---|---:|---:|
| PC fan attenuation during pauses | 18.82 | 37.52 |
| Background attenuation during foreground overlap | 14.98 | 21.37 |
| Overlapping clips with at least 18 dB of background attenuation | 24/168 | 138/168 |
| Whisper mid-band deviation | 1.48 | 0.53 |
| Quiet breath mid-band deviation | 6.94 | 2.38 |
| Whisper clips passing both criteria | 4/42 | 26/42 |
| Quiet breath clips passing both criteria | 1/14 | 5/14 |
| Ordinary speech mid-band SI-SDR | 2.44 | 3.31 |
| Lip licking mid-band SI-SDR | 6.24 | 7.23 |
| Sucking sounds mid-band SI-SDR | 4.41 | 6.03 |
| Absolute correlation between whisper residual and envelope | 0.621 | 0.632 |
| Total whisper mid-band residual attenuation | 9.78 | 9.27 |
| Total quiet breath mid-band residual attenuation | 11.19 | 7.82 |

These regular metrics match the previous version. Without simulated motor noise, 9/18 external whisper clips and 7/18 external quiet breath clips passed. Median background attenuation during pauses in the external recordings was 19.66 dB. The additional room-reflection simulation passed 14/36. After observing 1.5 seconds of background and then four seconds of silence before background and foreground resumed together, 21/56 development-set clips and 3/36 external clips passed both criteria. Extending the initial observation to four seconds raised these counts to 26/56 and 10/36, respectively. Of 216 noise-only windows across six backgrounds, 150 reached 18 dB of attenuation 120–300 ms after resumption. Short-term noise memory beyond cases with overlapping low-frequency airflow, and total mid-band residual attenuation, still need improvement.

Other experiments reduced bin smoothing, narrowed frequency bands, adjusted Wiener shrinkage, and varied protection according to sustained power in neighboring bins. Disabling smoothing across adjacent bins reduced development-set whisper mid-band deviation from 0.53 to 0.42 dB. It also reduced background attenuation from 21.24 to 20.77 dB and lowered the number of clips passing both criteria from 26/42 to 22/42. The current filter uses smoothing across adjacent bins.

## Scenarios to check when trying the filter

- In the −6 dB mixes of real recordings, 13 of 42 whisper clips lost more than 3 dB in the first active 50 ms relative to the original version. A clip can pass overall and still lose part of its onset.
- A separate low-frequency test used 168 and 840 Hz spectral lines and started airflow before low-pitched speech. Median full-band foreground loss across 9 quiet low-pitched speech clips rose from 13.06 to 36.90 dB. This setup differs from the tests above, where airflow and foreground began together over motor noise.
- Mid-band SI-SDR for ordinary speech mixes at +6 dB fell from 12.59 to 10.94 dB.

## Engineering validation and release criteria

Compared with the previous version, results were identical for all 6,822 metrics on historical cases, 456 lip-licking metrics, 3,136 metrics across 16 new random seeds, 444 external-recording metrics, and 222 reflection-simulation metrics. Compared with the original v3, of the 2,049 metric groups in the historical evaluation, 688 improved, 128 passed the non-inferiority test, 770 could not rule out regressions beyond the limits, and 463 had insufficient samples. These categories overlap.

The Linux ARM64 container passed 11 CTest tests and 96 Python tests. macOS passed AddressSanitizer and UndefinedBehaviorSanitizer checks. The macOS and Linux ARM64 WAV tools processed the same 16 kHz recording. At 0 dB, bypass matched the original samples. At 20 dB, the two outputs differed by one quantization unit in only two samples.

Regular timing takes the median of 15 runs within each scenario, then the median across the six scenarios. Values are in microseconds per hop. The worst-hop summary and the maximum observed across all measurements are reported separately. Pass decisions use paired intervals for each scenario.

| Platform and implementation | Mean | P99 | Worst hop | Maximum observed |
|---|---:|---:|---:|---:|
| macOS wall clock, original v3 | 35.41 | 86.43 | 190.06 | 7429.58 |
| macOS wall clock, previous version | 30.78 | 81.80 | 121.63 | 6360.58 |
| macOS wall clock, this version | 27.92 | 71.50 | 106.60 | 30922.79 |
| Linux ARM64 container, LADSPA wall clock, original v3 | 51.92 | 108.17 | 168.94 | 7027.21 |
| Linux ARM64 container, LADSPA wall clock, this version | 22.60 | 39.84 | 49.85 | 6672.29 |
| Linux ARM64 container, LADSPA thread CPU, previous version | 44.23 | 91.69 | 128.88 | 752.21 |
| Linux ARM64 container, LADSPA thread CPU, this version | 22.17 | 39.65 | 55.73 | 1462.21 |

Regular Linux ARM64 wall-clock timing passed 23/24 comparisons with the original v3. For fan noise alone, the paired worst-hop change was −42.73%, with a 95% interval of [−76.12%, +74.91%]. The interval could not rule out a regression beyond the limit. In a separate comparison with the previous version, paired reductions in mean thread CPU time ranged from 39.16% to 53.43% across the six scenarios, and all 24 comparisons passed.

To investigate the uncertainty in fan timing, the follow-up used a different seed for run order and repeated all six scenarios for 60 runs each. All 24 comparisons passed under the original limits. The paired worst-hop change for fan noise alone was −62.09% [−79.88%, −50.37%]. The maximum observed across all candidate measurements in the follow-up was 9322.12 microseconds. The two runs are reported separately.

Compared with the original v3, the core algorithm on macOS passed 16/24 wall-clock comparisons and 23/24 thread CPU comparisons. The white-noise scenario included one wall-clock measurement of 30.92 ms, above the 10.67 ms budget for 512 samples at 48 kHz. The measurement was retained. The separate thread CPU measurements had a maximum of 109.25 microseconds. Because the measurements were taken separately, they cannot establish the cause of the long tail.

The motor scenarios were timed separately. Instrumentation on macOS confirmed that shared tracking was active with a confidence weight above 0.5 for 421 of 656 frames per run in both scenarios. In the Linux ARM64 container, paired changes in mean wall-clock time per hop relative to the original v3 were −51.62% [−58.18%, −44.71%] at constant speed and −45.91% [−55.74%, −37.16%] with slow drift. Wall-clock and thread CPU measurements each passed 8/8 comparisons. Relative to the previous version, motor-scenario thread CPU time fell by 42.77% and 47.60%, respectively, with 7/8 comparisons passing. The worst hop with a drifting motor still could not rule out a regression beyond the limit.

**Formal acceptance is still pending.** The target headset was unavailable, so on-device timing remains pending. Blind listening comparisons with XiphRNN and commercial systems are also pending. This version is available as an opt-in experimental filter.
