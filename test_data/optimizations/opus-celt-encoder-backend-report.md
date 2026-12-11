# libopus CELT 编码端后端优化报告

本文以此前的 CELT 联合优化版为底本，说明叠加在其上的四处改动。改动都位于 `celt/celt_encoder.c`。代码附录保留完整的受影响函数、它们新增的辅助函数，以及编码入口中更新峰值的完整代码段。高通与反向掩蔽同属一个函数，因此在附录中连续呈现。 [联合优化版源码包](https://raw.githubusercontent.com/Git-Donner/libopus-opt/13161f973c59ed4762e65b77a1c8c0641b8682c7/test_data/optimizations/opus-celt-integrated-optimizations.zip) · [优化后的完整 celt_encoder.c](https://raw.githubusercontent.com/Git-Donner/libopus-opt/3381d93cc94f82170ad36780defcc8cfeed3cab0/test_data/optimizations/opus-celt-encoder-backend/files/celt/celt_encoder.c)

## 1. 先看这四处改动在哪里

`celt_encode_with_ec()` 接收一帧 PCM，以一连串处理步骤做出编码决策。下面的图只展开受改动影响的部分。PCM 是按采样时刻记录的音频幅度。对于 48 kHz、20 ms 的帧，每个声道有 `48000 × 0.020 = 960` 个当前采样点。CELT 的瞬态分析还会使用重叠区里的 120 个点，因此每个声道在这一步会处理 1,080 个点。

```mermaid
flowchart TD
    A["一帧 PCM"] --> B["扫描峰值并判定静音"]
    B --> C["预加重和重叠区准备"]
    C --> D["瞬态分析"]
    D --> D1["高通滤波和正向掩蔽"]
    D1 --> D2["反向掩蔽和查表"]
    D2 --> E["音调预滤波"]
    E --> E1["统计滤波前后的绝对值和"]
    E1 --> F["变换与后续编码"]
```

| 优化点 | 做了什么 | 所在位置 |
| --- | --- | --- |
| 1. 高通和正向掩蔽融合 | 每次高通两个点，立即用它们求能量，只写入一个掩蔽值 | `transient_analysis()`、`transient_highpass()`、`transient_float_passes()` |
| 2. 反向掩蔽按需写回 | 反向计算仍经过每个位置，只写回查表及断言会访问的位置 | `transient_float_passes()`、`transient_backward_mask()` |
| 3. 峰值扫描向量化 | 用 128-bit NEON 多路累积最大绝对值 | `celt_encoder_maxabs()`、`celt_encode_with_ec()` |
| 4. 预滤波统计合并 | 在一趟循环中计算滤波前和滤波后的绝对值和 | `run_prefilter()` |

理解这些改动时，可以把**寄存器**看作 CPU 正在使用的少量工作空间，把**临时数组**看作算法写到内存中、留给后续步骤使用的数据。相邻两步需要传递两个值时，把它们留在寄存器里就能省几条访存指令。一个值参与了递推，但后续只需要某些位置的结果，则可以只留下会被读取的位置。

## 2. 优化点一：高通滤波与正向掩蔽融合

### 2.1 原来为什么要走两趟

`transient_analysis()` 用来发现声音幅度变化很快的片段，例如鼓点刚落下的时刻。它先做高通滤波，让快速变化在计算结果里更显眼，然后用掩蔽计算给这些变化建立一个随时间变化的参考。编码器会用瞬态判定来决定后续是否采用更短的变换块，这关系到声音突然出现时的时间分辨率。

高通滤波每次处理一个输入 `x`。`mem0` 和 `mem1` 是从上一采样点传下来的两个状态。这里的 `old0` 表示本次更新之前的 `mem0`，所以第三条公式要使用旧值。

```text
高通输出 y = old0 + x
新的 mem0  = (old0 - x) + 0.5 × 旧 mem1
新的 mem1  = x - old0
```

原版将整帧高通结果暂存到 `tmp[]`。第二趟再读取 `tmp[2*i]` 和 `tmp[2*i+1]`，把两点变成一个能量值，然后更新正向掩蔽。正向掩蔽的状态会携带之前的能量，越早的能量影响越小。设 `d` 为代码中的 `forward_decay`，普通分支为 `1/16`，允许弱瞬态时为 `1/32`。

```text
每对的能量 E        = y0² + y1²
当前正向掩蔽状态 M  = E + (1 - d) × 上一对的 M
保存给反向阶段的值  = d × M
整帧能量累计 mean  += E
```

### 2.2 合并之后每一轮做什么

```text
优化前  高通整帧 → 写下整帧 y[] → 成对读回 y[] → 求能量和正向掩蔽
优化后  高通一对 → 直接用局部值 y0、y1 求能量 → 写下一个正向掩蔽值
```

优化版让高通输出 `y0`、`y1` 紧接其后被消费。每对样本仍依次更新两次高通状态，然后更新一次能量和正向掩蔽状态。在浮点构建中，`SROUND16(y, 2)` 和此处的移位宏展开为恒等操作，所以局部浮点值可以直接承接原来的计算。实现保留了乘加表达式、每个采样点的更新顺序和 `mean` 的累加顺序。

开头的 12 个样本是个关键细节。原代码先完成高通，再把头 12 个高通结果清零。优化版同样用真实输入推进 12 次高通状态，同时让它们对应的 6 个正向掩蔽值为零。这样从索引 12，也就是第 13 个样本开始，后续的高通状态与原流程相同。

### 2.3 算一对看区别

假设第一个有效样本对的高通结果为 `3`、`4`，当前掩蔽状态为 `0`，衰减系数为 `1/16`。本轮能量是 `3²+4²=25`，掩蔽状态变为 `25`，写入 `tmp[]` 的值是 `25/16=1.5625`。下一对若是 `0`、`4`，新状态就是 `16+15/16×25=39.4375`。

两版进行同样的运算。原版里的 `3`、`4` 要先各写一次数组，第二趟再读回来。优化版直接把这两个值交给平方和，数组里只留下 `1.5625`。对 1,080 点的分析长度，一块供各声道复用的临时数组从 1,080 个 `float` 缩到 540 个，即从 4,320 字节缩到 2,160 字节。

对于双声道的这一帧，消除高通中转对应 `2 × (1080 次写入 + 1080 次读取) × 4 字节 = 17,280 字节` 的逻辑数组读写。这是根据循环本身计算的读写量。

前后完整函数及辅助函数见[附录 A](#appendix-a)。

## 3. 优化点二：反向掩蔽按需写回

### 3.1 每个位置都影响后面的计算

正向掩蔽让当前强声影响后续位置的估计，反向掩蔽让强声影响它之前的位置。原来的反向循环从 `len2-1` 倒着走到 `0`。每个位置都要读取其正向掩蔽值，更新反向状态，并用该位置的结果更新最大掩蔽值 `maxE`。在浮点路径中，计算可写成下面的形式。

```text
当前反向状态 B = 当前正向掩蔽值 + 0.875 × 上一步的 B
当前反向结果 R = 0.125 × B
maxE            = max(maxE, R)
```

### 3.2 哪些值值得写回数组

反向循环结束后，谐波均值估计中的查表循环从索引 `12` 开始，每次加 `4`，直到 `i < len2-5`。另有断言会读 `tmp[0]`。优化版据此把**参与计算**和**保存结果**区分开来。每一个位置都依次更新 `B` 和 `maxE`，只有查表位置和索引 0 写回。

```text
反向处理顺序   … ← 12 ← 13 ← 14 ← 15 ← 16      从右向左
反向递推           算    算    算    算    算
数组写回           写    ·     ·     ·     写
```

实现先处理数组末尾到最后一个查表点之间的索引，然后每轮连续推进四项，只写这一组里的查表点。最后处理低索引的余下项目，并保留 `tmp[0]` 供 NaN 断言使用。最后一个查表点用 `(len2-6)&~3` 得到，含义是将查表允许的最大索引向下取到 4 的倍数。

### 3.3 算一组看为什么中间位置仍然重要

假设处理位置 16 前的反向状态为 `0`，输入的正向掩蔽值按位置 16、15、14、13、12 依次为 `8、9、0、0、0`。状态和输出如下。

| 位置 | 计算后的状态 B | 反向结果 R | 写回数组 |
| ---: | ---: | ---: | --- |
| 16 | 8 | 1 | 写 |
| 15 | 16 | 2 | 省略 |
| 14 | 14 | 1.75 | 省略 |
| 13 | 12.25 | 1.53125 | 省略 |
| 12 | 10.71875 | 1.33984375 | 写 |

位置 15 的结果 `2` 高于位置 16 的 `1`，仍应参与更新 `maxE`。它留下的状态 `16` 也决定了位置 14 的结果。**可以省下那次写入，计算顺序和信息传递必须保留。**

在 20 ms 用例中，每声道的 `len2=540`，查表位置是 `12、16、20、…、532`，共有 `(532-12)/4+1=131` 个。加上断言位置 `0`，每声道写回 132 项，少写 `540-132=408` 项。两声道共省去 `408×2×4=3,264` 字节的逻辑写入。与高通中转合计，前后两处优化在这一帧上省去 20,544 字节的逻辑数组读写。

前后完整函数及辅助函数见[附录 A](#appendix-a)。

## 4. 优化点三：用 128-bit NEON 扫描 PCM 峰值

### 4.1 编码器为什么扫描两段

所谓峰值，是样本**绝对值的最大值**。例如样本 `-0.75` 的幅度比 `0.50` 更大。编码入口要得到当前帧前段和重叠尾段的峰值，同时把尾段峰值保存到状态中，下帧还能与自身的峰值一起参与静音判断。

以 48 kHz、20 ms 双声道为例，`N=960`，`overlap=120`，`upsample=1`。这里用输入声道数 `CC=2` 计算交错 PCM 的元素个数，前段扫描 `2×(960-120)=1680` 项，尾段扫描 `2×120=240` 项。

原版每读一个样本就更新一个最大值和一个最小值，最后比较 `maxval` 和 `-minval`。这种写法对每个样本共用同一对累计值。优化版对常见的浮点输入直接扫描绝对值，把多个样本的比较同时交给 NEON。

### 4.2 一个向量如何消化四个样本

128 位可以容纳四个 32 位的 `float`。在 IEEE-754 单精度格式里，最高位控制符号。清除这一位就得到了绝对值的位编码。对于非负的有效数值，按无符号整数比较这个编码，顺序和数值大小一致。

| 输入浮点值 | 清除符号位后的编码 | 对应绝对值 |
| ---: | --- | ---: |
| -0.25 | `0x3e800000` | 0.25 |
| 0.50 | `0x3f000000` | 0.50 |
| -0.75 | `0x3f400000` | 0.75 |
| 0.125 | `0x3e000000` | 0.125 |

编码最大的元素是 `0x3f400000`，取回对应的浮点解释就是 `0.75`。`vreinterpretq_u32_f32()` 只更换对同一串 32 位的解释，`vandq_u32()` 清除符号位，`vmaxq_u32()` 同时比较四个位置。最后由 `vmaxvq_u32()` 从向量的四个位置中找出最大值。

```text
每轮的 16 个 PCM 样本
    ├── 4 个 → 清符号位 → 更新累计向量 a
    ├── 4 个 → 清符号位 → 更新累计向量 b
    ├── 4 个 → 清符号位 → 更新累计向量 c
    └── 4 个 → 清符号位 → 更新累计向量 d
循环结束后  a、b、c、d 合并 → 四个位置取最大值 → 得到峰值
```

实际实现让四个累计向量分别推进，每轮处理 16 个样本。这样可以让 CPU 调度多条独立的比较链。末尾若还剩至少四项，就每次读四项；最后的一到三项逐项处理。入口先将前段峰值求出一次，再与 `st->overlap_max` 比较，把函数调用从 `MAX32` 宏实参中移出来，因此无需依赖编译器消除重复求值。

### 4.3 为什么还保留标量扫描入口

原版的逐项比较有一些与输入顺序有关的边界行为。例如 `[0.8, NaN, 0.1, -0.2]` 中，比较遇到 NaN 时会把正在使用的极值状态替换掉，最终会得到约 `0.2`。把这些元素按普通大小做向量归约无法自然复用同样的规则。因此，峰值的位编码大于正无穷编码 `0x7f800000` 时，代码将该输入交回原来的标量流程。全零输入则按原标量约定返回最后一个零的相反符号。

阈值 `len >= 16` 保证使用向量主循环时有一组完整输入。编译条件选择 ARM64 浮点且可直接使用 NEON 的版本。代码也检查 ARM 的浮点控制寄存器 `FPCR`，在影响次正规数处理的特殊模式下沿用标量比较。

前后完整的峰值实现和入口调用见[附录 B](#appendix-b)。

## 5. 优化点四：合并预滤波前后的两趟统计

### 5.1 这里统计的是什么

`run_prefilter()` 会按候选音调周期对信号做梳状滤波。为了判断滤波是否值得采用，代码把当前声道**滤波前的绝对值和**保存为 `before[c]`，把**滤波后的绝对值和**保存为 `after[c]`。这里的幅度统计对每个样本取绝对值。浮点模式下的 `SHR32(..., 12)` 直接保留原值，定点模式下则先执行移位。

原版先遍历整个声道计算 `before[c]`，再执行滤波，最后遍历一遍计算 `after[c]`。函数开头已经把当前帧原始数据保存在 `pre[c]+max_period`。滤波以这块副本为输入，将结果写到当前帧的输出区。因此，滤波结束后，两组数据仍然可以按相同的序号读取。

### 5.2 一次循环同时推进两个累加器

```text
优化前  遍历原始数据累加 before → 梳状滤波 → 遍历滤波结果累加 after
优化后  梳状滤波 → 每轮读原始值一项、滤波值一项，分别更新 before 和 after
```

两个和仍各自按 `0、1、2、…` 的顺序累加。优化版让两条相互独立的累加链交错执行，并共用一套循环索引、边界检查和跳转。两个数组仍各读一遍。源代码使用普通 C 表达式，编译器可按既有架构选项安排指令。

例如滤波前的数据为 `[2, -3, 1, 0]`，滤波后为 `[1, -2, 1, 0]`。合并后的每一轮更新如下。

| 索引 | 加到 before 的绝对值 | before 累计 | 加到 after 的绝对值 | after 累计 |
| ---: | ---: | ---: | ---: | ---: |
| 0 | 2 | 2 | 1 | 1 |
| 1 | 3 | 5 | 2 | 3 |
| 2 | 1 | 6 | 1 | 4 |
| 3 | 0 | 6 | 0 | 4 |

最终得到 `before=6`、`after=4`。后面的滤波增益、双声道阈值和撤销判断继续使用这两个累计值。由于每一个和的加法顺序都保留，方案适用于浮点和定点两种模式。

前后完整函数见[附录 C](#appendix-c)。

## 6. 改动范围与源码索引

- 修改文件为 `celt/celt_encoder.c`。它包含瞬态检测、PCM 峰值调用和预滤波统计的全部实现。
- 瞬态检测的融合和按需写回用于 AArch64 浮点路径，分析长度为偶数且至少 36。其他组合由函数中的原有处理路径接管。
- 峰值扫描通过已有的 ARM NEON 构建条件选择。原始标量实现位于 `celt/mathops.h`，作为回退由新辅助函数调用。预滤波统计合并适用于两种数值模式。

| 代码区段 | 优化前位置 | 优化后位置 |
| --- | --- | --- |
| 瞬态检测及辅助函数 | celt/celt_encoder.c 第 270–472 行 | celt/celt_encoder.c 第 331–615 行 |
| 峰值扫描及类型入口 | celt/mathops.h 第 85–117 行 | celt/celt_encoder.c 第 54–113 行 |
| 峰值与静音判定调用段 | celt/celt_encoder.c 第 1973–1980 行 | celt/celt_encoder.c 第 2123–2131 行 |
| 音调预滤波及幅度统计 | celt/celt_encoder.c 第 1408–1606 行 | celt/celt_encoder.c 第 1551–1756 行 |

<a id="appendix-a"></a>

## 附录 A · 瞬态检测前后的完整代码

### A.1 优化前

```c
static int transient_analysis(const opus_val32 * OPUS_RESTRICT in, int len, int C,
                              opus_val16 *tf_estimate, int *tf_chan, int allow_weak_transients,
                              int *weak_transient, opus_val16 tone_freq, opus_val32 toneishness)
{
   int i;
   VARDECL(opus_val16, tmp);
   opus_val32 mem0,mem1;
   int is_transient = 0;
   opus_int32 mask_metric = 0;
   int c;
   opus_val16 tf_max;
   int len2;
   /* Forward masking: 6.7 dB/ms. */
#ifdef FIXED_POINT
   int forward_shift = 4;
#else
   opus_val16 forward_decay = QCONST16(.0625f,15);
#endif
   /* Table of 6*64/x, trained on real data to minimize the average error */
   static const unsigned char inv_table[128] = {
         255,255,156,110, 86, 70, 59, 51, 45, 40, 37, 33, 31, 28, 26, 25,
          23, 22, 21, 20, 19, 18, 17, 16, 16, 15, 15, 14, 13, 13, 12, 12,
          12, 12, 11, 11, 11, 10, 10, 10,  9,  9,  9,  9,  9,  9,  8,  8,
           8,  8,  8,  7,  7,  7,  7,  7,  7,  6,  6,  6,  6,  6,  6,  6,
           6,  6,  6,  6,  6,  6,  6,  6,  6,  5,  5,  5,  5,  5,  5,  5,
           5,  5,  5,  5,  5,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,
           4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  3,  3,
           3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  2,
   };
   SAVE_STACK;
#ifdef FIXED_POINT
   int in_shift = IMAX(0, celt_ilog2(1+celt_maxabs32(in, C*len))-14);
#endif
   ALLOC(tmp, len, opus_val16);

   *weak_transient = 0;
   /* For lower bitrates, let's be more conservative and have a forward masking
      decay of 3.3 dB/ms. This avoids having to code transients at very low
      bitrate (mostly for hybrid), which can result in unstable energy and/or
      partial collapse. */
   if (allow_weak_transients)
   {
#ifdef FIXED_POINT
      forward_shift = 5;
#else
      forward_decay = QCONST16(.03125f,15);
#endif
   }
   len2=len/2;
   for (c=0;c<C;c++)
   {
      opus_val32 mean;
      opus_int32 unmask=0;
      opus_val32 norm;
      opus_val16 maxE;
      mem0=0;
      mem1=0;
      /* High-pass filter: (1 - 2*z^-1 + z^-2) / (1 - z^-1 + .5*z^-2) */
      for (i=0;i<len;i++)
      {
#ifndef FIXED_POINT
         float mem00;
#endif
         opus_val32 x,y;
         x = SHR32(in[i+c*len],in_shift);
         y = ADD32(mem0, x);
#ifdef FIXED_POINT
         mem0 = mem1 + y - SHL32(x,1);
         mem1 = x - SHR32(y,1);
#else
         /* Original code:
         mem0 = mem1 + y - 2*x;
         mem1 = x - .5f*y;
         Modified code to shorten dependency chains: */
         mem00=mem0;
         mem0 = mem0 - x + .5f*mem1;
         mem1 =  x - mem00;
#endif
         tmp[i] = SROUND16(y, 2);
         /*printf("%f ", tmp[i]);*/
      }
      /*printf("\n");*/
      /* First few samples are bad because we don't propagate the memory */
      OPUS_CLEAR(tmp, 12);

#ifdef FIXED_POINT
      /* Normalize tmp to max range */
      {
         int shift=0;
         shift = 14-celt_ilog2(MAX16(1, celt_maxabs16(tmp, len)));
         if (shift!=0)
         {
            for (i=0;i<len;i++)
               tmp[i] = SHL16(tmp[i], shift);
         }
      }
#endif

      mean=0;
      mem0=0;
      /* Grouping by two to reduce complexity */
      /* Forward pass to compute the post-echo threshold*/
      for (i=0;i<len2;i++)
      {
         opus_val32 x2 = PSHR32(MULT16_16(tmp[2*i],tmp[2*i]) + MULT16_16(tmp[2*i+1],tmp[2*i+1]),4);
         mean += PSHR32(x2, 12);
#ifdef FIXED_POINT
         /* FIXME: Use PSHR16() instead */
         mem0 = mem0 + PSHR32(x2-mem0,forward_shift);
         tmp[i] = PSHR32(mem0, 12);
#else
         mem0 = x2 + (1.f-forward_decay)*mem0;
         tmp[i] = forward_decay*mem0;
#endif
      }

      mem0=0;
      maxE=0;
      /* Backward pass to compute the pre-echo threshold */
      for (i=len2-1;i>=0;i--)
      {
         /* Backward masking: 13.9 dB/ms. */
#ifdef FIXED_POINT
         /* FIXME: Use PSHR16() instead */
         mem0 = mem0 + PSHR32(SHL32(tmp[i],4)-mem0,3);
         tmp[i] = PSHR32(mem0, 4);
         maxE = MAX16(maxE, tmp[i]);
#else
         mem0 = tmp[i] + 0.875f*mem0;
         tmp[i] = 0.125f*mem0;
         maxE = MAX16(maxE, 0.125f*mem0);
#endif
      }
      /*for (i=0;i<len2;i++)printf("%f ", tmp[i]/mean);printf("\n");*/

      /* Compute the ratio of the "frame energy" over the harmonic mean of the energy.
         This essentially corresponds to a bitrate-normalized temporal noise-to-mask
         ratio */

      /* As a compromise with the old transient detector, frame energy is the
         geometric mean of the energy and half the max */
#ifdef FIXED_POINT
      /* Costs two sqrt() to avoid overflows */
      mean = MULT16_16(celt_sqrt(mean), celt_sqrt(MULT16_16(maxE,len2>>1)));
#else
      mean = celt_sqrt(mean * maxE*.5*len2);
#endif
      /* Inverse of the mean energy in Q15+6 */
      norm = SHL32(EXTEND32(len2),6+14)/ADD32(EPSILON,SHR32(mean,1));
      /* Compute harmonic mean discarding the unreliable boundaries
         The data is smooth, so we only take 1/4th of the samples */
      unmask=0;
      /* We should never see NaNs here. If we find any, then something really bad happened and we better abort
         before it does any damage later on. If these asserts are disabled (no hardening), then the table
         lookup a few lines below (id = ...) is likely to crash dur to an out-of-bounds read. DO NOT FIX
         that crash on NaN since it could result in a worse issue later on. */
      celt_assert(!celt_isnan(tmp[0]));
      celt_assert(!celt_isnan(norm));
      for (i=12;i<len2-5;i+=4)
      {
         int id;
#ifdef FIXED_POINT
         id = MAX32(0,MIN32(127,MULT16_32_Q15(tmp[i]+EPSILON,norm))); /* Do not round to nearest */
#else
         id = (int)MAX32(0,MIN32(127,floor(64*norm*(tmp[i]+EPSILON)))); /* Do not round to nearest */
#endif
         unmask += inv_table[id];
      }
      /*printf("%d\n", unmask);*/
      /* Normalize, compensate for the 1/4th of the sample and the factor of 6 in the inverse table */
      unmask = 64*unmask*4/(6*(len2-17));
      if (unmask>mask_metric)
      {
         *tf_chan = c;
         mask_metric = unmask;
      }
   }
   is_transient = mask_metric>200;
   /* Prevent the transient detector from confusing the partial cycle of a
      very low frequency tone with a transient. */
   if (toneishness > QCONST32(.98f, 29) && tone_freq < QCONST16(0.026f, 13))
   {
      is_transient = 0;
      mask_metric = 0;
   }
   /* For low bitrates, define "weak transients" that need to be
      handled differently to avoid partial collapse. */
   if (allow_weak_transients && is_transient && mask_metric<600) {
      is_transient = 0;
      *weak_transient = 1;
   }
   /* Arbitrary metric for VBR boost */
   tf_max = MAX16(0,celt_sqrt(27*mask_metric)-42);
   /* *tf_estimate = 1 + MIN16(1, sqrt(MAX16(0, tf_max-30))/20); */
   *tf_estimate = celt_sqrt(MAX32(0, SHL32(MULT16_16(QCONST16(0.0069,14),MIN16(163,tf_max)),14)-QCONST32(0.139,28)));
   /*printf("%d %f\n", tf_max, mask_metric);*/
   RESTORE_STACK;
#ifdef FUZZING
   is_transient = rand()&0x1;
#endif
   /*printf("%d %f %d\n", is_transient, (float)*tf_estimate, tf_max);*/
   return is_transient;
}
```

### A.2 优化后

以下代码包含三个新增辅助函数和完整的 `transient_analysis()`，包括编译条件及通用路径。

```c
#if defined(__aarch64__) && !defined(FIXED_POINT)
static OPUS_INLINE float transient_highpass(float x, float *mem0, float *mem1)
{
   float old0 = *mem0;
   float y = old0 + x;
   *mem0 = old0 - x + .5f*(*mem1);
   *mem1 = x - old0;
   return y;
}

static OPUS_INLINE float transient_backward_mask(float x, float *mem, float *maxE)
{
   float y;
   *mem = x + .875f*(*mem);
   y = .125f*(*mem);
   *maxE = MAX16(*maxE, y);
   return y;
}

static OPUS_INLINE float transient_float_passes(const float *in, float *tmp,
      int len2, float forward_decay, float *maxE)
{
   const float forward_coef = 1.f - forward_decay;
   const int last_saved = (len2-6)&~3;
   float hp0 = 0, hp1 = 0;
   float mask = 0;
   float mean = 0;
   int i;

   /* Advance the filter over the first 12 samples, with zero energy. */
   for (i=0;i<6;i++)
   {
      transient_highpass(in[2*i], &hp0, &hp1);
      transient_highpass(in[2*i+1], &hp0, &hp1);
      tmp[i] = 0;
   }

   /* Consume each pair directly instead of storing the high-pass output. */
   for (;i<len2;i++)
   {
      float y0 = transient_highpass(in[2*i], &hp0, &hp1);
      float y1 = transient_highpass(in[2*i+1], &hp0, &hp1);
      float energy = y0*y0 + y1*y1;
      mean += energy;
      mask = energy + forward_coef*mask;
      tmp[i] = forward_decay*mask;
   }

   mask = 0;
   *maxE = 0;
   for (i=len2-1;i>last_saved;i--)
      transient_backward_mask(tmp[i], &mask, maxE);
   /* Advance the backward recurrence at every index. The lookup only
      needs 12, 16, ..., last_saved, and the assertion checks index 0. */
   for (;i>=12;i-=4)
   {
      tmp[i] = transient_backward_mask(tmp[i], &mask, maxE);
      transient_backward_mask(tmp[i-1], &mask, maxE);
      transient_backward_mask(tmp[i-2], &mask, maxE);
      transient_backward_mask(tmp[i-3], &mask, maxE);
   }
   for (;i>0;i--)
      transient_backward_mask(tmp[i], &mask, maxE);
   tmp[0] = transient_backward_mask(tmp[0], &mask, maxE);
   return mean;
}
#endif

static int transient_analysis(const opus_val32 * OPUS_RESTRICT in, int len, int C,
                              opus_val16 *tf_estimate, int *tf_chan, int allow_weak_transients,
                              int *weak_transient, opus_val16 tone_freq, opus_val32 toneishness)
{
   int i;
   VARDECL(opus_val16, tmp);
   opus_val32 mem0,mem1;
   int is_transient = 0;
   opus_int32 mask_metric = 0;
   int c;
   opus_val16 tf_max;
   int len2;
#if defined(__aarch64__) && !defined(FIXED_POINT)
   const int use_fused_passes = len >= 36 && len % 2 == 0;
#endif
   /* Forward masking: 6.7 dB/ms. */
#ifdef FIXED_POINT
   int forward_shift = 4;
#else
   opus_val16 forward_decay = QCONST16(.0625f,15);
#endif
   /* Table of 6*64/x, trained on real data to minimize the average error */
   static const unsigned char inv_table[128] = {
         255,255,156,110, 86, 70, 59, 51, 45, 40, 37, 33, 31, 28, 26, 25,
          23, 22, 21, 20, 19, 18, 17, 16, 16, 15, 15, 14, 13, 13, 12, 12,
          12, 12, 11, 11, 11, 10, 10, 10,  9,  9,  9,  9,  9,  9,  8,  8,
           8,  8,  8,  7,  7,  7,  7,  7,  7,  6,  6,  6,  6,  6,  6,  6,
           6,  6,  6,  6,  6,  6,  6,  6,  6,  5,  5,  5,  5,  5,  5,  5,
           5,  5,  5,  5,  5,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,
           4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  4,  3,  3,
           3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  3,  2,
   };
   SAVE_STACK;
#ifdef FIXED_POINT
   int in_shift = IMAX(0, celt_ilog2(1+celt_maxabs32(in, C*len))-14);
#endif
#if defined(__aarch64__) && !defined(FIXED_POINT)
   ALLOC(tmp, use_fused_passes ? len/2 : len, opus_val16);
#else
   ALLOC(tmp, len, opus_val16);
#endif

   *weak_transient = 0;
   /* For lower bitrates, let's be more conservative and have a forward masking
      decay of 3.3 dB/ms. This avoids having to code transients at very low
      bitrate (mostly for hybrid), which can result in unstable energy and/or
      partial collapse. */
   if (allow_weak_transients)
   {
#ifdef FIXED_POINT
      forward_shift = 5;
#else
      forward_decay = QCONST16(.03125f,15);
#endif
   }
   len2=len/2;
   for (c=0;c<C;c++)
   {
      opus_val32 mean;
      opus_int32 unmask=0;
      opus_val32 norm;
      opus_val16 maxE;
#if defined(__aarch64__) && !defined(FIXED_POINT)
      if (use_fused_passes)
         mean = transient_float_passes(in+c*len, tmp, len2, forward_decay, &maxE);
      else
#endif
      {
         mem0=0;
         mem1=0;
         /* High-pass filter: (1 - 2*z^-1 + z^-2) / (1 - z^-1 + .5*z^-2) */
         for (i=0;i<len;i++)
         {
#ifndef FIXED_POINT
            float mem00;
#endif
            opus_val32 x,y;
            x = SHR32(in[i+c*len],in_shift);
            y = ADD32(mem0, x);
#ifdef FIXED_POINT
            mem0 = mem1 + y - SHL32(x,1);
            mem1 = x - SHR32(y,1);
#else
            /* Original code:
            mem0 = mem1 + y - 2*x;
            mem1 = x - .5f*y;
            Modified code to shorten dependency chains: */
            mem00=mem0;
            mem0 = mem0 - x + .5f*mem1;
            mem1 =  x - mem00;
#endif
            tmp[i] = SROUND16(y, 2);
            /*printf("%f ", tmp[i]);*/
         }
         /*printf("\n");*/
         /* First few samples are bad because we don't propagate the memory */
         OPUS_CLEAR(tmp, 12);

#ifdef FIXED_POINT
         /* Normalize tmp to max range */
         {
            int shift=0;
            shift = 14-celt_ilog2(MAX16(1, celt_maxabs16(tmp, len)));
            if (shift!=0)
            {
               for (i=0;i<len;i++)
                  tmp[i] = SHL16(tmp[i], shift);
            }
         }
#endif

         mean=0;
         mem0=0;
         /* Grouping by two to reduce complexity */
         /* Forward pass to compute the post-echo threshold*/
         for (i=0;i<len2;i++)
         {
            opus_val32 x2 = PSHR32(MULT16_16(tmp[2*i],tmp[2*i]) + MULT16_16(tmp[2*i+1],tmp[2*i+1]),4);
            mean += PSHR32(x2, 12);
#ifdef FIXED_POINT
            /* FIXME: Use PSHR16() instead */
            mem0 = mem0 + PSHR32(x2-mem0,forward_shift);
            tmp[i] = PSHR32(mem0, 12);
#else
            mem0 = x2 + (1.f-forward_decay)*mem0;
            tmp[i] = forward_decay*mem0;
#endif
         }

         mem0=0;
         maxE=0;
         /* Backward pass to compute the pre-echo threshold */
         for (i=len2-1;i>=0;i--)
         {
            /* Backward masking: 13.9 dB/ms. */
#ifdef FIXED_POINT
            /* FIXME: Use PSHR16() instead */
            mem0 = mem0 + PSHR32(SHL32(tmp[i],4)-mem0,3);
            tmp[i] = PSHR32(mem0, 4);
            maxE = MAX16(maxE, tmp[i]);
#else
            mem0 = tmp[i] + 0.875f*mem0;
            tmp[i] = 0.125f*mem0;
            maxE = MAX16(maxE, 0.125f*mem0);
#endif
         }
      }
      /*for (i=0;i<len2;i++)printf("%f ", tmp[i]/mean);printf("\n");*/

      /* Compute the ratio of the "frame energy" over the harmonic mean of the energy.
         This essentially corresponds to a bitrate-normalized temporal noise-to-mask
         ratio */

      /* As a compromise with the old transient detector, frame energy is the
         geometric mean of the energy and half the max */
#ifdef FIXED_POINT
      /* Costs two sqrt() to avoid overflows */
      mean = MULT16_16(celt_sqrt(mean), celt_sqrt(MULT16_16(maxE,len2>>1)));
#else
      mean = celt_sqrt(mean * maxE*.5*len2);
#endif
      /* Inverse of the mean energy in Q15+6 */
      norm = SHL32(EXTEND32(len2),6+14)/ADD32(EPSILON,SHR32(mean,1));
      /* Compute harmonic mean discarding the unreliable boundaries
         The data is smooth, so we only take 1/4th of the samples */
      unmask=0;
      /* We should never see NaNs here. If we find any, then something really bad happened and we better abort
         before it does any damage later on. If these asserts are disabled (no hardening), then the table
         lookup a few lines below (id = ...) is likely to crash dur to an out-of-bounds read. DO NOT FIX
         that crash on NaN since it could result in a worse issue later on. */
      celt_assert(!celt_isnan(tmp[0]));
      celt_assert(!celt_isnan(norm));
      for (i=12;i<len2-5;i+=4)
      {
         int id;
#ifdef FIXED_POINT
         id = MAX32(0,MIN32(127,MULT16_32_Q15(tmp[i]+EPSILON,norm))); /* Do not round to nearest */
#else
         id = (int)MAX32(0,MIN32(127,floor(64*norm*(tmp[i]+EPSILON)))); /* Do not round to nearest */
#endif
         unmask += inv_table[id];
      }
      /*printf("%d\n", unmask);*/
      /* Normalize, compensate for the 1/4th of the sample and the factor of 6 in the inverse table */
      unmask = 64*unmask*4/(6*(len2-17));
      if (unmask>mask_metric)
      {
         *tf_chan = c;
         mask_metric = unmask;
      }
   }
   is_transient = mask_metric>200;
   /* Prevent the transient detector from confusing the partial cycle of a
      very low frequency tone with a transient. */
   if (toneishness > QCONST32(.98f, 29) && tone_freq < QCONST16(0.026f, 13))
   {
      is_transient = 0;
      mask_metric = 0;
   }
   /* For low bitrates, define "weak transients" that need to be
      handled differently to avoid partial collapse. */
   if (allow_weak_transients && is_transient && mask_metric<600) {
      is_transient = 0;
      *weak_transient = 1;
   }
   /* Arbitrary metric for VBR boost */
   tf_max = MAX16(0,celt_sqrt(27*mask_metric)-42);
   /* *tf_estimate = 1 + MIN16(1, sqrt(MAX16(0, tf_max-30))/20); */
   *tf_estimate = celt_sqrt(MAX32(0, SHL32(MULT16_16(QCONST16(0.0069,14),MIN16(163,tf_max)),14)-QCONST32(0.139,28)));
   /*printf("%d %f\n", tf_max, mask_metric);*/
   RESTORE_STACK;
#ifdef FUZZING
   is_transient = rand()&0x1;
#endif
   /*printf("%d %f %d\n", is_transient, (float)*tf_estimate, tf_max);*/
   return is_transient;
}
```

<a id="appendix-b"></a>

## 附录 B · PCM 峰值扫描前后的完整代码

### B.1 优化前 · 标量峰值函数和类型入口

```c
#ifndef OVERRIDE_CELT_MAXABS16
static OPUS_INLINE opus_val32 celt_maxabs16(const opus_val16 *x, int len)
{
   int i;
   opus_val16 maxval = 0;
   opus_val16 minval = 0;
   for (i=0;i<len;i++)
   {
      maxval = MAX16(maxval, x[i]);
      minval = MIN16(minval, x[i]);
   }
   return MAX32(EXTEND32(maxval),-EXTEND32(minval));
}
#endif

#if defined(ENABLE_RES24) && defined(FIXED_POINT)
static OPUS_INLINE opus_res celt_maxabs_res(const opus_res *x, int len)
{
   int i;
   opus_res maxval = 0;
   opus_res minval = 0;
   for (i=0;i<len;i++)
   {
      maxval = MAX32(maxval, x[i]);
      minval = MIN32(minval, x[i]);
   }
   /* opus_res should never reach such amplitude, so we should be safe. */
   celt_sig_assert(minval != -2147483648);
   return MAX32(maxval,-minval);
}
#else
#define celt_maxabs_res celt_maxabs16
#endif
```

### B.2 优化前 · 编码入口的峰值和静音判定

```c
   sample_max=MAX32(st->overlap_max, celt_maxabs_res(pcm, CC*(N-overlap)/st->upsample));
   st->overlap_max=celt_maxabs_res(pcm+CC*(N-overlap)/st->upsample, CC*overlap/st->upsample);
   sample_max=MAX32(sample_max, st->overlap_max);
#ifdef FIXED_POINT
   silence = (sample_max==0);
#else
   silence = (sample_max <= (opus_val16)1/(1<<st->lsb_depth));
#endif
```

### B.3 优化后 · NEON 峰值函数及标量回退

```c
#if !defined(FIXED_POINT) && defined(__aarch64__) && defined(__ARM_NEON) && \
    defined(OPUS_ARM_PRESUME_NEON_INTR) && defined(__GNUC__) && \
    !defined(OVERRIDE_CELT_MAXABS16) && \
    !defined(__FAST_MATH__) && !defined(__NO_SIGNED_ZEROS__) && \
    (!defined(__FINITE_MATH_ONLY__) || !__FINITE_MATH_ONLY__)
#include <arm_neon.h>

static OPUS_INLINE opus_res celt_encoder_maxabs(const opus_res *x, int len)
{
   if (len >= 16)
   {
      opus_uint64 fpcr;
      __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
      /* Preserve scalar handling of subnormal operands with FZ, IDE or FIZ. */
      if ((fpcr & 0x01008001U) == 0)
      {
         const uint32x4_t abs_mask = vdupq_n_u32(0x7fffffffU);
         uint32x4_t a = vdupq_n_u32(0), b = a, c = a, d = a;
         opus_uint32 max_bits;
         int i = 0;
         /* An unsigned maximum on absolute IEEE float encodings also
            detects NaNs, whose encodings are greater than infinity. */
         for (;i<=len-16;i+=16)
         {
            uint32x4_t va = vreinterpretq_u32_f32(vld1q_f32(x+i));
            uint32x4_t vb = vreinterpretq_u32_f32(vld1q_f32(x+i+4));
            uint32x4_t vc = vreinterpretq_u32_f32(vld1q_f32(x+i+8));
            uint32x4_t vd = vreinterpretq_u32_f32(vld1q_f32(x+i+12));
            a = vmaxq_u32(a, vandq_u32(va, abs_mask));
            b = vmaxq_u32(b, vandq_u32(vb, abs_mask));
            c = vmaxq_u32(c, vandq_u32(vc, abs_mask));
            d = vmaxq_u32(d, vandq_u32(vd, abs_mask));
         }
         a = vmaxq_u32(vmaxq_u32(a,b), vmaxq_u32(c,d));
         for (;i<=len-4;i+=4)
            a = vmaxq_u32(a, vandq_u32(vreinterpretq_u32_f32(vld1q_f32(x+i)), abs_mask));
         max_bits = vmaxvq_u32(a);
         for (;i<len;i++)
         {
            opus_uint32 bits;
            memcpy(&bits, x+i, sizeof(bits));
            max_bits = IMAX(max_bits, bits & 0x7fffffffU);
         }
         if (max_bits <= 0x7f800000U)
         {
            opus_res maximum;
            /* With all zeros, the scalar minimum retains the final zero. */
            if (max_bits == 0)
               return -x[len-1];
            memcpy(&maximum, &max_bits, sizeof(maximum));
            return maximum;
         }
         /* A NaN can reset both scalar extrema. Replay in input order. */
      }
   }
   return celt_maxabs_res(x, len);
}
#else
#define celt_encoder_maxabs celt_maxabs_res
#endif
```

### B.4 优化后 · 编码入口的峰值和静音判定

```c
   sample_max=celt_encoder_maxabs(pcm, CC*(N-overlap)/st->upsample);
   sample_max=MAX32(st->overlap_max, sample_max);
   st->overlap_max=celt_encoder_maxabs(pcm+CC*(N-overlap)/st->upsample, CC*overlap/st->upsample);
   sample_max=MAX32(sample_max, st->overlap_max);
#ifdef FIXED_POINT
   silence = (sample_max==0);
#else
   silence = (sample_max <= (opus_val16)1/(1<<st->lsb_depth));
#endif
```

<a id="appendix-c"></a>

## 附录 C · 预滤波前后的完整代码

### C.1 优化前

```c
static int run_prefilter(CELTEncoder *st, celt_sig *in, celt_sig *prefilter_mem, int CC, int N,
      int prefilter_tapset, int *pitch, opus_val16 *gain, int *qgain, int enabled, int complexity, opus_val16 tf_estimate,
      int nbAvailableBytes, AnalysisInfo *analysis, opus_val16 tone_freq, opus_val32 toneishness ARG_QEXT(int qext_scale))
{
   int c;
   VARDECL(celt_sig, _pre);
   celt_sig *pre[2];
   const CELTMode *mode;
   int pitch_index;
   opus_val16 gain1;
   opus_val16 pf_threshold;
   int pf_on;
   int qg;
   int overlap;
   int min_period, max_period;
   opus_val32 before[2]={0}, after[2]={0};
   int cancel_pitch=0;
   SAVE_STACK;

   max_period = QEXT_SCALE(COMBFILTER_MAXPERIOD);
   min_period = QEXT_SCALE(COMBFILTER_MINPERIOD);
   mode = st->mode;
   overlap = mode->overlap;
   ALLOC(_pre, CC*(N+max_period), celt_sig);

   pre[0] = _pre;
   pre[1] = _pre + (N+max_period);


   c=0; do {
      OPUS_COPY(pre[c], prefilter_mem+c*max_period, max_period);
      OPUS_COPY(pre[c]+max_period, in+c*(N+overlap)+overlap, N);
   } while (++c<CC);

   /* If we detect that the signal is dominated by a single tone, don't rely on the standard pitch
      estimator, as it can become unreliable. */
   if (enabled && toneishness > QCONST32(.99f, 29)) {
      int multiple=1;
      /* Using aliased version of the postfilter above 24 kHz.
         First value is purposely slightly above pi to avoid triggering for Fs=48kHz. */
      if (QEXT_SCALE(tone_freq) >= QCONST16(3.1416f, 13)) tone_freq = QCONST16(3.141593f, 13) - tone_freq;
      /* If the pitch is too high for our post-filter, apply pitch doubling until
         we can get something that fits (not ideal, but better than nothing). */
      while (QEXT_SCALE(tone_freq) >= multiple*QCONST16(0.39f, 13)) multiple++;
      if (QEXT_SCALE(tone_freq) > QCONST16(0.006148f, 13)) {
#ifdef FIXED_POINT
         pitch_index = IMIN((51472*multiple+QEXT_SCALE(tone_freq)/2)/QEXT_SCALE(tone_freq), COMBFILTER_MAXPERIOD-2);
#else
         pitch_index = IMIN((int)floor(.5+2.f*M_PI*multiple/QEXT_SCALE(tone_freq)), COMBFILTER_MAXPERIOD-2);
#endif
      } else {
         /* If the pitch is too low, using a very high pitch will actually give us an improvement
            due to the DC component of the filter that will be close to our tone. Again, not ideal,
            but if we only have a single tone, it's better than nothing. */
         pitch_index = COMBFILTER_MINPERIOD;
      }
      gain1 = QCONST16(.75f, 15);
   } else if (enabled && complexity >= 5) {
      VARDECL(opus_val16, pitch_buf);
      ALLOC(pitch_buf, (max_period+N)>>1, opus_val16);

      pitch_downsample(pre, pitch_buf, (max_period+N)>>1, CC, 2, st->arch);
      /* Don't search for the fir last 1.5 octave of the range because
         there's too many false-positives due to short-term correlation */
      pitch_search(pitch_buf+(max_period>>1), pitch_buf, N,
            max_period-3*min_period, &pitch_index,
            st->arch);
      pitch_index = max_period-pitch_index;

      gain1 = remove_doubling(pitch_buf, max_period, min_period,
            N, &pitch_index, st->prefilter_period, st->prefilter_gain, st->arch);
      if (pitch_index > max_period-QEXT_SCALE(2))
         pitch_index = max_period-QEXT_SCALE(2);
#ifdef ENABLE_QEXT
      pitch_index /= qext_scale;
#endif
      gain1 = MULT16_16_Q15(QCONST16(.7f,15),gain1);
      /*printf("%d %d %f %f\n", pitch_change, pitch_index, gain1, st->analysis.tonality);*/
      if (st->loss_rate>2)
         gain1 = HALF32(gain1);
      if (st->loss_rate>4)
         gain1 = HALF32(gain1);
      if (st->loss_rate>8)
         gain1 = 0;
   } else {
      gain1 = 0;
      pitch_index = COMBFILTER_MINPERIOD;
   }
#ifndef DISABLE_FLOAT_API
   if (analysis->valid)
      gain1 = (opus_val16)(gain1 * analysis->max_pitch_ratio);
#else
   (void)analysis;
#endif
   /* Gain threshold for enabling the prefilter/postfilter */
   pf_threshold = QCONST16(.2f,15);

   /* Adjusting the threshold based on rate and continuity */
   if (abs(pitch_index-st->prefilter_period)*10>pitch_index)
   {
      pf_threshold += QCONST16(.2f,15);
      /* Completely disable the prefilter on strong transients without continuity. */
      if (tf_estimate > QCONST16(.98f, 14))
         gain1 = 0;
   }
   if (nbAvailableBytes<25)
      pf_threshold += QCONST16(.1f,15);
   if (nbAvailableBytes<35)
      pf_threshold += QCONST16(.1f,15);
   if (st->prefilter_gain > QCONST16(.4f,15))
      pf_threshold -= QCONST16(.1f,15);
   if (st->prefilter_gain > QCONST16(.55f,15))
      pf_threshold -= QCONST16(.1f,15);

   /* Hard threshold at 0.2 */
   pf_threshold = MAX16(pf_threshold, QCONST16(.2f,15));
   if (gain1<pf_threshold)
   {
      gain1 = 0;
      pf_on = 0;
      qg = 0;
   } else {
      /*This block is not gated by a total bits check only because
        of the nbAvailableBytes check above.*/
      if (ABS16(gain1-st->prefilter_gain)<QCONST16(.1f,15))
         gain1=st->prefilter_gain;

#ifdef FIXED_POINT
      qg = ((gain1+1536)>>10)/3-1;
#else
      qg = (int)floor(.5f+gain1*32/3)-1;
#endif
      qg = IMAX(0, IMIN(7, qg));
      gain1 = QCONST16(0.09375f,15)*(qg+1);
      pf_on = 1;
   }
   /*printf("%d %f\n", pitch_index, gain1);*/

   c=0; do {
      int i;
      int offset = mode->shortMdctSize-overlap;
      st->prefilter_period=IMAX(st->prefilter_period, COMBFILTER_MINPERIOD);
      OPUS_COPY(in+c*(N+overlap), st->in_mem+c*(overlap), overlap);
      for (i=0;i<N;i++) before[c] += ABS32(SHR32(in[c*(N+overlap)+overlap+i], 12));
      if (offset)
         comb_filter(in+c*(N+overlap)+overlap, pre[c]+max_period,
               st->prefilter_period, st->prefilter_period, offset, -st->prefilter_gain, -st->prefilter_gain,
               st->prefilter_tapset, st->prefilter_tapset, NULL, 0, st->arch ARG_QEXT(qext_scale));

      comb_filter(in+c*(N+overlap)+overlap+offset, pre[c]+max_period+offset,
            st->prefilter_period, pitch_index, N-offset, -st->prefilter_gain, -gain1,
            st->prefilter_tapset, prefilter_tapset, mode->window, overlap, st->arch ARG_QEXT(qext_scale));
      for (i=0;i<N;i++) after[c] += ABS32(SHR32(in[c*(N+overlap)+overlap+i], 12));
   } while (++c<CC);

   if (CC==2) {
      opus_val16 thresh[2];
      thresh[0] = MULT16_32_Q15(MULT16_16_Q15(QCONST16(.25f, 15), gain1), before[0]) + MULT16_32_Q15(QCONST16(.01f,15), before[1]);
      thresh[1] = MULT16_32_Q15(MULT16_16_Q15(QCONST16(.25f, 15), gain1), before[1]) + MULT16_32_Q15(QCONST16(.01f,15), before[0]);
      /* Don't use the filter if one channel gets significantly worse. */
      if (after[0]-before[0] > thresh[0] || after[1]-before[1] > thresh[1]) cancel_pitch = 1;
      /* Use the filter only if at least one channel gets significantly better. */
      if (before[0]-after[0] <  thresh[0] && before[1]-after[1] < thresh[1]) cancel_pitch = 1;
   } else {
      /* Check that the mono channel actually got better. */
      if (after[0] > before[0]) cancel_pitch = 1;
   }
   /* If needed, revert to a gain of zero. */
   if (cancel_pitch) {
      c=0; do {
         int offset = mode->shortMdctSize-overlap;
         OPUS_COPY(in+c*(N+overlap)+overlap, pre[c]+max_period, N);
         comb_filter(in+c*(N+overlap)+overlap+offset, pre[c]+max_period+offset,
                     st->prefilter_period, pitch_index, overlap, -st->prefilter_gain, -0,
                     st->prefilter_tapset, prefilter_tapset, mode->window, overlap, st->arch ARG_QEXT(qext_scale));
      } while (++c<CC);
      gain1 = 0;
      pf_on = 0;
      qg = 0;
   }

   c=0; do {
      OPUS_COPY(st->in_mem+c*(overlap), in+c*(N+overlap)+N, overlap);

      if (N>max_period)
      {
         OPUS_COPY(prefilter_mem+c*max_period, pre[c]+N, max_period);
      } else {
         OPUS_MOVE(prefilter_mem+c*max_period, prefilter_mem+c*max_period+N, max_period-N);
         OPUS_COPY(prefilter_mem+c*max_period+max_period-N, pre[c]+max_period, N);
      }
   } while (++c<CC);

   RESTORE_STACK;
   *gain = gain1;
   *pitch = pitch_index;
   *qgain = qg;
   return pf_on;
}
```

### C.2 优化后

```c
static int run_prefilter(CELTEncoder *st, celt_sig *in, celt_sig *prefilter_mem, int CC, int N,
      int prefilter_tapset, int *pitch, opus_val16 *gain, int *qgain, int enabled, int complexity, opus_val16 tf_estimate,
      int nbAvailableBytes, AnalysisInfo *analysis, opus_val16 tone_freq, opus_val32 toneishness ARG_QEXT(int qext_scale))
{
   int c;
   VARDECL(celt_sig, _pre);
   celt_sig *pre[2];
   const CELTMode *mode;
   int pitch_index;
   opus_val16 gain1;
   opus_val16 pf_threshold;
   int pf_on;
   int qg;
   int overlap;
   int min_period, max_period;
   opus_val32 before[2]={0}, after[2]={0};
   int cancel_pitch=0;
   SAVE_STACK;

   max_period = QEXT_SCALE(COMBFILTER_MAXPERIOD);
   min_period = QEXT_SCALE(COMBFILTER_MINPERIOD);
   mode = st->mode;
   overlap = mode->overlap;
   ALLOC(_pre, CC*(N+max_period), celt_sig);

   pre[0] = _pre;
   pre[1] = _pre + (N+max_period);


   c=0; do {
      OPUS_COPY(pre[c], prefilter_mem+c*max_period, max_period);
      OPUS_COPY(pre[c]+max_period, in+c*(N+overlap)+overlap, N);
   } while (++c<CC);

   /* If we detect that the signal is dominated by a single tone, don't rely on the standard pitch
      estimator, as it can become unreliable. */
   if (enabled && toneishness > QCONST32(.99f, 29)) {
      int multiple=1;
      /* Using aliased version of the postfilter above 24 kHz.
         First value is purposely slightly above pi to avoid triggering for Fs=48kHz. */
      if (QEXT_SCALE(tone_freq) >= QCONST16(3.1416f, 13)) tone_freq = QCONST16(3.141593f, 13) - tone_freq;
      /* If the pitch is too high for our post-filter, apply pitch doubling until
         we can get something that fits (not ideal, but better than nothing). */
      while (QEXT_SCALE(tone_freq) >= multiple*QCONST16(0.39f, 13)) multiple++;
      if (QEXT_SCALE(tone_freq) > QCONST16(0.006148f, 13)) {
#ifdef FIXED_POINT
         pitch_index = IMIN((51472*multiple+QEXT_SCALE(tone_freq)/2)/QEXT_SCALE(tone_freq), COMBFILTER_MAXPERIOD-2);
#else
         pitch_index = IMIN((int)floor(.5+2.f*M_PI*multiple/QEXT_SCALE(tone_freq)), COMBFILTER_MAXPERIOD-2);
#endif
      } else {
         /* If the pitch is too low, using a very high pitch will actually give us an improvement
            due to the DC component of the filter that will be close to our tone. Again, not ideal,
            but if we only have a single tone, it's better than nothing. */
         pitch_index = COMBFILTER_MINPERIOD;
      }
      gain1 = QCONST16(.75f, 15);
   } else if (enabled && complexity >= 5) {
      VARDECL(opus_val16, pitch_buf);
      ALLOC(pitch_buf, (max_period+N)>>1, opus_val16);

      pitch_downsample(pre, pitch_buf, (max_period+N)>>1, CC, 2, st->arch);
      /* Don't search for the fir last 1.5 octave of the range because
         there's too many false-positives due to short-term correlation */
      pitch_search(pitch_buf+(max_period>>1), pitch_buf, N,
            max_period-3*min_period, &pitch_index,
            st->arch);
      pitch_index = max_period-pitch_index;

      gain1 = remove_doubling(pitch_buf, max_period, min_period,
            N, &pitch_index, st->prefilter_period, st->prefilter_gain, st->arch);
      if (pitch_index > max_period-QEXT_SCALE(2))
         pitch_index = max_period-QEXT_SCALE(2);
#ifdef ENABLE_QEXT
      pitch_index /= qext_scale;
#endif
      gain1 = MULT16_16_Q15(QCONST16(.7f,15),gain1);
      /*printf("%d %d %f %f\n", pitch_change, pitch_index, gain1, st->analysis.tonality);*/
      if (st->loss_rate>2)
         gain1 = HALF32(gain1);
      if (st->loss_rate>4)
         gain1 = HALF32(gain1);
      if (st->loss_rate>8)
         gain1 = 0;
   } else {
      gain1 = 0;
      pitch_index = COMBFILTER_MINPERIOD;
   }
#ifndef DISABLE_FLOAT_API
   if (analysis->valid)
      gain1 = (opus_val16)(gain1 * analysis->max_pitch_ratio);
#else
   (void)analysis;
#endif
   /* Gain threshold for enabling the prefilter/postfilter */
   pf_threshold = QCONST16(.2f,15);

   /* Adjusting the threshold based on rate and continuity */
   if (abs(pitch_index-st->prefilter_period)*10>pitch_index)
   {
      pf_threshold += QCONST16(.2f,15);
      /* Completely disable the prefilter on strong transients without continuity. */
      if (tf_estimate > QCONST16(.98f, 14))
         gain1 = 0;
   }
   if (nbAvailableBytes<25)
      pf_threshold += QCONST16(.1f,15);
   if (nbAvailableBytes<35)
      pf_threshold += QCONST16(.1f,15);
   if (st->prefilter_gain > QCONST16(.4f,15))
      pf_threshold -= QCONST16(.1f,15);
   if (st->prefilter_gain > QCONST16(.55f,15))
      pf_threshold -= QCONST16(.1f,15);

   /* Hard threshold at 0.2 */
   pf_threshold = MAX16(pf_threshold, QCONST16(.2f,15));
   if (gain1<pf_threshold)
   {
      gain1 = 0;
      pf_on = 0;
      qg = 0;
   } else {
      /*This block is not gated by a total bits check only because
        of the nbAvailableBytes check above.*/
      if (ABS16(gain1-st->prefilter_gain)<QCONST16(.1f,15))
         gain1=st->prefilter_gain;

#ifdef FIXED_POINT
      qg = ((gain1+1536)>>10)/3-1;
#else
      qg = (int)floor(.5f+gain1*32/3)-1;
#endif
      qg = IMAX(0, IMIN(7, qg));
      gain1 = QCONST16(0.09375f,15)*(qg+1);
      pf_on = 1;
   }
   /*printf("%d %f\n", pitch_index, gain1);*/

   c=0; do {
      int i;
      int offset = mode->shortMdctSize-overlap;
      celt_sig *filtered = in+c*(N+overlap)+overlap;
      celt_sig *original = pre[c]+max_period;
      st->prefilter_period=IMAX(st->prefilter_period, COMBFILTER_MINPERIOD);
      OPUS_COPY(in+c*(N+overlap), st->in_mem+c*(overlap), overlap);
      if (offset)
         comb_filter(filtered, original,
               st->prefilter_period, st->prefilter_period, offset, -st->prefilter_gain, -st->prefilter_gain,
               st->prefilter_tapset, st->prefilter_tapset, NULL, 0, st->arch ARG_QEXT(qext_scale));

      comb_filter(filtered+offset, original+offset,
            st->prefilter_period, pitch_index, N-offset, -st->prefilter_gain, -gain1,
            st->prefilter_tapset, prefilter_tapset, mode->window, overlap, st->arch ARG_QEXT(qext_scale));
      /* The pitch analysis and comb filter only read the saved input.
         Interleave the independent sums while keeping each sample order. */
      for (i=0;i<N;i++)
      {
         before[c] += ABS32(SHR32(original[i], 12));
         after[c] += ABS32(SHR32(filtered[i], 12));
      }
   } while (++c<CC);

   if (CC==2) {
      opus_val16 thresh[2];
      thresh[0] = MULT16_32_Q15(MULT16_16_Q15(QCONST16(.25f, 15), gain1), before[0]) + MULT16_32_Q15(QCONST16(.01f,15), before[1]);
      thresh[1] = MULT16_32_Q15(MULT16_16_Q15(QCONST16(.25f, 15), gain1), before[1]) + MULT16_32_Q15(QCONST16(.01f,15), before[0]);
      /* Don't use the filter if one channel gets significantly worse. */
      if (after[0]-before[0] > thresh[0] || after[1]-before[1] > thresh[1]) cancel_pitch = 1;
      /* Use the filter only if at least one channel gets significantly better. */
      if (before[0]-after[0] <  thresh[0] && before[1]-after[1] < thresh[1]) cancel_pitch = 1;
   } else {
      /* Check that the mono channel actually got better. */
      if (after[0] > before[0]) cancel_pitch = 1;
   }
   /* If needed, revert to a gain of zero. */
   if (cancel_pitch) {
      c=0; do {
         int offset = mode->shortMdctSize-overlap;
         OPUS_COPY(in+c*(N+overlap)+overlap, pre[c]+max_period, N);
         comb_filter(in+c*(N+overlap)+overlap+offset, pre[c]+max_period+offset,
                     st->prefilter_period, pitch_index, overlap, -st->prefilter_gain, -0,
                     st->prefilter_tapset, prefilter_tapset, mode->window, overlap, st->arch ARG_QEXT(qext_scale));
      } while (++c<CC);
      gain1 = 0;
      pf_on = 0;
      qg = 0;
   }

   c=0; do {
      OPUS_COPY(st->in_mem+c*(overlap), in+c*(N+overlap)+N, overlap);

      if (N>max_period)
      {
         OPUS_COPY(prefilter_mem+c*max_period, pre[c]+N, max_period);
      } else {
         OPUS_MOVE(prefilter_mem+c*max_period, prefilter_mem+c*max_period+N, max_period-N);
         OPUS_COPY(prefilter_mem+c*max_period+max_period-N, pre[c]+max_period, N);
      }
   } while (++c<CC);

   RESTORE_STACK;
   *gain = gain1;
   *pitch = pitch_index;
   *qgain = qg;
   return pf_on;
}
```
