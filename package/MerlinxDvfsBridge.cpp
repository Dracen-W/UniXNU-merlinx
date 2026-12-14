/* SPDX-License-Identifier: MIT */
/*
 * MerlinxDvfsBridge.cpp - XNU CLPC perfcontrol bridge to UniXNU-MT6768-common dw_dvfs_abi.
 *
 * Non-invasively hooks XNU's sched_perfcontrol_register_callbacks() (csw + state_update)
 * to collect per-CPU 6-tier QoS utilization windows and feed them into the OS-agnostic
 * MT6768 DVFS governor (UniXNU-MT6768-common/power/) on a 12 ms kernel worker cadence.
 */
#include "dw_power/dw_dvfs_abi.h"
#include "dw_power/dw_pmic_mt6358.h"
#include "dw_power/mt6768_thermal.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
void merlinx_usb_log_line(const char *fmt, ...) __attribute__((weak));
void merlinx_pwrap_lock(void) __attribute__((weak));
void merlinx_pwrap_unlock(void) __attribute__((weak));
int  cpu_number(void);
}

#ifndef CONFIG_XNU_DW_DVFS_ENABLE
#define CONFIG_XNU_DW_DVFS_ENABLE 1
#endif
#ifndef CONFIG_XNU_DW_DVFS_BOOT_HOLD
#define CONFIG_XNU_DW_DVFS_BOOT_HOLD 1
#endif
#ifndef CONFIG_XNU_DW_CPUFREQ_ENABLE
#define CONFIG_XNU_DW_CPUFREQ_ENABLE 1
#endif
#ifndef CONFIG_XNU_DW_CPUFREQ_UP_RATE_MS
#define CONFIG_XNU_DW_CPUFREQ_UP_RATE_MS 12
#endif
#ifndef CONFIG_XNU_DW_CPUFREQ_DOWN_RATE_MS
#define CONFIG_XNU_DW_CPUFREQ_DOWN_RATE_MS 80
#endif
#ifndef CONFIG_XNU_DW_CPUFREQ_HEADROOM_PCT
#define CONFIG_XNU_DW_CPUFREQ_HEADROOM_PCT 125
#endif
#ifndef CONFIG_XNU_DW_CPUFREQ_INPUT_BOOST_MS
#define CONFIG_XNU_DW_CPUFREQ_INPUT_BOOST_MS 80
#endif
#ifndef CONFIG_XNU_DW_GPUFREQ_ENABLE
#define CONFIG_XNU_DW_GPUFREQ_ENABLE 1
#endif
#ifndef CONFIG_XNU_DW_GPUFREQ_IDLE_GATE_MS
#define CONFIG_XNU_DW_GPUFREQ_IDLE_GATE_MS 50
#endif
#ifndef CONFIG_XNU_DW_GPUFREQ_UP_THRESHOLD
#define CONFIG_XNU_DW_GPUFREQ_UP_THRESHOLD 45
#endif
/*
 * Temporary 850 MHz GPU stepless ceiling until Phase 2 thermal/power
 * optimization is complete, at which point this will be raised to 950 MHz.
 * Override at boot via `gpu-max-khz=<kHz>` (e.g., gpu-max-khz=950000).
 */
#ifndef CONFIG_XNU_DW_GPUFREQ_MAX_KHZ
#define CONFIG_XNU_DW_GPUFREQ_MAX_KHZ 850000
#endif
#ifndef CONFIG_XNU_DW_GPUFREQ_STEP_KHZ
#define CONFIG_XNU_DW_GPUFREQ_STEP_KHZ 5000
#endif

namespace {

constexpr int kMaxCpus = 8;
constexpr int kLittleCpuCount = 6; /* MT6768: CPUs 0..5 = Cortex-A55, CPUs 6..7 = Cortex-A75 */
constexpr uint64_t kPostDisplayGraceNs = 15ULL * 1000000000ULL;
constexpr uint32_t kDvfsPollIntervalMs = 40U;

struct alignas(64) PerCpuAcct {
    uint64_t lastTsAbs;
    uint64_t busyAbs[DW_QOS_TIER_COUNT];
    uint64_t idleAbs;
    int32_t  curQos;
    int32_t  peakQos;
};

static PerCpuAcct gCpuAcct[kMaxCpus];
static IOLock    *gDvfsLock = nullptr;
static bool       gStarted = false;
static bool       gDisplayReady = false;
static uint64_t   gDisplayReadyNs = 0;
static mt6768_thermal_state_t gThermalState;
static bool       gThermalActive      = false;
static bool       gThermalLoggedFirst = false;
static int32_t    gLastThermMaxMc     = 0;
static uint8_t    gLastThermHotIdx    = 0U;
static uint8_t    gLastThermLevel     = 0U;

static uintptr_t mapThermalMmio(uint64_t pa, uint64_t len)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, len);
    if (!mem) {
        return 0U;
    }
    IOMemoryMap *map = mem->map();
    if (!map) {
        mem->release();
        return 0U;
    }
    return static_cast<uintptr_t>(map->getVirtualAddress());
}

