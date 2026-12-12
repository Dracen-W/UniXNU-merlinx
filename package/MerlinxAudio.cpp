// SPDX-License-Identifier: BSD-2-Clause-Patent
// MT6768 AFE (0x11220000) + I2S3 + Cirrus Logic CS35L41 (SPI3 0x11013000)
// + ADDA (MT6358) kernel audio driver & IOUserClient for UniXNU merlinx.
#include "MerlinxAudio.h"
#include "MerlinxAudioABI.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void merlinx_usb_log_line(const char *fmt, ...) __attribute__((weak));
}

namespace {

/* Physical bases from merlinx.dts */
constexpr uint64_t kTopckgenPa       = 0x10000000ULL;
constexpr uint64_t kInfracfgPa       = 0x10001000ULL;
constexpr uint64_t kGpioPa           = 0x10005000ULL;
constexpr uint64_t kApmixedPa        = 0x1000C000ULL;
constexpr uint64_t kSpi3Pa           = 0x11013000ULL;
constexpr uint64_t kAfePa            = 0x11220000ULL;
constexpr uint64_t kMmioPageSize     = 0x1000ULL;

/* INFRA clock gate clear registers (clk-mt6768.c) */
constexpr uint32_t kInfraCg1Clr      = 0x008CU; /* IFR3: bit 25 = ifr_audio */
constexpr uint32_t kInfraCg2Clr      = 0x00A8U; /* IFR4: bit 4 = ifr_audio26m, bit 10 = ifr_spi3 */

/* APMIXED APLL1 registers (clk-mt6768.c) */
constexpr uint32_t kApll1Con0        = 0x0308U;
constexpr uint32_t kApll1Con1        = 0x030CU;
constexpr uint32_t kApll1Con2        = 0x0310U;
constexpr uint32_t kApll1Con4        = 0x0318U;

/* TOPCKGEN audio mux & I2S3 divider registers (clk-mt6768.c) */
constexpr uint32_t kClkCfgUpdate     = 0x0004U;
constexpr uint32_t kClkCfg3Set       = 0x0074U;
constexpr uint32_t kClkCfg3Clr       = 0x0078U;
constexpr uint32_t kClkCfg4Set       = 0x0084U;
constexpr uint32_t kClkCfg4Clr       = 0x0088U;
constexpr uint32_t kClkAudDiv0       = 0x0320U; /* bit 5 = apll12_div3 PDN, bit 11 = i2s3_m_sel */
constexpr uint32_t kClkAudDiv1       = 0x0324U; /* bits [31:24] = apll12_div3 */

/* MT6768 GPIO registers (0x10005000) */
constexpr uint32_t kGpioDirSetBase   = 0x0004U;
constexpr uint32_t kGpioDoutSetBase  = 0x0104U;
constexpr uint32_t kGpioDoutClrBase  = 0x0108U;
constexpr uint32_t kGpioModeBase     = 0x0300U;
constexpr uint32_t kGpioCs35l41Rst   = 79U;     /* merlin.dts: reset-gpio = <&pio 79 0> */

/* MT6768 AFE registers (mt6768-reg.h, base 0x11220000) */
constexpr uint32_t kAudioTopCon0     = 0x0000U;
constexpr uint32_t kAudioTopCon1     = 0x0004U;
constexpr uint32_t kAfeDacCon0       = 0x0010U;
constexpr uint32_t kAfeDacCon1       = 0x0014U;
constexpr uint32_t kAfeConn0         = 0x0020U;
constexpr uint32_t kAfeConn1         = 0x0024U;
constexpr uint32_t kAfeConn3         = 0x002CU;
constexpr uint32_t kAfeConn4         = 0x0030U;
constexpr uint32_t kAfeDl1Base       = 0x0040U;
constexpr uint32_t kAfeDl1Cur        = 0x0044U;
constexpr uint32_t kAfeDl1End        = 0x0048U;
constexpr uint32_t kAfeI2sCon3       = 0x004CU;
constexpr uint32_t kAfeAddaDlSrc2C0  = 0x0108U;
constexpr uint32_t kAfeAddaDlSrc2C1  = 0x010CU;
constexpr uint32_t kAfeAddaUlDlCon0  = 0x0124U;
constexpr uint32_t kAfeApll1TunerCfg = 0x03F0U;

/* MT6768 SPI3 controller registers (0x11013000) */
constexpr uint32_t kSpiCfg0          = 0x0000U;
constexpr uint32_t kSpiCfg1          = 0x0004U;
constexpr uint32_t kSpiTxData        = 0x0010U;
constexpr uint32_t kSpiRxData        = 0x0014U;
constexpr uint32_t kSpiCmd           = 0x0018U;
constexpr uint32_t kSpiStatus0       = 0x001CU;
constexpr uint32_t kSpiPadSel        = 0x0024U;
constexpr uint32_t kSpiCfg2          = 0x0028U;

/* CS35L41 SPI registers (cs35l41.h) */
constexpr uint32_t kCsDevid          = 0x00000000U;
constexpr uint32_t kCsRevid          = 0x00000004U;
constexpr uint32_t kCsTestKey        = 0x00000040U;
constexpr uint32_t kCsPwrCtrl1       = 0x00002014U;
constexpr uint32_t kCsPwrCtrl2       = 0x00002018U;
constexpr uint32_t kCsPupPatchReg    = 0x00002084U;
constexpr uint32_t kCsPllClkCtrl     = 0x00002C04U;
constexpr uint32_t kCsGlobalClkCtrl  = 0x00002C0CU;
constexpr uint32_t kCsBstPeakCur     = 0x00003808U;
constexpr uint32_t kCsBstCoeff       = 0x00003810U;
constexpr uint32_t kCsBstSlopeLbst   = 0x00003814U;
constexpr uint32_t kCsBstDcmCtrl     = 0x0000381CU;
constexpr uint32_t kCsVimonResync    = 0x00004100U;
constexpr uint32_t kCsErrata4310     = 0x00004310U;
constexpr uint32_t kCsVpvbstFsSel    = 0x00004400U;
constexpr uint32_t kCsSpEnables      = 0x00004800U;
constexpr uint32_t kCsSpFormat       = 0x00004808U;
constexpr uint32_t kCsSpRxSlot       = 0x00004820U;
constexpr uint32_t kCsSpRxWl         = 0x00004840U;
constexpr uint32_t kCsDacPcm1Src     = 0x00004C00U;
constexpr uint32_t kCsAmpDigVol      = 0x00006000U;
constexpr uint32_t kCsAmpGainCtrl    = 0x00006C04U;
constexpr uint32_t kCsIrq1Status1    = 0x00010010U;
constexpr uint32_t kCsIrq1Status3    = 0x00010018U;
constexpr uint32_t kCsIrq1Status4    = 0x0001001CU;
constexpr uint32_t kCsDsp1CcmCtrl    = 0x02BC1000U;

struct MmioRegion {
    IODeviceMemory *mem;
    IOMemoryMap *map;
    volatile uint8_t *base;
};

static bool mapMmio(uint64_t pa, uint64_t size, MmioRegion *out)
{
    if (out->base) {
        return true;
    }
    IODeviceMemory *mem = IODeviceMemory::withRange(
        static_cast<IOPhysicalAddress>(pa), static_cast<IOByteCount>(size));
    if (!mem) {
        return false;
    }
    IOMemoryMap *map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    if (!map || !map->getVirtualAddress()) {
        OSSafeReleaseNULL(map);
        mem->release();
        return false;
    }
    out->mem = mem;
    out->map = map;
    out->base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    return true;
}

static inline uint32_t rd32(volatile uint8_t *base, uint32_t off)
{
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dmb ld" ::: "memory");
    return v;
}

static inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
    __asm__ volatile("dmb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
}

static void gpioSetMode(volatile uint8_t *gpio, uint32_t pin, uint32_t mode)
{
    if (!gpio) {
        return;
    }
    uint32_t regOff = kGpioModeBase + (pin / 8U) * 0x10U;
    uint32_t shift = (pin % 8U) * 4U;
    uint32_t v = rd32(gpio, regOff);
    v = (v & ~(0x7U << shift)) | ((mode & 0x7U) << shift);
    wr32(gpio, regOff, v);
}

static void gpioSetOutput(volatile uint8_t *gpio, uint32_t pin, bool high)
{
    if (!gpio) {
        return;
    }
    uint32_t bank = (pin / 32U) * 0x10U;
    uint32_t bit = 1U << (pin % 32U);
    wr32(gpio, kGpioDirSetBase + bank, bit);
    wr32(gpio, (high ? kGpioDoutSetBase : kGpioDoutClrBase) + bank, bit);
}

/* Single <=32B full-duplex FIFO transaction on MT6768 SPI3 (mode 0, ~4 MHz). */
static bool spi3Xfer(volatile uint8_t *spi, const uint8_t *tx, uint8_t *rx, size_t len)
{
    if (!spi || len == 0 || len > 32U) {
        return false;
    }
    /* Reset controller */
    wr32(spi, kSpiCmd, (1U << 2));
    IODelay(2);
    wr32(spi, kSpiCmd, 0U);
    wr32(spi, kSpiPadSel, 0U);

    /* ~3.8 MHz SCLK (half-period 14 ticks @ ~109 MHz) */
    constexpr uint32_t kHalf = 14U;
    wr32(spi, kSpiCfg2, (kHalf & 0xFFFFU) | ((kHalf & 0xFFFFU) << 16));
    wr32(spi, kSpiCfg0, (2U & 0xFFFFU) | ((2U & 0xFFFFU) << 16));
    uint32_t cfg1 = ((static_cast<uint32_t>(len) - 1U) << 16) | (2U << 0);
    wr32(spi, kSpiCfg1, cfg1);

    size_t words = (len + 3U) / 4U;
    for (size_t w = 0; w < words; ++w) {
        uint32_t word = 0U;
        for (size_t b = 0; b < 4U; ++b) {
            size_t idx = w * 4U + b;
            if (tx && idx < len) {
                word |= static_cast<uint32_t>(tx[idx]) << (b * 8U);
            }
        }
        wr32(spi, kSpiTxData, word);
    }

    /* MSB first on TX and RX, SPI mode 0, ACT=1 */
    uint32_t cmd = (1U << 12) | (1U << 13) | (1U << 16) | (1U << 0);
    wr32(spi, kSpiCmd, cmd);

    bool done = false;
    for (unsigned poll = 0; poll < 5000U; ++poll) {
        if ((rd32(spi, kSpiStatus0) & 0x3U) != 0U) {
            done = true;
            break;
        }
        IODelay(1);
    }
    if (!done) {
        wr32(spi, kSpiCmd, (1U << 2));
        return false;
    }

    for (size_t w = 0; w < words; ++w) {
        uint32_t word = rd32(spi, kSpiRxData);
        if (rx) {
            for (size_t b = 0; b < 4U; ++b) {
                size_t idx = w * 4U + b;
                if (idx < len) {
                    rx[idx] = static_cast<uint8_t>((word >> (b * 8U)) & 0xFFU);
                }
            }
        }
    }
    return true;
}

/* CS35L41 SPI protocol: 32-bit BE addr (bit 31 = R/W), 16-bit zero pad, 32-bit BE val. */
static bool cs35l41Read(volatile uint8_t *spi, uint32_t reg, uint32_t *outVal)
{
    uint8_t tx[10] = {};
    uint8_t rx[10] = {};
    uint32_t addr = reg | 0x80000000U;
    tx[0] = static_cast<uint8_t>((addr >> 24) & 0xFFU);
    tx[1] = static_cast<uint8_t>((addr >> 16) & 0xFFU);
    tx[2] = static_cast<uint8_t>((addr >> 8) & 0xFFU);
    tx[3] = static_cast<uint8_t>(addr & 0xFFU);
    if (!spi3Xfer(spi, tx, rx, sizeof(tx))) {
        return false;
    }
    if (outVal) {
        *outVal = (static_cast<uint32_t>(rx[6]) << 24) |
                  (static_cast<uint32_t>(rx[7]) << 16) |
                  (static_cast<uint32_t>(rx[8]) << 8) |
                  static_cast<uint32_t>(rx[9]);
    }
    return true;
}

static bool cs35l41Write(volatile uint8_t *spi, uint32_t reg, uint32_t val)
{
    uint8_t tx[10] = {};
    uint32_t addr = reg & 0x7FFFFFFFU;
    tx[0] = static_cast<uint8_t>((addr >> 24) & 0xFFU);
    tx[1] = static_cast<uint8_t>((addr >> 16) & 0xFFU);
    tx[2] = static_cast<uint8_t>((addr >> 8) & 0xFFU);
    tx[3] = static_cast<uint8_t>(addr & 0xFFU);
    tx[6] = static_cast<uint8_t>((val >> 24) & 0xFFU);
    tx[7] = static_cast<uint8_t>((val >> 16) & 0xFFU);
    tx[8] = static_cast<uint8_t>((val >> 8) & 0xFFU);
    tx[9] = static_cast<uint8_t>(val & 0xFFU);
    return spi3Xfer(spi, tx, nullptr, sizeof(tx));
}

} /* anonymous namespace */

