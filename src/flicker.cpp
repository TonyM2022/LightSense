// ---------------- 闪烁度量层实现 ----------------
// 指标:
//   Flicker %    : 相对峰谷幅度 (IEEE 1789 Percent Flicker = 国标波动深度)
//   Flicker Index: 均值以上面积/总面积 (IEEE 1789, 时域)
//   Pst (LM)     : IEC TR 61547-1 谱估计 Pst = sqrt(Σ (m_k·H(f_k))²)
//                  双分支多分辨率 FFT:
//                    - 低频高分辨率分支 (625 Hz, 2048 点滑窗 3.28 s, 分辨率 0.305 Hz) 计算 0.9~80 Hz Pst^LM
//                    - 主分支 (20 ksps, 4096 点, 分辨率 4.88 Hz) 负责前 ~3.3 s 预热兜底、SVM 与全频谱展示
//   SVM          : IEC TR 63158 频闪可见度 SVM = (Σ (C_m/T(f_m))^3.7)^(1/3.7), 80~2000 Hz
//                  T(f) = 2.865e-5·f^1.543 + 0.225 (50% 人群可见阈)
//   Freq / Zone  : FFT 主频 (<80 Hz 由低频分支细化, 仅展示) + 综合判定 (v1.1: 光照量程前置否决 +
//                  Pst^LM ≤ 1 + SVM ≤ 0.4; 波动深度仅展示)
// 网页快照: 每个报告窗口填充最新波形包络/平均频谱/指标, 供 webdash 层推送
#include <Arduino.h>
#include <math.h>
#include <Preferences.h>
#include <arduinoFFT.h>
#include "config.h"
#include "flicker.h"

// FFT 缓存 (主分支与低频分支分时复用 vReal/vImag)
static float vReal[FFT_SIZE];                              // 实部 / 幅度谱
static float vImag[FFT_SIZE];                              // 虚部
static float specAccum[FFT_SIZE / 2 + 1];                  // 报告窗口内频谱累加
static ArduinoFFT<float> FFT(vReal, vImag, FFT_SIZE, (float)SAMPLE_RATE_HZ);
static ArduinoFFT<float> fftLF(vReal, vImag, LF_FFT_SIZE, LF_SAMPLE_RATE_HZ);

// ---------------- 低频抽取抗混叠滤波器 (4阶 Butterworth @ 2.5 ksps) ----------------
// 20 ksps 先经 8 点均值预抽取至 2.5 ksps, 再由 2 级双二阶 (Biquad) 滤除 >115 Hz 成分,
// 最后 4× 抽取至 625 Hz。在 2.5 ksps 下 K=tan(π·115/2500)≈0.1455, 数值条件良好;
// 对 625 Hz 采样下的混叠边界 (≥545 Hz) 衰减 >52 dB, 消除 100/500/1000 Hz 谐波混叠
typedef struct {
    double b0, b1, b2, a1, a2;
    double z1, z2;
} LfBiquad;

static LfBiquad lfSec1 = {};
static LfBiquad lfSec2 = {};
static bool lfLpfInit = false;
static bool lfPrimed = false;
static volatile bool lfResetPending = false;
static float lfRing[LF_FFT_SIZE];                          // 625 Hz 滑窗循环缓冲 (8 KB)
static uint16_t lfWriteIdx = 0;
static uint16_t lfFilled = 0;
static uint8_t lfPostCnt = 0;

// 窗口统计
static uint16_t winMax = 0;                                // 窗口内最大值
static uint16_t winMin = 4095;                             // 窗口内最小值
static uint32_t winSum = 0;                                // 窗口内总和
static uint32_t winCount = 0;                              // 窗口内样本数
static float winAboveMean = 0.0f;                          // 均值以上面积和 (Flicker Index)
static uint8_t winBlocks = 0;                              // 窗口内已处理块数 (频谱平均)

// 末块波形包络: 每 WAVE_SEG 点取 min/max (4096 点 → WEB_WAVE_POINTS 段)
#define WAVE_SEG (FFT_SIZE / WEB_WAVE_POINTS)
static float lastWmin[WEB_WAVE_POINTS];
static float lastWmax[WEB_WAVE_POINTS];

// 网页快照 (flickerReport 填充)
static FlickerSnapshot snap;

// 参考照度线性标定 (NVS) 与自然光背景直流基线
static Preferences calPrefs;
static float calSlope = LUX_CAL_DEFAULT_SLOPE;
static float calOffset = LUX_CAL_DEFAULT_OFFSET;
static volatile float bgDcAdc = 0.0f;

