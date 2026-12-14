// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded offline original lifecycle instrument + MT6768 OVL0 L0/L3 scanout alignment +
// MT6768/MT6358 APMIXED PLL CPU/CCI clock boost + FocalTech FT8719 SPI0 glue.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSerialize.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <stdarg.h>
#include <string.h>
#include "MerlinxButtons.h"
#include "MerlinxAudio.h"
#include "MerlinxBacklight.h"
#include "MerlinxBattery.h"

extern "C" {
#include "FtsBoard.h"
#include "FtsHid.h"
#include "FtsProtocol.h"
#include "FtsTouchCore.h"

void native_gop_text(unsigned line, const char *text) __attribute__((weak));
void native_gop_redraw_ring(void) __attribute__((weak));
void native_diag_process_summary(void) __attribute__((weak));
void native_musb_log_printf(const char *fmt, ...) __attribute__((weak));
void native_musb_cmd_append(const char *fmt, ...) __attribute__((weak));
IOReturn armcpu_spi_attach(uint32_t intid, bool edge,
    void (*handler)(void *), void *context, uint32_t *readback,
    uint64_t *router) __attribute__((weak));

int fts_touch_probe(void *board);
extern char fts_touch_rows[4][120];
extern volatile uint32_t fts_touch_stage_req, fts_touch_stage_done;
extern volatile uint32_t fts_touch_step, fts_touch_frames, fts_touch_reads;
extern volatile uint32_t fts_touch_idle, fts_touch_recover, fts_touch_bad;
extern volatile uint32_t fts_touch_contacts, fts_touch_model, fts_touch_version;
extern volatile int fts_touch_error;
extern volatile int fts_touch_last_x, fts_touch_last_y;

extern kmod_info_t g_kernel_kmod_info;
void merlinx_hid_static_init(void) __asm__("__GLOBAL__sub_I_MerlinxHidInput.cpp");
void merlinx_battery_static_init(void) __asm__("__GLOBAL__sub_I_MerlinxBattery.cpp");
IOService *native_hid_input_allocate(void);
IOService *native_hid_touch_allocate(void);
void merlinx_hid_inject_tap(uint16_t x, uint16_t y);
void merlinx_hid_inject_swipe(uint16_t x1, uint16_t y1, uint16_t x2, uint16_t y2, uint32_t steps);
void merlinx_hid_get_stats(
    uint32_t *outStarted,
    uint32_t *outDispatched,
    uint32_t *outFailed,
    int32_t *outLastKr,
    uint16_t *outLastX,
    uint16_t *outLastY,
    uint8_t *outLastContacts,
    uint8_t *outLastFlags);
extern volatile uint32_t native_legacy_retired_frames;
extern volatile uint32_t native_legacy_direct[14];
int merlinx_is_double_buffered(void);
volatile void *merlinx_get_active_scanout_va(volatile void *default_dst);
void merlinx_clean_scanout_range(const volatile void *va, size_t bytes);
void merlinx_present_scanout(void);
}

static volatile uint32_t gInUsbCmd = 0;

extern "C" void merlinx_usb_log_line(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if (native_musb_log_printf) {
        native_musb_log_printf("%s", buf);
    }
    if (gInUsbCmd && native_musb_cmd_append) {
        native_musb_cmd_append("%s", buf);
    }
}