class MerlinxAudioUserClient;

class MerlinxAudioService : public IOService {
    OSDeclareDefaultStructors(MerlinxAudioService)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;

    IOBufferMemoryDescriptor *shmDescriptor() const { return shmDesc_; }

    IOReturn handleStart(uint32_t sampleRate, uint32_t routeMask);
    IOReturn handleStop();
    IOReturn handleSetVolume(uint32_t volumeQ16, uint32_t muted);
    IOReturn handleGetPosition(uint64_t *outFrames, uint64_t *outHostTime,
                               uint64_t *outRunning, uint64_t *outFlags);

private:
    bool initHardwareOnce();
    void enableAudioClocks();
    bool probeAndInitCs35l41();
    void updateCs35l41Volume(uint32_t volumeQ16, uint32_t muted);
    void startAfeDl1();
    void stopAfeDl1();

    IOLock *lock_ = nullptr;
    IOBufferMemoryDescriptor *shmDesc_ = nullptr;
    IOMemoryMap *shmKernelMap_ = nullptr;
    MerlinxAudioSharedHeader *hdr_ = nullptr;
    uint32_t ringPa_ = 0U;

    MmioRegion topckgen_ = {};
    MmioRegion infracfg_ = {};
    MmioRegion gpio_ = {};
    MmioRegion apmixed_ = {};
    MmioRegion spi3_ = {};
    MmioRegion afe_ = {};