static uint64_t xnuNowNs(void *)
{
    uint64_t abs = 0, ns = 0;
    clock_get_uptime(&abs);
    absolutetime_to_nanoseconds(abs, &ns);
    return ns;
}

static void xnuUdelay(void *, uint32_t us)
{
    IODelay(us);
}

static void xnuLock(void *)
{
    if (gDvfsLock) {
        IOLockLock(gDvfsLock);
    }
    if (merlinx_pwrap_lock) {
        merlinx_pwrap_lock();
    }
}

static void xnuUnlock(void *)
{
    if (merlinx_pwrap_unlock) {
        merlinx_pwrap_unlock();
    }
    if (gDvfsLock) {
        IOLockUnlock(gDvfsLock);
    }
}

static uint32_t xnuMmioRead32(void *, uintptr_t base, uint32_t offset)
{
    if (!base) {
        return 0U;
    }
    return *reinterpret_cast<volatile uint32_t *>(base + offset);
}

static void xnuMmioWrite32(void *, uintptr_t base, uint32_t offset, uint32_t val)
{
    if (!base) {
        return;
    }
    *reinterpret_cast<volatile uint32_t *>(base + offset) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static void xnuLogLine(void *, const char *msg)
{
    if (merlinx_usb_log_line && msg) {
        merlinx_usb_log_line("%s", msg);
    }
}

/* Map XNU perfcontrol_class_t (6 scheduling buckets + IDLE) to OS-agnostic dw_qos_tier_t. */
static dw_qos_tier_t mapPerfctlClass(perfcontrol_class_t cls)
{
    switch (cls) {
    case PERFCONTROL_CLASS_IDLE:       return DW_QOS_IDLE;
    case PERFCONTROL_CLASS_BACKGROUND: return DW_QOS_BG;
    case PERFCONTROL_CLASS_UTILITY:    return DW_QOS_UT;
    case PERFCONTROL_CLASS_NONUI:      return DW_QOS_DF;
    case PERFCONTROL_CLASS_KERNEL:     return DW_QOS_IN;
    case PERFCONTROL_CLASS_UI:         return DW_QOS_UI;
    case PERFCONTROL_CLASS_ABOVEUI:
    case PERFCONTROL_CLASS_REALTIME:   return DW_QOS_RT;
    default:                           return DW_QOS_DF;
    }
}

static void accountDelta(uint32_t cpu_id, uint64_t timestamp, dw_qos_tier_t off_tier, dw_qos_tier_t on_tier)
{
    if (cpu_id >= static_cast<uint32_t>(kMaxCpus)) {
        return;
    }
    PerCpuAcct &acct = gCpuAcct[cpu_id];
    const uint64_t prev = acct.lastTsAbs;
    acct.lastTsAbs = timestamp;
    if (prev != 0ULL && timestamp > prev) {
        const uint64_t dt = timestamp - prev;
        if (off_tier == DW_QOS_IDLE) {
            __atomic_fetch_add(&acct.idleAbs, dt, __ATOMIC_RELAXED);
        } else if (off_tier >= 0 && off_tier < DW_QOS_TIER_COUNT) {
            __atomic_fetch_add(&acct.busyAbs[off_tier], dt, __ATOMIC_RELAXED);
            int32_t curPeak = __atomic_load_n(&acct.peakQos, __ATOMIC_RELAXED);
            if (static_cast<int32_t>(off_tier) > curPeak) {
                __atomic_store_n(&acct.peakQos, static_cast<int32_t>(off_tier), __ATOMIC_RELAXED);
            }
        }
    }
    __atomic_store_n(&acct.curQos, static_cast<int32_t>(on_tier), __ATOMIC_RELAXED);
    if (on_tier >= 0) {
        int32_t curPeak = __atomic_load_n(&acct.peakQos, __ATOMIC_RELAXED);
        if (static_cast<int32_t>(on_tier) > curPeak) {
            __atomic_store_n(&acct.peakQos, static_cast<int32_t>(on_tier), __ATOMIC_RELAXED);
        }
    }
}

/* IRQ-disabled XNU CLPC context-switch callback: strictly lock-free atomics only. */
static void merlinxPerfCsw(perfcontrol_event event,
                           uint32_t cpu_id,
                           uint64_t timestamp,
                           uint32_t flags,
                           struct perfcontrol_thread_data *offcore_thread,
                           struct perfcontrol_thread_data *oncore_thread,
                           struct perfcontrol_cpu_counters *cpu_counters,
                           void *unused)
{
    (void)event;
    (void)flags;
    (void)cpu_counters;
    (void)unused;
    dw_qos_tier_t off_t = offcore_thread ? mapPerfctlClass(offcore_thread->perfctl_class) : DW_QOS_IDLE;
    dw_qos_tier_t on_t  = oncore_thread  ? mapPerfctlClass(oncore_thread->perfctl_class)  : DW_QOS_IDLE;
    accountDelta(cpu_id, timestamp, off_t, on_t);
}

/* IRQ-disabled XNU CLPC quantum-expiry / QoS-update callback: catches 100%-busy threads. */
static void merlinxPerfStateUpdate(perfcontrol_event event,
                                   uint32_t cpu_id,
                                   uint64_t timestamp,
                                   uint32_t flags,
                                   struct perfcontrol_thread_data *thread_data,
                                   void *unused)
{
    (void)event;
    (void)flags;
    (void)unused;
    dw_qos_tier_t tier = thread_data ? mapPerfctlClass(thread_data->perfctl_class) : DW_QOS_DF;
    accountDelta(cpu_id, timestamp, tier, tier);
}

static void collectClusterSample(int first_cpu, int last_cpu, uint64_t now_ns, uint64_t window_ns,
                                 dw_cpu_window_sample_t *out)
{
    memset(out, 0, sizeof(*out));
    out->now_ns = now_ns;
    out->window_ns = window_ns;
    out->peak_qos = DW_QOS_IDLE;

    uint64_t max_core_busy = 0;
    for (int c = first_cpu; c <= last_cpu && c < kMaxCpus; ++c) {
        PerCpuAcct &acct = gCpuAcct[c];
        uint64_t core_busy_ns[DW_QOS_TIER_COUNT];
        uint64_t core_total_busy = 0;
        for (int q = 0; q < DW_QOS_TIER_COUNT; ++q) {
            uint64_t abs_dt = __atomic_exchange_n(&acct.busyAbs[q], 0ULL, __ATOMIC_RELAXED);
            uint64_t ns_dt = 0;
            absolutetime_to_nanoseconds(abs_dt, &ns_dt);
            core_busy_ns[q] = ns_dt;
            core_total_busy += ns_dt;
        }
        uint64_t idle_abs = __atomic_exchange_n(&acct.idleAbs, 0ULL, __ATOMIC_RELAXED);
        uint64_t idle_ns = 0;
        absolutetime_to_nanoseconds(idle_abs, &idle_ns);

        int32_t peak = __atomic_exchange_n(&acct.peakQos, DW_QOS_IDLE, __ATOMIC_RELAXED);
        int32_t cur  = __atomic_load_n(&acct.curQos, __ATOMIC_RELAXED);
        if (cur > peak) {
            peak = cur;
        }
        /* If a core stayed continuously running without a switch, credit the full window */
        if (core_total_busy == 0ULL && idle_ns == 0ULL && cur >= 0 && cur < DW_QOS_TIER_COUNT) {
            core_busy_ns[cur] = window_ns;
            core_total_busy = window_ns;
        }
        if (peak > static_cast<int32_t>(out->peak_qos)) {
            out->peak_qos = static_cast<dw_qos_tier_t>(peak);
        }
        if (core_total_busy >= max_core_busy) {
            max_core_busy = core_total_busy;
            for (int q = 0; q < DW_QOS_TIER_COUNT; ++q) {
                out->busy_ns[q] = core_busy_ns[q];
            }
            out->idle_ns = idle_ns;
        }
    }
}

static void pollThermalOnce(void)
{
    if (!gThermalActive) {
        return;
    }
    mt6768_thermal_sample_t samp;
    if (!mt6768_thermal_read_all(&gThermalState, &samp)) {
        return;
    }
    gLastThermMaxMc  = samp.max_mc;
    gLastThermHotIdx = samp.hottest_sensor;

    if (!gThermalLoggedFirst) {
        gThermalLoggedFirst = true;
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line(
                "[THERM] TS1..8(C): %d,%d,%d,%d,%d,%d,%d,%d mask=0x%02x max=%d.%dC(TS%u)\n",
                samp.temp_mc[0] / 1000, samp.temp_mc[1] / 1000,
                samp.temp_mc[2] / 1000, samp.temp_mc[3] / 1000,
                samp.temp_mc[4] / 1000, samp.temp_mc[5] / 1000,
                samp.temp_mc[6] / 1000, samp.temp_mc[7] / 1000,
                samp.valid_mask,
                samp.max_mc / 1000, (samp.max_mc < 0 ? -samp.max_mc : samp.max_mc) % 1000 / 100,
                static_cast<unsigned>(samp.hottest_sensor + 1U));
        }
    }

    mt6768_thermal_caps_t caps;
    if (mt6768_thermal_eval_caps(&gThermalState, samp.max_mc, &caps)) {
        gLastThermLevel = caps.level;
        for (uint32_t d = 0U; d < DW_DOMAIN_COUNT; ++d) {
            dw_dvfs_set_thermal_cap(static_cast<dw_power_domain_t>(d), caps.cap_khz[d]);
        }
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line(
                "[THERM] throttle L%u max=%d.%dC(TS%u) caps=(A55=%u A75=%u GPU=%u MHz)\n",
                static_cast<unsigned>(caps.level),
                samp.max_mc / 1000, (samp.max_mc < 0 ? -samp.max_mc : samp.max_mc) % 1000 / 100,
                static_cast<unsigned>(samp.hottest_sensor + 1U),
                caps.cap_khz[DW_DOMAIN_CPU_LITTLE] / 1000U,
                caps.cap_khz[DW_DOMAIN_CPU_BIG] / 1000U,
                caps.cap_khz[DW_DOMAIN_GPU] / 1000U);
        }
    }
}