namespace {

static uint32_t gMerlinxGopOsdForce = 0;
static int32_t  gMerlinxRowOffset   = 0;

// MT6768 physical addresses
static constexpr uint64_t kMtkMblockFbBasePa  = 0x7cdb0000ULL;
static constexpr uint64_t kMtkMblockFbSize    = 0x02250000ULL;
static constexpr uint64_t kMtkSimpleFbBasePa  = 0x7d6b0020ULL;
static constexpr uint64_t kMtkSimpleFbSize    = 0x009b6400ULL; // 1088 * 2340 * 4 bytes

static constexpr uint64_t kMtkDispsysBasePa   = 0x14000000ULL;
static constexpr uint64_t kMtkDispsysSize     = 0x00020000ULL;
static constexpr uint32_t kMtkOvl0Off         = 0x0000b000U;
static constexpr uint32_t kMtkOvl02LOff       = 0x0000c000U;

static constexpr uint32_t kOvlSta             = 0x000U;
static constexpr uint32_t kOvlIntEn           = 0x004U;
static constexpr uint32_t kOvlIntSta          = 0x008U;
static constexpr uint32_t kOvlIntFmeCpl       = (1U << 1);
static constexpr uint32_t kOvlEn              = 0x00cU;
static constexpr uint32_t kOvlDatapathCon     = 0x024U;
static constexpr uint32_t kOvlSrcCon          = 0x02cU;

static constexpr uint32_t kOvlL0Con           = 0x030U;
static constexpr uint32_t kOvlL0SrcSize       = 0x038U;
static constexpr uint32_t kOvlL0Offset        = 0x03cU;
static constexpr uint32_t kOvlL0Pitch         = 0x044U;
static constexpr uint32_t kOvlL0Addr          = 0xf40U;

static constexpr uint32_t kOvlL1Addr          = 0xf60U;
static constexpr uint32_t kOvlL2Addr          = 0xf80U;

static constexpr uint32_t kOvlL3Con           = 0x090U;
static constexpr uint32_t kOvlL3SrcSize       = 0x098U;
static constexpr uint32_t kOvlL3Offset        = 0x09cU;
static constexpr uint32_t kOvlL3Pitch         = 0x0a4U;
static constexpr uint32_t kOvlL3Addr          = 0xfa0U;

static constexpr uint32_t kOvlDatapathExtCon  = 0x324U;
static constexpr uint32_t kOvlEL0Addr         = 0xfd0U;

static constexpr uint64_t kMtkTopckgenPa      = 0x10000000ULL;
static constexpr uint64_t kMtkInfracfgAoPa    = 0x10001000ULL;
static constexpr uint64_t kMtkIocfgLmPa       = 0x10002200ULL;
static constexpr uint64_t kMtkPericfgPa       = 0x10003000ULL;
static constexpr uint64_t kMtkGpioBasePa      = 0x10005000ULL;
static constexpr uint64_t kMtkApmixedPa       = 0x1000c000ULL;
static constexpr uint64_t kMtkPwrapPa         = 0x1000d000ULL;
static constexpr uint64_t kMtkSpi0BasePa      = 0x1100a000ULL;

// MT6768 PWRAP WACS2 & MT6358 PMIC / APMIXEDSYS PLL registers
static constexpr uint32_t kPwrapWacs2Cmd      = 0x0c20U;
static constexpr uint32_t kPwrapWacs2Rdata    = 0x0c24U;
static constexpr uint32_t kPwrapWacs2Vldclr   = 0x0c28U;
static constexpr uint32_t kPwrapFsmIdle       = 0U;
static constexpr uint32_t kPwrapFsmWfVldclr   = 6U;

static constexpr uint32_t kArmpllLCon1        = 0x020cU; // ARMPLL_L (Cortex-A75 big cores, VPROC11)
static constexpr uint32_t kArmpllLLCon1       = 0x021cU; // ARMPLL_LL (Cortex-A55 little cores, VPROC12)
static constexpr uint32_t kCcipllCon1         = 0x022cU; // CCIPLL (cache-coherent interconnect)
static constexpr uint32_t kGpupllCon0         = 0x0248U; // MFGPLL / GPUPLL CON0 (bit 0 = EN)
static constexpr uint32_t kGpupllCon1         = 0x024cU; // MFGPLL / GPUPLL CON1 (PCW_CHG | POSDIV | DDS)
static constexpr uint32_t kGpupllPwrCon0      = 0x0254U; // MFGPLL / GPUPLL PWR_CON0 (bit 0 = PWR_ON, bit 1 = ISO)
static constexpr uint32_t kMt6358VgpuDbg0     = 0x151eU; // VGPU actual step (bits 6:0)
static constexpr uint32_t kMt6358VgpuElr0     = 0x1526U; // VGPU target step (bits 6:0)
static constexpr uint32_t kMt6358VsramGpuDbg0 = 0x1be2U; // VSRAM_GPU actual step (bits 14:8)
static constexpr uint32_t kMt6358VsramCon3    = 0x1bf4U; // VSRAM_GPU target step (bits 6:0)

static constexpr uint32_t kMt6358Vproc11Dbg0  = 0x139eU;
static constexpr uint32_t kMt6358Vproc11Elr0  = 0x13a6U;
static constexpr uint32_t kMt6358Vproc12Dbg0  = 0x141eU;
static constexpr uint32_t kMt6358Vproc12Elr0  = 0x1426U;
static constexpr uint32_t kMt6358Vsram11Dbg0  = 0x1b60U;
static constexpr uint32_t kMt6358Vsram11Track = 0x1b64U;
static constexpr uint32_t kMt6358Vsram12Track = 0x1b6cU;
static constexpr uint32_t kMt6358Vsram12Dbg0  = 0x1ba2U;
static constexpr uint32_t kMt6358VsramCon0    = 0x1beeU; // VSRAM_PROC11
static constexpr uint32_t kMt6358VsramCon1    = 0x1bf0U; // VSRAM_PROC12
static constexpr uint32_t kMt6358VoltStepMax  = 99U;     // 1.11875 V (500 mV + 99 * 6.25 mV)

static constexpr uint32_t kSpiCfg0Reg         = 0x0000U;
static constexpr uint32_t kSpiCfg1Reg         = 0x0004U;
static constexpr uint32_t kSpiTxSrcReg        [[maybe_unused]] = 0x0008U;
static constexpr uint32_t kSpiRxDstReg        [[maybe_unused]] = 0x000cU;
static constexpr uint32_t kSpiTxDataReg       = 0x0010U;
static constexpr uint32_t kSpiRxDataReg       = 0x0014U;
static constexpr uint32_t kSpiCmdReg          = 0x0018U;
static constexpr uint32_t kSpiStatus0Reg      = 0x001cU;
static constexpr uint32_t kSpiStatus1Reg      = 0x0020U;
static constexpr uint32_t kSpiPadSelReg       = 0x0024U;
static constexpr uint32_t kSpiCfg2Reg         = 0x0028U;

static constexpr uint32_t kSpiCmdAct          = (1U << 0);
static constexpr uint32_t kSpiCmdResume       = (1U << 1);
static constexpr uint32_t kSpiCmdRst          = (1U << 2);
static constexpr uint32_t kSpiCmdPauseEn      = (1U << 4);
static constexpr uint32_t kSpiCmdCpha         = (1U << 8);
static constexpr uint32_t kSpiCmdRxDma        [[maybe_unused]] = (1U << 10);
static constexpr uint32_t kSpiCmdTxDma        [[maybe_unused]] = (1U << 11);
static constexpr uint32_t kSpiCmdTxmsbf       = (1U << 12);
static constexpr uint32_t kSpiCmdRxmsbf       = (1U << 13);
static constexpr uint32_t kSpiCmdFinishIe     = (1U << 16);
static constexpr uint32_t kSpiCmdPauseIe      = (1U << 17);
static constexpr uint32_t kSpiFifoSize        = 32U;
static constexpr uint32_t kSpiHalfTicks       = 10U; // 109.2 MHz / (2 * 11) = ~4.96 MHz (< 8 MHz max)

static constexpr uint32_t kGpioTouchIrq       = 1U;
/* MT6768 EINT controller (merlinx.dts: eint@1000b000, SPI 186 -> GIC INTID 218, level-high). */
static constexpr uint64_t kMtkEintBasePa      = 0x1000B000ULL;
static constexpr uint32_t kEintStatOff        = 0x000U;
static constexpr uint32_t kEintAckOff         = 0x040U;
static constexpr uint32_t kEintMaskSetOff     = 0x0C0U;
static constexpr uint32_t kEintMaskClrOff     = 0x100U;
static constexpr uint32_t kEintSensSetOff     = 0x180U;
static constexpr uint32_t kEintPolClrOff      = 0x380U;
static constexpr uint32_t kEintDomEnOff       = 0x400U;
static constexpr uint32_t kEintTouchBit       = (1U << kGpioTouchIrq);
static constexpr uint32_t kGicEintIntid       = 32U + 186U;
static constexpr uint32_t kGpioSpi0Miso       = 85U;
static constexpr uint32_t kGpioSpi0Cs         = 86U;
static constexpr uint32_t kGpioSpi0Mosi       = 87U;
static constexpr uint32_t kGpioSpi0Clk        = 88U;
static constexpr uint32_t kGpioTouchRst       = 92U;

static IODeviceMemory *gCarveoutMem = nullptr;
static IOMemoryMap    *gCarveoutMap = nullptr;
static volatile uint8_t *gCarveoutBase = nullptr;

static IODeviceMemory *gDispsysMem = nullptr;
static IOMemoryMap    *gDispsysMap = nullptr;
static volatile uint8_t *gDispsysBase = nullptr;

static IODeviceMemory *gGpioMem = nullptr;
static IOMemoryMap    *gGpioMap = nullptr;
static volatile uint8_t *gGpioBase = nullptr;

static IODeviceMemory *gEintMem = nullptr;
static IOMemoryMap    *gEintMap = nullptr;
static volatile uint8_t *gEintBase = nullptr;
static IOLock         *gFtsIrqLock = nullptr;
static volatile uint32_t gFtsIrqPending = 0;
static uint32_t        gFtsIrqWaitEvent = 0;
static bool            gFtsIrqInitDone = false;
static bool            gFtsIrqReady = false;

static IODeviceMemory *gTopckMem = nullptr;
static IOMemoryMap    *gTopckMap = nullptr;
static volatile uint8_t *gTopckBase = nullptr;

static IODeviceMemory *gInfracfgMem = nullptr;
static IOMemoryMap    *gInfracfgMap = nullptr;
static volatile uint8_t *gInfracfgBase = nullptr;

static IODeviceMemory *gPericfgMem = nullptr;
static IOMemoryMap    *gPericfgMap = nullptr;
static volatile uint8_t *gPericfgBase = nullptr;

static IODeviceMemory *gApmixedMem = nullptr;
static IOMemoryMap    *gApmixedMap = nullptr;
static volatile uint8_t *gApmixedBase = nullptr;

static IODeviceMemory *gPwrapMem = nullptr;
static IOMemoryMap    *gPwrapMap = nullptr;
static volatile uint8_t *gPwrapBase = nullptr;
static volatile uint32_t gPwrapLock = 0;


static IODeviceMemory *gSpi0Mem = nullptr;
static IOMemoryMap    *gSpi0Map = nullptr;
static volatile uint8_t *gSpi0Base = nullptr;

static IODeviceMemory *gIocfgLmMem = nullptr;
static IOMemoryMap    *gIocfgLmMap = nullptr;
static volatile uint8_t *gIocfgLmBase = nullptr;

static uint64_t gActiveScanoutPa = kMtkSimpleFbBasePa;
static volatile uint8_t *gActiveScanoutVa = nullptr;
static bool gOvlDoubleBufEnabled = false;
static uint64_t gOvlBufPa[2] = {0, 0};
static volatile uint8_t *gOvlBufVa[2] = {nullptr, nullptr};
static uint32_t gOvlBackIdx = 1;
static uint32_t gOvlFlipCount = 0;
static uint32_t gOvlFlipSyncHits = 0;
static uint32_t gOvlFlipTimeouts = 0;
static bool gCarveoutBackgroundCleared = false;
static bool gCpuClocksBoosted = false;
static uint32_t gLastA75Mhz = 0;
static uint32_t gLastA55Mhz = 0;
static uint32_t gLastCciMhz = 0;

static uint32_t gOvl0BeforeSrcCon = 0;
static uint32_t gOvl0BeforeDatapathExt = 0;
static uint32_t gOvl0BeforeL0Con = 0;
static uint32_t gOvl0BeforeL0Addr = 0;
static uint32_t gOvl0BeforeL0Offset = 0;
static uint32_t gOvl0BeforeL0SrcSize = 0;
static uint32_t gOvl0BeforeL0Pitch = 0;
static uint32_t gOvl0BeforeL1Addr = 0;
static uint32_t gOvl0BeforeL2Addr = 0;
static uint32_t gOvl0BeforeL3Con = 0;
static uint32_t gOvl0BeforeL3Addr = 0;
static uint32_t gOvl0BeforeL3Offset = 0;
static uint32_t gOvl0BeforeL3SrcSize = 0;
static uint32_t gOvl0BeforeL3Pitch = 0;
static uint32_t gOvl0BeforeEL0Addr = 0;
static uint32_t gOvl02LBeforeSrcCon = 0;
static uint32_t gOvl02LBeforeL0Con = 0;
static uint32_t gOvl02LBeforeL0Addr = 0;
static uint32_t gOvl02LBeforeL1Addr = 0;
static uint32_t gOvlFixupCount = 0;

static uint32_t gSpiTransferCalls = 0;
static uint32_t gSpiHwTimeouts = 0;
static uint32_t gSpiDmaCalls = 0;
static uint32_t gSpiBootResetInjected = 0;
static uint32_t gSpiBootPadSel = 0;
static uint32_t gSpiSmallMode = 0; // 0 = HW SPI0 Mode 1, 2 = GPIO bit-bang (only via fts-spi-bb=1)
static uint32_t gSpiModeLogBudget = 32;
static uint32_t gLastLoggedStage = 0;
static uint32_t gStage2ResetCount = 0;
static bool gStage3NeedsCmd01 = false;
static int gFtsProbeResult = -999;
static bool gTouchWorkerStarted = false;
static bool gHidMetaRegistered = false;
static IOService *gActiveHidService = nullptr;
static volatile uint32_t gHidInputCommand = 0;

static inline uint32_t mmioRead32(volatile uint8_t *base, uint32_t off)
{
    if (!base) {
        return 0;
    }
    return *reinterpret_cast<volatile uint32_t *>(base + off);
}

static inline void mmioWrite32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
    if (!base) {
        return;
    }
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static volatile uint8_t *mapMmioWindow(
    uint64_t physAddr,
    uint64_t length,
    IODeviceMemory **outMem,
    IOMemoryMap **outMap,
    IOOptionBits cacheMode = kIOMapInhibitCache)
{
    if (!outMem || !outMap) {
        return nullptr;
    }
    if (*outMap) {
        return reinterpret_cast<volatile uint8_t *>((*outMap)->getVirtualAddress());
    }
    IODeviceMemory *mem = IODeviceMemory::withRange(
        static_cast<IOPhysicalAddress>(physAddr),
        static_cast<IOByteCount>(length));
    if (!mem) {
        return nullptr;
    }
    IOMemoryMap *map = mem->map(kIOMapAnywhere | cacheMode);
    if (!map || !map->getVirtualAddress()) {
        OSSafeReleaseNULL(map);
        mem->release();
        return nullptr;
    }
    *outMem = mem;
    *outMap = map;
    return reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
}

static bool merlinxPwrapWait(uint32_t wantState)
{
    if (!gPwrapBase) {
        return false;
    }
    for (uint32_t spin = 0; spin < 100000U; ++spin) {
        uint32_t rdata = mmioRead32(gPwrapBase, kPwrapWacs2Rdata);
        if (((rdata >> 16) & 7U) == wantState) {
            return true;
        }
    }
    return false;
}

static inline void merlinxPwrapAcquire(void)
{
    while (__atomic_exchange_n(&gPwrapLock, 1U, __ATOMIC_ACQUIRE) != 0U) {
        __asm__ volatile("yield" ::: "memory");
    }
}

static inline void merlinxPwrapRelease(void)
{
    __atomic_store_n(&gPwrapLock, 0U, __ATOMIC_RELEASE);
}

static bool merlinxPmicRead(uint32_t reg, uint32_t *outVal)
{
    if (!gPwrapBase || !outVal) {
        return false;
    }
    merlinxPwrapAcquire();
    bool ok = false;
    if (merlinxPwrapWait(kPwrapFsmIdle)) {
        mmioWrite32(gPwrapBase, kPwrapWacs2Cmd, ((reg >> 1U) & 0x7FFFU) << 16);
        if (merlinxPwrapWait(kPwrapFsmWfVldclr)) {
            *outVal = mmioRead32(gPwrapBase, kPwrapWacs2Rdata) & 0xFFFFU;
            mmioWrite32(gPwrapBase, kPwrapWacs2Vldclr, 1U);
            ok = true;
        }
    }
    merlinxPwrapRelease();
    return ok;
}

static bool merlinxPmicWrite(uint32_t reg, uint32_t val)
{
    if (!gPwrapBase) {
        return false;
    }
    merlinxPwrapAcquire();
    bool ok = false;
    if (merlinxPwrapWait(kPwrapFsmIdle)) {
        mmioWrite32(gPwrapBase, kPwrapWacs2Cmd,
            (1U << 31) | (((reg >> 1U) & 0x7FFFU) << 16) | (val & 0xFFFFU));
        ok = merlinxPwrapWait(kPwrapFsmIdle);
    }
    merlinxPwrapRelease();
    return ok;
}

extern "C" void merlinx_dvfs_start(volatile uint8_t *apmixed, volatile uint8_t *pwrap) __attribute__((weak));
extern "C" void merlinx_dvfs_notify_display_ready(void) __attribute__((weak));
extern "C" void merlinx_pwrap_lock(void) { merlinxPwrapAcquire(); }
extern "C" void merlinx_pwrap_unlock(void) { merlinxPwrapRelease(); }

extern "C" bool merlinx_pmic_read(uint32_t reg, uint32_t *outVal)
{
    if (!gPwrapBase) {
        gPwrapBase = mapMmioWindow(kMtkPwrapPa, 0x1000ULL, &gPwrapMem, &gPwrapMap);
    }
    return merlinxPmicRead(reg, outVal);
}

extern "C" bool merlinx_pmic_write(uint32_t reg, uint32_t val)
{
    if (!gPwrapBase) {
        gPwrapBase = mapMmioWindow(kMtkPwrapPa, 0x1000ULL, &gPwrapMem, &gPwrapMap);
    }
    return merlinxPmicWrite(reg, val);
}

static uint32_t merlinxPllMhz(uint32_t con1)
{
    uint32_t posdiv = 1U << ((con1 >> 24) & 7U);
    return static_cast<uint32_t>(
        (static_cast<uint64_t>(con1 & 0x3FFFFFU) * 26ULL) / (1ULL << 14) / posdiv);
}

static uint32_t merlinxPllDds(uint32_t vcoMhz)
{
    return ((vcoMhz << 14) / 26U) & 0x3FFFFFU;
}

// Raise one MT6768 CPU cluster (Cortex-A75 on ARMPLL_L or Cortex-A55 on ARMPLL_LL)
// using the exact MT6358 PMIC buck + VSRAM sequence verified on hardware:
//   1. Read current CON1, VPROC_DBG0, VSRAM_DBG0, VSRAM_TRACK, VPROC_ELR0.
//   2. Raise VSRAM first (if hardware tracking is off), then raise VPROC_ELR0.
//   3. Wait 1000 us and verify VPROC_DBG0 reached target step before touching PLL.
//   4. Write new 22-bit DDS with CHG (bit 31), wait 20 us, then update POSDIV (bits 26:24).
static bool merlinxRaiseCpuCluster(
    const char *name,
    uint32_t con1Off,
    uint32_t elrReg,
    uint32_t dbgReg,
    uint32_t vsramConReg,
    uint32_t vsramDbgReg,
    uint32_t trackReg,
    uint32_t targetMhz,
    uint32_t posdivSel,
    uint32_t targetStep,
    uint32_t *outMhz)
{
    if (!gApmixedBase || !gPwrapBase) {
        return false;
    }
    uint32_t con1 = mmioRead32(gApmixedBase, con1Off);
    uint32_t vproc = 0, vsram = 0, tracking = 0, elrWas = 0;
    if (!merlinxPmicRead(dbgReg, &vproc) ||
        !merlinxPmicRead(vsramDbgReg, &vsram) ||
        !merlinxPmicRead(trackReg, &tracking) ||
        !merlinxPmicRead(elrReg, &elrWas)) {
        merlinx_usb_log_line("[CPUFREQ] %s: PMIC read failed (CON1=0x%08x)\n", name, con1);
        return false;
    }
    uint32_t vprocStep = vproc & 0x7FU;
    uint32_t vsramStep = (vsram >> 8) & 0x7FU;
    uint32_t curMhz = merlinxPllMhz(con1);
    if (outMhz) {
        *outMhz = curMhz;
    }
    merlinx_usb_log_line(
        "[CPUFREQ] %s before: %u MHz (CON1=0x%08x) Vproc=%u (%u mV) VSRAM=%u (%u mV) track=0x%x\n",
        name, curMhz, con1,
        vprocStep, 500U + (vprocStep * 25U) / 4U,
        vsramStep, 500U + (vsramStep * 25U) / 4U,
        tracking);

    if (targetStep == 0U || (curMhz >= targetMhz - 25U && vprocStep >= targetStep)) {
        return true;
    }

    // Bootloader leaves both clusters around 1175 MHz (posdiv_sel=1, VCO=2350 MHz, ~800 mV step 48).
    uint32_t curPosdivSel = (con1 >> 24) & 7U;
    if (curPosdivSel > 1U || curMhz < 1000U || curMhz > 2050U || vprocStep < 36U || vprocStep > 105U) {
        merlinx_usb_log_line("[CPUFREQ] %s unexpected boot state; skipping PLL write\n", name);
        return false;
    }

    uint32_t wantSram = (targetStep + 16U > kMt6358VoltStepMax)
        ? kMt6358VoltStepMax
        : (targetStep + 16U);

    if ((tracking & 1U) == 0U) {
        uint32_t sramCon = 0;
        if (!merlinxPmicRead(vsramConReg, &sramCon) ||
            !merlinxPmicWrite(vsramConReg, (sramCon & ~0x7FU) | wantSram)) {
            merlinx_usb_log_line("[CPUFREQ] %s: failed to raise VSRAM to step %u\n", name, wantSram);
            return false;
        }
    }
    if (!merlinxPmicWrite(elrReg, (elrWas & ~0x7FU) | targetStep)) {
        merlinx_usb_log_line("[CPUFREQ] %s: failed to raise Vproc to step %u\n", name, targetStep);
        return false;
    }
    IODelay(1000);
    if (!merlinxPmicRead(dbgReg, &vproc) || (vproc & 0x7FU) != targetStep) {
        merlinx_usb_log_line(
            "[CPUFREQ] %s: Vproc readback step %u != %u; keeping clock at %u MHz\n",
            name, vproc & 0x7FU, targetStep, curMhz);
        return false;
    }

    uint32_t posdiv = 1U << posdivSel;
    uint32_t newDds = merlinxPllDds(targetMhz * posdiv);
    mmioWrite32(gApmixedBase, con1Off,
        (mmioRead32(gApmixedBase, con1Off) & ~0x3FFFFFU) | newDds | (1U << 31));
    IODelay(20);
    mmioWrite32(gApmixedBase, con1Off,
        (mmioRead32(gApmixedBase, con1Off) & ~(7U << 24)) | (posdivSel << 24));
    IODelay(2);

    con1 = mmioRead32(gApmixedBase, con1Off);
    (void)merlinxPmicRead(vsramDbgReg, &vsram);
    curMhz = merlinxPllMhz(con1);
    if (outMhz) {
        *outMhz = curMhz;
    }
    merlinx_usb_log_line(
        "[CPUFREQ] %s after:  %u MHz (CON1=0x%08x) Vproc=%u (%u mV) VSRAM=%u (%u mV)\n",
        name, curMhz, con1,
        targetStep, 500U + (targetStep * 25U) / 4U,
        (vsram >> 8) & 0x7FU, 500U + (((vsram >> 8) & 0x7FU) * 25U) / 4U);
    return true;
}

static void merlinxBoostCpuClocks(bool forceReport)
{
    uint32_t cpufreqMode = 3U;
    if (PE_parse_boot_argn("merlinx-cpufreq", &cpufreqMode, sizeof(cpufreqMode)) && cpufreqMode == 0U && !forceReport) {
        return;
    }
    if (gCpuClocksBoosted && !forceReport) {
        return;
    }
    if (!gApmixedBase) {
        gApmixedBase = mapMmioWindow(kMtkApmixedPa, 0x1000ULL, &gApmixedMem, &gApmixedMap);
    }
    if (!gPwrapBase) {
        gPwrapBase = mapMmioWindow(kMtkPwrapPa, 0x1000ULL, &gPwrapMem, &gPwrapMap);
    }
    if (!gApmixedBase || !gPwrapBase) {
        merlinx_usb_log_line("[CPUFREQ] Failed to map APMIXED (0x1000c000) or PWRAP (0x1000d000)\n");
        return;
    }

    // 1. Cortex-A75 big cores (ARMPLL_L_CON1 = 0x20C, VPROC11): 2000 MHz @ step 96 (1100 mV), VSRAM step 99 (1118.75 mV)
    bool okBig = merlinxRaiseCpuCluster(
        "A75-L",
        kArmpllLCon1,
        kMt6358Vproc11Elr0,
        kMt6358Vproc11Dbg0,
        kMt6358VsramCon0,
        kMt6358Vsram11Dbg0,
        kMt6358Vsram11Track,
        2000U,
        0U,
        (cpufreqMode >= 2U) ? 96U : 0U,
        &gLastA75Mhz);

    // 2. Cortex-A55 little cores (ARMPLL_LL_CON1 = 0x21C, VPROC12): 1700 MHz @ step 76 (975 mV), VSRAM step 92 (1075 mV)
    bool okLit = merlinxRaiseCpuCluster(
        "A55-LL",
        kArmpllLLCon1,
        kMt6358Vproc12Elr0,
        kMt6358Vproc12Dbg0,
        kMt6358VsramCon1,
        kMt6358Vsram12Dbg0,
        kMt6358Vsram12Track,
        1700U,
        1U,
        (cpufreqMode >= 3U) ? 76U : 0U,
        &gLastA55Mhz);

    // 3. CCI interconnect (CCIPLL_CON1 = 0x22C): raise to 1187 MHz (posdiv_sel=1, VCO=2374 MHz) once VPROC12 is raised.
    // Bootloader leaves CCIPLL_CON1 at 0x821f9d89 (posdiv_sel=2, posdiv=4 -> 821 MHz), so accept posdiv_sel in {1, 2}
    // and switch posdiv_sel to 1 (posdiv=2) with DDS=0x16d3b1 (1187 MHz).
    uint32_t cciCon1 = mmioRead32(gApmixedBase, kCcipllCon1);
    uint32_t cciBeforeMhz = merlinxPllMhz(cciCon1);
    uint32_t cciPosdivSel = (cciCon1 >> 24) & 7U;
    gLastCciMhz = cciBeforeMhz;
    if (okLit && cpufreqMode >= 3U && (cciPosdivSel == 1U || cciPosdivSel == 2U) &&
        cciBeforeMhz >= 700U && cciBeforeMhz < 1150U) {
        uint32_t cciDds = merlinxPllDds(1187U * 2U);
        mmioWrite32(gApmixedBase, kCcipllCon1,
            (cciCon1 & ~((7U << 24) | 0x3FFFFFU)) | (1U << 24) | cciDds | (1U << 31));
        IODelay(20);
        cciCon1 = mmioRead32(gApmixedBase, kCcipllCon1);
        gLastCciMhz = merlinxPllMhz(cciCon1);
    }
    merlinx_usb_log_line(
        "[CPUFREQ] CCIPLL: before=%u MHz after=%u MHz (CON1=0x%08x)\n",
        cciBeforeMhz, gLastCciMhz, cciCon1);

    // 4. Mali-G52 GPU (MFGPLL/GPUPLL_CON1 = 0x24C, VGPU = 0x1526, VSRAM_GPU = 0x1BF4):
    // Raise to 850 MHz (posdiv_sel=2 -> /4, VCO=3400 MHz) at VGPU=850 mV (step 56),
    // VSRAM_GPU=950 mV (step 72) — safely above MediaTek's 796 MHz / 780 mV OPP and
    // within MT6768's 950-1000 MHz ceiling.
    {
        uint32_t gpuCon0 = mmioRead32(gApmixedBase, kGpupllCon0);
        uint32_t gpuCon1 = mmioRead32(gApmixedBase, kGpupllCon1);
        uint32_t gpuPwr  = mmioRead32(gApmixedBase, kGpupllPwrCon0);
        uint32_t gpuBeforeMhz = merlinxPllMhz(gpuCon1);
        uint32_t vgpuDbg = 0, vsramDbg = 0, vgpuElr = 0, vsramCon = 0;
        bool pmicOk = merlinxPmicRead(kMt6358VgpuDbg0, &vgpuDbg) &&
                      merlinxPmicRead(kMt6358VsramGpuDbg0, &vsramDbg) &&
                      merlinxPmicRead(kMt6358VgpuElr0, &vgpuElr) &&
                      merlinxPmicRead(kMt6358VsramCon3, &vsramCon);
        if (pmicOk) {
            uint32_t vgpuStep = vgpuDbg & 0x7FU;
            uint32_t vsramStep = (vsramDbg >> 8) & 0x7FU;
            merlinx_usb_log_line(
                "[GPUFREQ] Mali before: %u MHz (CON0=0x%08x CON1=0x%08x PWR=0x%08x) VGPU=%u (%u mV) VSRAM=%u (%u mV)\n",
                gpuBeforeMhz, gpuCon0, gpuCon1, gpuPwr,
                vgpuStep, 500U + (vgpuStep * 25U) / 4U,
                vsramStep, 500U + (vsramStep * 25U) / 4U);

            const uint32_t targetVgpuStep = 56U;  // 850 mV
            const uint32_t targetVsramStep = 72U; // 950 mV (100 mV over VGPU)
            const uint32_t targetGpuMhz = 850U;
            if (cpufreqMode >= 2U && vgpuStep >= 8U && vgpuStep <= 72U) {
                bool voltOk = true;
                if (vsramStep < targetVsramStep) {
                    voltOk = merlinxPmicWrite(kMt6358VsramCon3,
                        (vsramCon & ~0x7FU) | targetVsramStep);
                }
                if (voltOk && vgpuStep < targetVgpuStep) {
                    voltOk = merlinxPmicWrite(kMt6358VgpuElr0,
                        (vgpuElr & ~0x7FU) | targetVgpuStep);
                }
                if (voltOk) {
                    IODelay(1000);
                    uint32_t rbVgpu = 0, rbVsram = 0;
                    (void)merlinxPmicRead(kMt6358VgpuDbg0, &rbVgpu);
                    (void)merlinxPmicRead(kMt6358VsramGpuDbg0, &rbVsram);
                    uint32_t curVgpu = rbVgpu & 0x7FU;
                    uint32_t curVsram = (rbVsram >> 8) & 0x7FU;
                    if (curVgpu >= targetVgpuStep && curVsram >= targetVsramStep) {
                        if ((gpuPwr & 1U) == 0U) {
                            mmioWrite32(gApmixedBase, kGpupllPwrCon0, gpuPwr | 1U);
                            IODelay(2);
                            mmioWrite32(gApmixedBase, kGpupllPwrCon0, (gpuPwr | 1U) & ~2U);
                            IODelay(2);
                        }
                        uint32_t gpuDds = merlinxPllDds(targetGpuMhz * 4U);
                        mmioWrite32(gApmixedBase, kGpupllCon1,
                            0x80000000U | (2U << 24) | (gpuDds & 0x3FFFFFU));
                        if ((gpuCon0 & 1U) == 0U) {
                            mmioWrite32(gApmixedBase, kGpupllCon0, gpuCon0 | 1U);
                        }
                        IODelay(20);
                        uint32_t afterCon1 = mmioRead32(gApmixedBase, kGpupllCon1);
                        uint32_t afterMhz = merlinxPllMhz(afterCon1);
                        merlinx_usb_log_line(
                            "[GPUFREQ] Mali after:  %u MHz (CON1=0x%08x) VGPU=%u (%u mV) VSRAM=%u (%u mV)\n",
                            afterMhz, afterCon1,
                            curVgpu, 500U + (curVgpu * 25U) / 4U,
                            curVsram, 500U + (curVsram * 25U) / 4U);
                    } else {
                        merlinx_usb_log_line(
                            "[GPUFREQ] Mali voltage readback mismatch (VGPU=%u VSRAM=%u); keeping %u MHz\n",
                            curVgpu, curVsram, gpuBeforeMhz);
                    }
                }
            }
        } else {
            merlinx_usb_log_line("[GPUFREQ] Mali PMIC read failed (CON1=0x%08x %u MHz)\n",
                gpuCon1, gpuBeforeMhz);
        }
    }

    if (okBig || okLit) {
        gCpuClocksBoosted = true;
        if (merlinx_dvfs_start) {
            merlinx_dvfs_start(gApmixedBase, gPwrapBase);
        }
    }
}

static uint32_t mtkGpioGetMode(uint32_t pin)
{
    if (!gGpioBase) {
        return 0;
    }
    uint32_t regOff = 0x300U + (pin / 8U) * 0x10U;
    uint32_t shift = (pin % 8U) * 4U;
    return (mmioRead32(gGpioBase, regOff) >> shift) & 0x7U;
}

static void mtkGpioSetMode(uint32_t pin, uint32_t mode)
{
    if (!gGpioBase) {
        return;
    }
    uint32_t regOff = 0x300U + (pin / 8U) * 0x10U;
    uint32_t shift = (pin % 8U) * 4U;
    uint32_t val = mmioRead32(gGpioBase, regOff);
    val &= ~(0xFU << shift);
    val |= ((mode & 0x7U) << shift);
    mmioWrite32(gGpioBase, regOff, val);
}

static void mtkGpioSetDir(uint32_t pin, bool output)
{
    if (!gGpioBase) {
        return;
    }
    uint32_t bankOff = 0x000U + (pin / 32U) * 0x10U;
    uint32_t bit = (1U << (pin % 32U));
    mmioWrite32(gGpioBase, bankOff + (output ? 4U : 8U), bit);
}

static void mtkGpioSetOut(uint32_t pin, bool high)
{
    if (!gGpioBase) {
        return;
    }
    uint32_t bankOff = 0x100U + (pin / 32U) * 0x10U;
    uint32_t bit = (1U << (pin % 32U));
    mmioWrite32(gGpioBase, bankOff + (high ? 4U : 8U), bit);
}

static int mtkGpioGetIn(uint32_t pin)
{
    if (!gGpioBase) {
        return 1;
    }
    uint32_t bankOff = 0x200U + (pin / 32U) * 0x10U;
    uint32_t val = mmioRead32(gGpioBase, bankOff);
    return ((val >> (pin % 32U)) & 1U) ? 1 : 0;
}

static void merlinxFillCarveoutRangeBlack(uint64_t startPa, uint64_t endPa)
{
    if (!gCarveoutBase || endPa <= startPa) {
        return;
    }
    if (startPa < kMtkMblockFbBasePa) {
        startPa = kMtkMblockFbBasePa;
    }
    uint64_t maxEnd = kMtkMblockFbBasePa + kMtkMblockFbSize - 0x4000ULL;
    if (endPa > maxEnd) {
        endPa = maxEnd;
    }
    if (endPa <= startPa) {
        return;
    }
    uint64_t startOff = (startPa - kMtkMblockFbBasePa) & ~7ULL;
    uint64_t endOff   = (endPa - kMtkMblockFbBasePa) & ~7ULL;
    volatile uint64_t *p64 = reinterpret_cast<volatile uint64_t *>(gCarveoutBase + startOff);
    size_t words = static_cast<size_t>((endOff - startOff) / sizeof(uint64_t));
    for (size_t i = 0; i < words; ++i) {
        p64[i] = 0xFF000000FF000000ULL;
    }
    merlinx_clean_scanout_range(gCarveoutBase + startOff, static_cast<size_t>(endOff - startOff));
}

// Inspect MT6768 DISP_OVL0 (0x1400b000) without disabling active layers (SRC=0x9 has L0 + L3 enabled!).
// Resolve the true foreground scanout address (L3_ADDR / EL0_ADDR) and wipe the background L0 splash
// buffer (0x7cdb0000) in DRAM to opaque black so OEM/Android logos never bleed through and the screen
// never goes blank.
static void merlinxFixupMtkOvl(bool wipeBackground)
{
    if (!gCarveoutBase) {
        gCarveoutBase = mapMmioWindow(
            kMtkMblockFbBasePa, kMtkMblockFbSize, &gCarveoutMem, &gCarveoutMap, kIOMapCopybackCache);
    }
    if (!gDispsysBase) {
        gDispsysBase = mapMmioWindow(
            kMtkDispsysBasePa, kMtkDispsysSize, &gDispsysMem, &gDispsysMap);
    }
    if (!gDispsysBase) {
        return;
    }

    volatile uint8_t *ovl0 = gDispsysBase + kMtkOvl0Off;
    volatile uint8_t *ovl02l = gDispsysBase + kMtkOvl02LOff;

    if (gOvlFixupCount == 0) {
        gOvl0BeforeSrcCon      = mmioRead32(ovl0, kOvlSrcCon);
        gOvl0BeforeDatapathExt = mmioRead32(ovl0, kOvlDatapathExtCon);
        gOvl0BeforeL0Con       = mmioRead32(ovl0, kOvlL0Con);
        gOvl0BeforeL0Addr      = mmioRead32(ovl0, kOvlL0Addr);
        gOvl0BeforeL0Offset    = mmioRead32(ovl0, kOvlL0Offset);
        gOvl0BeforeL0SrcSize   = mmioRead32(ovl0, kOvlL0SrcSize);
        gOvl0BeforeL0Pitch     = mmioRead32(ovl0, kOvlL0Pitch);
        gOvl0BeforeL1Addr      = mmioRead32(ovl0, kOvlL1Addr);
        gOvl0BeforeL2Addr      = mmioRead32(ovl0, kOvlL2Addr);
        gOvl0BeforeL3Con       = mmioRead32(ovl0, kOvlL3Con);
        gOvl0BeforeL3Addr      = mmioRead32(ovl0, kOvlL3Addr);
        gOvl0BeforeL3Offset    = mmioRead32(ovl0, kOvlL3Offset);
        gOvl0BeforeL3SrcSize   = mmioRead32(ovl0, kOvlL3SrcSize);
        gOvl0BeforeL3Pitch     = mmioRead32(ovl0, kOvlL3Pitch);
        gOvl0BeforeEL0Addr     = mmioRead32(ovl0, kOvlEL0Addr);

        gOvl02LBeforeSrcCon    = mmioRead32(ovl02l, kOvlSrcCon);
        gOvl02LBeforeL0Con     = mmioRead32(ovl02l, kOvlL0Con);
        gOvl02LBeforeL0Addr    = mmioRead32(ovl02l, kOvlL0Addr);
        gOvl02LBeforeL1Addr    = mmioRead32(ovl02l, kOvlL1Addr);

        merlinx_usb_log_line(
            "[OVL] OVL0: EN=0x%x DP=0x%x SRC=0x%x EXT=0x%x L0(con=0x%x,addr=0x%08x,off=0x%x,sz=0x%x,p=0x%x) "
            "L1=0x%08x L2=0x%08x L3(con=0x%x,addr=0x%08x,off=0x%x,sz=0x%x,p=0x%x) EL0=0x%08x\n",
            mmioRead32(ovl0, kOvlEn), mmioRead32(ovl0, kOvlDatapathCon),
            gOvl0BeforeSrcCon, gOvl0BeforeDatapathExt,
            gOvl0BeforeL0Con, gOvl0BeforeL0Addr, gOvl0BeforeL0Offset, gOvl0BeforeL0SrcSize, gOvl0BeforeL0Pitch,
            gOvl0BeforeL1Addr, gOvl0BeforeL2Addr,
            gOvl0BeforeL3Con, gOvl0BeforeL3Addr, gOvl0BeforeL3Offset, gOvl0BeforeL3SrcSize, gOvl0BeforeL3Pitch,
            gOvl0BeforeEL0Addr);
        merlinx_usb_log_line(
            "[OVL] OVL0_2L: SRC=0x%x L0_CON=0x%x L0_ADDR=0x%08x L1_ADDR=0x%08x\n",
            gOvl02LBeforeSrcCon, gOvl02LBeforeL0Con, gOvl02LBeforeL0Addr, gOvl02LBeforeL1Addr);

        // Determine the true foreground scanout physical address from the highest active layer in OVL0
        uint32_t candidatePa = 0;
        if ((gOvl0BeforeSrcCon & (1U << 3)) && gOvl0BeforeL3Addr >= kMtkMblockFbBasePa &&
            gOvl0BeforeL3Addr + kMtkSimpleFbSize <= kMtkMblockFbBasePa + kMtkMblockFbSize) {
            candidatePa = gOvl0BeforeL3Addr;
        } else if (gOvl0BeforeEL0Addr >= kMtkMblockFbBasePa &&
                   gOvl0BeforeEL0Addr + kMtkSimpleFbSize <= kMtkMblockFbBasePa + kMtkMblockFbSize) {
            candidatePa = gOvl0BeforeEL0Addr;
        } else if ((gOvl0BeforeSrcCon & (1U << 2)) && gOvl0BeforeL2Addr >= kMtkMblockFbBasePa &&
                   gOvl0BeforeL2Addr + kMtkSimpleFbSize <= kMtkMblockFbBasePa + kMtkMblockFbSize) {
            candidatePa = gOvl0BeforeL2Addr;
        } else if ((gOvl0BeforeSrcCon & (1U << 1)) && gOvl0BeforeL1Addr >= kMtkMblockFbBasePa &&
                   gOvl0BeforeL1Addr + kMtkSimpleFbSize <= kMtkMblockFbBasePa + kMtkMblockFbSize) {
            candidatePa = gOvl0BeforeL1Addr;
        }

        if (candidatePa != 0) {
            gActiveScanoutPa = candidatePa;
        } else {
            gActiveScanoutPa = kMtkSimpleFbBasePa;
        }

        int32_t argYoff = 0;
        if (PE_parse_boot_argn("merlinx-yoff", &argYoff, sizeof(argYoff))) {
            gMerlinxRowOffset = argYoff;
        }

        if (gCarveoutBase && gActiveScanoutPa >= kMtkMblockFbBasePa &&
            gActiveScanoutPa + kMtkSimpleFbSize <= kMtkMblockFbBasePa + kMtkMblockFbSize) {
            gActiveScanoutVa = gCarveoutBase + (gActiveScanoutPa - kMtkMblockFbBasePa);
            unsigned dblBufArg = 1;
            PE_parse_boot_argn("merlinx-dblbuf", &dblBufArg, sizeof(dblBufArg));
            const uint64_t backPa = (gActiveScanoutPa + kMtkSimpleFbSize + 0xFFFFULL) & ~0xFFFFULL;
            if (dblBufArg != 0 && gMerlinxRowOffset == 0 &&
                (gOvl0BeforeSrcCon & (1U << 3)) != 0 &&
                backPa + kMtkSimpleFbSize <= kMtkMblockFbBasePa + kMtkMblockFbSize - 0x4000ULL) {
                gOvlBufPa[0] = gActiveScanoutPa;
                gOvlBufVa[0] = gActiveScanoutVa;
                gOvlBufPa[1] = backPa;
                gOvlBufVa[1] = gCarveoutBase + (backPa - kMtkMblockFbBasePa);
                gOvlBackIdx = 1;
                merlinxFillCarveoutRangeBlack(backPa, backPa + kMtkSimpleFbSize);
                gOvlDoubleBufEnabled = true;
                merlinx_usb_log_line(
                    "[OVL] Double-buffer ready: buf0=0x%llx buf1=0x%llx (merlinx-dblbuf=1)\n",
                    (unsigned long long)gOvlBufPa[0], (unsigned long long)gOvlBufPa[1]);
            }
        }

        merlinx_usb_log_line(
            "[OVL] Active foreground scanout PA=0x%llx (delta from 0x7d6b0020 = %lld bytes / %lld rows)\n",
            (unsigned long long)gActiveScanoutPa,
            (long long)gActiveScanoutPa - (long long)kMtkSimpleFbBasePa,
            ((long long)gActiveScanoutPa - (long long)kMtkSimpleFbBasePa) / 4352LL);
    }

    // Only clear non-zero layer offset on L3 if present; NEVER disable L3 in OVL_SRC_CON!
    if ((mmioRead32(ovl0, kOvlSrcCon) & (1U << 3)) != 0) {
        if (mmioRead32(ovl0, kOvlL3Offset) != 0U) {
            mmioWrite32(ovl0, kOvlL3Offset, 0U);
        }
    }

    // Wipe LK splash layer L0 (0x7cdb0000) and carveout tail outside the active scanout window to opaque black
    if (wipeBackground && gCarveoutBase && !gCarveoutBackgroundCleared) {
        gCarveoutBackgroundCleared = true;
        merlinxFillCarveoutRangeBlack(kMtkMblockFbBasePa, gActiveScanoutPa);
        merlinxFillCarveoutRangeBlack(
            gActiveScanoutPa + kMtkSimpleFbSize,
            kMtkMblockFbBasePa + kMtkMblockFbSize - 0x4000ULL);
    }

    gOvlFixupCount++;
}

// Per pinctrl-mtk-mt6768.h & merlin.dts:
//   GPIO 85 = SPI0_MI  (MISO, Mode 2, dir=0 input, iocfg_lm 0x20 bit 4 IES)
//   GPIO 86 = SPI0_CSB (CS,   Mode 2 HW CS,         iocfg_lm 0x20 bit 3 IES)
//   GPIO 87 = SPI0_MO  (MOSI, Mode 2, dir=1 output, iocfg_lm 0x20 bit 5 IES)
//   GPIO 88 = SPI0_CLK (SCLK, Mode 2, dir=1 output, iocfg_lm 0x20 bit 2 IES)
// Do NOT touch GPIO 13..16 (which belong to NFC spi5@11015000 on merlinx).
static void merlinxSetSpi0IocfgLm()
{
    if (!gIocfgLmBase) {
        return;
    }
    // IES_CFG0_SET (0x024) for GPIO 85..88 and SMT_CFG0_SET (0x064) bit 1
    mmioWrite32(gIocfgLmBase, 0x024U, (1U << 4) | (1U << 3) | (1U << 5) | (1U << 2));
    mmioWrite32(gIocfgLmBase, 0x064U, (1U << 1));
}

static void merlinxSetSpi0PinsMode2(bool hwCsMode2 = true)
{
    merlinxSetSpi0IocfgLm();
    mtkGpioSetDir(kGpioSpi0Miso, false);
    mtkGpioSetOut(kGpioSpi0Cs,   true);
    mtkGpioSetDir(kGpioSpi0Cs,   true);
    mtkGpioSetOut(kGpioSpi0Mosi, false);
    mtkGpioSetDir(kGpioSpi0Mosi, true);
    mtkGpioSetOut(kGpioSpi0Clk,  false);
    mtkGpioSetDir(kGpioSpi0Clk,  true);

    mtkGpioSetMode(kGpioSpi0Miso, 2U);
    mtkGpioSetMode(kGpioSpi0Cs,   hwCsMode2 ? 2U : 0U);
    mtkGpioSetMode(kGpioSpi0Mosi, 2U);
    mtkGpioSetMode(kGpioSpi0Clk,  2U);
    if (gSpi0Base) {
        mmioWrite32(gSpi0Base, kSpiPadSelReg, gSpiBootPadSel & 0x7U);
    }
}

// Per MT6768 clk-mt6768.c and drivers/spi/spi-mt65xx.c:
// Keep topckgen CLK_CFG_2 (0x060) clk_spi_sel at 1 (univpll_d3_d2 = 109.2 MHz)
// and only clear PDN_SPI (bit 31) + trigger CLK_CFG_UPDATE (0x004 bit 11).
static void merlinxUngateSpi0Clocks()
{
    if (gTopckBase) {
        uint32_t cfg2 = mmioRead32(gTopckBase, 0x060U);
        if ((cfg2 & (1U << 31)) != 0U || ((cfg2 >> 24) & 7U) == 0U) {
            mmioWrite32(gTopckBase, 0x068U, (7U << 24) | (1U << 31));
            mmioWrite32(gTopckBase, 0x064U, (1U << 24));
            mmioWrite32(gTopckBase, 0x004U, (1U << 11));
        }
        mmioWrite32(gTopckBase, 0x078U, (1U << 23));
    }
    if (gInfracfgBase) {
        mmioWrite32(gInfracfgBase, 0x084U, (1U << 21));
        mmioWrite32(gInfracfgBase, 0x08CU, (1U << 21) | (1U << 27) | (1U << 28));
        mmioWrite32(gInfracfgBase, 0x0A8U, (1U << 1) | (1U << 21));
        mmioWrite32(gInfracfgBase, 0x0C4U, (1U << 1));
    }
    if (gPericfgBase) {
        mmioWrite32(gPericfgBase, 0x00CU, 0xFFFFFFFFU);
    }
}

// Per Linux drivers/spi/spi-mt65xx.c & FT8719P/focaltech_core.c:
// FT8719P on merlin uses SPI_MODE_1 (CPOL=0, CPHA=1)!
// SPI_CMD_RST resets SPI_CFG0 / SPI_CFG2, so SPI_PAD_SEL, SPI_CFG0, SPI_CFG2,
// and SPI_CMD bits must always be programmed AFTER clearing SPI_CMD_RST.
static void merlinxSpiResetAndSetupHw()
{
    mmioWrite32(gSpi0Base, kSpiCmdReg, kSpiCmdRst);
    IODelay(2);
    mmioWrite32(gSpi0Base, kSpiCmdReg, 0U);
    (void)mmioRead32(gSpi0Base, kSpiStatus0Reg);
    mmioWrite32(gSpi0Base, kSpiPadSelReg, gSpiBootPadSel & 0x7U);
    mmioWrite32(gSpi0Base, kSpiCfg0Reg, (kSpiHalfTicks << 16) | kSpiHalfTicks);
    mmioWrite32(gSpi0Base, kSpiCfg2Reg, (kSpiHalfTicks << 16) | kSpiHalfTicks);
    mmioWrite32(gSpi0Base, kSpiCmdReg,
        kSpiCmdCpha | kSpiCmdTxmsbf | kSpiCmdRxmsbf | kSpiCmdFinishIe | kSpiCmdPauseIe);
}

static void merlinxSpiIdleHw()
{
    if (!gSpi0Base) {
        return;
    }
    mmioWrite32(gSpi0Base, kSpiCmdReg, kSpiCmdRst);
    IODelay(1);
    mmioWrite32(gSpi0Base, kSpiCmdReg, 0U);
    (void)mmioRead32(gSpi0Base, kSpiStatus0Reg);
    mmioWrite32(gSpi0Base, kSpiPadSelReg, gSpiBootPadSel & 0x7U);
    mmioWrite32(gSpi0Base, kSpiCfg0Reg, (kSpiHalfTicks << 16) | kSpiHalfTicks);
    mmioWrite32(gSpi0Base, kSpiCfg2Reg, (kSpiHalfTicks << 16) | kSpiHalfTicks);
    mmioWrite32(gSpi0Base, kSpiCmdReg,
        kSpiCmdCpha | kSpiCmdTxmsbf | kSpiCmdRxmsbf | kSpiCmdFinishIe | kSpiCmdPauseIe);
}

// Wait for FINISH (bit 0) or PAUSE (bit 1) in SPI_STATUS0.
// A <=28-byte FIFO segment at ~4.96 MHz takes <=45.2 us on the wire (~225 polls).
// Never re-write SPI_CMD when SPI_STATUS1 bit 0 is already 1 (IDLE), which would
// re-shift stale FIFO bytes onto MOSI and corrupt PRAM! Instead, if poll >= 256
// (>65 us) and SPI_STATUS1 bit 0 is 1 (IDLE), the segment has already finished
// shifting on the wire even if SPI_STATUS0 missed latching PAUSE_INT_STATUS.
static bool merlinxSpiWaitComplete(uint32_t cmd)
{
    (void)cmd;
    for (uint32_t poll = 0; poll < 4000U; ++poll) {
        uint32_t st0 = mmioRead32(gSpi0Base, kSpiStatus0Reg);
        if ((st0 & 0x3U) != 0U) {
            return true;
        }
        if (poll >= 256U &&
            (mmioRead32(gSpi0Base, kSpiStatus1Reg) & 1U) != 0U) {
            (void)mmioRead32(gSpi0Base, kSpiStatus0Reg);
            return true;
        }
        if ((poll & 7U) == 7U) {
            IODelay(1);
        }
    }
    gSpiHwTimeouts++;
    merlinxUngateSpi0Clocks();
    merlinxSpiResetAndSetupHw();
    return false;
}

// Hardware SPI0 Mode 1 (CPOL=0, CPHA=1) transfer using PAUSE_EN + RESUME per
// Linux spi-mt65xx.c and FT8719P/focaltech_spi.c (1-byte tx[0], 30 us pause
// with CS held low, then remaining segments via RESUME; SPI_CMD_RST only after CS rises).
static int merlinxSpiTransferHwGpioCs(
    const uint8_t *tx,
    uint8_t *rx,
    size_t len,
    unsigned firstDelayUs)
{
    if (!gGpioBase || !gSpi0Base || len == 0) {
        return FTS_ERR_PARAM;
    }
    merlinxSpiResetAndSetupHw();

    constexpr uint32_t kBaseCmd =
        kSpiCmdCpha | kSpiCmdTxmsbf | kSpiCmdRxmsbf | kSpiCmdFinishIe | kSpiCmdPauseIe;

    size_t offset = 0;
    while (offset < len) {
        for (uint32_t spin = 0; spin < 500U; ++spin) {
            if ((mmioRead32(gSpi0Base, kSpiStatus1Reg) & 1U) != 0U) {
                break;
            }
            IODelay(1);
        }

        // Segment 0 writes 1 word (4 bytes) to the 8-word (32-byte) hardware FIFO
        // and shifts 1 byte, so cap subsequent PAUSE/RESUME segments to 28 bytes
        // (7 words) to guarantee 1 + 7 = 8 words never overflows the 8-word FIFO.
        constexpr size_t kSpiResumeFifoSize = 28U;
        size_t rem = len - offset;
        size_t segLen = (offset == 0 && firstDelayUs > 0U && len > 1U)
            ? 1U
            : ((rem > kSpiResumeFifoSize) ? kSpiResumeFifoSize : rem);
        bool lastSeg = (offset + segLen >= len);

        uint32_t cfg1 = ((static_cast<uint32_t>(segLen - 1U) & 0x3FFU) << 16) | kSpiHalfTicks;
        mmioWrite32(gSpi0Base, kSpiCfg1Reg, cfg1);

        size_t numWords = (segLen + 3U) / 4U;
        for (size_t w = 0; w < numWords; ++w) {
            uint32_t word = 0U;
            for (size_t b = 0; b < 4U; ++b) {
                size_t idx = offset + w * 4U + b;
                uint8_t byteVal = (tx && idx < offset + segLen) ? tx[idx] : 0U;
                word |= (static_cast<uint32_t>(byteVal) << (b * 8U));
            }
            mmioWrite32(gSpi0Base, kSpiTxDataReg, word);
        }

        uint32_t cmd = kBaseCmd;
        if (!lastSeg) {
            cmd |= kSpiCmdPauseEn;
        }
        cmd |= (offset == 0) ? kSpiCmdAct : kSpiCmdResume;
        mmioWrite32(gSpi0Base, kSpiCmdReg, cmd);

        if (!merlinxSpiWaitComplete(cmd)) {
            merlinxSpiIdleHw();
            return FTS_ERR_TIMEOUT;
        }

        for (size_t w = 0; w < numWords; ++w) {
            uint32_t word = mmioRead32(gSpi0Base, kSpiRxDataReg);
            if (rx) {
                for (size_t b = 0; b < 4U; ++b) {
                    size_t idx = offset + w * 4U + b;
                    if (idx < offset + segLen) {
                        rx[idx] = static_cast<uint8_t>((word >> (b * 8U)) & 0xFFU);
                    }
                }
            }
        }

        if (offset == 0 && firstDelayUs > 0U && !lastSeg) {
            IODelay(firstDelayUs);
        }
        offset += segLen;
    }

    merlinxSpiIdleHw();
    return FTS_OK;
}

// Pure GPIO bit-bang Mode 1 (CPOL=0, CPHA=1) on GPIO 85..88 (diagnostic only when fts-spi-bb=1).
static int merlinxSpiTransferBitbang(
    const uint8_t *tx,
    uint8_t *rx,
    size_t len,
    unsigned firstDelayUs)
{
    if (!gGpioBase || len == 0) {
        return FTS_ERR_PARAM;
    }
    merlinxSetSpi0IocfgLm();
    mtkGpioSetDir(kGpioSpi0Miso, false);
    mtkGpioSetMode(kGpioSpi0Miso, 0U);
    mtkGpioSetOut(kGpioSpi0Clk, false);
    mtkGpioSetDir(kGpioSpi0Clk, true);
    mtkGpioSetMode(kGpioSpi0Clk, 0U);
    mtkGpioSetOut(kGpioSpi0Mosi, false);
    mtkGpioSetDir(kGpioSpi0Mosi, true);
    mtkGpioSetMode(kGpioSpi0Mosi, 0U);
    mtkGpioSetOut(kGpioSpi0Cs, true);
    mtkGpioSetDir(kGpioSpi0Cs, true);
    mtkGpioSetMode(kGpioSpi0Cs, 0U);
    IODelay(2);

    mtkGpioSetOut(kGpioSpi0Cs, false);
    IODelay(2);

    for (size_t i = 0; i < len; ++i) {
        uint8_t outByte = tx ? tx[i] : 0U;
        uint8_t inByte = 0U;
        for (unsigned bit = 8U; bit-- > 0U;) {
            mtkGpioSetOut(kGpioSpi0Clk, true);
            mtkGpioSetOut(kGpioSpi0Mosi, ((outByte >> bit) & 1U) != 0U);
            IODelay(1);
            mtkGpioSetOut(kGpioSpi0Clk, false);
            if (mtkGpioGetIn(kGpioSpi0Miso) != 0) {
                inByte |= static_cast<uint8_t>(1U << bit);
            }
            IODelay(1);
        }
        if (rx) {
            rx[i] = inByte;
        }
        if (i == 0 && firstDelayUs > 0U && len > 1U) {
            IODelay(firstDelayUs);
        }
    }

    IODelay(2);
    mtkGpioSetOut(kGpioSpi0Cs, true);
    if (gSpiSmallMode != 2U) {
        merlinxSetSpi0PinsMode2(true);
    }
    return FTS_OK;
}

static bool merlinxInitTouchHardware()
{
    if (!gCarveoutBase) {
        gCarveoutBase = mapMmioWindow(
            kMtkMblockFbBasePa, kMtkMblockFbSize, &gCarveoutMem, &gCarveoutMap, kIOMapCopybackCache);
    }
    if (!gGpioBase) {
        gGpioBase = mapMmioWindow(kMtkGpioBasePa, 0x1000ULL, &gGpioMem, &gGpioMap);
    }
    if (!gTopckBase) {
        gTopckBase = mapMmioWindow(kMtkTopckgenPa, 0x1000ULL, &gTopckMem, &gTopckMap);
    }
    if (!gInfracfgBase) {
        gInfracfgBase = mapMmioWindow(kMtkInfracfgAoPa, 0x1000ULL, &gInfracfgMem, &gInfracfgMap);
    }
    if (!gPericfgBase) {
        gPericfgBase = mapMmioWindow(kMtkPericfgPa, 0x1000ULL, &gPericfgMem, &gPericfgMap);
    }
    if (!gSpi0Base) {
        gSpi0Base = mapMmioWindow(kMtkSpi0BasePa, 0x1000ULL, &gSpi0Mem, &gSpi0Map);
    }
    if (!gIocfgLmBase) {
        gIocfgLmBase = mapMmioWindow(kMtkIocfgLmPa, 0x1000ULL, &gIocfgLmMem, &gIocfgLmMap);
    }
    if (!gGpioBase || !gSpi0Base) {
        merlinx_usb_log_line("[FTS-HW] Failed to map GPIO or SPI0\n");
        return false;
    }

    merlinx_usb_log_line(
        "[FTS-HW] Boot GPIO modes: 85..88=(%u,%u,%u,%u) RST92=%u(in=%d) IRQ1=%u(in=%d)\n",
        mtkGpioGetMode(85), mtkGpioGetMode(86), mtkGpioGetMode(87), mtkGpioGetMode(88),
        mtkGpioGetMode(kGpioTouchRst), mtkGpioGetIn(kGpioTouchRst),
        mtkGpioGetMode(kGpioTouchIrq), mtkGpioGetIn(kGpioTouchIrq));

    // Ungate SPI0 clocks in topckgen and infracfg_ao while preserving 109.2 MHz clk_spi_sel=1
    merlinxUngateSpi0Clocks();

    // GPIO 92 = Touch Reset (mode 0, output high = released), GPIO 1 = Touch IRQ (mode 0, input)
    mtkGpioSetMode(kGpioTouchRst, 0U);
    mtkGpioSetDir(kGpioTouchRst, true);
    mtkGpioSetOut(kGpioTouchRst, true);

    mtkGpioSetMode(kGpioTouchIrq, 0U);
    mtkGpioSetDir(kGpioTouchIrq, false);

    // Configure SPI0 pins per merlin.dts (pad-select = 0, GPIO 85..88 Mode 2 HW CS + iocfg_lm IES)
    gSpiBootPadSel = mmioRead32(gSpi0Base, kSpiPadSelReg) & 0x7U;
    merlinxSpiResetAndSetupHw();
    merlinxSetSpi0PinsMode2(true);

    uint32_t useBb = 0U;
    PE_parse_boot_argn("fts-spi-bb", &useBb, sizeof(useBb));
    gSpiSmallMode = (useBb != 0U) ? 2U : 0U;
    gSpiModeLogBudget = 32U;
    gLastLoggedStage = 0U;

    merlinx_usb_log_line(
        "[FTS-HW] SPI0 HW ready (pad_sel=%u cg1=0x%08x clk_cfg2=0x%08x ies=0x%08x mode=%u IRQ1=%d RST92=%d)\n",
        gSpiBootPadSel,
        gInfracfgBase ? mmioRead32(gInfracfgBase, 0x090U) : 0U,
        gTopckBase ? mmioRead32(gTopckBase, 0x060U) : 0U,
        gIocfgLmBase ? mmioRead32(gIocfgLmBase, 0x020U) : 0U,
        gSpiSmallMode,
        mtkGpioGetIn(kGpioTouchIrq),
        mtkGpioGetIn(kGpioTouchRst));
    return true;
}

} // namespace