    bool hwDisabled_ = false;
    bool hwInited_ = false;
    bool cs35l41Present_ = false;
    bool running_ = false;
    uint32_t lastCurOff_ = 0U;
    uint64_t totalFrames_ = 0ULL;
};

class MerlinxAudioUserClient : public IOUserClient {
    OSDeclareDefaultStructors(MerlinxAudioUserClient)

public:
    bool start(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override;

private:
    MerlinxAudioService *owner_ = nullptr;
};

OSDefineMetaClassAndStructors(MerlinxAudioService, IOService)
OSDefineMetaClassAndStructors(MerlinxAudioUserClient, IOUserClient)

bool MerlinxAudioService::start(IOService *provider)
{
    if (!IOService::start(provider)) {
        return false;
    }
    lock_ = IOLockAlloc();
    if (!lock_) {
        return false;
    }

    uint32_t audioArg = 1U;
    PE_parse_boot_argn("merlinx-audio", &audioArg, sizeof(audioArg));
    hwDisabled_ = (audioArg == 0U);

    shmDesc_ = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
        MERLINX_AUDIO_SHM_TOTAL_BYTES,
        0x00000000FFFFF000ULL);
    if (!shmDesc_) {
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line("[AUDIO] failed to allocate 64KB DMA shared buffer\n");
        }
        return false;
    }
    if (shmDesc_->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        OSSafeReleaseNULL(shmDesc_);
        return false;
    }
    shmKernelMap_ = shmDesc_->map(kIOMapAnywhere | kIOMapInhibitCache);
    if (!shmKernelMap_ || !shmKernelMap_->getVirtualAddress()) {
        OSSafeReleaseNULL(shmKernelMap_);
        shmDesc_->complete(kIODirectionInOut);
        OSSafeReleaseNULL(shmDesc_);
        return false;
    }

    uint8_t *base = reinterpret_cast<uint8_t *>(shmKernelMap_->getVirtualAddress());
    memset(base, 0, MERLINX_AUDIO_SHM_TOTAL_BYTES);

    IOPhysicalAddress basePa = shmDesc_->getPhysicalAddress();
    ringPa_ = static_cast<uint32_t>(basePa + MERLINX_AUDIO_RING_OFFSET);

    hdr_ = reinterpret_cast<MerlinxAudioSharedHeader *>(base);
    hdr_->magic = MERLINX_AUDIO_SHM_MAGIC;
    hdr_->version = MERLINX_AUDIO_SHM_VERSION;
    hdr_->sample_rate = MERLINX_AUDIO_SAMPLE_RATE;
    hdr_->channels = MERLINX_AUDIO_CHANNELS;
    hdr_->ring_offset = MERLINX_AUDIO_RING_OFFSET;
    hdr_->ring_frames = MERLINX_AUDIO_RING_FRAMES;
    hdr_->ring_bytes = MERLINX_AUDIO_RING_BYTES;
    hdr_->volume_q16 = 49152U; /* 75% initial volume */
    hdr_->muted = 0U;
    hdr_->route_mask = MERLINX_AUDIO_ROUTE_SPEAKER | MERLINX_AUDIO_ROUTE_HEADPHONE;
    hdr_->afe_dl1_base = ringPa_;
    if (hwDisabled_) {
        hdr_->hw_flags = MERLINX_AUDIO_HW_DISABLED;
    }

    setName(MERLINX_AUDIO_SERVICE_NAME);
    setProperty("NativeSandboxGrantProcess", "mediaserverd,coreaudiod,audiomxd");
    setProperty("IOUserClientClass", "MerlinxAudioUserClient");
    registerService(kIOServiceAsynchronous);

    if (merlinx_usb_log_line) {
        merlinx_usb_log_line("[AUDIO] published %s ring_pa=0x%08x hw_en=%u\n",
                             MERLINX_AUDIO_SERVICE_NAME, ringPa_, hwDisabled_ ? 0U : 1U);
    }
    return true;
}

