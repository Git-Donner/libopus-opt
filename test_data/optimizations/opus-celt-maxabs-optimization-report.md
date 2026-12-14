# CELT 编码峰值扫描 `celt_encoder_maxabs()` 优化报告

本文对照峰值扫描仍使用标量实现的 CELT 联合优化版，以及当前发布的 **256-bit SVE 四路 `LD4W + FABS` 版**。代码段保留对应版本的原文、条件编译和注释。 [优化前源码包](https://raw.githubusercontent.com/Git-Donner/libopus-opt/13161f973c59ed4762e65b77a1c8c0641b8682c7/test_data/optimizations/opus-celt-integrated-optimizations.zip) · [当前完整 celt_encoder.c](https://raw.githubusercontent.com/Git-Donner/libopus-opt/93f61fb2fd1ef0edd6e968c3cdc7d7f660f09c25/test_data/optimizations/opus-celt-maxabs-sve256-ld4w-fabs/files/celt/celt_encoder.c)

## 1. 优化目标

`celt_encode_with_ec()` 在静音判定前调用两次峰值扫描，分别处理当前输入主体和末尾重叠区。每次扫描都需要返回这段 PCM 样本的最大绝对值。优化集中在扫描循环，静音阈值和重叠区的计算沿用原有代码。

当前实现有两个主要变化。

- 先取样本的绝对值，再比较无符号位模式。每一路向量只维护一个最大值。
- 256-bit SVE 每轮用一条 `LD4W` 加载 32 个样本，分别更新四个向量累加器。四路可以交错执行，各路自己的递推顺序仍由循环保持。

## 2. 优化前的源码

### 2.1 标量峰值函数

浮点构建中，`celt_maxabs_res` 展开为 `celt_maxabs16`。循环逐元素维护 `maxval` 和 `minval`，结束后比较 `maxval` 和 `-minval`，由此得到最大绝对值。例如输入 `[-8, 3, -2]` 时，两条更新链分别得到 `3` 和 `-8`，最后返回 `8`。 [celt/mathops.h 第 85–117 行](https://github.com/Git-Donner/libopus-opt/blob/13161f973c59ed4762e65b77a1c8c0641b8682c7/celt/mathops.h#L85-L117)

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

### 2.2 编码入口调用

以下是优化前 `celt/celt_encoder.c` 第 1973–1980 行。扫描结果与前一帧留下的重叠区峰值合并，再和相应静音阈值比较。 [基线源码包中的 files/celt/celt_encoder.c](https://raw.githubusercontent.com/Git-Donner/libopus-opt/13161f973c59ed4762e65b77a1c8c0641b8682c7/test_data/optimizations/opus-celt-integrated-optimizations.zip)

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

## 3. 优化后的源码

### 3.1 完整峰值扫描实现

以下是发布版 `celt/celt_encoder.c` 第 54–177 行，包含 SVE 路径、NEON 路径、入口选择和特殊值处理。 [发布版源码第 54–177 行](https://github.com/Git-Donner/libopus-opt/blob/93f61fb2fd1ef0edd6e968c3cdc7d7f660f09c25/test_data/optimizations/opus-celt-maxabs-sve256-ld4w-fabs/files/celt/celt_encoder.c#L54-L177)

```c
#if !defined(FIXED_POINT) && defined(__aarch64__) && defined(__ARM_NEON) && \
    defined(OPUS_ARM_PRESUME_NEON_INTR) && defined(__GNUC__) && \
    !defined(OVERRIDE_CELT_MAXABS16) && \
    !defined(__FAST_MATH__) && !defined(__NO_SIGNED_ZEROS__) && \
    (!defined(__FINITE_MATH_ONLY__) || !__FINITE_MATH_ONLY__)
#include <arm_neon.h>

#if defined(OPUS_ARM_MAY_HAVE_SVE256_INTR) && defined(__ARM_FEATURE_SVE)
#include <arm_sve.h>

static OPUS_INLINE svuint32_t celt_maxabs_sve_abs_bits(svbool_t active,
      svfloat32_t samples)
{
   svfloat32_t magnitude;
   /* Only the active lanes are used. Allow a separate destination so GCC
      can consume an LD4W tuple without MOVPRFX copies. */
   __asm__("fabs %0.s, %1/m, %2.s"
         : "=w"(magnitude) : "Upl"(active), "w"(samples));
   return svreinterpret_u32_f32(magnitude);
}

static OPUS_INLINE svuint32_t celt_maxabs_sve_load(svbool_t active,
      const opus_res *x)
{
   return celt_maxabs_sve_abs_bits(active, svld1_f32(active, x));
}

/* The caller has checked that this thread has eight 32-bit lanes. */
static OPUS_INLINE opus_uint32 celt_encoder_maxabs_sve256_bits(
      const opus_res *x, int len)
{
   svbool_t all = svptrue_b32();
   svuint32_t a = svdup_n_u32(0), b = a, c = a, d = a;
   int i = 0;

   for (;i<=len-32;i+=32)
   {
      /* LD4W deinterleaves the 32 samples. Their order does not affect
         the maximum of the unsigned magnitude bits. */
      svfloat32x4_t samples = svld4_f32(all, x+i);
      a = svmax_u32_x(all, a, celt_maxabs_sve_abs_bits(all, svget4_f32(samples, 0)));
      b = svmax_u32_x(all, b, celt_maxabs_sve_abs_bits(all, svget4_f32(samples, 1)));
      c = svmax_u32_x(all, c, celt_maxabs_sve_abs_bits(all, svget4_f32(samples, 2)));
      d = svmax_u32_x(all, d, celt_maxabs_sve_abs_bits(all, svget4_f32(samples, 3)));
   }
   a = svmax_u32_x(all, svmax_u32_x(all, a, b), svmax_u32_x(all, c, d));
   for (;i<=len-8;i+=8)
      a = svmax_u32_x(all, a, celt_maxabs_sve_load(all, x+i));
   if (i<len)
   {
      svbool_t tail = svwhilelt_b32_s32(i, len);
      a = svmax_u32_m(tail, a, celt_maxabs_sve_load(tail, x+i));
   }
   return svmaxv_u32(all, a);
}
#endif

static OPUS_INLINE opus_uint32 celt_encoder_maxabs_neon_bits(
      const opus_res *x, int len)
{
   const uint32x4_t abs_mask = vdupq_n_u32(0x7fffffffU);
   uint32x4_t a = vdupq_n_u32(0), b = a, c = a, d = a;
   opus_uint32 max_bits;
   int i = 0;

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
   return max_bits;
}

static OPUS_INLINE opus_res celt_encoder_maxabs(const opus_res *x, int len)
{
   if (len >= 16)
   {
      opus_uint64 fpcr;
      __asm__ __volatile__("mrs %0, fpcr" : "=r"(fpcr));
      /* Preserve scalar handling of subnormal operands with FZ, IDE or FIZ. */
      if ((fpcr & 0x01008001U) == 0)
      {
         opus_uint32 max_bits;
         /* An unsigned maximum on absolute IEEE float encodings also
            detects NaNs, whose encodings are greater than infinity. */
#if defined(OPUS_ARM_MAY_HAVE_SVE256_INTR) && defined(__ARM_FEATURE_SVE)
         if (len>=32 && svcntw()==8)
            max_bits = celt_encoder_maxabs_sve256_bits(x, len);
         else
#endif
            max_bits = celt_encoder_maxabs_neon_bits(x, len);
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

### 3.2 编码入口调用

新版把第一次扫描的结果先放进 `sample_max`，再与 `st->overlap_max` 比较。两处扫描统一调用 `celt_encoder_maxabs()`。 [发布版源码第 2187–2195 行](https://github.com/Git-Donner/libopus-opt/blob/93f61fb2fd1ef0edd6e968c3cdc7d7f660f09c25/test_data/optimizations/opus-celt-maxabs-sve256-ld4w-fabs/files/celt/celt_encoder.c#L2187-L2195)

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

## 4. SVE 主循环逐步解析

### 4.1 一条 LD4W 读取四个向量

`svld4_f32(all, x+i)` 读取连续的 32 个 `float`。它按下表的方式把样本交错拆进四个向量，表里的索引以当前块起点为零。最大值只取决于这些样本中谁最大，所以这种分配与每 8 个样本分成一组得到相同的块内最大值。

| 累加器 | 第一个 32 样本块中负责的样本索引 |
| --- | --- |
| `a` | 0、4、8、12、16、20、24、28 |
| `b` | 1、5、9、13、17、21、25、29 |
| `c` | 2、6、10、14、18、22、26、30 |
| `d` | 3、7、11、15、19、23、27、31 |

循环从 `i=0` 开始，每轮 `i+=32`。只有 `i<=len-32` 才执行全谓词加载。与早期四路 SVE 版相比，主循环的加载从 4 条 `LD1W` 变成 1 条 `LD4W`，本轮读取的 PCM 总量仍为 128 字节。 [早期四路 SVE 源码](https://github.com/Git-Donner/libopus-opt/blob/7925160c1b4b5f39882f466010fa1370fbc66053/test_data/optimizations/opus-celt-maxabs-sve256/files/celt/celt_encoder.c#L64-L95)

### 4.2 FABS 取绝对值，UMAX 更新每一路

`celt_maxabs_sve_abs_bits()` 用 `FABS` 去掉有效元素的符号，再用 `svreinterpret_u32_f32()` 将原位模式交给 `svmax_u32_x()`。对非负的 IEEE 754 binary32 数值，按无符号位模式排序和按数值排序的结果一致。`reinterpret` 仅改变类型解释，在已检查的汇编里没有对应的转换指令。

GCC 14.2 对完整文件使用纯 intrinsic `svabs_f32_m(samples, active, samples)` 时，主循环仍生成 3 条 `MOVPRFX`。发布版用一小段内联汇编指定 `FABS` 的输入和输出，从而省掉这 3 条指令。加载和最大值归约仍使用 ACLE intrinsic。

同一路的 `UMAX` 需要前一轮的结果，四路之间互相独立，因此 CPU 可以在一条链等待时推进其他链。代价是同时保留四个向量状态，以及循环结束后的合并开销。

从标量实现到当前版本，循环的变化如下。读取范围以完整主循环为例。

| 实现 | 每轮读取 | 保留的状态 | 循环内的核心操作 |
| --- | --- | --- | --- |
| 原标量 | 1 个样本 | 标量最大值、最小值 | 比较并更新两条状态 |
| 128-bit NEON | 16 个样本 | 4 路向量最大值 | 4 次向量加载，清符号位并按无符号大小比较 |
| 第一版 256-bit SVE | 32 个样本 | 4 路向量最大值 | 4 条 `LD1W`，用 `AND` 清符号位再用 `UMAX` 比较 |
| 当前 256-bit SVE | 32 个样本 | 4 路向量最大值 | 1 条 `LD4W`，用 `FABS` 取绝对值再用 `UMAX` 比较 |

### 4.3 合并四路并处理尾部

主循环结束后，先在两层树中完成三次向量 `UMAX`。第一层分别比较 `a/b` 和 `c/d`，第二层合并这两个结果。然后处理剩余的完整 8 样本向量。最后不足 8 个样本时，`svwhilelt_b32_s32(i, len)` 只开启有效元素，谓词加载只读有效地址，`svmax_u32_m()` 保留无效通道上的累加结果。收尾的 `svmaxv_u32()` 把 8 个通道归约成一个标量。

## 5. 路径选择与边界行为

| 条件 | 处理方式 |
| --- | --- |
| 通过 NEON 编译保护和 `FPCR` 检查，SVE 路径已编入，线程向量长度为 256 bit，且 `len >= 32` | 使用四路 SVE。编译条件见第 54–62 行，运行时用 `svcntw()==8` 检查有效向量长度。 |
| 通过 NEON 编译保护和 `FPCR` 检查，且 `len >= 16`，SVE 条件不满足 | 使用 128-bit NEON。 |
| 向量编译保护不满足、`len < 16`，或 `FPCR` 命中 `0x01008001U` | 使用 `celt_maxabs_res()` 的既有实现，保留特定浮点控制模式下的标量行为。 |
| 向量归约结果大于 `0x7f800000U` | 数据中出现了 NaN，回退到原始标量函数，按原输入顺序重算。正无穷本身等于这个阈值。 |
| 向量归约结果为零 | 由 `-x[len-1]` 保留原标量函数的有符号零结果。 |

项目构建必须启用 SVE 源码路径，且该编译单元必须目标化 SVE，现有的 `--enable-sve` 与 `-march=armv8.2-a+sve` 可继续使用。该峰值实现用到的 `LD4W`、`FABS` 和 `UMAX` 都属于 SVE，线程向量长度和指令集支持分别由相应条件控制。

## 6. 已核实的结果

- **指令生成**。AArch64 GCC 14.2 的示例主循环，从原四条 `LD1W` 版的 15 条汇编指令缩到 `LD4W + FABS` 版的 12 条，统计含索引更新、比较和回跳。新版主循环为 1 条 `LD4W`、4 条 `FABS`、4 条 `UMAX` 和 3 条循环控制指令。指令条数与鲲鹏实际执行周期分别看待。
- **算子验证**。QEMU 使用 128、256、512 bit 向量长度，每种比较 163,856 组输入的返回值位模式和 FPSR，覆盖不同长度、尾部、正负零、非规格化值、NaN、无穷和舍入模式。非 256-bit 情况验证了 NEON 回退。
- **编解码输出**。QEMU 以 256-bit SVE 执行 `2ch-48khz-96kbps-20ms` 共 3,100 帧，对照旧四路 SVE 版，编码包、最终熵编码状态和解码 PCM 逐字节一致。新版在鲲鹏上的端到端收益待实测。

本次峰值扫描优化只需替换 `celt/celt_encoder.c`。 [下载发布版完整源码](https://raw.githubusercontent.com/Git-Donner/libopus-opt/93f61fb2fd1ef0edd6e968c3cdc7d7f660f09c25/test_data/optimizations/opus-celt-maxabs-sve256-ld4w-fabs/files/celt/celt_encoder.c) · [下载保留相对路径的源码 ZIP](https://raw.githubusercontent.com/Git-Donner/libopus-opt/93f61fb2fd1ef0edd6e968c3cdc7d7f660f09c25/test_data/optimizations/opus-celt-maxabs-sve256-ld4w-fabs.zip)