extern "C" int merlinx_is_double_buffered(void)
{
    return (gOvlDoubleBufEnabled && gDispsysBase && gOvlBufVa[0] && gOvlBufVa[1]) ? 1 : 0;
}

extern "C" volatile void *merlinx_get_active_scanout_va(volatile void *default_dst)
{
    if (native_legacy_retired_frames >= 1 && !gCarveoutBackgroundCleared && gCarveoutBase) {
        merlinxFixupMtkOvl(true);
    }
    if (merlinx_is_double_buffered()) {
        return gOvlBufVa[gOvlBackIdx & 1U];
    }
    volatile uint8_t *base = gActiveScanoutVa ? gActiveScanoutVa :
        reinterpret_cast<volatile uint8_t *>(default_dst);
    if (!base) {
        return default_dst;
    }
    if (gMerlinxRowOffset != 0 && gCarveoutBase) {
        int64_t byteOff = static_cast<int64_t>(gMerlinxRowOffset) * 4352LL;
        volatile uint8_t *shifted = base + byteOff;
        if (shifted >= gCarveoutBase &&
            shifted + kMtkSimpleFbSize <= gCarveoutBase + kMtkMblockFbSize - 0x4000ULL) {
            return shifted;
        }
    }
    return base;
}

extern "C" void merlinx_present_scanout(void)
{
    if (!merlinx_is_double_buffered()) {
        return;
    }
    volatile uint8_t *ovl0 = gDispsysBase + kMtkOvl0Off;
    const uint32_t idx = gOvlBackIdx & 1U;
    const uint64_t targetPa = gOvlBufPa[idx];
    /* Wait strictly on FME_CPL (bit 1 = frame scanout complete / VBlank), NOT
     * REG_CMT (bit 0). On MT6768 OVL0, REG_CMT stays asserted (0x4001) or fires
     * immediately on shadow register write, causing wait=0us and releasing the
     * previous front buffer while the panel is still scanning it out. */
    const uint32_t syncMask = kOvlIntFmeCpl;

    const uint32_t inten = mmioRead32(ovl0, kOvlIntEn);
    if ((inten & syncMask) != syncMask) {
        mmioWrite32(ovl0, kOvlIntEn, inten | syncMask);
    }
    /* MediaTek DISP_OVL_INTSTA is W0C (matching Linux mtk_disp_ovl.c writel(0));
     * clear all stale status bits before programming OVL_L3_ADDR. */
    mmioWrite32(ovl0, kOvlIntSta, 0U);
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t preClrSta = mmioRead32(ovl0, kOvlIntSta);
    if (preClrSta & syncMask) {
        /* Defensive fallback if a board revision uses W1C semantics. */
        mmioWrite32(ovl0, kOvlIntSta, syncMask);
        __asm__ volatile("dsb sy" ::: "memory");
        preClrSta = mmioRead32(ovl0, kOvlIntSta);
    }

    /* Program shadow register OVL_L3_ADDR BEFORE waiting for FME_CPL:
     * hardware log confirmed OVL_EN=0x1 (shadow register mode enabled), where
     * OVL_L3_ADDR latches atomically at the next SOF. Writing first ensures
     * IOSleep(1) wakeups (~1 ms > ~0.2 ms VBlank) never miss the SOF window,
     * and waiting for FME_CPL guarantees the previous front buffer has
     * finished scanning out before CPU overwrites it. */
    mmioWrite32(ovl0, kOvlL3Addr, static_cast<uint32_t>(targetPa));
    __asm__ volatile("dsb sy" ::: "memory");

    uint64_t t0Abs = 0, t0Ns = 0;
    clock_get_uptime(&t0Abs);
    absolutetime_to_nanoseconds(t0Abs, &t0Ns);
    uint32_t seenSta = 0;
    uint64_t waitedUs = 0;
    for (;;) {
        seenSta = mmioRead32(ovl0, kOvlIntSta);
        if (seenSta & syncMask) {
            mmioWrite32(ovl0, kOvlIntSta, 0U);
            ++gOvlFlipSyncHits;
            break;
        }
        uint64_t nowAbs = 0, nowNs = 0;
        clock_get_uptime(&nowAbs);
        absolutetime_to_nanoseconds(nowAbs, &nowNs);
        waitedUs = (nowNs > t0Ns) ? ((nowNs - t0Ns) / 1000ULL) : 0ULL;
        if (waitedUs >= 20000ULL) {
            ++gOvlFlipTimeouts;
            break;
        }
        if (waitedUs < 2000ULL) {
            IODelay(100);
        } else {
            IOSleep(1);
        }
    }

    gOvlBackIdx = idx ^ 1U;
    ++gOvlFlipCount;
    if (gOvlFlipCount == 1U || (gOvlFlipCount % 300U) == 0U) {
        merlinx_usb_log_line(
            "[OVL] Flip #%u pa=0x%llx sta=0x%x pre=0x%x intsta=0x%x wait=%lluus (sync=%u tmo=%u gpu_waits=%u max=%uus)\n",
            gOvlFlipCount, (unsigned long long)targetPa,
            mmioRead32(ovl0, kOvlSta), preClrSta, seenSta,
            (unsigned long long)waitedUs, gOvlFlipSyncHits, gOvlFlipTimeouts,
            native_legacy_direct[9], native_legacy_direct[11]);
    }
}