void MerlinxAudioService::stop(IOService *provider)
{
    handleStop();
    IOService::stop(provider);
}

IOReturn MerlinxAudioService::newUserClient(task_t owningTask, void *securityID,
                                            UInt32 type, OSDictionary *properties,
                                            IOUserClient **handler)
{
    if (handler) {
        *handler = nullptr;
    }
    MerlinxAudioUserClient *client = new MerlinxAudioUserClient;
    if (!client) {
        return kIOReturnNoMemory;
    }
    if (!client->initWithTask(owningTask, securityID, type, properties)) {
        client->release();
        return kIOReturnNoMemory;
    }
    if (!client->attach(this) || !client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    if (handler) {
        *handler = client;
    }
    if (merlinx_usb_log_line) {
        merlinx_usb_log_line("[AUDIO] client open type=%u\n", static_cast<unsigned>(type));
    }
    return kIOReturnSuccess;
}

void MerlinxAudioService::enableAudioClocks()
{
    /* Un-gate INFRA audio AXI (bit 25), audio 26M (bit 4), and SPI3 (bit 10) */
    wr32(infracfg_.base, kInfraCg1Clr, (1U << 25));
    wr32(infracfg_.base, kInfraCg2Clr, (1U << 4) | (1U << 10));

    /* Power on APMIXED APLL1 (196.608 MHz default reset PCW for 48 kHz family) */
    uint32_t con0 = rd32(apmixed_.base, kApll1Con0);
    if ((con0 & 1U) == 0U) {
        uint32_t con4 = rd32(apmixed_.base, kApll1Con4);
        wr32(apmixed_.base, kApll1Con4, con4 | 1U); /* PWR_ON */
        IODelay(30);
        wr32(apmixed_.base, kApll1Con4, (con4 | 1U) & ~(1U << 1)); /* ISO_EN=0 */
        IODelay(10);
        /* Set 196.608 MHz if CON2 is zero: VCO=786.432MHz (POSDIV=2 -> /4), PCW=30.2473846 */
        if (rd32(apmixed_.base, kApll1Con2) == 0U) {
            wr32(apmixed_.base, kApll1Con1, (2U << 24));
            wr32(apmixed_.base, kApll1Con2, 0x3C7EA932U);
        }
        wr32(apmixed_.base, kApll1Con0, con0 | 1U); /* PLL_EN */
        IODelay(60);
    }

    /* TOPCKGEN: audio_sel = syspll3_d4 (1), aud_intbus = syspll1_d4 (1),
     * aud_1 = apll1_ck (1), aud_engen1 = apll1_d8 (3 -> 24.576 MHz). */
    wr32(topckgen_.base, kClkCfg3Clr, (1U << 31) | (3U << 24));
    wr32(topckgen_.base, kClkCfg3Set, (1U << 24));
    wr32(topckgen_.base, kClkCfg4Clr,
         (1U << 7) | (3U << 0) | (1U << 15) | (1U << 8) | (1U << 23) | (3U << 16));
    wr32(topckgen_.base, kClkCfg4Set, (1U << 0) | (1U << 8) | (3U << 16));
    wr32(topckgen_.base, kClkCfgUpdate, (1U << 15) | (1U << 16) | (1U << 17) | (1U << 18));

    /* I2S3 MCLK = APLL1 / 16 = 12.288 MHz */
    uint32_t div0 = rd32(topckgen_.base, kClkAudDiv0);
    div0 &= ~((1U << 5) | (1U << 11)); /* un-gate apll12_div3, select apll1_ck */
    wr32(topckgen_.base, kClkAudDiv0, div0);
    uint32_t div1 = rd32(topckgen_.base, kClkAudDiv1);
    div1 = (div1 & 0x00FFFFFFU) | (15U << 24);
    wr32(topckgen_.base, kClkAudDiv1, div1);

    /* Pinmux: I2S3 (GPIO 36,37,38 -> mode 2), ADDA MOSI (GPIO 136..139 -> mode 1) */
    gpioSetMode(gpio_.base, 36U, 2U);
    gpioSetMode(gpio_.base, 37U, 2U);
    gpioSetMode(gpio_.base, 38U, 2U);
    gpioSetMode(gpio_.base, 136U, 1U);
    gpioSetMode(gpio_.base, 137U, 1U);
    gpioSetMode(gpio_.base, 138U, 1U);
    gpioSetMode(gpio_.base, 139U, 1U);
}

bool MerlinxAudioService::probeAndInitCs35l41()
{
    /* Pulse CS35L41 reset GPIO 79 (active low) */
    gpioSetMode(gpio_.base, kGpioCs35l41Rst, 0U);
    gpioSetOutput(gpio_.base, kGpioCs35l41Rst, false);
    IOSleep(2);
    gpioSetOutput(gpio_.base, kGpioCs35l41Rst, true);
    IOSleep(5);

    /* Wait for OTP_BOOT_DONE (IRQ1_STATUS4 bit 1) after reset release */
    uint32_t irq4 = 0U;
    for (unsigned i = 0; i < 20U; ++i) {
        if (cs35l41Read(spi3_.base, kCsIrq1Status4, &irq4) && (irq4 & 0x2U) != 0U) {
            break;
        }
        IOSleep(1);
    }

    uint32_t devid = 0U;
    uint32_t revid = 0U;
    if (!cs35l41Read(spi3_.base, kCsDevid, &devid)) {
        return false;
    }
    cs35l41Read(spi3_.base, kCsRevid, &revid);
    if (hdr_) {
        hdr_->cs35l41_devid = devid;
        hdr_->cs35l41_revid = revid;
    }
    if (merlinx_usb_log_line) {
        merlinx_usb_log_line("[AUDIO] CS35L41 probe devid=0x%08x revid=0x%08x irq4=0x%x\n",
                             devid, revid, irq4);
    }
    if ((devid & 0x000FFFFFU) != 0x00035A40U) {
        return false;
    }

    /* Rev B2 errata sequence + halt unused Halo DSP core */
    cs35l41Write(spi3_.base, kCsTestKey, 0x00000055U);
    cs35l41Write(spi3_.base, kCsTestKey, 0x000000AAU);
    cs35l41Write(spi3_.base, kCsVimonResync, 0x00000000U);
    cs35l41Write(spi3_.base, kCsErrata4310, 0x00000000U);
    cs35l41Write(spi3_.base, kCsVpvbstFsSel, 0x00000000U);
    cs35l41Write(spi3_.base, kCsBstDcmCtrl, 0x00000051U);
    cs35l41Write(spi3_.base, kCsDsp1CcmCtrl, 0x00000000U);
    cs35l41Write(spi3_.base, kCsTestKey, 0x000000CCU);
    cs35l41Write(spi3_.base, kCsTestKey, 0x00000033U);

    /* Internal boost config from merlinx.dts (1000 nH, 15 uF, 4500 mA -> 0x4A) */
    cs35l41Write(spi3_.base, kCsBstCoeff, 0x00002424U);
    cs35l41Write(spi3_.base, kCsBstSlopeLbst, 0x00007500U);
    cs35l41Write(spi3_.base, kCsBstPeakCur, 0x0000004AU);

    /* Global sample rate = 48 kHz (CS35L41_GLOBAL_FS = 0x03) */
    cs35l41Write(spi3_.base, kCsGlobalClkCtrl, 0x03U);

    /* ASP I2S slave, 16-bit slot & word length, RX1=slot0, RX2=slot1 */
    cs35l41Write(spi3_.base, kCsSpFormat, (16U << 24) | (16U << 16) | (2U << 8));
    cs35l41Write(spi3_.base, kCsSpRxWl, 16U);
    cs35l41Write(spi3_.base, kCsSpRxSlot, (1U << 8) | 0U);
    cs35l41Write(spi3_.base, kCsSpEnables, (1U << 16) | (1U << 17));

    /* Direct ASP -> DAC playback (no Halo DSP firmware required) */
    cs35l41Write(spi3_.base, kCsDacPcm1Src, 0x08U);
    cs35l41Write(spi3_.base, kCsAmpGainCtrl, (0x10U << 5));
    cs35l41Write(spi3_.base, kCsAmpDigVol, 0x0000U);

    /* Enable Boost (BST_EN=2 << 4) + AMP_EN (bit 0) */
    cs35l41Write(spi3_.base, kCsPwrCtrl2, (2U << 4) | 1U);
    return true;
}

void MerlinxAudioService::updateCs35l41Volume(uint32_t volumeQ16, uint32_t muted)
{
    if (!cs35l41Present_ || !spi3_.base) {
        return;
    }
    if (muted || volumeQ16 == 0U) {
        cs35l41Write(spi3_.base, kCsAmpDigVol, (0x400U << 3)); /* mute */
        return;
    }
    /* Map 0..65536 linearly to -48 dB .. 0 dB (0.125 dB/step -> -384..0 signed 11-bit) */
    uint32_t attenSteps = ((65536U - (volumeQ16 > 65536U ? 65536U : volumeQ16)) * 384U) / 65536U;
    uint32_t pcmVol = (0U - attenSteps) & 0x7FFU;
    cs35l41Write(spi3_.base, kCsAmpDigVol, (pcmVol << 3));
}

bool MerlinxAudioService::initHardwareOnce()
{
    if (hwInited_) {
        return true;
    }
    if (hwDisabled_) {
        return false;
    }
    if (!mapMmio(kTopckgenPa, kMmioPageSize, &topckgen_) ||
        !mapMmio(kInfracfgPa, kMmioPageSize, &infracfg_) ||
        !mapMmio(kGpioPa, kMmioPageSize, &gpio_) ||
        !mapMmio(kApmixedPa, kMmioPageSize, &apmixed_) ||
        !mapMmio(kSpi3Pa, kMmioPageSize, &spi3_) ||
        !mapMmio(kAfePa, kMmioPageSize, &afe_)) {
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line("[AUDIO] MMIO mapping failed\n");
        }
        return false;
    }

    enableAudioClocks();
    cs35l41Present_ = probeAndInitCs35l41();
    if (hdr_ && cs35l41Present_) {
        hdr_->hw_flags |= MERLINX_AUDIO_HW_CS35L41_OK;
    }
    hwInited_ = true;
    return true;
}