static void lfCalcButterworthBiquad(LfBiquad *sec, double fc, double fs, double invQ)
{
    constexpr double LF_PI = 3.14159265358979323846;
    double K = tan(LF_PI * fc / fs);
    double K2 = K * K;
    double norm = 1.0 / (1.0 + invQ * K + K2);
    sec->b0 = K2 * norm;
    sec->b1 = 2.0 * sec->b0;
    sec->b2 = sec->b0;
    sec->a1 = 2.0 * (K2 - 1.0) * norm;
    sec->a2 = (1.0 - invQ * K + K2) * norm;
    sec->z1 = 0.0;
    sec->z2 = 0.0;
}

static void lfLpfInitCoeffs(void)
{
    const double fsPre = (double)SAMPLE_RATE_HZ / (double)LF_PRE_DECIM;
    // 4阶 Butterworth 两对共轭极点: 1/Q1 = 2*cos(3π/8), 1/Q2 = 2*cos(π/8)
    lfCalcButterworthBiquad(&lfSec1, (double)LF_LPF_FC_HZ, fsPre, 0.7653668647301795);
    lfCalcButterworthBiquad(&lfSec2, (double)LF_LPF_FC_HZ, fsPre, 1.8477590650225735);
    lfLpfInit = true;
}

static void lfPrimeBiquad(LfBiquad *sec, double x0)
{
    sec->z1 = (1.0 - sec->b0) * x0;
    sec->z2 = (sec->b2 - sec->a2) * x0;
}

static double lfStepBiquad(LfBiquad *sec, double x)
{
    double y = sec->b0 * x + sec->z1;
    sec->z1 = sec->b1 * x - sec->a1 * y + sec->z2;
    sec->z2 = sec->b2 * x - sec->a2 * y;
    return y;
}

static void lfApplyResetIfPending(void)
{
    if (!lfResetPending)
        return;
    lfResetPending = false;
    lfWriteIdx = 0;
    lfFilled = 0;
    lfPostCnt = 0;
    lfPrimed = false;
    lfSec1.z1 = lfSec1.z2 = 0.0;
    lfSec2.z1 = lfSec2.z2 = 0.0;
}

static void processLowFreqBlock(const float *samples)
{
    lfApplyResetIfPending();
    if (!lfLpfInit)
        lfLpfInitCoeffs();

    uint32_t idx = 0;
    const uint32_t preCount = FFT_SIZE / LF_PRE_DECIM;
    for (uint32_t p = 0; p < preCount; p++)
    {
        float acc = 0.0f;
        for (uint32_t m = 0; m < LF_PRE_DECIM; m++)
            acc += samples[idx++];
        double x = (double)acc * (1.0 / (double)LF_PRE_DECIM);

        if (!lfPrimed)
        {
            lfPrimeBiquad(&lfSec1, x);
            lfPrimeBiquad(&lfSec2, x);
            lfPrimed = true;
        }
        double y = lfStepBiquad(&lfSec1, x);
        y = lfStepBiquad(&lfSec2, y);

        if (++lfPostCnt >= LF_POST_DECIM)
        {
            lfPostCnt = 0;
            lfRing[lfWriteIdx] = (float)y;
            lfWriteIdx = (lfWriteIdx + 1) % LF_FFT_SIZE;
            if (lfFilled < LF_FFT_SIZE)
                lfFilled++;
        }
    }
}

