# RNNoise 上游基线

本目录内的源码来自 Xiph 官方 RNNoise 仓库，固定在提交：

```text
70f1d256acd4b34a572f999a05c87bf00b67730d
```

该快照晚于 `v0.2`，包含 32 频带网络、`bb18d2f` 的瞬态噪声增益衰减修复，以及后续官方模型更新。Echoless 只内置运行时所需的最小源码集合，不包含训练工具和示例程序。

模型来自该提交 `model_version` 指向的官方 Xiph 模型包：

```text
model version: 0a8755f8e2d834eff6a54714ecc7d75f9932e845df35f8b59bc52a7cfe6e8b37
上游完整权重 SHA-256: 1b99898350e75656c77d068162fea402afe51eff15dc751989b1e9f53b98bf91
内置 INT8 权重包 SHA-256: 1ad07b428be34c74d9678d05b3c387b73ccf0e6203a1a5f9ce58689b30b303c8
```

上游完整权重由官方 `src/write_weights.c` 使用该模型包的 `src/rnnoise_data.c` 生成。内置的 `weights_blob.bin` 删除了已有同名 `_weights_int8` 对应项的 7 个 `_weights_float` 记录。其余记录按原顺序保留，包括仅提供浮点权重的首层和输出层、偏置及量化比例。源码和模型在构建时嵌入 LADSPA 插件，运行时不下载模型，也不依赖外部 RNNoise 动态库。

Echoless 对该快照保留一处生命周期修补：`rnnoise_model_from_buffer()` 会把
`RNNModel.file` 显式初始化为 `NULL`。上游函数没有初始化该字段，而
`rnnoise_model_free()` 会读取它并在非空时调用 `fclose()`；未初始化值会在部分 Linux
分配布局下导致析构崩溃。该修补不改变模型或音频处理行为。

上游地址：<https://github.com/xiph/rnnoise>

许可见同目录 `COPYING`（BSD-3-Clause）。

Frame Mic Tuner 从 Echoless 提交 `0b7a77cf152af0b545cdeb16849ec812c2511418` 取用该快照。
模型初始化路径补充了内存分配失败处理。推理使用上游实现与上游提供的 INT8 权重。