void MerlinxAudioService::startAfeDl1()
{
    /* Clear AFE clock gates (AUDIO_TOP_CON0: AFE/22M/24M/TUNER/DAC/PREDIS/TML; CON1: I2S3_BCLK) */
    uint32_t top0 = rd32(afe_.base, kAudioTopCon0);
    top0 &= ~((1U << 2) | (1U << 8) | (1U << 9) | (1U << 19) | (1U << 25) | (1U << 26) | (1U << 27));
    wr32(afe_.base, kAudioTopCon0, top0);

    uint32_t top1 = rd32(afe_.base, kAudioTopCon1);
    /* Clear PDN for I2S1/2/3/4 BCLK (AFE_I2S_CON3 uses bit 7 = I2S4_BCLK!) */
    top1 &= ~(0xFU << 4);
    wr32(afe_.base, kAudioTopCon1, top1);

    /* Enable APLL1 tuner for low-jitter HD I2S3 mode (mt8183/mt6768 AFE) */
    wr32(afe_.base, kAfeApll1TunerCfg, 0x00000832U);
    wr32(afe_.base, kAfeApll1TunerCfg, 0x00000833U);

    /* Configure DL1 DMA ring (48 kHz, stereo 16-bit) */
    wr32(afe_.base, kAfeDl1Base, ringPa_);
    wr32(afe_.base, kAfeDl1End, ringPa_ + MERLINX_AUDIO_RING_BYTES - 1U);

    uint32_t dac1 = rd32(afe_.base, kAfeDacCon1);
    dac1 = (dac1 & ~((0xFU << 0) | (1U << 21))) | (10U << 0); /* 10 = 48 kHz, bit 21 = 0 (stereo) */
    wr32(afe_.base, kAfeDacCon1, dac1);

    /* Interconnect: DL1_CH1/CH2 (I05/I06) -> O00/O01 (I2S3) and O03/O04 (ADDA) */
    wr32(afe_.base, kAfeConn0, rd32(afe_.base, kAfeConn0) | (1U << 5));
    wr32(afe_.base, kAfeConn1, rd32(afe_.base, kAfeConn1) | (1U << 6));
    wr32(afe_.base, kAfeConn3, rd32(afe_.base, kAfeConn3) | (1U << 5));
    wr32(afe_.base, kAfeConn4, rd32(afe_.base, kAfeConn4) | (1U << 6));

    /* I2S3 master output: start in standard AFE clock mode (HD_EN=0, 48 kHz, 16-bit I2S) */
    uint32_t i2s3 = (0U << 12) | (10U << 8) | (1U << 3) | (0U << 1) | 1U;
    wr32(afe_.base, kAfeI2sCon3, i2s3);

    /* ADDA DL SRC2 (48 kHz) */
    wr32(afe_.base, kAfeAddaDlSrc2C1, 0xF74F0000U);
    wr32(afe_.base, kAfeAddaDlSrc2C0, (8U << 28) | (3U << 11) | (1U << 1) | 1U);
    wr32(afe_.base, kAfeAddaUlDlCon0, rd32(afe_.base, kAfeAddaUlDlCon0) | 1U);

    /* Enable AFE + DL1 */
    uint32_t dac0 = rd32(afe_.base, kAfeDacCon0);
    wr32(afe_.base, kAfeDacCon0, dac0 | (1U << 1) | 1U);

    /* Power up CS35L41 PLL + Global Enable AFTER I2S3 BCK/LRCK are running.
     * Probe standard AFE clock vs HD APLL1 and 1.536M/3.072M SCLK vs 48k LRCLK
     * until CS35L41 asserts PUP_DONE (IRQ1_STATUS1 bit 24) + PLL_LOCK (IRQ1_STATUS3 bit 1). */
    if (cs35l41Present_) {
        struct PllTry {
            uint32_t i2s3Val;
            uint32_t spFmt;
            uint32_t refFreq;
            uint32_t clkSel;
        };
        static const PllTry kTries[] = {
            /* 0: Normal AFE clk, 16-bit (32*fs=1.536MHz SCLK) */
            { (0U << 12) | (10U << 8) | (1U << 3) | (0U << 1) | 1U, (16U << 24) | (16U << 16) | (2U << 8), 0x1BU, 0U },
            /* 1: Normal AFE clk, 32-bit slot (64*fs=3.072MHz SCLK) */
            { (0U << 12) | (10U << 8) | (1U << 3) | (1U << 1) | 1U, (32U << 24) | (32U << 16) | (2U << 8), 0x21U, 0U },
            /* 2: Normal AFE clk, lock PLL directly to LRCLK = 48 kHz */
            { (0U << 12) | (10U << 8) | (1U << 3) | (0U << 1) | 1U, (16U << 24) | (16U << 16) | (2U << 8), 0x09U, 1U },
            /* 3: HD APLL1 clk, 32-bit slot (64*fs=3.072MHz SCLK) */
            { (1U << 12) | (10U << 8) | (1U << 3) | (1U << 1) | 1U, (32U << 24) | (32U << 16) | (2U << 8), 0x21U, 0U },
        };
        uint32_t irq1 = 0U;
        uint32_t irq3 = 0U;
        unsigned wonTry = 99U;
        for (unsigned t = 0; t < sizeof(kTries) / sizeof(kTries[0]); ++t) {
            cs35l41Write(spi3_.base, kCsPwrCtrl1, 0U);
            wr32(afe_.base, kAfeI2sCon3, kTries[t].i2s3Val & ~1U);
            IODelay(50);
            wr32(afe_.base, kAfeI2sCon3, kTries[t].i2s3Val);
            IOSleep(2);

            cs35l41Write(spi3_.base, kCsSpFormat, kTries[t].spFmt);
            uint32_t basePll = (kTries[t].refFreq << 5) | (kTries[t].clkSel & 0x7U);
            cs35l41Write(spi3_.base, kCsPllClkCtrl, (1U << 11) | basePll);
            cs35l41Write(spi3_.base, kCsPllClkCtrl, basePll);
            cs35l41Write(spi3_.base, kCsPllClkCtrl, basePll | (1U << 4));

            cs35l41Write(spi3_.base, kCsIrq1Status1, 0x03000000U);
            cs35l41Write(spi3_.base, kCsIrq1Status3, 0x00000002U);

            cs35l41Write(spi3_.base, kCsTestKey, 0x00000055U);
            cs35l41Write(spi3_.base, kCsTestKey, 0x000000AAU);
            cs35l41Write(spi3_.base, kCsPupPatchReg, 0x002F1AA0U);
            cs35l41Write(spi3_.base, kCsTestKey, 0x000000CCU);
            cs35l41Write(spi3_.base, kCsTestKey, 0x00000033U);

            cs35l41Write(spi3_.base, kCsPwrCtrl1, 1U); /* GLOBAL_EN = 1 */
            irq1 = 0U;
            irq3 = 0U;
            for (unsigned i = 0; i < 15U; ++i) {
                cs35l41Read(spi3_.base, kCsIrq1Status1, &irq1);
                cs35l41Read(spi3_.base, kCsIrq1Status3, &irq3);
                if ((irq1 & 0x01000000U) != 0U) {
                    wonTry = t;
                    break;
                }
                IOSleep(1);
            }
            if (wonTry != 99U) {
                cs35l41Write(spi3_.base, kCsIrq1Status1, 0x01000000U);
                break;
            }
        }
        updateCs35l41Volume(hdr_ ? hdr_->volume_q16 : 49152U, hdr_ ? hdr_->muted : 0U);

        uint32_t pwr1 = 0U, pwr2 = 0U, pll = 0U, vol = 0U;
        cs35l41Read(spi3_.base, kCsPwrCtrl1, &pwr1);
        cs35l41Read(spi3_.base, kCsPwrCtrl2, &pwr2);
        cs35l41Read(spi3_.base, kCsPllClkCtrl, &pll);
        cs35l41Read(spi3_.base, kCsAmpDigVol, &vol);
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line(
                "[AUDIO] CS35L41 st try=%u pwr1=0x%x pwr2=0x%x pll=0x%x irq1=0x%x irq3=0x%x vol=0x%x i2s3=0x%x gpio36=0x%x\n",
                wonTry, pwr1, pwr2, pll, irq1, irq3, vol,
                rd32(afe_.base, kAfeI2sCon3),
                gpio_.base ? rd32(gpio_.base, kGpioModeBase + 4U * 0x10U) : 0U);
        }
    }

    if (hdr_) {
        hdr_->hw_flags |= MERLINX_AUDIO_HW_AFE_ACTIVE;
    }
}