extern "C" void merlinx_clean_scanout_range(const volatile void *va, size_t bytes)
{
    if (!va || bytes == 0 || !gCarveoutBase) {
        __asm__ volatile("dsb st" ::: "memory");
        return;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(va);
    const uintptr_t base = reinterpret_cast<uintptr_t>(gCarveoutBase);
    if (addr < base || addr >= base + kMtkMblockFbSize) {
        __asm__ volatile("dsb st" ::: "memory");
        return;
    }
    size_t maxLen = static_cast<size_t>((base + kMtkMblockFbSize) - addr);
    if (bytes > maxLen) {
        bytes = maxLen;
    }
    /* Clean directly by wired kernel VA (`dc cvac`): the MT6768 mblock FB
     * carveout (0x7cdb0000..0x7f000000) is outside XNU's phystokv() linear
     * direct map, so clean_dcache64(phys, ..., 1) triggers an EL1 fault. */
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4u) << ((ctr >> 16) & 0xFu);
    const uintptr_t step = (line >= 16u && line <= 256u) ? line : 64u;
    const uintptr_t begin = addr & ~(step - 1u);
    const uintptr_t end = (addr + bytes + step - 1u) & ~(step - 1u);
    __asm__ volatile("dsb ishst" ::: "memory");
    for (uintptr_t p = begin; p < end; p += step) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static int merlinxStage3SendTouchCmd01(unsigned first_delay_us)
{
    static const uint8_t kCmd01[3] = { FTS_PACKAGE_COMMAND, FTS_CTRL_READ | 1U, 0x01U };
    uint8_t cmdRx[3] = { 0, 0, 0 };
    int rc = merlinxSpiTransferHwGpioCs(kCmd01, cmdRx, sizeof(kCmd01), first_delay_us);
    if (rc != FTS_OK) {
        return rc;
    }
    IODelay(FTS_CS_HIGH_DELAY_US);
    for (unsigned poll = 0; poll < 8U; ++poll) {
        static const uint8_t kStTx[2] = { FTS_PACKAGE_STATUS, 0U };
        uint8_t stRx[2] = { 0, 0 };
        if (merlinxSpiTransferHwGpioCs(kStTx, stRx, sizeof(kStTx), first_delay_us) == FTS_OK) {
            IODelay(FTS_CS_HIGH_DELAY_US);
            if ((stRx[1] & 0x80U) == 0U) {
                break;
            }
        }
        IODelay(50);
    }
    return FTS_OK;
}

// FocalTechTouch submodule board transport contract
extern "C" int fts_board_spi_transfer(
    void *context,
    const uint8_t *tx,
    uint8_t *rx,
    size_t len,
    unsigned first_delay_us)
{
    (void)context;
    if (len == 0) {
        return FTS_OK;
    }

    gSpiTransferCalls++;
    if (len > 12U) {
        gSpiDmaCalls++;
    }

    bool isStage3TouchRead = (fts_touch_stage_done >= 3U &&
                              len == (1U + FTS_TOUCH_FRAME_LEN + 2U) &&
                              tx && tx[0] == FTS_PACKAGE_DATA &&
                              gSpiSmallMode != 2U);
    if (isStage3TouchRead && gStage3NeedsCmd01) {
        (void)merlinxStage3SendTouchCmd01(first_delay_us);
    }

    int rc = FTS_ERR_TIMEOUT;
    if (gSpiSmallMode == 2U) {
        rc = merlinxSpiTransferBitbang(tx, rx, len, first_delay_us);
    } else {
        unsigned maxTries = (len <= kSpiFifoSize) ? 3U : 2U;
        for (unsigned attempt = 0; attempt < maxTries; ++attempt) {
            rc = merlinxSpiTransferHwGpioCs(tx, rx, len, first_delay_us);
            if (rc == FTS_OK) {
                break;
            }
            IODelay(150);
        }
    }

    // In FT8719P/focaltech_core.c (fts_read_touchdata), reading the 90-byte
    // touch report requires sending command 0x01 (FTS_CMD_READ_TOUCHDATA)
    // before the 0x3F data read. If a bare 0x3F read did not return a 0x9x
    // touch header while IRQ1 is low, issue 0x01 and re-read the data package.
    if (rc == FTS_OK && isStage3TouchRead && !gStage3NeedsCmd01 &&
        rx && (rx[1] & 0xF0U) != 0x90U && mtkGpioGetIn(kGpioTouchIrq) == 0) {
        if (merlinxStage3SendTouchCmd01(first_delay_us) == FTS_OK &&
            merlinxSpiTransferHwGpioCs(tx, rx, len, first_delay_us) == FTS_OK) {
            if ((rx[1] & 0xF0U) == 0x90U) {
                gStage3NeedsCmd01 = true;
                merlinx_usb_log_line("[FTS-HW] Stage 3 enabled 0x01 touch read command prefix\n");
            }
        }
    }

    if (fts_touch_stage_done != gLastLoggedStage) {
        gLastLoggedStage = fts_touch_stage_done;
        if (gSpiModeLogBudget < 64U) {
            gSpiModeLogBudget = 64U;
        }
    }
    uint32_t chunkIdxInAttempt = gSpiDmaCalls;
    if (len == 9U) {
        gSpiDmaCalls = 0U;
        chunkIdxInAttempt = 0U;
        if (gSpiModeLogBudget < 32U) {
            gSpiModeLogBudget = 32U;
        }
    }
    // During Stage 2 firmware download, log the first chunk and then save
    // log budget for ECC check (0xCC/0xCE/0xCD) and app start (0x08).
    bool skipMidChunkLog = (fts_touch_stage_done == 1U &&
                            chunkIdxInAttempt >= 2U &&
                            rc == FTS_OK);
    bool skipStage3OkLog = (fts_touch_stage_done >= 3U && rc == FTS_OK);
    if (gSpiModeLogBudget > 0U && !skipMidChunkLog && !skipStage3OkLog) {
        gSpiModeLogBudget--;
        merlinx_usb_log_line(
            "[FTS-SPI] #%u stg=%u mode=%u len=%u dly=%u tx=%02x,%02x,%02x rx=%02x,%02x,%02x,%02x,%02x rc=%d\n",
            gSpiTransferCalls, fts_touch_stage_done, gSpiSmallMode, static_cast<unsigned>(len), first_delay_us,
            (tx && len > 0) ? tx[0] : 0, (tx && len > 1) ? tx[1] : 0, (tx && len > 2) ? tx[2] : 0,
            (rx && len > 0) ? rx[0] : 0, (rx && len > 1) ? rx[1] : 0, (rx && len > 2) ? rx[2] : 0,
            (rx && len > 3) ? rx[3] : 0, (rx && len > 4) ? rx[4] : 0, rc);
    }
    return rc;
}

extern "C" void fts_board_delay_us(void *context, unsigned us)
{
    (void)context;
    IODelay(us);
}

extern "C" void fts_board_delay_ms(void *context, unsigned ms)
{
    (void)context;
    if (ms == 0) {
        return;
    }
    if (ms <= 15U) {
        IODelay(ms * 1000U);
    } else {
        IOSleep(ms);
    }
}

extern "C" void fts_board_reset(void *context, int asserted)
{
    (void)context;
    if (asserted != 0) {
        if (fts_touch_stage_done == 0U) {
            gSpiBootResetInjected++;
        } else if (fts_touch_stage_done == 1U) {
            gStage2ResetCount++;
            if (gStage2ResetCount >= 2U) {
                gSpiModeLogBudget = 20U;
                merlinx_usb_log_line("[FTS-HW] Stage 2 retry #%u on HW SPI0\n", gStage2ResetCount);
            }
        }
        // Always keep HW SPI0 clocks ungated and pins in Mode 2 across resets
        // (never switch to GPIO bit-bang, which reads 0x00 on MT6768 SPI0 pads).
        if (gSpiSmallMode != 2U) {
            merlinxUngateSpi0Clocks();
            merlinxSpiResetAndSetupHw();
            merlinxSetSpi0PinsMode2(true);
        }
    }
    // asserted=1 drives active-low reset GPIO 92 low; asserted=0 releases it high.
    mtkGpioSetOut(kGpioTouchRst, asserted == 0);
}

static void merlinxEintIrqHandler(void *context)
{
    (void)context;
    if (!gEintBase) {
        return;
    }
    const uint32_t stat = mmioRead32(gEintBase, kEintStatOff);
    if (stat == 0U) {
        return;
    }
    /* Mask immediately to prevent level-triggered GIC storm until touch thread reads SPI0. */
    mmioWrite32(gEintBase, kEintMaskSetOff, stat);
    mmioWrite32(gEintBase, kEintAckOff, stat);
    if ((stat & kEintTouchBit) != 0U) {
        __atomic_add_fetch(&gFtsIrqPending, 1U, __ATOMIC_RELEASE);
        thread_wakeup(&gFtsIrqWaitEvent);
    }
}

static void merlinxInitTouchEintOnce()
{
    if (gFtsIrqInitDone) {
        return;
    }
    gFtsIrqInitDone = true;

    unsigned irqEnable = 1U;
    (void)PE_parse_boot_argn("fts-irq", &irqEnable, sizeof(irqEnable));
    if (irqEnable == 0U) {
        merlinx_usb_log_line("[FTS-IRQ] disabled via fts-irq=0 -> 2 ms GPIO polling\n");
        return;
    }
    if (!armcpu_spi_attach) {
        merlinx_usb_log_line("[FTS-IRQ] armcpu_spi_attach unavailable -> 2 ms GPIO polling\n");
        return;
    }
    if (!gEintBase) {
        gEintBase = mapMmioWindow(kMtkEintBasePa, 0x1000ULL, &gEintMem, &gEintMap);
    }
    if (!gEintBase) {
        merlinx_usb_log_line("[FTS-IRQ] EINT MMIO map failed -> 2 ms GPIO polling\n");
        return;
    }
    gFtsIrqLock = IOLockAlloc();
    if (!gFtsIrqLock) {
        return;
    }

    /* Configure EINT1 (GPIO1): masked, level-sensitive, active-low, domain 0 enabled. */
    mmioWrite32(gEintBase, kEintMaskSetOff, kEintTouchBit);
    mmioWrite32(gEintBase, kEintSensSetOff, kEintTouchBit);
    mmioWrite32(gEintBase, kEintPolClrOff,  kEintTouchBit);
    const uint32_t dom = mmioRead32(gEintBase, kEintDomEnOff);
    mmioWrite32(gEintBase, kEintDomEnOff, dom | kEintTouchBit);
    mmioWrite32(gEintBase, kEintAckOff, kEintTouchBit);

    uint32_t readback = 0U;
    uint64_t router = 0ULL;
    const IOReturn kr = armcpu_spi_attach(
        kGicEintIntid, false, merlinxEintIrqHandler, nullptr, &readback, &router);
    if (kr != kIOReturnSuccess) {
        merlinx_usb_log_line("[FTS-IRQ] EINT1 attach failed (0x%x) -> 2 ms GPIO polling\n", kr);
        return;
    }
    gFtsIrqReady = true;
    merlinx_usb_log_line("[FTS-IRQ] EINT1 attached (intid=%u rb=%04x router=%llx) -> interrupt-driven touch\n",
        kGicEintIntid, readback, router);
}

extern "C" int fts_board_irq_wait(void *context, unsigned timeout_ms)
{
    (void)context;
    merlinxInitTouchEintOnce();
    const unsigned limitMs = (timeout_ms == 0U) ? 100U : timeout_ms;

    if (gFtsIrqReady && gFtsIrqLock && gEintBase) {
        if (mtkGpioGetIn(kGpioTouchIrq) == 0) {
            __atomic_store_n(&gFtsIrqPending, 0U, __ATOMIC_RELEASE);
            return FTS_OK;
        }
        uint64_t deadlineAbs = 0ULL;
        clock_interval_to_deadline(limitMs, kMillisecondScale, &deadlineAbs);

        IOLockLock(gFtsIrqLock);
        __atomic_store_n(&gFtsIrqPending, 0U, __ATOMIC_RELEASE);
        mmioWrite32(gEintBase, kEintAckOff, kEintTouchBit);
        mmioWrite32(gEintBase, kEintMaskClrOff, kEintTouchBit);
        if (mtkGpioGetIn(kGpioTouchIrq) != 0 &&
            __atomic_load_n(&gFtsIrqPending, __ATOMIC_ACQUIRE) == 0U) {
            (void)IOLockSleepDeadline(gFtsIrqLock, &gFtsIrqWaitEvent,
                deadlineAbs, THREAD_ABORTSAFE);
        }
        mmioWrite32(gEintBase, kEintMaskSetOff, kEintTouchBit);
        const uint32_t pending = __atomic_exchange_n(&gFtsIrqPending, 0U, __ATOMIC_ACQ_REL);
        IOLockUnlock(gFtsIrqLock);

        if (pending != 0U || mtkGpioGetIn(kGpioTouchIrq) == 0) {
            return FTS_OK;
        }
        return FTS_ERR_TIMEOUT;
    }

    unsigned waitedMs = 0;
    while (waitedMs < limitMs) {
        if (mtkGpioGetIn(kGpioTouchIrq) == 0) {
            return FTS_OK;
        }
        IOSleep(2);
        waitedMs += 2U;
    }
    return FTS_ERR_TIMEOUT;
}

extern "C" void native_hid_input_observed(unsigned stage, int status)
{
    (void)stage;
    (void)status;
}

static void decorateDigitizerHierarchy(IORegistryEntry *root, unsigned depth)
{
    if (!root || !depth) {
        return;
    }
    IOService *svc = OSDynamicCast(IOService, root);
    if (svc) {
        svc->setProperty("Built-In", kOSBooleanTrue);
        svc->setProperty("DisplayIntegrated", kOSBooleanTrue);
        svc->setProperty("AppleEmbedded", kOSBooleanTrue);
        if (svc->metaCast("IOHIDEventDriver")) {
            if (OSNumber *up = OSNumber::withNumber(0x0dULL, 32)) {
                svc->setProperty("PrimaryUsagePage", up);
                up->release();
            }
            if (OSNumber *u = OSNumber::withNumber(0x04ULL, 32)) {
                svc->setProperty("PrimaryUsage", u);
                u->release();
            }
        }
    }
    OSIterator *it = root->getChildIterator(gIOServicePlane);
    if (!it) {
        return;
    }
    while (OSObject *obj = it->getNextObject()) {
        if (IORegistryEntry *child = OSDynamicCast(IORegistryEntry, obj)) {
            decorateDigitizerHierarchy(child, depth - 1);
        }
    }
    it->release();
}

extern "C" void native_hid_live_checkpoint(IOService *service)
{
    decorateDigitizerHierarchy(service, 4);
}

extern "C" bool native_hid_input_requested(void)
{
    if (__atomic_exchange_n(&gHidInputCommand, 0U, __ATOMIC_ACQUIRE) != 0U) {
        return true;
    }
    return false;
}

static void merlinxStartHidAndTouchThread(void *, wait_result_t)
{
    // Initialize SPI0 and start the FT8719 touch probe IMMEDIATELY (before
    // launchd spawns and saturates eMMC I/O with dyld_shared_cache reads).
    if (!merlinxInitTouchHardware()) {
        return;
    }

    gFtsProbeResult = fts_touch_probe(nullptr);
    merlinx_usb_log_line("[FTS-HW] fts_touch_probe() => %d\n", gFtsProbeResult);

    int rcFam = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    int rcDrv = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver");
    OSDictionary *hidMatch = IOService::nameMatching("IOHIDResource");
    IOService *hidResource = hidMatch
        ? IOService::waitForMatchingService(hidMatch, 5000000000ULL)
        : nullptr;
    OSSafeReleaseNULL(hidMatch);
    merlinx_usb_log_line("[FTS-HID] Load IOHIDFamily=0x%x IOHIDEventDriver=0x%x IOHIDResource=%p\n",
        rcFam, rcDrv, hidResource);

    if (!gHidMetaRegistered) {
        // Must use g_kernel_kmod_info.name ("__kernel__"), NOT an unregistered kmod identifier!
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (handle) {
            merlinx_hid_static_init();
            IOReturn mret = OSMetaClass::postModLoad(handle);
            gHidMetaRegistered = (mret == kIOReturnSuccess);
            merlinx_usb_log_line("[FTS-HID] postModLoad MerlinxHidInput=0x%x\n", mret);
        }
    }

    if (gHidMetaRegistered && !gActiveHidService) {
        IOService *parent = hidResource ? hidResource : IOService::getResourceService();
        IOService *hid = native_hid_input_allocate();
        if (parent && hid && hid->init() && hid->attach(parent) && hid->start(parent)) {
            hid->registerService(kIOServiceAsynchronous);
            gActiveHidService = hid;
            decorateDigitizerHierarchy(hid, 4);
            merlinx_usb_log_line("[FTS-HID] Published NativeHidInput=%p on parent=%p\n", hid, parent);
            merlinx_buttons_start();
            merlinx_audio_start();
            merlinx_backlight_start();
            {
                void *battHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
                if (battHandle) {
                    merlinx_battery_static_init();
                    IOReturn bret = OSMetaClass::postModLoad(battHandle);
                    merlinx_usb_log_line("[BATT] postModLoad MerlinxBattery=0x%x\n", bret);
                    if (bret == kIOReturnSuccess) {
                        merlinx_battery_start();
                    }
                }
            }
        } else if (hid) {
            hid->release();
        }
    }
    OSSafeReleaseNULL(hidResource);

    uint32_t ticks = 0;
    for (;;) {
        IOSleep(100);
        ticks++;
        if (ticks == 15 || ticks == 60) {
            if (gActiveHidService) {
                decorateDigitizerHierarchy(gActiveHidService, 4);
            }
        }
        if ((ticks % 50U) == 0 && fts_touch_rows[0][0] != '\0') {
            merlinx_usb_log_line("[FTS] %s | %s | %s\n",
                fts_touch_rows[0], fts_touch_rows[1], fts_touch_rows[2]);
        }
    }
}

static void dline(unsigned line, const char *format, ...) {
    char text[96];
    va_list list;
    if (!native_gop_text) return;
    va_start(list, format);
    vsnprintf(text, sizeof(text), format, list);
    va_end(list);
    native_gop_text(line, text);
}

/* Last-resort visual path: prove the boot GOP still scans out even when the
 * original framebuffer provider is not accepted by userland. */
static void gopPaint(const char *why, bool full) {
    PE_Video video = {};
    if (PE_current_console(&video) || !video.v_baseAddr || !video.v_width ||
        !video.v_height || video.v_depth != 32 || video.v_rotate ||
        !video.v_rowBytes || video.v_width > 16384 || video.v_height > 16384) {
        dline(21, "GOP NOVID %s", why);
        return;
    }
    IODeviceMemory *memory = IODeviceMemory::withRange(video.v_baseAddr,
        (IOByteCount)video.v_rowBytes * video.v_height);
    IOMemoryMap *mapping = memory ? memory->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (memory) memory->release();
    if (!mapping || !mapping->getVirtualAddress()) {
        dline(21, "GOP NOMAP %s", why);
        OSSafeReleaseNULL(mapping);
        return;
    }
    static const uint32_t colors[8] = {
        0xFFFFFFFFU, 0xFFFFFF00U, 0xFF00FFFFU, 0xFF00FF00U,
        0xFFFF00FFU, 0xFFFF0000U, 0xFF0000FFU, 0xFF000000U,
    };
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(mapping->getVirtualAddress());
    const uint32_t first = full ? 0 : (video.v_height > 320 ? video.v_height - 320 : 0);
    for (uint32_t y = first; y < video.v_height; ++y) {
        volatile uint32_t *row = reinterpret_cast<volatile uint32_t *>(base + (uint64_t)y * video.v_rowBytes);
        for (uint32_t x = 0; x < video.v_width; ++x)
            row[x] = colors[(uint64_t)x * 8 / video.v_width];
    }
    __asm__ volatile("dsb sy" ::: "memory");
    dline(21, "GOP FALLBACK %s", why);
    mapping->release();
}

extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
static IOService *pendingLegacyDisplay;
static IOService *activeGOPPresenter,*activeGOPNub;
static IOService *gpuHandoffPresenter;
extern "C" bool native_gop_gpu_offer(IOService *,void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
extern "C" void native_gop_presenter_set_source(IOService *presenter,IOService *nub);
volatile uint32_t native_legacy_gpu_fallbacks,native_legacy_gpu_last_status;
static IOService *activeLegacyDisplay;
static IOService *activeKeyStore;
extern "C" IOService *native_keyevents_allocate(void);
volatile uint32_t native_keyevents_refused_opens,native_aks_opens,native_aks_calls;
extern "C" void native_keyevents_open_refused(void) {__atomic_fetch_add(&native_keyevents_refused_opens,1,__ATOMIC_RELAXED);}
extern "C" bool native_aks_state_enabled(void) {
    unsigned v=0;return PE_parse_boot_argn("sheng-aks",&v,sizeof(v)) && v==1;
}
extern "C" uint32_t native_aks_lock_state(void) {
    unsigned v=0;return PE_parse_boot_argn("sheng-aks-lock",&v,sizeof(v))?v:0;
}
extern "C" void native_aks_opened(void) {
    unsigned n=__atomic_fetch_add(&native_aks_opens,1,__ATOMIC_RELAXED)+1;
    if(n<=4)dline(100,"AKS OPEN #%u",n);
}
extern "C" void native_aks_call(uint32_t selector,int32_t rc) {
    unsigned n=__atomic_fetch_add(&native_aks_calls,1,__ATOMIC_RELAXED)+1;
    if(n==1 || (rc!=0 && n<=6))dline(100,"AKS S%u %x",selector,(unsigned)rc);
}
static IOMemoryMap *diagnosticAnchorMapping;
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) { return 0; }
extern "C" uint32_t native_ufs_dpu_map(unsigned,const uint64_t *,unsigned) { return 0; }
extern "C" volatile uint32_t native_ufs_dpu_state = 0;
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded,unitRotationAdded;
static void finishUnitScalePolicy(bool keep) {
    if(unitScaleChosen && !keep) {
        if(unitScaleAdded)unitScaleChosen->removeProperty("display-scale");
        if(unitRotationAdded)unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);unitScaleAdded=false;unitRotationAdded=false;
}
static bool publishOrMatchWord(IORegistryEntry *entry,const char *key,uint32_t value,bool &added) {
    OSObject *previous=entry->getProperty(key);
    if(previous) {
        OSData *data=OSDynamicCast(OSData,previous);uint32_t word=0;
        if(!data || data->getLength()!=sizeof(word))return false;
        memcpy(&word,data->getBytesNoCopy(),sizeof(word));return word==value;
    }
    OSData *data=OSData::withBytes(&value,sizeof(value));
    bool result=data && entry->setProperty(key,data);OSSafeReleaseNULL(data);added=result;return result;
}
extern "C" {
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status=-1;
volatile uint32_t native_legacy_init_result,native_legacy_start_result,native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match,native_legacy_object_size,native_legacy_released;
volatile uint64_t native_legacy_object,native_legacy_nub,native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object,native_legacy_guard_caller;
volatile int native_legacy_surface_status=-1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base,native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map,native_legacy_gop_virtual,native_legacy_gop_physical,native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width,native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls,native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status=-1;
volatile uint32_t native_legacy_unit_scale_calls,native_legacy_chosen_scale,native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage,native_legacy_pm_calls,native_legacy_pm_callbacks,native_legacy_pm_ordinal;
volatile int native_legacy_pm_status=-1;
volatile uint32_t native_legacy_swap_validation_calls,native_legacy_swap_validation_result,native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request,native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status=-1;
volatile uint64_t native_legacy_transfer_bytes,native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls,native_legacy_retired_generation,native_legacy_presented_generation,native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current,native_legacy_retired_pending;
char native_legacy_properties[4096];
volatile uint32_t native_legacy_client_calls,native_legacy_client_type;
volatile int native_legacy_client_pid,native_legacy_client_status=-1;
volatile int native_legacy_swap_pid;
volatile uint64_t native_legacy_client_task,native_legacy_client_object;
char native_legacy_client_class[64];
static char native_legacy_client_name[32];
static char native_legacy_swap_name[32];
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
int boot_progress_prepare_scanout(void) { return 1; }
void boot_progress_cancel_scanout(void) {}
void boot_progress_stage(const char *) {}
volatile uint32_t native_legacy_prepare_calls,native_legacy_prepare_reason,native_legacy_prepare_attempts;
volatile uint32_t native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts;
volatile uint64_t native_legacy_prepare_wait_us;
static uint64_t probeNowUs(void) {uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
bool native_legacy_prepare_scanout(void) {
    native_legacy_prepare_calls=native_legacy_prepare_calls+1;native_legacy_prepare_reason=0;native_legacy_prepare_attempts=0;
    if(native_legacy_prepare_calls<=12)dline(29,"DISP PREP %u",native_legacy_prepare_calls);
    if (ml_at_interrupt_context()) {native_legacy_prepare_reason=1;return false;}
    if (!ml_get_interrupts_enabled()) {native_legacy_prepare_reason=2;return false;}
    const uint64_t began=probeNowUs();
    for (unsigned attempt=0;attempt<100;++attempt) {
        native_legacy_prepare_attempts=attempt+1;
        if (boot_progress_prepare_scanout()) {
            if(attempt) {
                native_legacy_prepare_retried=native_legacy_prepare_retried+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
                if(attempt+1>native_legacy_prepare_max_attempts)native_legacy_prepare_max_attempts=attempt+1;
            }
            return true;
        }
        IOSleep(1);
    }
    native_legacy_prepare_failures=native_legacy_prepare_failures+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
    native_legacy_prepare_reason=3;
    boot_progress_cancel_scanout();
    return false;
}
__attribute__((noinline)) void native_legacy_display_checkpoint(void) {__asm__ volatile("" ::: "memory");}
__attribute__((noinline)) void native_legacy_gop_mapping_checkpoint(void) {__asm__ volatile("" ::: "memory");}
__attribute__((noinline)) void native_legacy_client_checkpoint(void) {__asm__ volatile("" ::: "memory");}
void native_legacy_pm_observed(unsigned stage,IOReturn status,unsigned long ordinal) {
    native_legacy_pm_stage=stage;native_legacy_pm_status=status;native_legacy_pm_ordinal=(uint32_t)ordinal;
    native_legacy_pm_calls=native_legacy_pm_calls+1;
    if(stage==3)native_legacy_pm_callbacks=native_legacy_pm_callbacks+1;
    dline(29,"DISP PM %u %x",stage,(unsigned)status);
}
__attribute__((noinline)) void native_legacy_swap_validation_checkpoint(bool,unsigned,const void *,const void *) {__asm__ volatile("" ::: "memory");}
volatile uint32_t native_legacy_swap_accepted_count,native_legacy_swap_rejected_count,native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surfaces[4];
volatile uint32_t native_legacy_rej_state[3],native_legacy_rej_options[3],native_legacy_rej_size[2],native_legacy_rej_rects[2][4];
char native_legacy_rej_class[32];
volatile uint64_t native_legacy_rej_surface[7];
void native_legacy_surface_rejected(uint64_t width,uint64_t height,uint32_t format,uint32_t planes,uint64_t stride,uint64_t allocation,uint64_t bytes) {
    native_legacy_rej_surface[0]=width;native_legacy_rej_surface[1]=height;native_legacy_rej_surface[2]=format;native_legacy_rej_surface[3]=planes;
    native_legacy_rej_surface[4]=stride;native_legacy_rej_surface[5]=allocation;native_legacy_rej_surface[6]=bytes;
    dline(30,"DISP REJ %llux%llu %x",(unsigned long long)width,(unsigned long long)height,format);
}
static void recordRejectedSwap(unsigned reason,const void *request,const void *surface) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(request);
    if(!bytes)return;
    native_legacy_rej_reason=reason;
    uint64_t surfaces[4]={};memcpy(surfaces,bytes+2624,sizeof(surfaces));
    for(unsigned i=0;i<4;++i)native_legacy_rej_surfaces[i]=surfaces[i];
    const unsigned stateOffsets[3]={792,796,800},optionOffsets[3]={804,808,812};
    for(unsigned i=0;i<3;++i){uint32_t a=0,b=0;memcpy(&a,bytes+stateOffsets[i],4);memcpy(&b,bytes+optionOffsets[i],4);
        native_legacy_rej_state[i]=a;native_legacy_rej_options[i]=b;}
    uint32_t w=0,h=0;memcpy(&w,bytes+816,4);memcpy(&h,bytes+820,4);native_legacy_rej_size[0]=w;native_legacy_rej_size[1]=h;
    const unsigned rectOffsets[2]={17,81};
    for(unsigned r=0;r<2;++r){uint32_t rect[4]={};memcpy(rect,bytes+rectOffsets[r],sizeof(rect));
        for(unsigned i=0;i<4;++i)native_legacy_rej_rects[r][i]=rect[i];}
    char name[32]={};
    if(surface){const OSObject *object=reinterpret_cast<const OSObject *>(surface);
        const OSMetaClass *meta=object->getMetaClass();const char *cls=meta?meta->getClassName():nullptr;
        if(cls)strlcpy(name,cls,sizeof(name));}
    memcpy(native_legacy_rej_class,name,sizeof(name));
}
#define NATIVE_LEGACY_FRAMES 32
volatile uint32_t native_legacy_frame_count;
volatile uint32_t native_legacy_frame_kind[NATIVE_LEGACY_FRAMES];
volatile uint32_t native_legacy_frame_time[NATIVE_LEGACY_FRAMES];
volatile uint64_t native_legacy_frame_stats[NATIVE_LEGACY_FRAMES][5];
static uint64_t frameEpoch;
static bool gDvfsDisplayNotified;
void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy) {
    uint32_t n=native_legacy_frame_count;
    uint64_t now,frequency;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(now));__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
    if(!frameEpoch)frameEpoch=now;
    if(n<NATIVE_LEGACY_FRAMES) {
        native_legacy_frame_kind[n]=kind;
        native_legacy_frame_time[n]=frequency?(uint32_t)((now-frameEpoch)/frequency):0;
        native_legacy_frame_stats[n][0]=count;native_legacy_frame_stats[n][1]=minx;native_legacy_frame_stats[n][2]=miny;
        native_legacy_frame_stats[n][3]=maxx;native_legacy_frame_stats[n][4]=maxy;
    }
    native_legacy_frame_count=n+1;
    dline(31,"DISP FRAME %u K%u",n+1,kind);
    if (!gDvfsDisplayNotified && merlinx_dvfs_notify_display_ready) {
        gDvfsDisplayNotified = true;
        merlinx_dvfs_notify_display_ready();
    }
    if(n<NATIVE_LEGACY_FRAMES)
        printf("sheng-fb: frame %u kind %u: %llu lit pixels in (%llu,%llu)-(%llu,%llu)\n",n,kind,count,minx,miny,maxx,maxy);
}
volatile uint32_t native_legacy_frame_colors[8][4];
volatile uint64_t native_legacy_frame_color_counts[8][4],native_legacy_frame_color_other[8];
void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other) {
    uint32_t n=native_legacy_frame_count;
    if(!n || n>8)return;
    n-=1;
    for(unsigned i=0;i<4;++i){native_legacy_frame_colors[n][i]=colors[i];native_legacy_frame_color_counts[n][i]=counts[i];}
    native_legacy_frame_color_other[n]=other;
}
struct SwapEvent {uint64_t submitted,offered,done;uint32_t number;};
static SwapEvent swapEvents[64];static uint32_t swapEventCount;
extern "C" void native_legacy_swap_stage(unsigned stage) {
    const uint64_t now=probeNowUs();
    uint32_t total=swapEventCount;
    if(stage==0) {
        SwapEvent &e=swapEvents[total%64];e={now,0,0,total+1};swapEventCount=total+1;return;
    }
    uint32_t first=total>64?total-64:0;
    for(uint32_t i=first;i<total;++i) {
        SwapEvent &e=swapEvents[i%64];
        if(stage==1 && !e.offered && !e.done){e.offered=now;return;}
        if(stage==2 && !e.done){e.done=now;if(!e.offered)e.offered=now;return;}
    }
}
extern "C" unsigned native_legacy_swap_timeline(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    uint32_t total=swapEventCount,first=total>40?total-40:0;
    for(uint32_t i=first;i<total && at+90<cap;++i) {
        const SwapEvent &e=swapEvents[i%64];
        uint64_t previous=i>first?swapEvents[(i-1)%64].submitted:e.submitted;
        at+=static_cast<unsigned>(snprintf(out+at,cap-at,"W%u t=%llu.%03llus +%llums offer=%lldms done=%lldms\n",e.number,(unsigned long long)(e.submitted/1000000),
            (unsigned long long)((e.submitted/1000)%1000),(unsigned long long)((e.submitted-previous)/1000),
            e.offered?(long long)((e.offered-e.submitted)/1000):-1LL,e.done?(long long)((e.done-e.submitted)/1000):-1LL));
    }
    return at;
}
extern "C" void native_legacy_vsync_notify_original(void *display,uint64_t timestamp,uint64_t continuousTime,uint64_t interval);
static volatile uint32_t vsyncInNotify;
extern "C" void native_legacy_vsync_notify(void *display,uint64_t timestamp,uint64_t continuousTime,uint64_t interval) {
    vsyncInNotify=1;
    native_legacy_vsync_notify_original(display,timestamp,continuousTime,interval);
    vsyncInNotify=0;
}
static volatile uint64_t vsyncEvents[6];
static volatile unsigned vsyncHz;
static thread_call_t vsyncWatch;
static void vsyncWatchFn(thread_call_param_t,thread_call_param_t) {
    dline(32,"VS s%llu a%llu i%llu l%llu n%u",
        (unsigned long long)vsyncEvents[1],(unsigned long long)vsyncEvents[0],
        (unsigned long long)vsyncEvents[2],(unsigned long long)vsyncEvents[3],(unsigned)vsyncInNotify);
    uint64_t deadline;clock_interval_to_deadline(2000,kMillisecondScale,&deadline);
    thread_call_enter_delayed(vsyncWatch,deadline);
}
void native_legacy_vsync_observed(unsigned event,unsigned hz) {
    if(event<6)vsyncEvents[event]=vsyncEvents[event]+1;
    vsyncHz=hz;
    if(event>=4 || (event<6 && vsyncEvents[event]<=4))dline(31,"DISP VSYNC %u %u",event,hz);
    if(event==4 && !vsyncWatch) {
        vsyncWatch=thread_call_allocate(vsyncWatchFn,nullptr);
        if(vsyncWatch)vsyncWatchFn(nullptr,nullptr);
    }
}
extern "C" unsigned native_legacy_prepare_report(char *out,unsigned cap) {
    return static_cast<unsigned>(snprintf(out,cap,"prepare calls=%u failures=%u retried=%u max_attempts=%u waited_ms=%llu vsync hz=%u sent=%llu arms=%llu idle=%llu late=%llu start=%llu refresh=%llu",
        native_legacy_prepare_calls,native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts,
        (unsigned long long)(native_legacy_prepare_wait_us/1000),vsyncHz,(unsigned long long)vsyncEvents[1],(unsigned long long)vsyncEvents[0],
        (unsigned long long)vsyncEvents[2],(unsigned long long)vsyncEvents[3],(unsigned long long)vsyncEvents[4],(unsigned long long)vsyncEvents[5]));
}
void native_legacy_swap_validation_observed(bool accepted,unsigned reason,const void *request,const void *surface) {
    if(accepted) {
        native_legacy_swap_stage(0);
        native_legacy_swap_accepted_count=native_legacy_swap_accepted_count+1;
        task_t stask=current_task();
        int spid=stask?proc_pid((proc_t)get_bsdtask_info(stask)):0;
        if(spid>0) {
            native_legacy_swap_pid=spid;
            native_legacy_swap_name[0]=0;
            proc_name(spid,native_legacy_swap_name,sizeof(native_legacy_swap_name));
        }
    }
    else {native_legacy_swap_rejected_count=native_legacy_swap_rejected_count+1;recordRejectedSwap(reason,request,surface);}
    native_legacy_swap_validation_calls=native_legacy_swap_validation_calls+1;
    native_legacy_swap_validation_result=accepted;native_legacy_swap_validation_reason=reason;
    dline(26,"DISP VAL %d R%u",accepted,reason);
    native_legacy_swap_request=(uintptr_t)request;native_legacy_swap_surface=(uintptr_t)surface;
    native_legacy_swap_validation_checkpoint(accepted,reason,request,surface);
}
volatile uint64_t native_legacy_copy_n,native_legacy_copy_last,native_legacy_copy_max,native_legacy_copy_sum,native_legacy_copy_bytes_last,native_legacy_copy_bytes_sum;
void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes) {
    native_legacy_copy_bytes_last=bytes;native_legacy_copy_bytes_sum=native_legacy_copy_bytes_sum+bytes;
    native_legacy_copy_n=native_legacy_copy_n+1;native_legacy_copy_last=ticks;native_legacy_copy_sum=native_legacy_copy_sum+ticks;
    if(ticks>native_legacy_copy_max)native_legacy_copy_max=ticks;
    if(native_legacy_copy_n<=32) {
        uint64_t frequency;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
        printf("sheng-fb: copy %u: %llu bytes in %llu us\n",(unsigned)native_legacy_copy_n,bytes,frequency?ticks*1000000/frequency:0);
    }
}
__attribute__((noinline)) void native_legacy_transfer_observed(IOReturn status,const void *request,uint64_t bytes) {
    native_legacy_transfer_calls=native_legacy_transfer_calls+1;
    if(status==kIOReturnSuccess)native_legacy_swap_stage(2);
    if(status==kIOReturnSuccess && bytes>0) {
        if(native_legacy_frame_count==0) {
            native_legacy_frame_count=1;
            dline(31,"DISP FRAME 1 K9");
        }
        if(!gDvfsDisplayNotified && merlinx_dvfs_notify_display_ready) {
            gDvfsDisplayNotified=true;
            merlinx_dvfs_notify_display_ready();
        }
    }
    native_legacy_transfer_status=status;native_legacy_transfer_request=(uintptr_t)request;native_legacy_transfer_bytes=bytes;
    if(native_legacy_transfer_calls<=6 || status!=kIOReturnSuccess)dline(30,"DISP COPY %x %llu",(unsigned)status,(unsigned long long)bytes);
    if(status!=kIOReturnSuccess) {
        char message[120];snprintf(message,sizeof(message),"DISPLAY COPY FAILED status=%08x prepare=%u tries=%u",
          (unsigned)status,native_legacy_prepare_reason,native_legacy_prepare_attempts);
        boot_progress_stage(message);
    }
}
bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,uint32_t format) {
    return gpuHandoffPresenter && native_gop_gpu_offer(gpuHandoffPresenter,display,memory,stride,width,height,format);
}
void native_legacy_gpu_fallback_observed(int status) {
    native_legacy_gpu_last_status=(uint32_t)status;native_legacy_gpu_fallbacks=native_legacy_gpu_fallbacks+1;
}
__attribute__((noinline)) void native_legacy_retirement_observed(IOService *display) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(display);
    uint64_t current=0,pending=0;uint32_t completed=0,presented=0,frames=0;
    memcpy(&current,bytes+5472,8);memcpy(&pending,bytes+5480,8);
    memcpy(&completed,bytes+5820,4);memcpy(&presented,bytes+5824,4);memcpy(&frames,bytes+252,4);
    native_legacy_retired_current=current;native_legacy_retired_pending=pending;
    native_legacy_retired_generation=completed;native_legacy_presented_generation=presented;native_legacy_retired_frames=frames;
    native_legacy_retirement_calls=native_legacy_retirement_calls+1;
    if (frames == 1) {
        merlinxFixupMtkOvl(true);
    }
    if(native_legacy_retirement_calls<=6)dline(30,"DISP RET %u/%u F%u S%d:%.6s C%u/%d:%.6s",completed,presented,frames,
        native_legacy_swap_pid,native_legacy_swap_name[0]?native_legacy_swap_name:"-",
        native_legacy_client_calls,native_legacy_client_pid,native_legacy_client_name[0]?native_legacy_client_name:"-");
    if (frames < 6 || gMerlinxGopOsdForce) {
        if(native_diag_process_summary)native_diag_process_summary();
        if(native_gop_redraw_ring)native_gop_redraw_ring();
    }
}
extern "C" unsigned native_legacy_properties_now(char *out,unsigned cap) {
    if(!out || !cap)return 0;
    out[0]=0;
    IOService *display=reinterpret_cast<IOService *>(native_legacy_object);
    if(!display)return 0;
    OSSerialize *xml=OSSerialize::withCapacity(8192);
    unsigned size=0;
    if(xml && display->serializeProperties(xml)) {
        size=xml->getLength();if(size>=cap)size=cap-1;
        memcpy(out,xml->text(),size);out[size]=0;
    }
    OSSafeReleaseNULL(xml);
    return size;
}
void native_legacy_registration_observed(IOService *display) {
    native_legacy_registration_calls=native_legacy_registration_calls+1;
    dline(27,"DISP REG %u",native_legacy_registration_calls);
    OSSerialize *xml=OSSerialize::withCapacity(2048);
    if(xml && display->serializeProperties(xml)) {
        unsigned size=xml->getLength();if(size>=sizeof(native_legacy_properties))size=sizeof(native_legacy_properties)-1;
        memcpy(native_legacy_properties,xml->text(),size);native_legacy_properties[size]=0;native_legacy_properties_length=size;
    }
    OSSafeReleaseNULL(xml);
}
void native_legacy_client_enter(task_t task,uint32_t type) {
    native_legacy_client_calls=native_legacy_client_calls+1;native_legacy_client_task=(uintptr_t)task;
    native_legacy_client_type=type;native_legacy_client_pid=task?proc_pid((proc_t)get_bsdtask_info(task)):0;
    native_legacy_client_name[0]=0;
    if(native_legacy_client_pid)proc_name(native_legacy_client_pid,native_legacy_client_name,sizeof(native_legacy_client_name));
    dline(28,"DISP CLIENT %d %s T%u",native_legacy_client_pid,native_legacy_client_name,type);
    dline(100,"CL#%u %d %.12s T%u",native_legacy_client_calls,native_legacy_client_pid,
        native_legacy_client_name[0]?native_legacy_client_name:"-",type);
}
enum {kSeenClients=8,kSelectors=96,kRegEvents=8,kVtableSlots=256};
struct ClientStat {
    uintptr_t object;int pid;uint32_t calls,fails;uint32_t selector_calls[kSelectors],selector_fails[kSelectors],selector_status[kSelectors];
    unsigned regs;struct {uint32_t type;uint64_t port;uint32_t ref,status;} reg[kRegEvents];
    uint64_t sel6_first[3],sel6_last[3];uint32_t sel6_distinct;uint64_t sel6_seen[8][3];uint32_t sel6_calls[8],sel6_fails[8],sel6_status[8];
    uint32_t seq_count;struct {uint32_t a,b,c,status,done,presented;} seq[24];
    uintptr_t original_external,original_register;
};
static ClientStat seenClients[kSeenClients];static unsigned seenClientCount;
typedef IOReturn (*ExternalFn)(IOUserClient *,uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *);
typedef IOReturn (*RegisterFn)(IOUserClient *,mach_port_t,UInt32,UInt32);
static ClientStat *statFor(IOUserClient *client) {
    for(unsigned i=0;i<seenClientCount;++i)if(seenClients[i].object==(uintptr_t)client)return &seenClients[i];
    return nullptr;
}
static IOReturn wrappedExternal(IOUserClient *client,uint32_t selector,IOExternalMethodArguments *args,IOExternalMethodDispatch *dispatch,OSObject *target,void *ref) {
    ClientStat *stat=statFor(client);
    IOReturn status=stat?reinterpret_cast<ExternalFn>(stat->original_external)(client,selector,args,dispatch,target,ref):kIOReturnNotAttached;
    if(stat) {
        if(selector==6 && args && args->scalarInput && args->scalarInputCount>=3) {
            const uint64_t *in=args->scalarInput;
            if(!stat->sel6_distinct && !stat->sel6_first[0] && !stat->sel6_first[1])memcpy(stat->sel6_first,in,sizeof stat->sel6_first);
            memcpy(stat->sel6_last,in,sizeof stat->sel6_last);
            int at=-1;
            for(unsigned k=0;k<stat->sel6_distinct && k<8;++k)if(!memcmp(stat->sel6_seen[k],in,24))at=(int)k;
            if(at<0 && stat->sel6_distinct<8){at=(int)stat->sel6_distinct++;memcpy(stat->sel6_seen[at],in,24);}
            if(stat->seq_count<24){
                auto &e=stat->seq[stat->seq_count++];e.a=(uint32_t)in[0];e.b=(uint32_t)in[1];e.c=(uint32_t)in[2];e.status=(uint32_t)status;
                const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
                e.done=e.presented=0;if(object){memcpy(&e.done,object+5820,4);memcpy(&e.presented,object+5824,4);}
            }
            if(at>=0){++stat->sel6_calls[at];if(status)++stat->sel6_fails[at];stat->sel6_status[at]=(uint32_t)status;}
        }
        ++stat->calls;if(status)++stat->fails;
        if(selector<kSelectors){++stat->selector_calls[selector];if(status)++stat->selector_fails[selector];stat->selector_status[selector]=(uint32_t)status;}
    }
    return status;
}
static IOReturn wrappedRegister(IOUserClient *client,mach_port_t port,UInt32 type,UInt32 refCon) {
    ClientStat *stat=statFor(client);
    IOReturn status=stat?reinterpret_cast<RegisterFn>(stat->original_register)(client,port,type,refCon):kIOReturnNotAttached;
    if(stat && stat->regs<kRegEvents){auto &e=stat->reg[stat->regs++];e.type=type;e.port=(uint64_t)(uintptr_t)port;e.ref=refCon;e.status=(uint32_t)status;}
    return status;
}
static void interpose(IOUserClient *client,int pid) {
    /* Disabled: lockless vtable mutation on IOMobileFramebufferUserClient is unsafe under 8-core SMP. */
    (void)client;(void)pid;return;
#if __has_feature(ptrauth_calls)
    (void)client;(void)pid;return;
#endif
    if(seenClientCount>=kSeenClients)return;
    ClientStat &stat=seenClients[seenClientCount];
    memset(&stat,0,sizeof stat);
    uintptr_t *vtable=*reinterpret_cast<uintptr_t **>(client);
    uintptr_t *copy=static_cast<uintptr_t *>(IOMalloc(kVtableSlots*sizeof(uintptr_t)));
    if(!copy)return;
    memcpy(copy,vtable,kVtableSlots*sizeof(uintptr_t));
    stat.object=(uintptr_t)client;stat.pid=pid;stat.original_external=copy[168];stat.original_register=copy[175];
    copy[168]=(uintptr_t)&wrappedExternal;copy[175]=(uintptr_t)&wrappedRegister;
    ++seenClientCount;
    *reinterpret_cast<uintptr_t **>(client)=copy;
}
extern "C" unsigned native_legacy_state_words(char *out,unsigned cap) {
    out[0]=0;
    const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
    if(!object)return 0;
    unsigned at=static_cast<unsigned>(snprintf(out,cap,"d+5808:"));
    for(unsigned o=5808;o<5872 && at+16<cap;o+=4){uint32_t v;memcpy(&v,object+o,4);at+=static_cast<unsigned>(snprintf(out+at,cap-at," %x",v));}
    return at;
}
extern "C" unsigned native_legacy_clients_dump(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    for(unsigned c=0;c<seenClientCount && at+120<cap;++c) {
        const ClientStat &s=seenClients[c];
        at+=static_cast<unsigned>(snprintf(out+at,cap-at,"C%u pid=%d calls=%u fails=%u regs=%u",c,s.pid,s.calls,s.fails,s.regs));
        for(unsigned r=0;r<s.regs && r<kRegEvents && at+60<cap;++r)
            at+=static_cast<unsigned>(snprintf(out+at,cap-at," reg(t%u,p%llx,r%x)=%x",s.reg[r].type,(unsigned long long)s.reg[r].port,s.reg[r].ref,s.reg[r].status));
        at+=static_cast<unsigned>(snprintf(out+at,cap-at,"\n"));
        for(unsigned k=0;k<s.sel6_distinct && k<8 && at+100<cap;++k)
            at+=static_cast<unsigned>(snprintf(out+at,cap-at,"  sel6 args %llx %llx %llx: %u calls %u fails last %x\n",(unsigned long long)s.sel6_seen[k][0],(unsigned long long)s.sel6_seen[k][1],(unsigned long long)s.sel6_seen[k][2],s.sel6_calls[k],s.sel6_fails[k],s.sel6_status[k]));
        for(unsigned k=0;k<s.seq_count && at+90<cap;++k)
            at+=static_cast<unsigned>(snprintf(out+at,cap-at,"  s6#%u %x %x %x -> %x [5820]=%x [5824]=%x\n",k,s.seq[k].a,s.seq[k].b,s.seq[k].c,s.seq[k].status,s.seq[k].done,s.seq[k].presented));
        unsigned n=0;
        for(unsigned sel=0;sel<kSelectors && at+40<cap;++sel) {
            if(!s.selector_calls[sel])continue;
            if(!n)at+=static_cast<unsigned>(snprintf(out+at,cap-at,"  sel"));
            at+=static_cast<unsigned>(snprintf(out+at,cap-at," %u:%u/%u/%x",sel,s.selector_calls[sel],s.selector_fails[sel],s.selector_status[sel]));
            if(++n%6==0)at+=static_cast<unsigned>(snprintf(out+at,cap-at,"\n  sel"));
        }
        if(n)at+=static_cast<unsigned>(snprintf(out+at,cap-at,"\n"));
    }
    return at;
}
void native_legacy_client_observed(IOReturn status,IOUserClient *client) {
    if(client && !status)interpose(client,native_legacy_client_pid);
    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;
    if(client)strlcpy(native_legacy_client_class,client->getMetaClass()->getClassName(),sizeof(native_legacy_client_class));
    dline(28,"DISP CLIENT %d %s %x",native_legacy_client_pid,native_legacy_client_name,(unsigned)status);
    dline(100,"CL %d %.16s %x",native_legacy_client_pid,native_legacy_client_name,(unsigned)status);
    native_legacy_client_checkpoint();
}
__attribute__((noinline)) bool native_legacy_gop_mapping_observed(IOService *object,IOMemoryMap *mapping,uint32_t width,uint32_t height) {
    if((uintptr_t)object!=native_legacy_object)panic("NativeLegacyDisplay: wrong mapping owner");
    native_legacy_gop_map=(uintptr_t)mapping;native_legacy_gop_virtual=mapping->getVirtualAddress();
    native_legacy_gop_physical=mapping->getPhysicalAddress();native_legacy_gop_bytes=mapping->getLength();
    native_legacy_gop_width=width;native_legacy_gop_height=height;
    PE_parse_boot_argn("merlinx-gop-osd",&gMerlinxGopOsdForce,sizeof(gMerlinxGopOsdForce));
    merlinxFixupMtkOvl(false);
    dline(24,"DISP MAP %llx->%llx",
        (unsigned long long)mapping->getPhysicalAddress(),
        (unsigned long long)gActiveScanoutPa);
    if(!diagnosticAnchorMapping) {
        PE_Video anchorVideo={};
        if(!PE_current_console(&anchorVideo) && anchorVideo.v_depth==32 &&
           anchorVideo.v_rowBytes<=65536 &&
           anchorVideo.v_width==width && anchorVideo.v_height==height &&
           anchorVideo.v_baseAddr==mapping->getPhysicalAddress() && !anchorVideo.v_rotate) {
            mapping->retain();
            if(boot_progress_pulse_anchor(mapping->getVirtualAddress(),mapping->getLength(),width,height,
                (unsigned)anchorVideo.v_rowBytes))diagnosticAnchorMapping=mapping;
            else mapping->release();
        }
    }
    native_legacy_gop_mapping_checkpoint();
    unsigned enabled=0;PE_parse_boot_argn("offline-legacy-unit-scale",&enabled,sizeof(enabled));
    if(!enabled)return true;
    native_legacy_unit_scale_calls=native_legacy_unit_scale_calls+1;native_legacy_unit_scale_status=1;
    unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    PE_Video video={};
    if(enabled<1 || enabled>3 || phase!=4 || unitScaleChosen || PE_current_console(&video) ||
       video.v_width!=width || video.v_height!=height || video.v_rotate ||
       mapping->getPhysicalAddress()!=video.v_baseAddr)return false;
    unitScaleChosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    if(!unitScaleChosen || !publishOrMatchWord(unitScaleChosen,"display-scale",enabled,unitScaleAdded) ||
       !publishOrMatchWord(unitScaleChosen,"display-rotation",video.v_rotate,unitRotationAdded)) {
        finishUnitScalePolicy(false);return false;
    }
    OSData *scale=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-scale"));
    OSData *rotation=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-rotation"));
    uint32_t actualScale=0,actualRotation=0;
    if(!scale || !rotation || scale->getLength()!=4 || rotation->getLength()!=4) {
        finishUnitScalePolicy(false);return false;
    }
    memcpy(&actualScale,scale->getBytesNoCopy(),4);memcpy(&actualRotation,rotation->getBytesNoCopy(),4);
    native_legacy_chosen_scale=actualScale;native_legacy_chosen_rotation=actualRotation;
    native_legacy_unit_scale_status=actualScale==enabled && actualRotation==video.v_rotate?0:2;
    if(native_legacy_unit_scale_status){finishUnitScalePolicy(false);return false;}
    return true;
}
__attribute__((noreturn,noinline)) void native_legacy_backend_guard(unsigned slot,void *object,void *caller) {
    native_legacy_guard_slot=slot;native_legacy_guard_object=(uintptr_t)object;native_legacy_guard_caller=(uintptr_t)caller;
    panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x bytes=%llu retire=%u handoff=%u/%u",
      slot,(uint64_t)(uintptr_t)caller,native_legacy_stage,native_legacy_pm_stage,
      native_legacy_swap_validation_result,native_legacy_swap_validation_reason,
      (unsigned)native_legacy_transfer_status,native_legacy_transfer_bytes,native_legacy_retirement_calls,
      native_legacy_prepare_reason,native_legacy_prepare_attempts);
}
void native_legacy_display_probe(void);
void native_legacy_display_probe(void) {
    if(native_legacy_stage)return;
    native_legacy_stage=1;dline(21,"DISP PROBE 1");
    merlinxBoostCpuClocks(false);
    if (gLastA75Mhz || gLastA55Mhz) {
        dline(22,"CPU %u/%uMHz",gLastA75Mhz,gLastA55Mhz);
    }
    void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!handle){native_legacy_display_checkpoint();return;}
    native_legacy_display_static_init();native_gop_presenter_static_init();native_legacy_meta_status=OSMetaClass::postModLoad(handle);
    if(native_legacy_meta_status){native_legacy_display_checkpoint();return;}
    PE_Video video={};native_legacy_stage=2;dline(21,"DISP PROBE 2");
    if(PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height || video.v_depth!=32
        || video.v_rotate || video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4
        || video.v_rowBytes>UINT64_MAX/video.v_height){dline(22,"DISP NOGOP");native_legacy_display_checkpoint();return;}
    IOService *display=native_legacy_display_allocate();native_legacy_object=(uintptr_t)display;
    if(!display){native_legacy_display_checkpoint();return;}
    native_legacy_object_size=display->getMetaClass()->getClassSize();
    native_legacy_parent_match=(display->metaCast("IOMobileFramebufferLegacy") && display->metaCast("IOMobileFramebuffer") && display->metaCast("IOService"));
    native_legacy_stage=3;native_legacy_init_result=display->init();dline(22,"DISP INIT %d",native_legacy_init_result);
    unsigned phase=1;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    if(native_legacy_init_result && (phase==2 || phase==3 || phase==4)) {
        pendingLegacyDisplay=display;return;
    }
    native_legacy_stage=7;gopPaint("EARLY", true);display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
