// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board-specific panel backlight service for Xiaomi Redmi Note 9 (merlinx, MT6768):
// uses UniXNU-MT6768-common's I2C v2 PIO/FIFO driver on i2c0@11007000 to drive
// Kinetic KTD3136 (0x36), Kinetic KTD3137 (0x37), or TI LM3697 (0x36), and presents itself as
// AppleARMBacklight for iOS 16 CoreBrightness / backboardd.
#include "MerlinxBacklight.h"
#include "mt6768_i2c/mt6768_i2c.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void merlinx_usb_log_line(const char *fmt, ...) __attribute__((weak));
}

namespace {

/* 11-bit hardware brightness range (6.53" IPS LCD). */
constexpr uint32_t kMaxLevel     = 2047U;
constexpr uint32_t kFadeStepMs   = 16U;
constexpr uint32_t kMaxFadeMs    = 5000U;

/* Board backlight I2C 7-bit addresses on i2c0@11007000 (merlinx.dts). */
constexpr uint8_t kAddrLm3697    = 0x36U;
constexpr uint8_t kAddrKtd3137   = 0x37U;

/* TI LM3697 registers */
constexpr uint8_t kLm3697RegRev        = 0x00U;
constexpr uint8_t kLm3697RegCtrlALsb   = 0x20U;
constexpr uint8_t kLm3697RegCtrlAMsb   = 0x21U;
constexpr uint8_t kLm3697RegCtrlBLsb   = 0x22U;
constexpr uint8_t kLm3697RegCtrlBMsb   = 0x23U;
constexpr uint8_t kLm3697RegCtrlEnable = 0x24U;

/* Kinetic KTD3136 (0x36) / KTD3137 (0x37) registers (identical map) */
constexpr uint8_t kKtd3137RegDevId     = 0x00U;
constexpr uint8_t kKtd3137RegMode      = 0x02U;
constexpr uint8_t kKtd3137RegControl   = 0x03U;
constexpr uint8_t kKtd3137RegRatioLsb  = 0x04U;
constexpr uint8_t kKtd3137RegRatioMsb  = 0x05U;
constexpr uint8_t kKtd3137RegPwm       = 0x06U;
constexpr uint8_t kKtd3137RegStatus    = 0x0AU;
constexpr uint8_t kKtd3137ModeBlEn     = 0x01U;

static inline bool isKtd313xDevId(uint8_t id)
{
    return id == 0x12U || id == 0x18U || id == 0x19U;
}

enum class BacklightChip : uint8_t {
    None = 0,
    Ktd313x,
    Lm3697,
};

struct MmioRegion {
    IODeviceMemory *mem;
    IOMemoryMap *map;
    volatile uint8_t *base;
};

struct I2cHwCtx {
    MmioRegion infra;
    MmioRegion i2c0;
    mt6768_i2c_t bus;
};

static I2cHwCtx gHw = {};
static uint64_t gPendingRequest = 0ULL;
static const OSMetaClass *gAppleBacklightClass = nullptr;
static uint32_t gSetLogCount = 0U;
static uint32_t gExtraSetLogCount = 0U;
static uint32_t gHwLogCount = 0U;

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

static uint32_t i2cReadReg(void *ctx, uint32_t off)
{
    auto *hw = static_cast<I2cHwCtx *>(ctx);
    return rd32(hw->i2c0.base, off);
}

static void i2cWriteReg(void *ctx, uint32_t off, uint32_t val)
{
    auto *hw = static_cast<I2cHwCtx *>(ctx);
    wr32(hw->i2c0.base, off, val);
}

static void i2cWriteInfra(void *ctx, uint32_t off, uint32_t val)
{
    auto *hw = static_cast<I2cHwCtx *>(ctx);
    wr32(hw->infra.base, off, val);
}

static void i2cUdelay(void *, uint32_t us)
{
    IODelay(us);
}

static inline uint64_t nowAbs(void)
{
    uint64_t t = 0;
    clock_get_uptime(&t);
    return t;
}

static inline void blLog(const char *msg, uint32_t a, uint32_t b, uint32_t c)
{
    if (merlinx_usb_log_line) {
        merlinx_usb_log_line("[BL] %s (0x%x, 0x%x, 0x%x)\n", msg, a, b, c);
    }
}

} // namespace