static void merlinxDvfsWorker(void *, wait_result_t)
{
    uint64_t prev_ns = xnuNowNs(nullptr);
    uint32_t log_ticks = 0;
    uint32_t therm_ticks = 0;

    for (;;) {
        IOSleep(kDvfsPollIntervalMs);
        const uint64_t now_ns = xnuNowNs(nullptr);
        const uint64_t win_ns = (now_ns > prev_ns) ? (now_ns - prev_ns) : 40000000ULL;
        prev_ns = now_ns;

        if (gDisplayReady && gDisplayReadyNs != 0ULL && (now_ns - gDisplayReadyNs) >= kPostDisplayGraceNs) {
            gDisplayReadyNs = 0ULL;
            dw_dvfs_set_boot_hold(false);
            if (merlinx_usb_log_line) {
                merlinx_usb_log_line("[DVFS] post-boot settle done -> dynamic DVFS active\n");
            }
        }

        if (++therm_ticks >= 25U) { /* ~1s die thermal poll */
            therm_ticks = 0U;
            pollThermalOnce();
        }

        dw_cpu_window_sample_t lit_s, big_s;
        collectClusterSample(0, kLittleCpuCount - 1, now_ns, win_ns, &lit_s);
        collectClusterSample(kLittleCpuCount, kMaxCpus - 1, now_ns, win_ns, &big_s);
        (void)dw_dvfs_report_cpu_window(&lit_s, &big_s);

        if (++log_ticks >= 250U) { /* ~10s periodic summary only when active */
            log_ticks = 0;
            dw_dvfs_stats_t st;
            dw_dvfs_get_stats(&st);
            if (st.active && merlinx_usb_log_line) {
                const int32_t t_w = gLastThermMaxMc / 1000;
                const int32_t t_f = ((gLastThermMaxMc < 0 ? -gLastThermMaxMc : gLastThermMaxMc) % 1000) / 100;
                merlinx_usb_log_line(
                    "[DVFS] A55=%uMHz(%umV) A75=%uMHz(%umV) CCI=%uMHz GPU=%uMHz tr=(%llu,%llu,%llu) boost=%llu T=%d.%dC(TS%u/L%u)\n",
                    st.cur_freq_khz[DW_DOMAIN_CPU_LITTLE] / 1000U,
                    st.cur_volt_uv[DW_DOMAIN_CPU_LITTLE] / 1000U,
                    st.cur_freq_khz[DW_DOMAIN_CPU_BIG] / 1000U,
                    st.cur_volt_uv[DW_DOMAIN_CPU_BIG] / 1000U,
                    st.cur_freq_khz[DW_DOMAIN_CCI] / 1000U,
                    st.cur_freq_khz[DW_DOMAIN_GPU] / 1000U,
                    (unsigned long long)st.transitions[DW_DOMAIN_CPU_LITTLE],
                    (unsigned long long)st.transitions[DW_DOMAIN_CPU_BIG],
                    (unsigned long long)st.transitions[DW_DOMAIN_GPU],
                    (unsigned long long)st.boost_events,
                    t_w, t_f,
                    static_cast<unsigned>(gLastThermHotIdx + 1U),
                    static_cast<unsigned>(gLastThermLevel));
            }
        }
    }
}

} // namespace