void native_legacy_display_late_probe(void);
void native_legacy_display_late_probe(void) {
    IOService *display=pendingLegacyDisplay;if(!display)return;pendingLegacyDisplay=nullptr;dline(21,"DISP LATE");
    merlinxBoostCpuClocks(false);
    native_legacy_surface_status=OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    OSDictionary *matching=IOService::nameMatching("IOCoreSurfaceRoot");
    IOService *surface=matching?IOService::waitForMatchingService(matching,5000000000ULL):nullptr;
    native_legacy_surface_found=surface!=nullptr;dline(23,"DISP SURF %d F%d",native_legacy_surface_status,native_legacy_surface_found);OSSafeReleaseNULL(surface);OSSafeReleaseNULL(matching);
    PE_Video video={};
    if(!native_legacy_surface_status && native_legacy_surface_found && !PE_current_console(&video)
        && video.v_baseAddr && video.v_width && video.v_height && video.v_depth==32
        && !video.v_rotate && video.v_width<=16384 && video.v_height<=16384
        && video.v_rowBytes>=video.v_width*4 && video.v_rowBytes<=UINT64_MAX/video.v_height) {
        native_legacy_video_base=video.v_baseAddr;native_legacy_video_bytes=video.v_rowBytes*video.v_height;dline(23,"DISP VID %llx %ux%u",(unsigned long long)video.v_baseAddr,(unsigned)video.v_width,(unsigned)video.v_height);
        native_legacy_stage=4;IOService *nub=new IOService;
        native_legacy_nub=(uintptr_t)nub;bool nubAttached=false,nubStarted=false,attached=false,started=false;
        IORegistryEntry *displayTreeParent=nullptr;bool dtAttached=false;
        IOService *parent=IOService::getResourceService();
        if(!activeKeyStore && parent) {
            IOService *aks=native_keyevents_allocate();
            if(aks && aks->init() && aks->attach(parent) && aks->start(parent)) {
                activeKeyStore=aks;dline(100,"AKS UP");
            } else if(aks) {
                aks->release();
            }
        }
        IODeviceMemory *memory=IODeviceMemory::withRange(video.v_baseAddr,video.v_rowBytes*video.v_height);
        OSArray *ranges=OSArray::withCapacity(1);
        if(nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);nub->setDeviceMemory(ranges);nub->setName("NativeGOPFramebuffer");
            nubAttached=nub->attach(parent);if(nubAttached)nubStarted=nub->start(parent);dline(25,"DISP NUB A%d S%d",nubAttached,nubStarted);
            if(nubStarted) {
                unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
                if(phase==4) {
                    displayTreeParent=IORegistryEntry::fromPath("/arm-io",gIODTPlane);
                    const char type[]="display-subsystem";OSData *data=OSData::withBytes(type,sizeof(type));
                    if(displayTreeParent && data && nub->setProperty("device_type",data)) {
                        nub->setName("gop-display",gIODTPlane);dtAttached=nub->attachToParent(displayTreeParent,gIODTPlane);
                    }
                    OSSafeReleaseNULL(data);native_legacy_dt_attached=dtAttached;
                }
                if(phase==3) {
                    IOService *presenter=native_gop_presenter_create();bool presenterAttached=false;
                    if(presenter && presenter->init() && (presenterAttached=presenter->attach(nub)) && presenter->start(nub)) {
                        activeGOPPresenter=presenter;activeGOPNub=nub;nub=nullptr;nubAttached=false;nubStarted=false;
                    } else {if(presenterAttached)presenter->detach(nub);OSSafeReleaseNULL(presenter);}
                } else {
                    SInt32 score=0;native_legacy_probe_match=(phase!=4 || dtAttached) && display->probe(nub,&score)==display;
                    if(native_legacy_probe_match)attached=display->attach(nub);
                    if(attached){native_legacy_stage=5;started=display->start(nub);native_legacy_start_result=started;dline(26,"DISP P%d A%d S%d",native_legacy_probe_match,attached,started);}
                    if(started && phase==4) {
                        activeLegacyDisplay=display;activeGOPNub=nub;native_legacy_stage=10;dline(31,"DISP UP");
                        merlinxFixupMtkOvl(false);
                        unsigned gopTest=0;PE_parse_boot_argn("merlinx-gop-test",&gopTest,sizeof(gopTest));
                        if(gopTest==1)gopPaint("TEST", false);
                        {
                            unsigned gpu=0;PE_parse_boot_argn("sheng-fb-gpu",&gpu,sizeof gpu);
                            if(gpu==1) {
                                IOService *handoff=native_gop_presenter_create();
                                IOService *home=IOService::getResourceService();
                                bool handoffAttached=false;
                                if(handoff && home)native_gop_presenter_set_source(handoff,nub);
                                if(handoff && home && handoff->init() && (handoffAttached=handoff->attach(home)) && handoff->start(home))gpuHandoffPresenter=handoff;
                                else {if(handoffAttached)handoff->detach(home);OSSafeReleaseNULL(handoff);}
                            }
                        }
                        if (!gTouchWorkerStarted) {
                            gTouchWorkerStarted = true;
                            thread_t touchThread = THREAD_NULL;
                            if (kernel_thread_start(merlinxStartHidAndTouchThread, nullptr, &touchThread) == KERN_SUCCESS) {
                                thread_deallocate(touchThread);
                            }
                        }
                        finishUnitScalePolicy(true);
                        OSSafeReleaseNULL(displayTreeParent);
                        native_legacy_display_checkpoint();return;
                    }
                }
            }
        }
        native_legacy_stage=6;dline(31,"DISP FAIL");finishUnitScalePolicy(false);
        if(started)display->stop(nub);if(attached)display->detach(nub);
        if(dtAttached)nub->detachFromParent(displayTreeParent,gIODTPlane);
        if(nubStarted)nub->stop(parent);if(nubAttached)nub->detach(parent);
        OSSafeReleaseNULL(ranges);OSSafeReleaseNULL(memory);OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
    native_legacy_stage=7;gopPaint("FALLBACK", true);display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}