class MerlinxBacklight : public IOService {
    OSDeclareDefaultStructors(MerlinxBacklight)

public:
    bool startBacklight(BacklightChip chip, uint8_t chipAddr, uint32_t initialLevel,
                        uint8_t savedCtrl, uint8_t bankMask);
    IOReturn setProperties(OSObject *properties) override;

private:
    IOWorkLoop *loop_ = nullptr;
    IOTimerEventSource *requestTimer_ = nullptr;
    IOTimerEventSource *fadeTimer_ = nullptr;

    BacklightChip chip_ = BacklightChip::None;
    uint8_t chipAddr_ = kAddrLm3697;
    uint8_t savedCtrl_ = 0U;
    uint8_t bankMask_ = 0x03U;
    bool blEnabled_ = true;
    bool loggedFirstSet_ = false;

    uint32_t level_ = kMaxLevel / 2U;
    uint32_t from_ = kMaxLevel / 2U;
    uint32_t to_ = kMaxLevel / 2U;
    uint64_t fadeStart_ = 0ULL;
    uint64_t fadePeriod_ = 0ULL;

    static const OSMetaClass *appleMetaClass(const OSMetaClassBase *) { return gAppleBacklightClass; }

    bool impersonateAppleARMBacklight();
    void publishParameters(uint32_t value);
    void writeHardwareLevel(uint32_t value);
    void beginFade(uint32_t goal, uint32_t milliseconds);

    static void requestFired(OSObject *owner, IOTimerEventSource *sender);
    static void fadeStep(OSObject *owner, IOTimerEventSource *sender);
};

OSDefineMetaClassAndStructors(MerlinxBacklight, IOService)

bool MerlinxBacklight::impersonateAppleARMBacklight()
{
    enum { kVtableSlots = 320, kGetMetaClassSlot = 7 };
    const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
    gAppleBacklightClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (!gAppleBacklightClass) {
        return false;
    }
    uintptr_t *copy = static_cast<uintptr_t *>(IOMalloc(kVtableSlots * sizeof(uintptr_t)));
    if (!copy) {
        return false;
    }
    memcpy(copy, *reinterpret_cast<uintptr_t **>(this), kVtableSlots * sizeof(uintptr_t));
    copy[kGetMetaClassSlot] = reinterpret_cast<uintptr_t>(&appleMetaClass);
    __asm__ volatile("dmb ish" ::: "memory");
    *reinterpret_cast<uintptr_t **>(this) = copy;
    return true;
}

void MerlinxBacklight::publishParameters(uint32_t value)
{
    OSDictionary *brightness = OSDictionary::withCapacity(3);
    OSDictionary *parameters = OSDictionary::withCapacity(1);
    OSNumber *nMin = OSNumber::withNumber(0ULL, 32);
    OSNumber *nMax = OSNumber::withNumber(kMaxLevel, 32);
    OSNumber *nCur = OSNumber::withNumber(value, 32);

    if (brightness && parameters && nMin && nMax && nCur) {
        brightness->setObject("min", nMin);
        brightness->setObject("max", nMax);
        brightness->setObject("value", nCur);
        parameters->setObject("brightness", brightness);
        setProperty("IODisplayParameters", parameters);
    }

    OSSafeReleaseNULL(nMin);
    OSSafeReleaseNULL(nMax);
    OSSafeReleaseNULL(nCur);
    OSSafeReleaseNULL(brightness);
    OSSafeReleaseNULL(parameters);
}

