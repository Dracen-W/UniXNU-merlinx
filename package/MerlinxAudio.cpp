// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board-specific audio service for Xiaomi Redmi Note 9 (merlinx, MT6768):
// delegates SoC AFE/clock/GPIO control to UniXNU-MT6768-common (mt6768_afe.c)
// and drives the board's Cirrus Logic CS35L41 B2 SmartPA over SPI3 (0x11013000).
#include "MerlinxAudio.h"
#include "mt6768_audio/mt6768_afe.h"
#include "mt6768_audio/mt6768_audio_abi.h"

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

/* Board-specific physical base & GPIO from merlinx.dts */
constexpr uint64_t kSpi3Pa           = 0x11013000ULL;
constexpr uint32_t kGpioCs35l41Rst   = 79U;     /* reset-gpio = <&pio 79 0> */

/* MT6768 SPI3 controller registers (0x11013000) */
constexpr uint32_t kSpiCfg0          = 0x0000U;
constexpr uint32_t kSpiCfg1          = 0x0004U;
constexpr uint32_t kSpiTxData        = 0x0010U;
constexpr uint32_t kSpiRxData        = 0x0014U;
constexpr uint32_t kSpiCmd           = 0x0018U;
constexpr uint32_t kSpiStatus0       = 0x001CU;
constexpr uint32_t kSpiPadSel        = 0x0024U;
constexpr uint32_t kSpiCfg2          = 0x0028U;

/* CS35L41 SPI registers */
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

static uint32_t afeMmioRead32(void *, uintptr_t base, uint32_t off)
{
    return rd32(reinterpret_cast<volatile uint8_t *>(base), off);
}

static void afeMmioWrite32(void *, uintptr_t base, uint32_t off, uint32_t val)
{
    wr32(reinterpret_cast<volatile uint8_t *>(base), off, val);
}

static void afeUdelay(void *, uint32_t us)
{
    IODelay(us);
}