// Interactive USB diagnostic commands
void merlinx_usb_cmd_disp(void) {
    gInUsbCmd = 1;
    merlinxFixupMtkOvl(true);
    volatile uint8_t *ovl0 = gDispsysBase ? (gDispsysBase + kMtkOvl0Off) : nullptr;
    volatile uint8_t *ovl02l = gDispsysBase ? (gDispsysBase + kMtkOvl02LOff) : nullptr;
    merlinx_usb_log_line(
        "[DISP] gop_pa=0x%llx active_scanout_pa=0x%llx yoff=%d %ux%u retired=%u accepted=%u rejected=%u copy_n=%llu\n",
        (unsigned long long)native_legacy_gop_physical,
        (unsigned long long)gActiveScanoutPa,
        gMerlinxRowOffset,
        native_legacy_gop_width,
        native_legacy_gop_height,
        native_legacy_retired_frames,
        native_legacy_swap_accepted_count,
        native_legacy_swap_rejected_count,
        (unsigned long long)native_legacy_copy_n);
    if (ovl0 && ovl02l) {
        merlinx_usb_log_line(
            "[DISP] OVL0: SRC=0x%x EXT=0x%x L0=0x%08x(con=0x%x,off=0x%x) L1=0x%08x L2=0x%08x L3=0x%08x(con=0x%x,off=0x%x,sz=0x%x,p=0x%x) EL0=0x%08x\n",
            mmioRead32(ovl0, kOvlSrcCon),
            mmioRead32(ovl0, kOvlDatapathExtCon),
            mmioRead32(ovl0, kOvlL0Addr), mmioRead32(ovl0, kOvlL0Con), mmioRead32(ovl0, kOvlL0Offset),
            mmioRead32(ovl0, kOvlL1Addr),
            mmioRead32(ovl0, kOvlL2Addr),
            mmioRead32(ovl0, kOvlL3Addr), mmioRead32(ovl0, kOvlL3Con), mmioRead32(ovl0, kOvlL3Offset),
            mmioRead32(ovl0, kOvlL3SrcSize), mmioRead32(ovl0, kOvlL3Pitch),
            mmioRead32(ovl0, kOvlEL0Addr));
    }
    gInUsbCmd = 0;
}

