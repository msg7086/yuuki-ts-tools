# Nothing to read here.

# No support from author.

# Take your best guess and use it at your own risk.

-----

# TS Tools

`tst` 从本地 TS、M2TS、MMTS 录制和 Blu-ray 播放列表中列轨并拆流。`ts2ass` 从广播录制中提取字幕，支持批量导出 ASS。两个命令共享 TS Tools 的传输读取器和输出文件管理。运行时无需 FFmpeg。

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
tst recording.ts --scan
tst recording.ts v: picture.m2v a2: sound.aac
tst recording.m2ts --service 101 v1: picture.hevc
tst recording.mmts v: picture.h265 a: sound.aac
tst recording.mmts a:sound.loas
tst recording.ts --demux
```

默认选择首个节目，可用 `--service` 指定。绝对编号、`v:`、`a:`、`s:` 均从 1 开始，`v:` 等价于 `v1:`。列表给出每轨可用的输出后缀。手动拆流按输出文件后缀选择格式，后缀大小写不敏感。例如对 HEVC 轨请求 `.mp4` 时，会得到 `Unsupported conversion: HEVC -> .mp4. Supported extensions: .hevc .h265`。

直接运行 `tst recording.ts` 或指定 `--list` 会快速列轨。TS、M2TS、MMTS 和连续 TS/M2TS 分卷共用 **16 MiB 或 1 秒**的探测预算，先到者为准。取得节目表和可探测的音视频参数后可提前结束，每次处理完一个 1 MiB 读取块就检查是否继续。耗时包含读取和解析，单次同步读取可能超过 1 秒。输出会给出实际读取的字节数。表中已经声明但尚未读到载荷的 AAC 也会列出，采样率和声道显示为未知。

`tst recording.ts --scan` 读取整个录制，列出中途出现的轨道和每条 AAC 音轨的配置变化。TS、M2TS 和 MMTS 都会报告每段首帧在源流中的显示时间戳（PTS），单位为微秒。无法定位时显示 `source PTS unknown`。拆流会自行发现晚出现的轨道。只需检查损坏时使用 `--check`。

快速列轨、`--scan` 和拆流都按发现顺序分配轨号。同一张节目表中新公布的轨道按表内顺序编号，后发现的轨道追加到末尾。先发现的音轨始终可用 `a1:` 选取，即使后来的音轨 packet ID 更小。旧版按 packet ID 对 MMTS 轨道重新排序，使用旧版数字或类型编号的脚本，升级时请核对一次列表。

多节目输入会列出探测范围内发现的节目号。TS 轨道可显示 ISO 639 语言、MPEG-2 序列头中的画面尺寸和基础帧率，或 AAC 头中已识别的采样率和声道配置。

TS/M2TS 的 AVC、HEVC 和 MMTS 的 `hev1` 轨道可从首个可解析的序列参数集（SPS）取得裁剪后的画面尺寸。HEVC 场序列显示单场尺寸并标注 `per field`。快速列轨只使用已读数据中的参数集，尺寸未知时可用 `--scan` 查找后续参数集。

AVC 在时序固定且无逐图像结构信令时显示标称帧率。HEVC 读取帧序列最高时间子层的固定图像间隔。如果还有逐图像时序信令，程序会核对紧随参数集的首幅图像，并在普通帧的结果中标注 `first picture`。缺少依据或遇到重复显示时，帧率显示为 `frame rate unknown`。

| 输入轨道 | 可用输出后缀 |
| --- | --- |
| TS/M2TS MPEG-1 / MPEG-2 视频 | 分别为 `.m1v` / `.m2v` |
| TS/M2TS AVC | `.h264`、`.avc` |
| Blu-ray VC-1（直接打开 HDMV 片段或播放列表） | `.vc1`，保留原始视频码流 |
| Blu-ray TrueHD（含兼容 AC-3） | 同一轨指定 `.thd` 或 `.truehd` 提取无损音频，指定 `.ac3` 提取兼容音频。自动拆流分别写出两者 |
| Blu-ray DTS / DTS-HD / Dolby Digital Plus | 片段和播放列表均支持原样输出 `.dts` / `.dtshd` / `.eac3` |
| Blu-ray LPCM（HDMV 片段或播放列表） | `.wav`，支持 16/24-bit、48/96/192 kHz；按 WAVE 声道顺序写出，超过 RIFF 大小上限时使用 RF64 |
| TS/M2TS HEVC，或广播 MMTS `hev1`（4 字节 NAL 长度、带内参数集） | `.hevc`、`.h265`，输出 Annex B |
| TS/M2TS MPEG 音频、ADTS AAC、类型 0x81 的 AC-3 | 分别为 `.mpa`、`.aac`、`.ac3` |
| TS/M2TS LOAS/LATM AAC | `.loas` 原载荷；支持的 AAC-LC 配置也可写为 `.aac`（ADTS） |
| 广播 MMTS `mp4a`，包含单节目、单层、单子帧的 LATM v0 AAC-LC | `.loas`、`.aac`（ADTS） |
| TS/M2TS ARIB B24、TTML、PGS | B24 写 `.b24`；TTML 写 `.bin`；PGS 段载荷写 `.pgs` |
| MMTS `stpp` | `.bin`，依次写完整原始字幕样本（含广播样本头） |

`--demux` 在输入目录中生成 `文件主名.绝对轨号.后缀`，选择首条视频和全部支持的音频、字幕。未知轨道会显示在列表中。缺少可写单元时，显式选择会报错，自动选择会点名跳过空轨。成功写出会替换同名目标。退出码 1 表示请求失败，2 表示已完成提取流程并有读取或写出警告。截断的录制即使留下可用文件也可能返回 2。

从 TS、M2TS 或 MMTS 拆出 AAC 时，`tst` 默认按每条轨道实际出现的配置变化分段，手选轨道和 `--demux` 都适用。以下命令分别演示默认分段和整轨导出。

```sh
tst recording.m2ts a1: main.loas a2: sub.loas
tst recording.m2ts a1: whole.loas --no-split-on-config-change
```

第一条命令中，若主音轨依次为立体声、5.1、22.2，会写出 `main.part01.loas`、`main.part02.loas`、`main.part03.loas`。若副音轨始终是立体声，即使它在节目中途才出现，也只写 `sub.loas`。配置切回先前的值也会新开一段。第二条命令将主音轨写进一个文件。22.2 声道可用 `.loas` 保留，显式要求 `.aac` 时会报告 ADTS 无法表示该配置。

分段依据 ADTS 帧头或受支持的 LATM 配置中的 profile、采样率和声道配置等字段。码率波动不会切段。若声道布局只在 PCE 等未解析的信令中给出，程序会提示检测范围。原样导出 LOAS 时，若录制开头缺少 LATM 配置，开头的完整帧会保存在标记为配置未知的段中。拆流报告包含每段的 AAC 配置和首帧源 PTS。

广播 MMTS 的 `mp4a` 轨道使用节目表中该音轨的 MPU 呈现时间，以及扩展时间戳描述符给出的帧间隔。如果录制从 MPU 中途开始，且后续存在可定位的时间戳，程序可以按连续 AAC 帧的采样数回推段首时间。遇到丢包、分片不完整或无法确定帧时长时会中断推算。源 PTS 使用录制的时钟；音视频相对延迟的适用范围见下方 `--analyze-delay` 说明。

对于 TS/M2TS 中的 MPEG-2 或 HEVC 视频与 ADTS AAC-LC 音轨，拆流默认补偿起始延迟。负值按最近的完整 AAC 帧裁剪，正值按同一粒度重复首个完整 AAC 帧。程序显示计划编辑的帧数与剩余偏移。延迟补偿只在轨道开头执行一次。如果要裁掉的一段内 AAC 帧时长发生变化，程序会报错。其他编码组合继续按原始时序导出，并提示该组合尚未支持补偿。

`tst recording.ts a: output.aac --keep-delay` 保留完整 AAC 帧，按实际未补偿偏移生成 `output -120ms.aac`、`output +80ms.aac` 或 `output 0ms.aac`。分段时每个文件单独标记起点，例如 `output.part02 +3584ms.aac` 表示该段应在参考视频起点后 3.584 秒开始播放。该开关作用于全部音频输出，也适用于 `--demux`。多条视频可用 `--video N` 指定参考。受支持组合缺少起点依据时，或所请求的延迟标记无法计算时，返回 3 并保留已有输出。

连续 TS/M2TS 录制若从两次节目表之间切入，拆流会按开头 2 MiB 内第一张有效 PMT 的音视频映射，读取它之前已经完整开始的 PES。此前若观察到失步或节目归属变化，则从节目表建立后开始。完全没有信令的切换仍可能无法辨认。

## 连续录制分卷

```sh
tst "part1.ts+part2.ts" --check
tst "part1.m2ts+part2.m2ts" v: video.hevc a: sound.aac
tst "recording+01.ts" + "recording+02.ts" --analyze-delay
```

按录制顺序给出同一条 TS 或 M2TS 的分卷。列轨、检查、延迟分析和拆流共用连续的输入字节位置。分卷可切在包或音视频帧中间，音频起始延迟只处理一次。`--check` 同时显示逻辑偏移、所在文件及文件内偏移。`--demux` 用首卷的目录和主名生成输出。

带 `+` 的参数优先作为已存在的完整路径；文件名本身含 `+` 时，可像第三例一样用单独的 `+` 参数隔开各卷。成员路径各自相对于当前目录解析。输入应来自同一连续录制，程序会报告可识别的节目或传输格式变化，时间线缺口按原录制保留。

## 合并裸音频

```sh
tst "part1.aac+part2.aac" joined.aac
```

AC-3、16 位大端或小端封装的 DTS 核心、带 LOAS 同步头的单节目单层 AAC-LC 也可以用相同语法合并，后缀分别为 `.ac3`、`.dts`、`.loas`。每帧检查长度和配置，DTS 的字节序须一致，LOAS 必须有初始配置。

以一个 `.aac` 输出路径合并 ADTS 裸流。可以合并多个完整 AAC 文件，也可以还原切在 ADTS 帧头或载荷内部的连续分卷。程序逐帧读取，要求 MPEG 版本、profile、采样率和声道配置一致。支持显式声道配置、每帧一个 raw data block，原样保留帧头、已有 CRC 和音频载荷。输出沿用输入帧顺序和时长。

裸 AAC 合并始终要求配置一致。将 LOAS 写作 ADTS、未知封装、配置不兼容或帧截断时会报告错误，并保留已有目标文件。输出后缀为 `.aac`，大小写均可。

## Blu-ray 播放列表和章节

```sh
tst Movie/BDMV
tst Movie/BDMV "1)"
tst Movie/BDMV/PLAYLIST/00800.mpls 1: chapters.txt
tst Movie/BDMV "1)" v: movie.hevc a: soundtrack.dtshd s: subtitles.sup
tst Movie/BDMV "1)" a: lossless.thd a: compatibility.ac3
tst Movie/BDMV "1)" --demux
```

播放列表列轨会在首个片段的快速探测预算内读取编码头。LPCM、AC-3、DTS、DTS-HD、TrueHD 和 Dolby Digital Plus 可显示已解析的采样率和声道数；LPCM 与 DTS 系列也可显示头中声明的位深。

光盘根目录和 `BDMV` 目录都可用于列标题。每个播放列表单独列出，先按时长降序，再按文件名排序。同一部电影的不同剪辑或语言版本各自保留。可以用带括号的标题号或直接用 MPLS 文件选择。列表显示播放顺序、片段编号、IN/OUT、STC 和连接类型；轨号按播放列表中第一段的主轨道表排列。

多角度标题默认走角度 1，可用 `--angle N` 选择。普通播放项沿用公共片段。主轨按组、槽位、编码和语言匹配，PID 可随片段变化；同轨的编码属性变化或中途缺席会按连续区间输出 .part01、.part02 等文件。槽位改用另一编码或语言时会列为单独的可选轨道。

有章节时，绝对轨号 `1:` 用于导出 OGM 章节文本。章节时间从所选标题的开头计算，取整到毫秒。只使用入口标记，合并重合的入口；有多个章节且最后一个入口距离片尾不足一秒时，将它视为跳至片尾的标记。

播放列表拆流需要同一 BDMV 下的 `CLIPINF` 和 `STREAM`。程序按每个 PlayItem 的 STN 槽位、编码属性、语言和 PID 选择轨道，用 CLPI 核对文件长度与时钟范围。完整片段支持常见的 MPEG-2、AVC、HEVC、AC-3 和 PGS 段载荷；Blu-ray DTS 写入 `.dts`，DTS-HD 保留核心与扩展写入 `.dtshd`。自动拆流把章节和媒体写到**当前目录**，文件名为 `播放列表编号.绝对轨号.后缀`。

带子路径的播放列表只列出和提取主播放路径上的主视频、主音频和主字幕。轨号按保留轨道的顺序排列。互动菜单、画中画、次要音视频及 UHD 增强层不进入拆流列表。章节沿用主时间线。完整性检查覆盖主路径所引用的物理片段。

播放列表的 PGS 字幕默认写为 `.sup`，直接打开 HDMV 片段时也可指定 `.sup`，时间戳沿用片段自身的 90 kHz 时钟。播放列表中各段的显示与解码时间换算到同一标题时间线，早于标题开头的时间取零。也可指定 `.pgs` 输出原始段载荷。

TrueHD 和兼容 AC-3 按 PES 扩展流标识原样分开。完整播放项可直接拆流。剪辑和无缝连接会分别核对两条子流的帧时钟；独立 TrueHD 起点须带 major sync，同一片段首尾相接时可延续解码状态。

LPCM 的片段内剪辑按采样点执行。一个 WAV 文件中的采样率、位深和声道布局必须一致。

单段音频保留原始音帧。无缝连接的 AC-3 和带 48 kHz 核心的 DTS / DTS-HD 根据标题时间线处理接缝处重叠的帧。广播 AAC 延迟选项限于单文件录制。

`tst Movie/BDMV "1)" --check` 检查主路径引用的 M2TS。完整播放项检查整个所选 STC；内部剪辑用主视频的 CLPI 索引向前和向后取随机访问点，报告实际覆盖的物理字节区间。静帧菜单也按其实际引用的片段字节检查。窗口内所有 PID 都参与检查。不同窗口分别检查，相同片段的相同窗口只扫描一次。

片段内剪辑按 45 kHz 的 IN（含）和 OUT（不含）选择带时间戳的 PES。内部视频 IN 需要携带参数集的 AVC/HEVC IDR 、闭合 GOP 的 MPEG-2 I 帧或带序列头与入口头的 VC-1 I 帧，跨 OUT 的重排会报错。内部音频剪辑支持每个 PES 一个 AC-3/DTS 帧或 DTS-HD 核心/扩展帧。内部字幕剪辑、静帧播放会报告不支持。可直接查看这些列表的元数据。

## 音频延迟分析

`tst recording.ts --analyze-delay` 分析所选节目中的 ADTS AAC-LC 音轨。`--video 1 --audio 2` 用绝对轨号指定参考对。程序在开头 16 MiB 寻找完整音频帧，以首个有配置的 MPEG-2 I 图像或 HEVC 随机访问图像及其前导显示图像中最早的 PTS 为视频起点。结果显示两处 PES 的时间与文件偏移。缺少依据或格式尚未支持时返回 3。

广播 MMTS 的 `hev1` 视频与 `mp4a` AAC-LC 支持 `--analyze-delay` 和 `--keep-delay`。程序从 MPU 时间戳和逐图像描述符还原显示时间，跳过随机访问时应丢弃的 RASL 图像，并计入可显示的 RADL 图像。音频起点取拆流时第一个带有效配置的完整帧。普通 MMTS 拆流保留原始音频帧；例如 `tst recording.mmts a: main.loas --keep-delay` 会给文件名加上实测延迟。视频时钟、帧序或后续分段的时间依据不足时，延迟标记会报错。

TS/M2TS 的 HEVC 延迟处理目前限于 SPS 声明单一时间子层的码流。多时间子层的广播录制可能出现视频参考与 eac3to 结果相差数百毫秒的情况，程序会报告依据不足。开放 GOP 切头时，不同 AviSynth source 也可能选择不同的显示起点，即使拆出的 AAC 与 eac3to 对齐也会产生同步差异。

## 广播录制检查

`tst recording.ts --check` 扫描全部 PID，可与列轨或拆流一起使用。报告给出异常类别、物理字节偏移、PID 和总次数。TS/M2TS 包失步、TEI、适配字段长度或连续计数错误返回 2；合法重复、显式中断和文件切边单独计数。控制台每类最多显示前 12 个位置。

检查还验证各节目 PAT/PMT 的 CRC、长度，以及已识别媒体 PES 的头部和声明长度。文件末尾未结束的单元作为切边记录。

交互终端以红色标出错误及非零错误数，黄色标出 `warning:`。正常切边与显式中断使用默认颜色。标准输出和标准错误分别判断，重定向到文件或管道时写纯文本。设置 `NO_COLOR=1` 可关闭颜色。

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