/* Single <=32B full-duplex FIFO transaction on MT6768 SPI3 (mode 0, ~3.8 MHz). */
static bool spi3Xfer(volatile uint8_t *spi, const uint8_t *tx, uint8_t *rx, size_t len)
{
    if (!spi || len == 0 || len > 32U) {
        return false;
    }
    wr32(spi, kSpiCmd, (1U << 2));
    IODelay(2);
    wr32(spi, kSpiCmd, 0U);
    wr32(spi, kSpiPadSel, 0U);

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
    bool probeAndInitCs35l41();
    void powerUpCs35l41();
    void powerDownCs35l41();
    void updateCs35l41Volume(uint32_t volumeQ16, uint32_t muted);
    void startAfeDl1();
    void stopAfeDl1();

    IOLock *lock_ = nullptr;
    IOBufferMemoryDescriptor *shmDesc_ = nullptr;
    IOMemoryMap *shmKernelMap_ = nullptr;
    Mt6768AudioSharedHeader *hdr_ = nullptr;
    uint32_t ringPa_ = 0U;

    MmioRegion topckgen_ = {};
    MmioRegion infracfg_ = {};
    MmioRegion gpio_ = {};
    MmioRegion apmixed_ = {};
    MmioRegion spi3_ = {};
    MmioRegion afe_ = {};
    mt6768_afe_ops_t afeOps_ = {};
    mt6768_afe_board_cfg_t afeCfg_ = {};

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
        MT6768_AUDIO_SHM_TOTAL_BYTES,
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
    memset(base, 0, MT6768_AUDIO_SHM_TOTAL_BYTES);

    IOPhysicalAddress basePa = shmDesc_->getPhysicalAddress();
    ringPa_ = static_cast<uint32_t>(basePa + MT6768_AUDIO_RING_OFFSET);

    hdr_ = reinterpret_cast<Mt6768AudioSharedHeader *>(base);
    hdr_->magic = MT6768_AUDIO_SHM_MAGIC;
    hdr_->version = MT6768_AUDIO_SHM_VERSION;
    hdr_->sample_rate = MT6768_AUDIO_SAMPLE_RATE;
    hdr_->channels = MT6768_AUDIO_CHANNELS;
    hdr_->ring_offset = MT6768_AUDIO_RING_OFFSET;
    hdr_->ring_frames = MT6768_AUDIO_RING_FRAMES;
    hdr_->ring_bytes = MT6768_AUDIO_RING_BYTES;
    hdr_->volume_q16 = 49152U; /* 75% initial volume */
    hdr_->muted = 0U;
    hdr_->route_mask = MT6768_AUDIO_ROUTE_SPEAKER | MT6768_AUDIO_ROUTE_HEADPHONE;
    hdr_->afe_dl1_base = ringPa_;
    if (hwDisabled_) {
        hdr_->hw_flags = MT6768_AUDIO_HW_DISABLED;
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
    return kIOReturnSuccess;
}

bool MerlinxAudioService::probeAndInitCs35l41()
{
    /* Pulse CS35L41 reset GPIO 79 (active low) */
    mt6768_gpio_set_mode(&afeOps_, kGpioCs35l41Rst, 0U);
    mt6768_gpio_set_output(&afeOps_, kGpioCs35l41Rst, false);
    IOSleep(2);
    mt6768_gpio_set_output(&afeOps_, kGpioCs35l41Rst, true);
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
        hdr_->smartpa_devid = devid;
        hdr_->smartpa_revid = revid;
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

    /* ASP I2S slave, 16-bit slot & word length (SCLK = 1.536 MHz), RX1=slot0, RX2=slot1 */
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

void MerlinxAudioService::powerUpCs35l41()
{
    if (!cs35l41Present_ || !spi3_.base) {
        return;
    }
    /* Lock PLL to I2S3 SCLK = 1.536 MHz (REFCLK_FREQ=0x1B, CLK_SEL=0 -> 0x360 | PLL_CLK_EN = 0x370) */
    constexpr uint32_t kBasePll = (0x1BU << 5) | 0U;
    cs35l41Write(spi3_.base, kCsPllClkCtrl, (1U << 11) | kBasePll);
    cs35l41Write(spi3_.base, kCsPllClkCtrl, kBasePll);
    cs35l41Write(spi3_.base, kCsPllClkCtrl, kBasePll | (1U << 4));

    cs35l41Write(spi3_.base, kCsIrq1Status1, 0x03000000U);
    cs35l41Write(spi3_.base, kCsIrq1Status3, 0x00000002U);

    /* Rev B2 power-up patch before GLOBAL_EN */
    cs35l41Write(spi3_.base, kCsTestKey, 0x00000055U);
    cs35l41Write(spi3_.base, kCsTestKey, 0x000000AAU);
    cs35l41Write(spi3_.base, kCsPupPatchReg, 0x002F1AA0U);
    cs35l41Write(spi3_.base, kCsTestKey, 0x000000CCU);
    cs35l41Write(spi3_.base, kCsTestKey, 0x00000033U);

    cs35l41Write(spi3_.base, kCsPwrCtrl1, 1U); /* GLOBAL_EN = 1 */
    uint32_t irq1 = 0U;
    for (unsigned i = 0; i < 15U; ++i) {
        if (cs35l41Read(spi3_.base, kCsIrq1Status1, &irq1) && (irq1 & 0x01000000U) != 0U) {
            cs35l41Write(spi3_.base, kCsIrq1Status1, 0x01000000U);
            break;
        }
        IOSleep(1);
    }
    updateCs35l41Volume(hdr_ ? hdr_->volume_q16 : 49152U, hdr_ ? hdr_->muted : 0U);
}

void MerlinxAudioService::powerDownCs35l41()
{
    if (!cs35l41Present_ || !spi3_.base) {
        return;
    }
    cs35l41Write(spi3_.base, kCsPwrCtrl1, 0U); /* GLOBAL_EN = 0 */
    cs35l41Write(spi3_.base, kCsTestKey, 0x00000055U);
    cs35l41Write(spi3_.base, kCsTestKey, 0x000000AAU);
    cs35l41Write(spi3_.base, kCsPupPatchReg, 0x002F1AA3U);
    cs35l41Write(spi3_.base, kCsTestKey, 0x000000CCU);
    cs35l41Write(spi3_.base, kCsTestKey, 0x00000033U);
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
    if (!mapMmio(MT6768_AUDIO_TOPCKGEN_PA, MT6768_AUDIO_MMIO_PAGE_SIZE, &topckgen_) ||
        !mapMmio(MT6768_AUDIO_INFRACFG_PA, MT6768_AUDIO_MMIO_PAGE_SIZE, &infracfg_) ||
        !mapMmio(MT6768_AUDIO_GPIO_PA, MT6768_AUDIO_MMIO_PAGE_SIZE, &gpio_) ||
        !mapMmio(MT6768_AUDIO_APMIXED_PA, MT6768_AUDIO_MMIO_PAGE_SIZE, &apmixed_) ||
        !mapMmio(kSpi3Pa, MT6768_AUDIO_MMIO_PAGE_SIZE, &spi3_) ||
        !mapMmio(MT6768_AUDIO_AFE_PA, MT6768_AUDIO_MMIO_PAGE_SIZE, &afe_)) {
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line("[AUDIO] MMIO mapping failed\n");
        }
        return false;
    }

    afeOps_.ctx = nullptr;
    afeOps_.topckgen_base = reinterpret_cast<uintptr_t>(topckgen_.base);
    afeOps_.infracfg_base = reinterpret_cast<uintptr_t>(infracfg_.base);
    afeOps_.gpio_base = reinterpret_cast<uintptr_t>(gpio_.base);
    afeOps_.apmixed_base = reinterpret_cast<uintptr_t>(apmixed_.base);
    afeOps_.afe_base = reinterpret_cast<uintptr_t>(afe_.base);
    afeOps_.mmio_read32 = afeMmioRead32;
    afeOps_.mmio_write32 = afeMmioWrite32;
    afeOps_.udelay = afeUdelay;

    afeCfg_.infra_cg2_extra_mask = MT6768_INFRA_CG2_SPI3_BIT;
    afeCfg_.i2s3_con3_val = MT6768_AFE_I2S_CON3_48K_16BIT_STD;
    afeCfg_.enable_i2s3_pins = true;
    afeCfg_.enable_adda_pins = true;
    afeCfg_.enable_i2s3_out = true;
    afeCfg_.enable_adda_out = true;

    mt6768_afe_enable_clocks(&afeOps_, &afeCfg_);
    cs35l41Present_ = probeAndInitCs35l41();
    if (hdr_ && cs35l41Present_) {
        hdr_->hw_flags |= MT6768_AUDIO_HW_SMARTPA_OK;
    }
    hwInited_ = true;
    return true;
}

void MerlinxAudioService::startAfeDl1()
{
    mt6768_afe_start_dl1(&afeOps_, &afeCfg_, ringPa_, MT6768_AUDIO_RING_BYTES);
    /* Wait briefly for I2S3 BCK/LRCK to stabilize before locking CS35L41 PLL */
    if (cs35l41Present_) {
        IOSleep(2);
        powerUpCs35l41();
    }
    if (hdr_) {
        hdr_->hw_flags |= MT6768_AUDIO_HW_AFE_ACTIVE;
    }
}

void MerlinxAudioService::stopAfeDl1()
{
    if (!hwInited_) {
        return;
    }
    powerDownCs35l41();
    mt6768_afe_stop_dl1(&afeOps_);
    if (hdr_) {
        hdr_->hw_flags &= ~MT6768_AUDIO_HW_AFE_ACTIVE;
    }
}

IOReturn MerlinxAudioService::handleStart(uint32_t sampleRate, uint32_t routeMask)
{
    IOLockLock(lock_);
    if (!running_) {
        if (hdr_) {
            uint8_t *ring = reinterpret_cast<uint8_t *>(hdr_) + MT6768_AUDIO_RING_OFFSET;
            memset(ring, 0, MT6768_AUDIO_RING_BYTES);
            hdr_->sample_rate = (sampleRate != 0U) ? sampleRate : MT6768_AUDIO_SAMPLE_RATE;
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
            if (hwInited_) {
                hdr_->afe_dl1_cur = mt6768_afe_read_dl1_cur(&afeOps_);
            }
        }
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line("[AUDIO] Start rate=%u route=0x%x flags=0x%x\n",
                                 hdr_ ? hdr_->sample_rate : 48000U,
                                 routeMask,
                                 hdr_ ? hdr_->hw_flags : 0U);
        }
    }
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

IOReturn MerlinxAudioService::handleStop()
{
    IOLockLock(lock_);
    if (running_) {
        stopAfeDl1();
        running_ = false;
        if (hdr_) {
            hdr_->running = 0U;
        }
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line("[AUDIO] Stop wr=%llu\n",
                                 static_cast<unsigned long long>(hdr_ ? hdr_->write_frame_pos : 0ULL));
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
    if (hdr_) {
        hdr_->volume_q16 = clampedVol;
        hdr_->muted = clampedMute;
    }
    if (running_ && cs35l41Present_) {
        updateCs35l41Volume(clampedVol, clampedMute);
    }
    IOLockUnlock(lock_);
    return kIOReturnSuccess;
}

IOReturn MerlinxAudioService::handleGetPosition(uint64_t *outFrames, uint64_t *outHostTime,
                                                uint64_t *outRunning, uint64_t *outFlags)
{
    IOLockLock(lock_);
    uint64_t now = mach_absolute_time();
    if (running_ && hwInited_) {
        uint32_t cur = mt6768_afe_read_dl1_cur(&afeOps_);
        if (hdr_) {
            hdr_->afe_dl1_cur = cur;
        }
        if (cur >= ringPa_ && cur < ringPa_ + MT6768_AUDIO_RING_BYTES) {
            uint32_t off = (cur - ringPa_) & ~3U;
            uint32_t deltaBytes = (off >= lastCurOff_)
                ? (off - lastCurOff_)
                : (MT6768_AUDIO_RING_BYTES - lastCurOff_ + off);
            totalFrames_ += static_cast<uint64_t>(deltaBytes / MT6768_AUDIO_BYTES_PER_FRAME);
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
    case MT6768_AUDIO_SEL_START: {
        uint32_t rate = (args->scalarInputCount >= 1U)
            ? static_cast<uint32_t>(args->scalarInput[0]) : MT6768_AUDIO_SAMPLE_RATE;
        uint32_t route = (args->scalarInputCount >= 2U)
            ? static_cast<uint32_t>(args->scalarInput[1])
            : (MT6768_AUDIO_ROUTE_SPEAKER | MT6768_AUDIO_ROUTE_HEADPHONE);
        return owner_->handleStart(rate, route);
    }
    case MT6768_AUDIO_SEL_STOP:
        return owner_->handleStop();
    case MT6768_AUDIO_SEL_SET_VOLUME: {
        uint32_t vol = (args->scalarInputCount >= 1U)
            ? static_cast<uint32_t>(args->scalarInput[0]) : 49152U;
        uint32_t muted = (args->scalarInputCount >= 2U)
            ? static_cast<uint32_t>(args->scalarInput[1]) : 0U;
        return owner_->handleSetVolume(vol, muted);
    }
    case MT6768_AUDIO_SEL_GET_POSITION: {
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
    case MT6768_AUDIO_SEL_LOG_UNKNOWN:
        return kIOReturnSuccess;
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