void MerlinxAudioService::stopAfeDl1()
{
    if (!hwInited_) {
        return;
    }
    if (cs35l41Present_ && spi3_.base) {
        cs35l41Write(spi3_.base, kCsPwrCtrl1, 0U); /* GLOBAL_EN = 0 */
        cs35l41Write(spi3_.base, kCsTestKey, 0x00000055U);
        cs35l41Write(spi3_.base, kCsTestKey, 0x000000AAU);
        cs35l41Write(spi3_.base, kCsPupPatchReg, 0x002F1AA3U);
        cs35l41Write(spi3_.base, kCsTestKey, 0x000000CCU);
        cs35l41Write(spi3_.base, kCsTestKey, 0x00000033U);
    }
    if (afe_.base) {
        wr32(afe_.base, kAfeDacCon0, rd32(afe_.base, kAfeDacCon0) & ~((1U << 1) | 1U));
        wr32(afe_.base, kAfeI2sCon3, rd32(afe_.base, kAfeI2sCon3) & ~1U);
    }
    if (hdr_) {
        hdr_->hw_flags &= ~MERLINX_AUDIO_HW_AFE_ACTIVE;
    }
}

IOReturn MerlinxAudioService::handleStart(uint32_t sampleRate, uint32_t routeMask)
{
    IOLockLock(lock_);
    if (!running_) {
        if (hdr_) {
            uint8_t *ring = reinterpret_cast<uint8_t *>(hdr_) + MERLINX_AUDIO_RING_OFFSET;
            memset(ring, 0, MERLINX_AUDIO_RING_BYTES);
            hdr_->sample_rate = (sampleRate != 0U) ? sampleRate : MERLINX_AUDIO_SAMPLE_RATE;
            hdr_->route_mask = routeMask;
            hdr_->hw_frame_pos = 0ULL;
            hdr_->start_host_time = mach_absolute_time();
            hdr_->last_host_time = hdr_->start_host_time;
        }
        lastCurOff_ = 0U;
        totalFrames_ = 0ULL;

        if (!hwDisabled_ && initHardwareOnce()) {
            startAfeDl1();
        }
        running_ = true;
        if (hdr_) {
            hdr_->running = 1U;
            if (afe_.base) {
                IODelay(500);
                hdr_->afe_dl1_cur = rd32(afe_.base, kAfeDl1Cur);
            }
        }
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line("[AUDIO] Start rate=%u route=0x%x flags=0x%x dl1=0x%08x->0x%08x\n",
                                 hdr_ ? hdr_->sample_rate : 48000U,
                                 routeMask,
                                 hdr_ ? hdr_->hw_flags : 0U,
                                 ringPa_,
                                 hdr_ ? hdr_->afe_dl1_cur : 0U);
        }
    }
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