void MerlinxBacklight::writeHardwareLevel(uint32_t value)
{
    if (value > kMaxLevel) {
        value = kMaxLevel;
    }
    const uint8_t lsb = static_cast<uint8_t>(value & 0x07U);
    const uint8_t msb = static_cast<uint8_t>((value >> 3) & 0xFFU);
    const bool wantEn = (value > 0U);

    if (chip_ == BacklightChip::Ktd313x) {
        const int rc1 = mt6768_i2c_reg_write8(&gHw.bus, chipAddr_, kKtd3137RegRatioLsb, lsb);
        const int rc2 = mt6768_i2c_reg_write8(&gHw.bus, chipAddr_, kKtd3137RegRatioMsb, msb);
        if (wantEn != blEnabled_) {
            const uint8_t mode = wantEn ? static_cast<uint8_t>(savedCtrl_ | kKtd3137ModeBlEn)
                                        : static_cast<uint8_t>(savedCtrl_ & ~kKtd3137ModeBlEn);
            mt6768_i2c_reg_write8(&gHw.bus, chipAddr_, kKtd3137RegMode, mode);
            blEnabled_ = wantEn;
        }
        const uint32_t n = __atomic_fetch_add(&gHwLogCount, 1U, __ATOMIC_RELAXED);
        if (n < 16U && merlinx_usb_log_line) {
            uint8_t rbLsb = 0U, rbMsb = 0U, rbMode = 0U;
            mt6768_i2c_reg_read8(&gHw.bus, chipAddr_, kKtd3137RegRatioLsb, &rbLsb);
            mt6768_i2c_reg_read8(&gHw.bus, chipAddr_, kKtd3137RegRatioMsb, &rbMsb);
            mt6768_i2c_reg_read8(&gHw.bus, chipAddr_, kKtd3137RegMode, &rbMode);
            const uint32_t rb = (static_cast<uint32_t>(rbMsb) << 3) | (rbLsb & 0x07U);
            merlinx_usb_log_line("[BL] hw#%u addr=0x%x val=0x%x rc=(%d,%d) rb=0x%x mode=0x%x\n",
                                 n, chipAddr_, value, rc1, rc2, rb, rbMode);
        }
    } else if (chip_ == BacklightChip::Lm3697) {
        int rc1 = MT6768_I2C_OK, rc2 = MT6768_I2C_OK;
        if (bankMask_ & 0x01U) {
            rc1 = mt6768_i2c_reg_write8(&gHw.bus, chipAddr_, kLm3697RegCtrlALsb, lsb);
            rc2 = mt6768_i2c_reg_write8(&gHw.bus, chipAddr_, kLm3697RegCtrlAMsb, msb);
        }
        if (bankMask_ & 0x02U) {
            rc1 = mt6768_i2c_reg_write8(&gHw.bus, chipAddr_, kLm3697RegCtrlBLsb, lsb);
            rc2 = mt6768_i2c_reg_write8(&gHw.bus, chipAddr_, kLm3697RegCtrlBMsb, msb);
        }
        if (wantEn != blEnabled_) {
            const uint8_t en = wantEn ? static_cast<uint8_t>(savedCtrl_ | bankMask_)
                                      : static_cast<uint8_t>(savedCtrl_ & ~bankMask_);
            mt6768_i2c_reg_write8(&gHw.bus, chipAddr_, kLm3697RegCtrlEnable, en);
            blEnabled_ = wantEn;
        }
        const uint32_t n = __atomic_fetch_add(&gHwLogCount, 1U, __ATOMIC_RELAXED);
        if (n < 16U && merlinx_usb_log_line) {
            uint8_t rbLsb = 0U, rbMsb = 0U, rbEn = 0U;
            const uint8_t lReg = (bankMask_ & 0x01U) ? kLm3697RegCtrlALsb : kLm3697RegCtrlBLsb;
            const uint8_t mReg = (bankMask_ & 0x01U) ? kLm3697RegCtrlAMsb : kLm3697RegCtrlBMsb;
            mt6768_i2c_reg_read8(&gHw.bus, chipAddr_, lReg, &rbLsb);
            mt6768_i2c_reg_read8(&gHw.bus, chipAddr_, mReg, &rbMsb);
            mt6768_i2c_reg_read8(&gHw.bus, chipAddr_, kLm3697RegCtrlEnable, &rbEn);
            const uint32_t rb = (static_cast<uint32_t>(rbMsb) << 3) | (rbLsb & 0x07U);
            merlinx_usb_log_line("[BL] hw#%u addr=0x%x val=0x%x rc=(%d,%d) rb=0x%x en=0x%x\n",
                                 n, chipAddr_, value, rc1, rc2, rb, rbEn);
        }
    }
}

void MerlinxBacklight::fadeStep(OSObject *owner, IOTimerEventSource *sender)
{
    auto *self = static_cast<MerlinxBacklight *>(owner);
    if (!self) {
        return;
    }
    const uint64_t elapsed = nowAbs() - self->fadeStart_;
    uint32_t next = self->to_;
    if (self->fadePeriod_ > 0ULL && elapsed < self->fadePeriod_) {
        const int64_t delta = static_cast<int64_t>(self->to_) - static_cast<int64_t>(self->from_);
        next = static_cast<uint32_t>(
            static_cast<int64_t>(self->from_) +
            (delta * static_cast<int64_t>(elapsed)) / static_cast<int64_t>(self->fadePeriod_));
    }
    if (next != self->level_) {
        self->writeHardwareLevel(next);
        self->level_ = next;
    }
    if (next != self->to_) {
        sender->setTimeoutMS(kFadeStepMs);
    }
}