// ---------------- IEC 61000-4-15 人眼闪烁加权 ----------------
// 锚点: Table 2 正弦调制 Pst=1 可见阈值 ΔV/V (%), H(f) = 1/thr(f) (m 为相对调制幅度)
// → 8.8Hz 处 thr=0.25%, H=400: 单独 0.25% 正弦调制贡献 Pst=1 (标定点)
// >35 Hz: 阈值按 IEC 61000-4-15 闪烁仪 35 Hz 六阶 Butterworth 低通滚降外推至 80 Hz, >80 Hz 权重 0
static float flickerWeight(float f)
{
    const float thrF[] = {1.0f, 2.0f, 4.0f, 6.0f, 8.8f, 10.0f,
                          12.0f, 16.0f, 20.0f, 25.0f, 35.0f};
    const float thrM[] = {1.43f, 0.90f, 0.55f, 0.397f, 0.25f, 0.262f,
                          0.312f, 0.482f, 0.70f, 1.14f, 2.58f};
    const uint8_t NPTS = 11;
    const float thr35 = 2.58f;

    if (f < thrF[0]) f = thrF[0];
    if (f > 80.0f) return 0.0f;            // >80 Hz: 超出人眼闪烁融合范围

    if (f > thrF[NPTS - 1])                // 35~80 Hz: 6 阶 Butterworth 滚降 (连续锚定 35 Hz)
    {
        float r = f / thrF[NPTS - 1];
        float r2 = r * r;
        float r6 = r2 * r2 * r2;
        float ratio = sqrtf(0.5f * (1.0f + r6 * r6));
        return 100.0f / (thr35 * ratio);
    }

    for (uint8_t i = 0; i < NPTS - 1; i++)
    {
        if (f <= thrF[i + 1])
        {
            float t = (logf(f) - logf(thrF[i])) /
                      (logf(thrF[i + 1]) - logf(thrF[i]));
            float thr = expf(logf(thrM[i]) +
                             t * (logf(thrM[i + 1]) - logf(thrM[i])));
            return 100.0f / thr;
        }
    }
    return 0.0f;
}

// Hann 主瓣簇提取: 取 3bin 幅度和÷2 恢复真实分量幅度 (Hann 主瓣三bin和恒 ≈ 2|X_peak|,
// bin 中心/偏心误差 <7%), 抛物线插值细分真实频率后返回
static void hannCluster(const float *spec, uint32_t k, float binHz,
                        float *ampOut, float *freqOut)
{
    float amp = (spec[k - 1] + spec[k] + spec[k + 1]) * 0.5f;
    float den = spec[k - 1] - 2.0f * spec[k] + spec[k + 1];
    float delta = (den < -1e-12f) ? 0.5f * (spec[k - 1] - spec[k + 1]) / den
                                  : 0.0f;
    if (delta > 0.5f)  delta = 0.5f;
    if (delta < -0.5f) delta = -0.5f;
    *ampOut = amp;
    *freqOut = ((float)k + delta) * binHz;
}

// 由频谱计算 Pst^LM 谱估计 (主分支兜底与低频高分辨率分支共用)
// 逐"分量簇"加权而非逐 bin: Hann 主瓣跨 ~4 bin, 避免非 bin 中心泄漏被重复计入
static float pstFromSpectrum(const float *spec, float dcRef,
                             uint32_t binMin, uint32_t binMax, float binHz,
                             bool compensateLpf,
                             float *peakFreqOut, float *peakModOut)
{
    float s = 0.0f;
    float bestAmp = 0.0f;
    float bestFreq = 0.0f;
    uint32_t k = binMin;
    while (k <= binMax)
    {
        if (spec[k] >= spec[k - 1] && spec[k] >= spec[k + 1])   // 局部极大 → 一个分量
        {
            float amp = 0.0f, f = 0.0f;
            hannCluster(spec, k, binHz, &amp, &f);
            float mk = 2.0f * amp / dcRef;
            if (compensateLpf)
            {
                // 补偿 8 点预抽取 sinc 与 4 阶 Butterworth LPF 在 ≤80 Hz 的微小滚降
                float r = f / LF_LPF_FC_HZ;
                float r2 = r * r;
                float r4 = r2 * r2;
                float lpfComp = sqrtf(1.0f + r4 * r4);
                float sincArg = 3.14159265f * f * (float)LF_PRE_DECIM / (float)SAMPLE_RATE_HZ;
                float sincComp = (sincArg > 1e-4f) ? (sincArg / sinf(sincArg)) : 1.0f;
                mk *= lpfComp * sincComp;
            }
            if (amp > bestAmp)
            {
                bestAmp = amp;
                bestFreq = f;
            }
            float wk = flickerWeight(f);
            s += (mk * wk) * (mk * wk);
            k += 3;                              // 跳过本主瓣, 避免泄漏项重复计入
        }
        else
        {
            k++;
        }
    }
    if (peakFreqOut) *peakFreqOut = bestFreq;
    if (peakModOut)  *peakModOut  = (dcRef > 0.0f) ? (2.0f * bestAmp / dcRef) : 0.0f;
    return sqrtf(s);
}