extern "C" void merlinx_dvfs_start(volatile uint8_t *apmixed_base, volatile uint8_t *pwrap_base)
{
    if (gStarted || !apmixed_base || !pwrap_base) {
        return;
    }
    unsigned enable_arg = CONFIG_XNU_DW_DVFS_ENABLE ? 1U : 0U;
    (void)PE_parse_boot_argn("dw_dvfs", &enable_arg, sizeof(enable_arg));
    if (enable_arg == 0U) {
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line("[DVFS] disabled via dw_dvfs=0\n");
        }
        return;
    }

    gDvfsLock = IOLockAlloc();
    if (!gDvfsLock) {
        return;
    }
    for (int c = 0; c < kMaxCpus; ++c) {
        gCpuAcct[c].curQos  = DW_QOS_IDLE;
        gCpuAcct[c].peakQos = DW_QOS_IDLE;
    }

    dw_dvfs_platform_ops_t ops = {
        .now_ns       = xnuNowNs,
        .udelay       = xnuUdelay,
        .lock         = xnuLock,
        .unlock       = xnuUnlock,
        .mmio_read32  = xnuMmioRead32,
        .mmio_write32 = xnuMmioWrite32,
        .log_line     = xnuLogLine,
        .ctx          = nullptr,
        .apmixed_base = reinterpret_cast<uintptr_t>(apmixed_base),
        .pwrap_base   = reinterpret_cast<uintptr_t>(pwrap_base),
    };

    dw_dvfs_tuning_t tuning;
    dw_dvfs_default_tuning(&tuning);
    tuning.cpu_up_rate_limit_ms   = CONFIG_XNU_DW_CPUFREQ_UP_RATE_MS;
    tuning.cpu_down_rate_limit_ms = CONFIG_XNU_DW_CPUFREQ_DOWN_RATE_MS;
    tuning.cpu_headroom_pct       = CONFIG_XNU_DW_CPUFREQ_HEADROOM_PCT;
    tuning.input_boost_ms         = CONFIG_XNU_DW_CPUFREQ_INPUT_BOOST_MS;
    unsigned gpu_max_khz = CONFIG_XNU_DW_GPUFREQ_MAX_KHZ;
    (void)PE_parse_boot_argn("gpu-max-khz", &gpu_max_khz, sizeof(gpu_max_khz));
    tuning.gpu_idle_gate_ms       = CONFIG_XNU_DW_GPUFREQ_IDLE_GATE_MS;
    tuning.gpu_up_threshold_pct   = CONFIG_XNU_DW_GPUFREQ_UP_THRESHOLD;
    tuning.gpu_max_freq_khz       = gpu_max_khz;
    tuning.gpu_step_khz           = CONFIG_XNU_DW_GPUFREQ_STEP_KHZ;
    tuning.enable_cpu_dvfs        = (CONFIG_XNU_DW_CPUFREQ_ENABLE != 0);
    tuning.enable_gpu_dvfs        = (CONFIG_XNU_DW_GPUFREQ_ENABLE != 0);
    tuning.start_in_boot_hold     = (CONFIG_XNU_DW_DVFS_BOOT_HOLD != 0);

    if (dw_dvfs_init(DW_DVFS_ABI_VERSION, &ops, &tuning) != 0) {
        return;
    }

    /* Register non-invasive XNU CLPC perfcontrol callbacks */
    struct sched_perfcontrol_callbacks cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.version      = SCHED_PERFCONTROL_CALLBACKS_VERSION_CURRENT;
    cbs.csw          = merlinxPerfCsw;
    cbs.state_update = merlinxPerfStateUpdate;
    sched_perfcontrol_register_callbacks(&cbs, 0);

    unsigned therm_enable = 1U;
    (void)PE_parse_boot_argn("merlinx-thermal", &therm_enable, sizeof(therm_enable));
    if (therm_enable != 0U) {
        mt6768_thermal_ops_t tops = {
            .mmio_read32   = xnuMmioRead32,
            .mmio_write32  = xnuMmioWrite32,
            .udelay        = xnuUdelay,
            .ctx           = nullptr,
            .thermal_base  = mapThermalMmio(MT6768_THERMAL_PA, 0x1000ULL),
            .auxadc_base   = mapThermalMmio(MT6768_AUXADC_PA, 0x1000ULL),
            .apmixed_base  = reinterpret_cast<uintptr_t>(apmixed_base),
            .infracfg_base = mapThermalMmio(MT6768_INFRACFG_AO_PA, 0x1000ULL),
            .efuse_base    = mapThermalMmio(MT6768_EFUSE_PA, 0x1000ULL),
        };
        if (mt6768_thermal_init(&gThermalState, &tops)) {
            gThermalActive = true;
            if (merlinx_usb_log_line) {
                merlinx_usb_log_line(
                    "[THERM] MT6768 8-sensor init ok (efuse=%d degc=%d ge=%d oe=%d slope=%d%s)\n",
                    gThermalState.cal.efuse_valid ? 1 : 0,
                    gThermalState.cal.degc_cali,
                    gThermalState.cal.adc_ge,
                    gThermalState.cal.adc_oe,
                    gThermalState.cal.o_slope,
                    gThermalState.cal.o_slope_sign ? "-" : "+");
            }
        } else if (merlinx_usb_log_line) {
            merlinx_usb_log_line("[THERM] MT6768 thermal init failed\n");
        }
    } else if (merlinx_usb_log_line) {
        merlinx_usb_log_line("[THERM] disabled via merlinx-thermal=0\n");
    }

    gStarted = true;

    thread_t worker = nullptr;
    if (kernel_thread_start(merlinxDvfsWorker, nullptr, &worker) == KERN_SUCCESS && worker) {
        thread_deallocate(worker);
    }
    if (merlinx_usb_log_line) {
        merlinx_usb_log_line("[DVFS] MT6768 governor started (boot_hold=%d cpu=%d gpu=%d gpu_max=%u kHz step=%u kHz)\n",
            tuning.start_in_boot_hold ? 1 : 0,
            tuning.enable_cpu_dvfs ? 1 : 0,
            tuning.enable_gpu_dvfs ? 1 : 0,
            tuning.gpu_max_freq_khz,
            tuning.gpu_step_khz);
    }
}