void MerlinxBacklight::beginFade(uint32_t goal, uint32_t milliseconds)
{
    fadeTimer_->cancelTimeout();
    from_ = level_;
    to_ = goal;
    fadeStart_ = nowAbs();
    if (milliseconds == 0U) {
        fadePeriod_ = 0ULL;
    } else {
        nanoseconds_to_absolutetime(
            static_cast<uint64_t>(milliseconds) * NSEC_PER_MSEC, &fadePeriod_);
    }
    fadeStep(this, fadeTimer_);
}

void MerlinxBacklight::requestFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<MerlinxBacklight *>(owner);
    if (!self) {
        return;
    }
    const uint64_t req = __atomic_exchange_n(&gPendingRequest, 0ULL, __ATOMIC_ACQ_REL);
    if ((req & (1ULL << 63)) == 0ULL) {
        return;
    }
    const uint32_t goal = static_cast<uint32_t>((req >> 16) & 0xFFFFU);
    const uint32_t ms = static_cast<uint32_t>(req & 0xFFFFU);
    if (!self->loggedFirstSet_) {
        self->loggedFirstSet_ = true;
        blLog("first CoreBrightness set", goal, ms, self->level_);
    }
    self->beginFade(goal, ms);
}

bool MerlinxBacklight::startBacklight(BacklightChip chip, uint8_t chipAddr, uint32_t initialLevel,
                                      uint8_t savedCtrl, uint8_t bankMask)
{
    chip_ = chip;
    chipAddr_ = chipAddr;
    savedCtrl_ = savedCtrl;
    bankMask_ = bankMask ? bankMask : 0x03U;
    level_ = from_ = to_ = (initialLevel <= kMaxLevel && initialLevel > 0U)
                               ? initialLevel
                               : (kMaxLevel / 2U);
    blEnabled_ = (level_ > 0U);

    loop_ = IOWorkLoop::workLoop();
    requestTimer_ = IOTimerEventSource::timerEventSource(this, &MerlinxBacklight::requestFired);
    fadeTimer_ = IOTimerEventSource::timerEventSource(this, &MerlinxBacklight::fadeStep);
    if (!loop_ || !requestTimer_ || !fadeTimer_) {
        return false;
    }
    if (loop_->addEventSource(requestTimer_) != kIOReturnSuccess ||
        loop_->addEventSource(fadeTimer_) != kIOReturnSuccess) {
        return false;
    }

    uint32_t control = 1U;
    PE_parse_boot_argn("backlight-control", &control, sizeof(control));
    const bool impersonated = (control == 1U) && impersonateAppleARMBacklight();
    if (impersonated) {
        setProperty("NativeSandboxGrantProcess", "backboardd");
        setProperty("backlight-control", true);
    }

    publishParameters(level_);
    registerService();
    const char *chipLabel = (chip_ == BacklightChip::Ktd313x)
                                ? ((chipAddr_ == kAddrLm3697) ? "KTD3136 ready" : "KTD3137 ready")
                                : "LM3697 ready";
    blLog(chipLabel, level_, savedCtrl_, impersonated ? 1U : 0U);
    return true;
}