// SVM 频闪可见阈函数 (IEC TR 63158): T(f) = 2.865e-5·f^1.543 + 0.225
// 单位为相对调制幅度, 50% 人群检出概率; 随频率单调上升 (高频越不敏感)
static float svmThreshold(float f)
{
    return 2.865e-5f * powf(f, 1.543f) + 0.225f;
}

// 由频谱计算 SVM (IEC TR 63158): SVM = (Σ (C_m/T(f_m))^3.7)^(1/3.7), 80~2000 Hz
// 分量提取与 pstFromSpectrum 相同 (主瓣簇 3bin 幅度和÷2 + 抛物线插值定频),
// 仅求和指数 (3.7 次 Minkowski 范数, 强分量主导) 与频段 (SVM_BIN_MIN~MAX) 不同
static float svmFromSpectrum(const float *spec, float dcRef)
{
    float s = 0.0f;
    uint32_t k = SVM_BIN_MIN;
    while (k <= SVM_BIN_MAX)
    {
        if (spec[k] >= spec[k - 1] && spec[k] >= spec[k + 1])   // 局部极大 → 一个分量
        {
            float amp = 0.0f, f = 0.0f;
            hannCluster(spec, k, FFT_BIN_HZ, &amp, &f);
            float x = (2.0f * amp / dcRef) / svmThreshold(f);
            if (x > 0.0f)
                s += powf(x, 3.7f);
            k += 3;                              // 跳过本主瓣
        }
        else
        {
            k++;
        }
    }
    return (s > 0.0f) ? powf(s, 1.0f / 3.7f) : 0.0f;
}

// ---------------- 综合判定 (光照前置 + Pst^LM + SVM, v1.1) ----------------
// 光照量程前置否决: 窗口均值 ADC 码过暗/过亮时 Pst/SVM 数据无效, 直接判光照异常
//   过暗: DC 基准过小噪声底虚高; 过亮: 接近满量程削顶引入假谐波
// 双指标口径 (v0.9): Pst^LM ≤ 1 (IEC TR 61547-1) + SVM ≤ 0.4 (IEC TR 63158 / EU 2024)
// 频闪仪页入参为 1s 窗值, 教室侧为全窗均值; 波动深度与主频仅展示不判定
uint8_t flickerVerdict(float pst, float svm, float vavg)
{
    if (vavg < (float)ADC_DARK_LIMIT)   return FV_DARK;
    if (vavg > (float)ADC_BRIGHT_LIMIT) return FV_BRIGHT;

    bool pstOK = (pst <= 1.0f);
    bool svmOK = (svm <= 0.4f);

    if (pstOK && svmOK)  return FV_PASS;
    if (!pstOK && svmOK) return FV_FAIL_PST;
    if (pstOK && !svmOK) return FV_FAIL_SVM;
    return FV_FAIL_BOTH;
}

void flickerResetWindow(void)
{
    winMax = 0;
    winMin = 4095;
    winSum = 0;
    winCount = 0;
    winAboveMean = 0.0f;
    winBlocks = 0;
    for (uint32_t k = 0; k <= FFT_SIZE / 2; k++)
        specAccum[k] = 0.0f;
}

void flickerResetLowFreq(void)
{
    // 只置标志, 由主循环 flickerProcessBlock/Report 执行实际清零, 避免与网页任务并发写缓冲
    lfResetPending = true;
}

void flickerProcessBlock(const float *samples)
{
    // 0. 低频分支抽取 (20 ksps → 625 Hz 滑窗)
    processLowFreqBlock(samples);

    // 1. 时域统计 + 波形包络降采样 (每 WAVE_SEG 点取 min/max)
    uint32_t sum = 0;
    uint16_t bMax = 0;
    uint16_t bMin = 4095;
    uint16_t segMin = 4095;
    uint16_t segMax = 0;
    uint32_t seg = 0;
    for (uint32_t i = 0; i < FFT_SIZE; i++)
    {
        uint16_t v = (uint16_t)samples[i];
        if (v > bMax) bMax = v;
        if (v < bMin) bMin = v;
        if (v > segMax) segMax = v;
        if (v < segMin) segMin = v;
        sum += v;
        vReal[i] = (float)v;

        if ((i % WAVE_SEG) == WAVE_SEG - 1)      // 段末: 保存包络点
        {
            lastWmin[seg] = (float)segMin;
            lastWmax[seg] = (float)segMax;
            seg++;
            segMin = 4095;
            segMax = 0;
        }
    }
    winBlocks++;

    if (bMax > winMax) winMax = bMax;
    if (bMin < winMin) winMin = bMin;
    winSum += sum;
    winCount += FFT_SIZE;

    // 2. Flicker Index 累加: 均值以上面积 (IEEE 1789, 时域)
    //    窗口含大量整周期时无需对齐周期边界
    float mean = (float)sum / (float)FFT_SIZE;
    for (uint32_t i = 0; i < FFT_SIZE; i++)
    {
        float d = vReal[i] - mean;
        if (d > 0.0f) winAboveMean += d;
    }

    // 3. 去直流 + 加 Hann 窗 + FFT (arduinoFFT 库)
    for (uint32_t i = 0; i < FFT_SIZE; i++)
        vImag[i] = 0.0f;
    FFT.dcRemoval();
    FFT.windowing(FFTWindow::Hann, FFTDirection::Forward);
    FFT.compute(FFTDirection::Forward);
    FFT.complexToMagnitude();

    // 4. 幅度谱累加到报告窗口
    for (uint32_t k = 0; k <= FFT_SIZE / 2; k++)
    {
        specAccum[k] += vReal[k];
    }
}

