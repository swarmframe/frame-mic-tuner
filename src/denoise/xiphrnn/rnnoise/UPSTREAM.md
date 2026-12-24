# RNNoise Upstream Baseline

The source code in this directory comes from the official Xiph RNNoise repository and is pinned to the following commit.

```text
70f1d256acd4b34a572f999a05c87bf00b67730d
```

This snapshot postdates `v0.2` and includes the 32-band network, the transient noise gain attenuation fix from `bb18d2f`, and subsequent official model updates. Echoless bundles only the source code needed at runtime. Training tools and examples are outside that subset.

The model comes from the official Xiph model package identified by `model_version` at that commit.

```text
model version: 0a8755f8e2d834eff6a54714ecc7d75f9932e845df35f8b59bc52a7cfe6e8b37
Full upstream weights SHA-256: 1b99898350e75656c77d068162fea402afe51eff15dc751989b1e9f53b98bf91
Bundled INT8 weights SHA-256: 1ad07b428be34c74d9678d05b3c387b73ccf0e6203a1a5f9ce58689b30b303c8
```

The upstream `src/write_weights.c` tool generates the full weights from the model package's `src/rnnoise_data.c`. The bundled `weights_blob.bin` omits seven `_weights_float` records that have corresponding `_weights_int8` records with the same base names. The remaining records retain their original order, including the float-only weights for the first and output layers, biases, and quantization scales. The build embeds the source and model in the LADSPA plugin. The plugin runs without a model download or an external RNNoise shared library.

Echoless retains one model lifecycle fix in this snapshot. `rnnoise_model_from_buffer()` explicitly initializes `RNNModel.file` to `NULL`. The upstream function leaves the field uninitialized. `rnnoise_model_free()` reads the field and calls `fclose()` if it is non-null, so an uninitialized value can cause a crash during cleanup under some Linux memory allocation layouts. The fix is limited to model lifecycle handling.

[Xiph RNNoise upstream repository](https://github.com/xiph/rnnoise)

The code is licensed under BSD-3-Clause. [COPYING](COPYING)

Frame Mic Tuner took this snapshot from Echoless commit `0b7a77cf152af0b545cdeb16849ec812c2511418`. Model initialization handles memory allocation failures. Inference uses the upstream implementation and the INT8 weights supplied by upstream.