IOReturn MerlinxBacklight::setProperties(OSObject *properties)
{
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    if (!dict) {
        return kIOReturnBadArgument;
    }

    const uint32_t setIdx = __atomic_fetch_add(&gSetLogCount, 1U, __ATOMIC_RELAXED);
    if (merlinx_usb_log_line) {
        if (setIdx < 8U) {
            if (OSCollectionIterator *it = OSCollectionIterator::withCollection(dict)) {
                while (const OSSymbol *k = OSDynamicCast(OSSymbol, it->getNextObject())) {
                    OSObject *v = dict->getObject(k);
                    const char *ks = k->getCStringNoCopy() ? k->getCStringNoCopy() : "?";
                    if (OSNumber *num = OSDynamicCast(OSNumber, v)) {
                        merlinx_usb_log_line("[BL] set#%u %s=0x%x\n", setIdx, ks, num->unsigned32BitValue());
                    } else {
                        const char *cls = v ? v->getMetaClass()->getClassName() : "NULL";
                        merlinx_usb_log_line("[BL] set#%u %s=<%s>\n", setIdx, ks, cls);
                    }
                }
                it->release();
            }
        } else if (gExtraSetLogCount < 16U) {
            if (OSCollectionIterator *it = OSCollectionIterator::withCollection(dict)) {
                while (const OSSymbol *k = OSDynamicCast(OSSymbol, it->getNextObject())) {
                    const char *ks = k->getCStringNoCopy() ? k->getCStringNoCopy() : "?";
                    if (strcmp(ks, "FadePeriod") == 0 ||
                        strcmp(ks, "brightness") == 0 ||
                        strcmp(ks, "backlight-level") == 0) {
                        continue;
                    }
                    if (__atomic_fetch_add(&gExtraSetLogCount, 1U, __ATOMIC_RELAXED) >= 16U) {
                        break;
                    }
                    OSObject *v = dict->getObject(k);
                    if (OSNumber *num = OSDynamicCast(OSNumber, v)) {
                        merlinx_usb_log_line("[BL] set-x#%u %s=0x%x\n", setIdx, ks, num->unsigned32BitValue());
                    } else {
                        const char *cls = v ? v->getMetaClass()->getClassName() : "NULL";
                        merlinx_usb_log_line("[BL] set-x#%u %s=<%s>\n", setIdx, ks, cls);
                    }
                }
                it->release();
            }
        }
    }

    OSNumber *brt = OSDynamicCast(OSNumber, dict->getObject("brightness"));
    if (!brt) {
        brt = OSDynamicCast(OSNumber, dict->getObject("backlight-level"));
    }
    if (!brt) {
        return kIOReturnSuccess;
    }

    const int32_t req = static_cast<int32_t>(brt->unsigned32BitValue());
    const uint32_t goal = req < 0 ? 0U : (static_cast<uint32_t>(req) > kMaxLevel ? kMaxLevel : static_cast<uint32_t>(req));

    OSNumber *fadePeriod = OSDynamicCast(OSNumber, dict->getObject("FadePeriod"));
    uint64_t milliseconds = fadePeriod ? ((static_cast<uint64_t>(fadePeriod->unsigned32BitValue()) * 1000ULL) >> 16) : 0ULL;
    if (milliseconds > kMaxFadeMs) {
        milliseconds = kMaxFadeMs;
    }

    const uint64_t packed = (1ULL << 63) | (static_cast<uint64_t>(goal) << 16) | milliseconds;
    __atomic_store_n(&gPendingRequest, packed, __ATOMIC_RELEASE);
    requestTimer_->setTimeoutUS(1U);
    publishParameters(goal);
    return kIOReturnSuccess;
}

static bool gBacklightStarted = false;

