# TS Tools

`tst` 从本地 TS、M2TS、MMTS 录制中列轨并拆流。`ts2ass` 从这些录制中提取广播字幕，支持批量导出 ASS。两个命令共享 TS Tools 的传输读取器和输出文件管理。运行时无需 FFmpeg。

## 构建

需要 C++20、CMake 3.20+ 和 Git。首次配置会获取固定版本的 libaribcaption，TinyXML2 随源码提供。已有 libaribcaption 源码时，可以在配置时加 `-DFETCHCONTENT_SOURCE_DIR_ARIBCAPTION=/path/to/libaribcaption`。版本和许可见[依赖说明](third_party/README.md)。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel 4
```

默认构建生成 `tst`、`ts2ass`，Windows 下带 `.exe`。单配置生成器使用 `build/`，Visual Studio 等多配置生成器使用 `build/Release/`。

## 列轨和拆流

```sh
tst recording.ts
tst recording.ts v: picture.m2v a2: sound.aac
tst recording.m2ts --service 101 v1: picture.hevc
tst recording.mmts v: picture.h265 a: sound.aac
tst recording.mmts a:sound.loas
tst recording.ts --demux
```

默认选择首个节目，可用 `--service` 指定。绝对编号、`v:`、`a:`、`s:` 均从 1 开始，`v:` 等价于 `v1:`。列表给出每轨可用的输出后缀。手动拆流按输出文件后缀选择格式，后缀大小写不敏感。例如对 HEVC 轨请求 `.mp4` 时，会得到 `Unsupported conversion: HEVC -> .mp4. Supported extensions: .hevc .h265`。

多节目输入会列出发现的节目号。TS 轨道可显示 ISO 639 语言、MPEG-2 序列头中的画面尺寸和基础帧率，或 ADTS 头中的采样率与声道数。

| 输入轨道 | 可用输出后缀 |
| --- | --- |
| TS/M2TS MPEG-1 / MPEG-2 视频 | 分别为 `.m1v` / `.m2v` |
| TS/M2TS AVC | `.h264`、`.avc` |
| TS/M2TS HEVC，或广播 MMTS `hev1`（4 字节 NAL 长度、带内参数集） | `.hevc`、`.h265`，输出 Annex B |
| TS/M2TS MPEG 音频、ADTS AAC、类型 0x81 的 AC-3 | 分别为 `.mpa`、`.aac`、`.ac3` |
| TS/M2TS LOAS/LATM AAC | `.loas` 原载荷；支持的 AAC-LC 配置也可写为 `.aac`（ADTS） |
| 广播 MMTS `mp4a`，包含单节目、单层、单子帧的 LATM v0 AAC-LC | `.loas`、`.aac`（ADTS） |
| TS/M2TS ARIB B24、TTML、PGS | B24 写 `.b24`；TTML 写 `.bin`；PGS 段载荷写 `.pgs` |
| MMTS `stpp` | `.bin`，依次写完整原始字幕样本（含广播样本头） |

`--demux` 在输入目录中生成 `文件主名.绝对轨号.后缀`，选择首条视频和全部支持的音频、字幕。未知轨道会显示在列表中。缺少可写单元时，显式选择会报错，自动选择会点名跳过空轨。成功写出会替换同名目标。退出码 1 表示请求失败，2 表示已完成提取流程并有读取或写出警告。截断的录制即使留下可用文件也可能返回 2。

音频拆流保留原始帧时序，按所选后缀写出封装。输出文件名采用用户指定的名称或上述自动命名规则。

连续 TS/M2TS 录制若从两次节目表之间切入，拆流会按开头 2 MiB 内第一张有效 PMT 的音视频映射，读取它之前已经完整开始的 PES。此前若观察到失步或节目归属变化，则从节目表建立后开始。完全没有信令的切换仍可能无法辨认。

## 广播录制检查

`tst recording.ts --analyze-delay` 分析所选节目中的 ADTS AAC-LC 音轨。`--video 1 --audio 2` 用绝对轨号指定参考对。程序在开头 16 MiB 寻找完整音频帧，以首个有配置的 MPEG-2 I 图像或 HEVC 随机访问图像及其前导显示图像中最早的 PTS 为视频起点。结果显示两处 PES 的时间与文件偏移。缺少依据或格式尚未支持时返回 3。

`tst recording.ts --check` 扫描全部 PID，可与列轨或拆流一起使用。报告给出异常类别、物理字节偏移、PID 和总次数。TS/M2TS 包失步、TEI、适配字段长度或连续计数错误返回 2；合法重复、显式中断和文件切边单独计数。控制台每类最多显示前 12 个位置。

检查还验证各节目 PAT/PMT 的 CRC、长度，以及已识别媒体 PES 的头部和声明长度。文件末尾未结束的单元作为切边记录。

对广播 MMTS，`--check` 按流、packet ID 检查 MMTP 序号，并检查定时 MFU 的分片标识和偏移。缺包、乱序与重复分别计数，也覆盖未选择的音视频资产。

## 字幕导出

```sh
ts2ass recording.ts
ts2ass -f -k recording.mmts -o episode.ass
ts2ass recording.m2ts --list
ts2ass --service 101 --pid 0x130 recording.ts --trace timing.csv
ts2ass episode01.ts episode02.m2ts episode03.mmts
```

默认每个输入生成一份 `.kingyubi.ass`。`-f` 保留格式，`-k` 保留 TTML 文档时间。批量逐文件执行，单个失败会继续处理后续文件。`-o` 和 `--trace` 仅接受单输入。所有原有选项见 `ts2ass --help`。
