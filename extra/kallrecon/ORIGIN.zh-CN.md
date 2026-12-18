# ORIGIN — extra/kallrecon/ 的来源

[English](ORIGIN.md) | **简体中文**

移植自 **Dere3046/KallRecon**
<https://github.com/Dere3046/KallRecon> —— “在 ARM64 GKI 上重建 kallsyms，只依赖
`sprint_symbol`”。GPL-2.0 许可。

上游 `lib/` 对应到 `extra/kallrecon/`：

| 上游 | 此处 |
|---|---|
| `lib/*.c`、`lib/*.h`、`lib/anchor.S` | `extra/kallrecon/` |

未移植：`lib/raana/` —— KallRecon 的可选运行时辅助，这些模块所用的布局探测不需要它。

这些文件与上游 `lib/` 逐字节相同；已用 `core.c` 与 `discover.c` 的 blob 哈希验证。

由 `extra/cgrouplimits/`（pids/cpu）与 `extra/devtmpfs/` 使用，它们调用其
`kallrecon_klp()` 函数指针来解析厂商内核未导出的符号。