void flickerReport(uint32_t overflow)
{
    // Flicker%: 相对峰谷幅度 (IEEE 1789 定义)
    float flickerPercent = 0.0f;
    if ((winMax + winMin) > 0)
    {
        flickerPercent =
            100.0f * (float)(winMax - winMin) /
            (float)(winMax + winMin);
    }

    // Flicker Index (IEEE 1789): 均值以上面积 / 总面积
    float flickerIndex = (winSum > 0) ? (winAboveMean / (float)winSum) : 0.0f;

    // 在平均频谱中搜索主频峰值 (bin 1 起, 抛物线插值细分)
    // 注: 不用 FFT.setArrays()+majorPeak() —— setArrays 每次报告都
    //     delete[]/new[] 未初始化的窗系数缓存, 而 windowing() 会按旧标志
    //     直接复用该缓存, 堆上垃圾被当作 Hann 系数 (FFT 输出全 NaN 的根因)
    float freq = 0.0f;
    if (winCount > 0)
    {
        uint32_t kMax = 1;
        float mMax = specAccum[1];
        // 主频搜索限定在 5.2 kHz 内 (与 5 kHz 显示频带对齐, 避免 5.5~10 kHz 驱动高频混叠抢占主频)
        uint32_t kSearchMax = (uint32_t)(5200.0f / FFT_BIN_HZ);
        if (kSearchMax >= FFT_SIZE / 2)
            kSearchMax = FFT_SIZE / 2 - 1;
        for (uint32_t k = 2; k <= kSearchMax; k++)
        {
            if (specAccum[k] > mMax)
            {
                mMax = specAccum[k];
                kMax = k;
            }
        }
        if (mMax > 0.0f)
        {
            float ym1 = specAccum[kMax - 1];
            float yp1 = specAccum[kMax + 1];
            float den = ym1 - 2.0f * mMax + yp1;
            float delta = (den < -1e-12f) ? 0.5f * (ym1 - yp1) / den
                                          : 0.0f;
            if (delta > 0.5f)
                delta = 0.5f;
            if (delta < -0.5f)
                delta = -0.5f;
            freq = ((float)kMax + delta) * FFT_BIN_HZ;
        }
    }
    // 纯噪声/无信号保护
    if (isnan(freq) || freq < 0.0f)
        freq = 0.0f;

    // 频谱归一化为单块平均: specAccum 是窗口内 winBlocks 块 FFT 幅度累加,
    // 而 Pst 的 DC 基准 |X_DC| = 窗口均值×N/2 是单块尺度, 两者必须同尺度,
    // 否则 m_k 虚大 winBlocks(=5) 倍 (50Hz 100% 方波 Pst 实测 ~150 的根因)
    if (winBlocks > 1)
    {
        float inv = 1.0f / (float)winBlocks;
        for (uint32_t k = 0; k <= FFT_SIZE / 2; k++)
            specAccum[k] *= inv;
    }

    // Pst^LM (IEC TR 61547-1 谱估计) + SVM (IEC TR 63158)
    // 双分支策略:
    //   - SVM (80~2000 Hz): 使用主分支 (20 ksps, 4096 点, 4.88 Hz) 窗口平均频谱
    //   - Pst^LM (0.9~80 Hz): 低频滑窗满 2048 点 (3.28 s) 后切入低频分支 (0.305 Hz 分辨率),
    //     并在主频 <80 Hz 时顺带细化 freq; 预热前 ~3.3 s 期间使用主分支兜底
    float pst = 0.0f;
    float svm = 0.0f;
    if (winCount > 0)
    {
        float dcRef = ((float)winSum / (float)winCount) *
                      ((float)FFT_SIZE * 0.5f);
        if (dcRef > 0.0f)
        {
            svm = svmFromSpectrum(specAccum, dcRef);

            lfApplyResetIfPending();
            if (lfFilled >= LF_FFT_SIZE)
            {
                double lfSum = 0.0;
                for (uint32_t i = 0; i < LF_FFT_SIZE; i++)
                {
                    float s = lfRing[(lfWriteIdx + i) % LF_FFT_SIZE];
                    vReal[i] = s;
                    vImag[i] = 0.0f;
                    lfSum += (double)s;
                }
                float dcRefLF = (float)(lfSum * 0.5);
                if (dcRefLF > 0.0f)
                {
                    fftLF.dcRemoval();
                    fftLF.windowing(FFTWindow::Hann, FFTDirection::Forward);
                    fftLF.compute(FFTDirection::Forward);
                    fftLF.complexToMagnitude();
                    float lfFreq = 0.0f, lfMod = 0.0f;
                    pst = pstFromSpectrum(vReal, dcRefLF, LF_PST_BIN_MIN, LF_PST_BIN_MAX,
                                          LF_FFT_BIN_HZ, true, &lfFreq, &lfMod);
                    if (freq < 80.0f && lfMod > 0.001f && lfFreq > 0.0f && !isnan(lfFreq))
                        freq = lfFreq;
                }
            }
            else
            {
                pst = pstFromSpectrum(specAccum, dcRef, 1, PST_BIN_MAX, FFT_BIN_HZ,
                                      false, nullptr, nullptr);
            }
        }
    }

    Serial.println();
    Serial.println("------------------");

    Serial.print("Samples  : ");
    Serial.println(winCount);

    Serial.print("Max      : ");
    Serial.println(winMax);

    Serial.print("Min      : ");
    Serial.println(winMin);

    Serial.print("Average  : ");
    Serial.println((float)winSum / (float)winCount, 1);

    Serial.print("Flicker  : ");
    Serial.print(flickerPercent, 2);
    Serial.println(" %");

    Serial.print("FlickerIx: ");
    Serial.println(flickerIndex, 3);

    Serial.print("Pst (LM) : ");
    Serial.println(pst, 3);

    Serial.print("SVM      : ");
    Serial.println(svm, 3);

    Serial.print("Freq     : ");
    Serial.print(freq, 2);
    Serial.println(" Hz");

    // 综合判定: 光照量程前置否决 + Pst^LM ≤ 1 + SVM ≤ 0.4 (v1.1, 与教室测量口径一致)
    snap.vavg = (float)winSum / (float)winCount;
    snap.zone = flickerVerdict(pst, svm, snap.vavg);
    snap.luxEst = flickerAdcToLux(snap.vavg);
    float bg = bgDcAdc;
    snap.bgDcAdc = bg;
    if (bg > 10.0f && snap.vavg > bg + 50.0f)
    {
        snap.bgRatioPct = 100.0f * bg / snap.vavg;
        float kDc = snap.vavg / (snap.vavg - bg);
        snap.pstDeBg = pst * kDc;
        snap.svmDeBg = svm * kDc;
    }
    else
    {
        snap.bgRatioPct = (bg > 10.0f && snap.vavg > 1.0f) ? 100.0f : 0.0f;
        snap.pstDeBg = 0.0f;
        snap.svmDeBg = 0.0f;
    }
    static const char *const zoneStr[] = {"PASS", "FAIL-M", "FAIL-PST", "FAIL-BOTH",
                                          "EXEMPT", "FAIL-SVM", "TOO-DARK", "TOO-BRIGHT"};
    Serial.print("Zone     : Light+Pst+SVM ");
    Serial.println(zoneStr[snap.zone]);
    if (snap.luxEst >= 0.0f)
    {
        Serial.print("LuxEst   : ~");
        Serial.print(snap.luxEst, 0);
        Serial.println(" lx");
    }

    if (overflow > 0)
    {
        Serial.print("Overflow : ");
        Serial.println(overflow);
    }

    Serial.println("------------------");
    Serial.println();

    // 填充网页快照 (重置窗口前完成)
    snap.seq++;
    snap.samples = winCount;
    snap.overflow = overflow;
    snap.vmax = winMax;
    snap.vmin = winMin;
    snap.flickerPercent = flickerPercent;
    snap.flickerIndex = flickerIndex;
    snap.pstLM = pst;
    snap.svm = svm;
    snap.freqHz = freq;
    for (uint32_t g = 0; g < WEB_WAVE_POINTS; g++)
    {
        snap.wmin[g] = lastWmin[g];
        snap.wmax[g] = lastWmax[g];
    }
    // 频谱: 单块平均后按对数频带 max-pool 降采样 (跳过 DC bin 0, 显示上限 5 kHz)
    // 正向映射 bin k -> 组 g = N*ln(k)/ln(KMAX): 组号线性 = 对数线性 (与前端刻度一致);
    // 低频端多组共享同一 bin, 空组延续前一组的值 (阶梯平台), 高频端每组约 27 bin 取 max
    const uint32_t kLogMax = (uint32_t)(5000.0f / FFT_BIN_HZ);
    const float N_OVER_LOGR = (float)WEB_SPEC_POINTS / logf((float)kLogMax);
    int32_t gPrev = -1;
    for (uint32_t k = 1; k <= kLogMax; k++)
    {
        int32_t g = (int32_t)(logf((float)k) * N_OVER_LOGR);
        if (g > WEB_SPEC_POINTS - 1)
            g = WEB_SPEC_POINTS - 1;
        float a = specAccum[k];
        if (g > gPrev)
        {
            for (int32_t q = gPrev + 1; q < g; q++)   // 无 bin 覆盖的组: 延续前值
                snap.spec[q] = (gPrev >= 0) ? snap.spec[gPrev] : 0.0f;
            snap.spec[g] = a;
            gPrev = g;
        }
        else if (a > snap.spec[g])
        {
            snap.spec[g] = a;
        }
    }
    while (gPrev + 1 < (int32_t)WEB_SPEC_POINTS)      // 兜底: 末尾空组
    {
        snap.spec[gPrev + 1] = (gPrev >= 0) ? snap.spec[gPrev] : 0.0f;
        gPrev++;
    }

    flickerResetWindow();
}

