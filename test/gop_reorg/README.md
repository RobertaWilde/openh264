# GOP 结构重组与参考完整性校验

剪辑 H.264 码流时，按片段（segment）重组时间线会改变帧的输出序号。帧头里的
参考关系仍然指向重组前的源帧序号，若直接拼接码流，参考帧可能被删除或落到引用
帧之后，解码器参考链错乱，表现为花屏。本模块在 OpenH264 中加入一层与码流解析
解耦的 GOP 重组引擎，负责：

- 按帧类型（IDR / 开放 GOP 的非 IDR I 帧 / 普通 I / P / B）与显式参考帧集
  划分 GOP 结构；
- 按编辑计划（有序片段区间或显式输出顺序）重组帧序列；
- 维护强制的「帧 - 类型 - 参考帧集 - 重组后参考」表，重组时用源序号到输出序号
  的映射逐边重映射；
- 对重组结果做参考完整性校验，输出逐条问题与 GOP 分段报告；
- 提供三种计划策略：严格按计划、参考闭包补全祖先、片段起点向最近锚点吸附。

## 代码位置

- 接口与数据结构：`codec/common/inc/gop_reorg.h`
  - C++ API：`openh264::gop::CGopReorganizer`、`SFrameDesc`、`SFrameRecord`、
    `SReorgReport`、`SGopInfo`、`SIntegrityIssue`
  - C ABI：`GopReorg_ReorganizeOrder`、`GopReorg_ReorganizeSegments`、
    `GopReorg_FreeResult`、`GopReorg_DumpTable`（符号已从 `libopenh264.so`
    导出，并列入 `openh264.def`）
- 实现：`codec/common/src/gop_reorg.cpp`，已加入 `codec/common/targets.mk`
  与 `codec/common/meson.build`，随 `libcommon` / `libopenh264` 构建。
- 官方 gtest 用例：`test/common/GopReorgTest.cpp`，已注册到
  `test/common/targets.mk` 与 `test/common/meson.build`，随 `codec_unittest`
  运行（`--gtest_filter=GopReorg.*`）。
- 零依赖断言套件与 C ABI 冒烟：本目录 `gop_reorg_check.cpp`、
  `gop_reorg_c_smoke.c`、`run_checks.sh`。

## 强制表结构

`SReorgReport.records` 就是重组表，每个输出帧一行，列含义：

| 字段 | 对应列 | 含义 |
| --- | --- | --- |
| `outFrame` | 帧 | 重组后输出解码顺序中的序号 |
| `srcFrame` | 帧（源） | 重组前源表序号，参考帧集使用同一套序号 |
| `type` | 类型 | `GOP_FRAME_IDR` / `GOP_FRAME_OPEN_I` / `GOP_FRAME_I` / `GOP_FRAME_P` / `GOP_FRAME_B` |
| `refSrc` | 参考帧集 | 该帧引用的源帧序号集合（原样保留） |
| `remappedRef` | 重组后参考 | 经 `srcToOut` 映射得到的输出序号；无法解析时为 `GOP_REORG_REF_INVALID (-1)` |
| `gopId` / `anchorOut` | GOP 归属 | 重组后 GOP 编号与锚点输出位置 |
| `issueFlags` | 校验位 | 本行命中的 `EGopIssueCode` 位掩码 |

重组的核心映射过程：

1. 为每个源帧建立 `srcToOut[src] = 首个输出位置`；
2. 对每行的每个源参考 `r`，写入 `remappedRef = srcToOut[r]`；
3. `r` 越界报 `REF_INDEX_OUT_OF_RANGE`；`r` 不在输出序列报
   `REF_FRAME_DISCARDED`；映射后的位置不早于引用帧报
   `REF_ORDER_VIOLATION`；
4. 再做 GOP 分段、跨边界引用分析和传递闭包根校验
   （`CHAIN_ROOT_MISSING`）。

IDR 是闭合锚点（引用集必须为空，跨 IDR 的引用按错误处理）；非 IDR I 帧标记
为开放 GOP 锚点，跨其边界的引用产生 `CROSS_OPEN_GOP_REF` 警告而不是直接
判死，因为开放 GOP 本来就允许链跨边界延续。

## 编辑策略

- `GOP_POLICY_STRICT`：严格使用给定计划，所有缺陷原样上报。剪辑器据此决定
  拒绝切点或提示用户。