IOReturn MerlinxAudioService::handleStop()
{
    IOLockLock(lock_);
    if (running_) {
        uint32_t dl1Cur = afe_.base ? rd32(afe_.base, kAfeDl1Cur) : 0U;
        uint32_t dl1Delta = (dl1Cur >= ringPa_) ? (dl1Cur - ringPa_) : 0U;
        uint32_t peak = 0U;
        uint64_t wrFrames = 0ULL;
        if (hdr_) {
            wrFrames = hdr_->write_frame_pos;
            const int16_t *pcm = reinterpret_cast<const int16_t *>(
                reinterpret_cast<const uint8_t *>(hdr_) + MERLINX_AUDIO_RING_OFFSET);
            const uint32_t samples = MERLINX_AUDIO_RING_FRAMES * MERLINX_AUDIO_CHANNELS;
            for (uint32_t i = 0; i < samples; ++i) {
                int32_t v = pcm[i];
                uint32_t av = static_cast<uint32_t>(v < 0 ? -v : v);
                if (av > peak) peak = av;
            }
        }
        stopAfeDl1();
        running_ = false;
        if (hdr_) {
            hdr_->running = 0U;
        }
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line("[AUDIO] Stop dl1=0x%08x(+%u) wr=%llu peak=%u\n",
                                 dl1Cur, dl1Delta,
                                 static_cast<unsigned long long>(wrFrames), peak);
        }
    }
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

IOReturn MerlinxAudioService::handleSetVolume(uint32_t volumeQ16, uint32_t muted)
{
    IOLockLock(lock_);
    uint32_t clampedVol = (volumeQ16 > 65536U) ? 65536U : volumeQ16;
    uint32_t clampedMute = muted ? 1U : 0U;
    bool changed = true;
    if (hdr_) {
        changed = (hdr_->volume_q16 != clampedVol || hdr_->muted != clampedMute);
        hdr_->volume_q16 = clampedVol;
        hdr_->muted = clampedMute;
    }
    if (running_ && cs35l41Present_) {
        updateCs35l41Volume(clampedVol, clampedMute);
    }
    if (changed && merlinx_usb_log_line) {
        merlinx_usb_log_line("[AUDIO] vol=%u mute=%u\n", clampedVol, clampedMute);
    }
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

IOReturn MerlinxAudioService::handleGetPosition(uint64_t *outFrames, uint64_t *outHostTime,
                                                uint64_t *outRunning, uint64_t *outFlags)
{
    IOLockLock(lock_);
    uint64_t now = mach_absolute_time();
    if (running_ && hwInited_ && afe_.base) {
        uint32_t cur = rd32(afe_.base, kAfeDl1Cur);
        if (hdr_) {
            hdr_->afe_dl1_cur = cur;
        }
        if (cur >= ringPa_ && cur < ringPa_ + MERLINX_AUDIO_RING_BYTES) {
            uint32_t off = (cur - ringPa_) & ~3U;
            uint32_t deltaBytes = (off >= lastCurOff_)
                ? (off - lastCurOff_)
                : (MERLINX_AUDIO_RING_BYTES - lastCurOff_ + off);
            totalFrames_ += static_cast<uint64_t>(deltaBytes / MERLINX_AUDIO_BYTES_PER_FRAME);
            lastCurOff_ = off;
        }
    }
    if (hdr_) {
        hdr_->hw_frame_pos = totalFrames_;
        hdr_->last_host_time = now;
    }
    if (outFrames) {
        *outFrames = totalFrames_;
    }
    if (outHostTime) {
        *outHostTime = now;
    }
    if (outRunning) {
        *outRunning = running_ ? 1ULL : 0ULL;
    }
    if (outFlags) {
        *outFlags = hdr_ ? static_cast<uint64_t>(hdr_->hw_flags) : 0ULL;
    }
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

bool MerlinxAudioUserClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider)) {
        return false;
    }
    owner_ = OSDynamicCast(MerlinxAudioService, provider);
    return owner_ != nullptr;
}