extern "C" void merlinx_backlight_start(void)
{
    if (gBacklightStarted) {
        return;
    }

    uint32_t enableBl = 1U;
    PE_parse_boot_argn("merlinx-bl", &enableBl, sizeof(enableBl));
    if (enableBl == 0U) {
        blLog("disabled by merlinx-bl=0", 0U, 0U, 0U);
        return;
    }

    if (!mapMmio(MT6768_I2C_INFRACFG_PA, MT6768_I2C_MMIO_SIZE, &gHw.infra) ||
        !mapMmio(MT6768_I2C0_PA, MT6768_I2C_MMIO_SIZE, &gHw.i2c0)) {
        blLog("MMIO map failed", 0U, 0U, 0U);
        return;
    }

    mt6768_i2c_ops_t ops = {};
    ops.ctx = &gHw;
    ops.read_i2c = i2cReadReg;
    ops.write_i2c = i2cWriteReg;
    ops.write_infra = i2cWriteInfra;
    ops.udelay = i2cUdelay;

    if (mt6768_i2c_init(&gHw.bus, &ops, true) != MT6768_I2C_OK) {
        blLog("i2c0 init failed", 0U, 0U, 0U);
        return;
    }
    blLog("i2c0 timing", gHw.bus.timing.timing, gHw.bus.timing.clock_div,
          gHw.bus.timing.preserved_from_hw ? 1U : 0U);

    BacklightChip chip = BacklightChip::None;
    uint8_t chipAddr = kAddrLm3697;
    uint32_t initialLevel = kMaxLevel / 2U;
    uint8_t savedCtrl = 0U;
    uint8_t bankMask = 0x03U;
    uint8_t id37 = 0U;
    uint8_t id36 = 0U;

    /* Probe KTD3137 (0x37) and KTD3136 / LM3697 (0x36). */
    const int rc37 = mt6768_i2c_reg_read8(&gHw.bus, kAddrKtd3137, kKtd3137RegDevId, &id37);
    const int rc36 = mt6768_i2c_reg_read8(&gHw.bus, kAddrLm3697, kLm3697RegRev, &id36);
    blLog("probe 0x37/0x36",
          (static_cast<uint32_t>(rc37 & 0xFF) << 8) | id37,
          (static_cast<uint32_t>(rc36 & 0xFF) << 8) | id36, 0U);

    const bool foundKtd37 = (rc37 == MT6768_I2C_OK) && isKtd313xDevId(id37);
    const bool foundKtd36 = !foundKtd37 && (rc36 == MT6768_I2C_OK) && isKtd313xDevId(id36);

    if (foundKtd37 || foundKtd36) {
        chipAddr = foundKtd37 ? kAddrKtd3137 : kAddrLm3697;
        const uint8_t devId = foundKtd37 ? id37 : id36;
        uint8_t mode = kKtd3137ModeBlEn;
        uint8_t lsb = 0U;
        uint8_t msb = 0x80U;
        uint8_t ctrl = 0U, pwm = 0U, status = 0U;
        mt6768_i2c_reg_read8(&gHw.bus, chipAddr, kKtd3137RegMode, &mode);
        mt6768_i2c_reg_read8(&gHw.bus, chipAddr, kKtd3137RegControl, &ctrl);
        mt6768_i2c_reg_read8(&gHw.bus, chipAddr, kKtd3137RegRatioLsb, &lsb);
        mt6768_i2c_reg_read8(&gHw.bus, chipAddr, kKtd3137RegRatioMsb, &msb);
        mt6768_i2c_reg_read8(&gHw.bus, chipAddr, kKtd3137RegPwm, &pwm);
        mt6768_i2c_reg_read8(&gHw.bus, chipAddr, kKtd3137RegStatus, &status);
        chip = BacklightChip::Ktd313x;
        savedCtrl = mode;
        initialLevel = (static_cast<uint32_t>(msb) << 3) | (lsb & 0x07U);
        blLog(foundKtd37 ? "probed KTD3137" : "probed KTD3136", devId, mode, initialLevel);
        blLog(foundKtd37 ? "KTD3137 ctrl/pwm/sta" : "KTD3136 ctrl/pwm/sta", ctrl, pwm, status);
    } else if (rc36 == MT6768_I2C_OK) {
        chipAddr = kAddrLm3697;
        uint8_t en = 0x03U;
        uint8_t lsb = 0U;
        uint8_t msb = 0x80U;
        mt6768_i2c_reg_read8(&gHw.bus, chipAddr, kLm3697RegCtrlEnable, &en);
        bankMask = (en & 0x03U) ? static_cast<uint8_t>(en & 0x03U) : 0x03U;
        if (bankMask & 0x01U) {
            mt6768_i2c_reg_read8(&gHw.bus, chipAddr, kLm3697RegCtrlALsb, &lsb);
            mt6768_i2c_reg_read8(&gHw.bus, chipAddr, kLm3697RegCtrlAMsb, &msb);
        } else {
            mt6768_i2c_reg_read8(&gHw.bus, chipAddr, kLm3697RegCtrlBLsb, &lsb);
            mt6768_i2c_reg_read8(&gHw.bus, chipAddr, kLm3697RegCtrlBMsb, &msb);
        }
        chip = BacklightChip::Lm3697;
        savedCtrl = en;
        initialLevel = (static_cast<uint32_t>(msb) << 3) | (lsb & 0x07U);
        blLog("probed LM3697", id36, en, initialLevel);
    } else {
        blLog("no backlight IC on i2c0", gHw.bus.timing.timing,
              gHw.bus.timing.preserved_from_hw ? 1U : 0U, 0U);
        return;
    }

    MerlinxBacklight *service = OSTypeAlloc(MerlinxBacklight);
    if (!service || !service->init() || !service->attach(IOService::getPlatform()) ||
        !service->startBacklight(chip, chipAddr, initialLevel, savedCtrl, bankMask)) {
        if (service) {
            service->release();
        }
        blLog("service start failed", 0U, 0U, 0U);
        return;
    }
    service->release();
    gBacklightStarted = true;
}