- `GOP_POLICY_REFERENCE_CLOSURE`：对计划帧做传递参考闭包，把被遗漏的祖先
  帧按源解码顺序插入到对应连续片段之前。适用于“删掉了被引用帧 / 从 GOP
  中间下刀”的自动修复；结构上无法凭空补出越界描述的帧。
- `GOP_POLICY_SNAP_TO_ANCHOR`：把每个连续片段的起点向前扩展到最近的帧内
  锚点（IDR / OPEN_I / I）。注意吸附到开放 GOP 的非 IDR I 锚点并不会切断
  跨边界参考，校验仍会报告缺失的跨边界引用。

## 边界覆盖

`gop_reorg_check.cpp` 与 `GopReorgTest.cpp` 逐条覆盖题目要求的四个边界：

1. **首帧非关键帧**：从 GOP 内部 B 帧 `src2` 切 `[2,8)`，严格模式报
   `FIRST_FRAME_NOT_ANCHOR` 与参考 `0、1` 缺失；`SNAP_TO_ANCHOR` 回退到
   IDR `src0`，或 `REFERENCE_CLOSURE` 补回 `0、1` 后结果为 `GOP_REORG_OK`。
2. **参考帧被删除**：计划 `[0,2,3,4]` 删除 `src1`，`src2` 的重映射变为
   `-1`，并沿链传播 `CHAIN_ROOT_MISSING` 到 `src3、src4`；闭包策略重新
   加入 `src1` 后整条链重映射正确。另有“双参考删掉一个”和“参考序号越界”
   用例。
3. **开放 GOP**：构造 `IDR0 ... P3 | OPEN_I4, B5{3,4} ... IDR9`，其中
   `B5` 跨开放边界引用上一 GOP 的 `src3`。整段重组时该边产生
   `CROSS_OPEN_GOP_REF` 警告且 GOP 标记 `openGop/crossBoundaryRef`；从
   `[4,9)` 切在开放锚点上会丢掉 `src3` 并报 `REF_FRAME_DISCARDED`（花屏
   根因）；闭包修复后输出序为 `[0,1,3,4,5,6,7,8]`，`src5` 的参考集
   `{3,4}` 重映射为 `{2,3}`，警告保留作为结构标注。
4. **重组跨越 GOP 边界**：拼接 `[0,4)` 与 `[8,12)` 两个闭合 GOP，输出表
   中 `src9->out4`、`src10->{4,5}` 等重映射全部正确且零问题；交换两个
   完整 GOP 的顺序同样正确重映射；从 `[2,10)` 跨 GOP 中间下刀会被首帧与
   悬空引用检查捕获，闭包修复后通过。

## 性能门槛

`TestPerformance10k` / `GopReorg.PerformanceTenThousandFramesUnder500Ms`
构造 10000 帧、每 50 帧一个 IDR 的链（含 P/B 与双参考边），并按 100 帧
一段模拟 100 个剪辑片段。断言核心重组与校验耗时小于 500000 µs、墙钟耗时
小于 500 ms。本机（gcc 15，`-O2`）独立套件 5 次运行核心耗时约
0.34–0.76 ms（最佳 0.342 ms），仓库 `codec_unittest` 内约 0.8 ms，相对
门槛有三个数量级余量。算法为 O(n + e)，映射表为连续数组，热路径无逐帧堆
分配。

## 运行方式

```bash
# 零依赖：C++ 176 项断言 + C ABI 冒烟，含性能门槛
./test/gop_reorg/run_checks.sh

# 仓库 gtest 套件（需要仓库根目录存在 gtest/，可用 make gtest-bootstrap）
make codec_unittest
./codec_unittest --gtest_filter='GopReorg.*'

# 全量回归（本机已验证 673 tests passed, 0 failed）
./codec_unittest
```

`run_checks.sh` 会把开放 GOP 修复后的完整重组表打印到标准输出，并把
`GopReorg_DumpTable` 的 C ABI 输出写到 `/tmp/gop_reorg_c_smoke_dump.txt`。

## 与码流改写的关系

本模块产出的 `remappedRef` 是码流重写器需要的参考身份映射：后续若要实际
改写 H.264 码流，可由切片头解析得到 `SFrameDesc.refSrc`（帧类型、
`nal_unit_type`、`slice_type` 与参考列表），重组后按 `remappedRef` 修补
`ref_pic_list_modification` / 参考标记与 POC 相关字段，并在输出前再次
调用本模块的校验作为闸门。模块本身不解析 NAL、不改动压缩载荷，保持与
解码器内部结构解耦，可被剪辑工具、转码服务或测试直接复用。