extern "C" void merlinx_dvfs_notify_display_ready(void)
{
    if (!gStarted || gDisplayReady) {
        return;
    }
    gDisplayReady = true;
    gDisplayReadyNs = xnuNowNs(nullptr);
    if (merlinx_usb_log_line) {
        merlinx_usb_log_line("[DVFS] LockScreen frame 1 ready -> holding full speed for 15s settle\n");
    }
}

extern "C" void merlinx_dvfs_notify_input_boost(void)
{
    if (!gStarted) {
        return;
    }
    dw_dvfs_boost(DW_QOS_UI, CONFIG_XNU_DW_CPUFREQ_INPUT_BOOST_MS, xnuNowNs(nullptr));
}

extern "C" int merlinx_dvfs_current_qos_tier(void)
{
    if (!gStarted) {
        return DW_QOS_DF;
    }
    const int cpu = cpu_number();
    if (cpu < 0 || cpu >= kMaxCpus) {
        return DW_QOS_DF;
    }
    return __atomic_load_n(&gCpuAcct[cpu].curQos, __ATOMIC_RELAXED);
}

extern "C" void merlinx_dvfs_report_gpu_window(uint64_t now_ns,
                                               uint64_t busy_ns,
                                               uint64_t total_ns,
                                               uint64_t idle_streak_ns,
                                               int peak_qos,
                                               bool *out_want_power_gate)
{
    if (!gStarted) {
        return;
    }
    dw_gpu_window_sample_t s;
    s.now_ns         = now_ns;
    s.busy_ns        = busy_ns;
    s.total_ns       = total_ns;
    s.idle_streak_ns = idle_streak_ns;
    s.peak_qos       = (peak_qos >= DW_QOS_IDLE && peak_qos < DW_QOS_TIER_COUNT)
                           ? static_cast<dw_qos_tier_t>(peak_qos)
                           : DW_QOS_IDLE;
    dw_gpu_decision_t dec;
    if (dw_dvfs_report_gpu_window(&s, &dec) == 0 && out_want_power_gate) {
        *out_want_power_gate = dec.want_power_gate;
    }
}