void merlinx_usb_cmd_yoff(int32_t rows) {
    gInUsbCmd = 1;
    gMerlinxRowOffset = rows;
    merlinx_usb_log_line("[DISP] Set vertical scanout row offset yoff=%d rows (%lld bytes)\n",
        gMerlinxRowOffset, static_cast<long long>(gMerlinxRowOffset) * 4352LL);
    gInUsbCmd = 0;
}

void merlinx_usb_cmd_touch(void) {
    gInUsbCmd = 1;
    uint32_t started = 0, dispatched = 0, failed = 0;
    int32_t lastKr = 0;
    uint16_t lastX = 0, lastY = 0;
    uint8_t lastContacts = 0, lastFlags = 0;
    merlinx_hid_get_stats(&started, &dispatched, &failed, &lastKr, &lastX, &lastY, &lastContacts, &lastFlags);
    merlinx_usb_log_line(
        "[TOUCH] probe_rc=%d spi_xfers=%u spi_dma=%u spi_timeouts=%u rst_inj=%u irq_gpio1=%d rst_gpio92=%d\n",
        gFtsProbeResult, gSpiTransferCalls, gSpiDmaCalls, gSpiHwTimeouts, gSpiBootResetInjected,
        mtkGpioGetIn(kGpioTouchIrq), mtkGpioGetIn(kGpioTouchRst));
    for (unsigned i = 0; i < 4; ++i) {
        if (fts_touch_rows[i][0]) {
            merlinx_usb_log_line("[TOUCH] %s\n", fts_touch_rows[i]);
        }
    }
    merlinx_usb_log_line(
        "[TOUCH] hid_started=%u rpt_ok=%u rpt_fail=%u last_kr=0x%x contacts=%u flags=0x%02x last_xy=(%u,%u)\n",
        started, dispatched, failed, static_cast<unsigned>(lastKr),
        lastContacts, lastFlags, lastX, lastY);
    gInUsbCmd = 0;
}