const FlickerSnapshot *flickerSnapshot(void)
{
    return &snap;
}

void flickerCalBegin(void)
{
    calPrefs.begin("cal", false);
    calSlope = calPrefs.getFloat("slope", LUX_CAL_DEFAULT_SLOPE);
    calOffset = calPrefs.getFloat("offset", LUX_CAL_DEFAULT_OFFSET);
    calPrefs.end();
    if (!isfinite(calSlope) || calSlope <= 0.0f)
    {
        calSlope = 0.0f;
        calOffset = 0.0f;
    }
    if (!isfinite(calOffset))
        calOffset = 0.0f;
    if (calSlope > 0.0f)
        Serial.printf("LuxCal  : slope=%.5f offset=%.2f\n", calSlope, calOffset);
}

bool flickerCalSet(float slope, float offset)
{
    if (!isfinite(slope) || !isfinite(offset))
        return false;
    if (slope <= 0.0f)
    {
        calSlope = 0.0f;
        calOffset = 0.0f;
    }
    else
    {
        calSlope = slope;
        calOffset = offset;
    }
    calPrefs.begin("cal", false);
    calPrefs.putFloat("slope", calSlope);
    calPrefs.putFloat("offset", calOffset);
    calPrefs.end();
    Serial.printf("LuxCal  : saved slope=%.5f offset=%.2f\n", calSlope, calOffset);
    return true;
}

void flickerCalGet(float *slope, float *offset)
{
    if (slope) *slope = calSlope;
    if (offset) *offset = calOffset;
}

float flickerAdcToLux(float adc)
{
    if (calSlope <= 0.0f)
        return -1.0f;
    float lx = calSlope * adc + calOffset;
    return (lx < 0.0f) ? 0.0f : lx;
}

void flickerBgCaptureFromLast(void)
{
    bgDcAdc = (snap.samples > 0 && snap.vavg > 0.0f) ? snap.vavg : 0.0f;
    Serial.printf("BgLight : captured %.1f ADC\n", (float)bgDcAdc);
}

void flickerBgClear(void)
{
    bgDcAdc = 0.0f;
    Serial.println("BgLight : cleared");
}

float flickerBgGet(void)
{
    return bgDcAdc;
}