IOReturn MerlinxAudioUserClient::clientClose()
{
    if (merlinx_usb_log_line) {
        merlinx_usb_log_line("[AUDIO] client close\n");
    }
    if (owner_) {
        owner_->handleStop();
    }
    terminate();
    return kIOReturnSuccess;
}

IOReturn MerlinxAudioUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                     IOMemoryDescriptor **memory)
{
    if (type != 0U || !owner_ || !owner_->shmDescriptor() || !memory) {
        return kIOReturnUnsupported;
    }
    IOBufferMemoryDescriptor *desc = owner_->shmDescriptor();
    desc->retain();
    *memory = desc;
    if (options) {
        *options = kIOMapInhibitCache;
    }
    if (merlinx_usb_log_line) {
        merlinx_usb_log_line("[AUDIO] client mmap type=%u\n", static_cast<unsigned>(type));
    }
    return kIOReturnSuccess;
}

IOReturn MerlinxAudioUserClient::externalMethod(uint32_t selector,
                                                IOExternalMethodArguments *args,
                                                IOExternalMethodDispatch *,
                                                OSObject *,
                                                void *)
{
    if (!owner_ || !args) {
        return kIOReturnNotReady;
    }
    switch (selector) {
    case MERLINX_AUDIO_SEL_START: {
        uint32_t rate = (args->scalarInputCount >= 1U)
            ? static_cast<uint32_t>(args->scalarInput[0]) : MERLINX_AUDIO_SAMPLE_RATE;
        uint32_t route = (args->scalarInputCount >= 2U)
            ? static_cast<uint32_t>(args->scalarInput[1])
            : (MERLINX_AUDIO_ROUTE_SPEAKER | MERLINX_AUDIO_ROUTE_HEADPHONE);
        return owner_->handleStart(rate, route);
    }
    case MERLINX_AUDIO_SEL_STOP:
        return owner_->handleStop();
    case MERLINX_AUDIO_SEL_SET_VOLUME: {
        uint32_t vol = (args->scalarInputCount >= 1U)
            ? static_cast<uint32_t>(args->scalarInput[0]) : 49152U;
        uint32_t muted = (args->scalarInputCount >= 2U)
            ? static_cast<uint32_t>(args->scalarInput[1]) : 0U;
        return owner_->handleSetVolume(vol, muted);
    }
    case MERLINX_AUDIO_SEL_GET_POSITION: {
        uint64_t frames = 0ULL, hostTime = 0ULL, running = 0ULL, flags = 0ULL;
        IOReturn kr = owner_->handleGetPosition(&frames, &hostTime, &running, &flags);
        if (kr == kIOReturnSuccess && args->scalarOutput) {
            if (args->scalarOutputCount >= 1U) args->scalarOutput[0] = frames;
            if (args->scalarOutputCount >= 2U) args->scalarOutput[1] = hostTime;
            if (args->scalarOutputCount >= 3U) args->scalarOutput[2] = running;
            if (args->scalarOutputCount >= 4U) args->scalarOutput[3] = flags;
        }
        return kr;
    }
    case MERLINX_AUDIO_SEL_LOG_UNKNOWN: {
        uint32_t obj = (args->scalarInputCount >= 1U) ? static_cast<uint32_t>(args->scalarInput[0]) : 0U;
        uint32_t sel = (args->scalarInputCount >= 2U) ? static_cast<uint32_t>(args->scalarInput[1]) : 0U;
        uint32_t sc  = (args->scalarInputCount >= 3U) ? static_cast<uint32_t>(args->scalarInput[2]) : 0U;
        uint32_t op  = (args->scalarInputCount >= 4U) ? static_cast<uint32_t>(args->scalarInput[3]) : 0U;
        if (merlinx_usb_log_line) {
            char c0 = static_cast<char>((sel >> 24) & 0xFFU);
            char c1 = static_cast<char>((sel >> 16) & 0xFFU);
            char c2 = static_cast<char>((sel >> 8) & 0xFFU);
            char c3 = static_cast<char>(sel & 0xFFU);
            if (c0 < 32 || c0 > 126) c0 = '.';
            if (c1 < 32 || c1 > 126) c1 = '.';
            if (c2 < 32 || c2 > 126) c2 = '.';
            if (c3 < 32 || c3 > 126) c3 = '.';
            merlinx_usb_log_line("[AUDIO] unk op=%u obj=%u sel='%c%c%c%c'(0x%08x) sc=0x%08x\n",
                                 op, obj, c0, c1, c2, c3, sel, sc);
        }
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnUnsupported;
    }
}

static MerlinxAudioService *gAudioService = nullptr;

extern "C" void merlinx_audio_start(void)
{
    if (gAudioService) {
        return;
    }
    IOService *parent = IOService::getResourceService();
    if (!parent) {
        return;
    }
    MerlinxAudioService *svc = new MerlinxAudioService;
    if (!svc) {
        return;
    }
    if (svc->init() && svc->attach(parent) && svc->start(parent)) {
        gAudioService = svc;
    } else {
        svc->release();
    }
}