void merlinx_usb_cmd_tap(uint32_t x, uint32_t y) {
    gInUsbCmd = 1;
    merlinx_usb_log_line("[TOUCH] Injecting tap (%u, %u)\n", x, y);
    merlinx_hid_inject_tap(static_cast<uint16_t>(x), static_cast<uint16_t>(y));
    gInUsbCmd = 0;
}

void merlinx_usb_cmd_swipe(uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2) {
    gInUsbCmd = 1;
    merlinx_usb_log_line("[TOUCH] Injecting swipe (%u,%u)->(%u,%u)\n", x1, y1, x2, y2);
    merlinx_hid_inject_swipe(
        static_cast<uint16_t>(x1), static_cast<uint16_t>(y1),
        static_cast<uint16_t>(x2), static_cast<uint16_t>(y2), 16);
    gInUsbCmd = 0;
}

void merlinx_usb_cmd_home(void) {
    gInUsbCmd = 1;
    merlinx_usb_log_line("[TOUCH] Injecting Home button + bottom-edge unlock swipe\n");
    __atomic_store_n(&gHidInputCommand, 1U, __ATOMIC_RELEASE);
    merlinx_hid_inject_swipe(540, 2336, 540, 1100, 16);
    gInUsbCmd = 0;
}

void merlinx_usb_cmd_cpufreq(void) {
    gInUsbCmd = 1;
    merlinxBoostCpuClocks(true);
    gInUsbCmd = 0;
}
}