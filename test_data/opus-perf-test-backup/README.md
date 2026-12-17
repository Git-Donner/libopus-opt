# opus_perf_test 源码备份 · 2026-12-17

[下载完整 ZIP](./opus_perf_test-20261217.zip)

解压后进入 `opus_perf_test/`。包内保留了当日云端框架的全部 36 个源文件、配置及说明，包括 9 份当前配置和 16 份历史配置。恢复时请用目标机器的 libopus 静态库和对应的头文件重新执行 `make`。单独保存在服务器上的自定义配置、已生成的解码语料和测试结果需另行备份。

原始 README 中对比脚本的说明有几处已过时。当前 `scripts/compare.py` 支持用 `-o` 指定任意输出目录并自动创建，每次对比保留一个带时间戳的 TXT 日志。表格中的 `Speed Gain` 是处理速度提升百分比，`Interval` 是所有配对提升百分比的最小值和最大值。输出哈希不同会给出警告，已移除 `--allow-output-differences` 参数。运行 `python3 scripts/compare.py --help` 可查看当前选项。

在 ZIP 所在目录可用下列命令核对下载文件。

```sh
echo '3a8b9e81c347f0cf7fccf4cf21a24d2d79dd4d815f80b84aa6bec86db7eb94de  opus_perf_test-20261217.zip' | sha256sum -c -
```
