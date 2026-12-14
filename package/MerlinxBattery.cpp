// SPDX-License-Identifier: BSD-2-Clause-Patent
// Battery reporting service for Xiaomi Redmi Note 9 (merlinx, MT6768 + MT6358):
// reads VBAT (BATADC), VBUS detect (VCDT), and battery NTC (BAT_TEMP, Murata NCP03WF104)
// through UniXNU-MT6768-common's MT6358 PMIC AUXADC driver, maps VBAT through the
// 5020 mAh merlin.dts 101-point OCV curve, and publishes an IOPMPowerSource for iOS powerd.
#include "MerlinxBattery.h"
#include "dw_power/mt6768_pmic_auxadc.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
void merlinx_usb_log_line(const char *fmt, ...) __attribute__((weak));
bool merlinx_pmic_read(uint32_t reg, uint32_t *outVal);
bool merlinx_pmic_write(uint32_t reg, uint32_t val);
}

namespace {

constexpr uint32_t kPollIntervalMs         = 5000U;
constexpr uint32_t kLogEveryTicks          = 12U; /* 60s periodic log */
constexpr uint32_t kDesignCapacityMah      = 5020U;
constexpr uint32_t kNtcPullupMv            = 2800U;
constexpr uint32_t kNtcPullupOhm           = 100000U;
constexpr uint32_t kVcdtConnectMv          = 250U;
constexpr uint32_t kVcdtDisconnectMv       = 180U;
constexpr uint32_t kUsbHostAdapterFamily   = 0xe0004000U;
constexpr uint32_t kUsbAdapterWatts        = 5U;
constexpr uint32_t kUsbAdapterMv           = 5000U;
constexpr uint32_t kUsbAdapterMa           = 1000U;

/*
 * 101-point OCV table (uV) for merlinx 5020 mAh battery at 25 C (from mt6768-xiaomi-merlin.dts).
 * Index 0 = 100%, index 100 = 0%.
 */
static const uint32_t kOcvTableUv[101] = {
    4415000U, 4403332U, 4392914U, 4382332U, 4371835U,
    4361543U, 4350810U, 4340714U, 4329956U, 4318579U,
    4306867U, 4295179U, 4283435U, 4271687U, 4259350U,
    4247362U, 4235596U, 4223897U, 4211907U, 4199500U,
    4187494U, 4175782U, 4164534U, 4153269U, 4141910U,
    4130682U, 4119309U, 4108118U, 4097235U, 4086702U,
    4076371U, 4065800U, 4055664U, 4046062U, 4036453U,
    4026699U, 4017280U, 4007647U, 3998754U, 3989874U,
    3980651U, 3970797U, 3959777U, 3947674U, 3933228U,
    3919475U, 3908011U, 3898616U, 3890554U, 3883887U,
    3877227U, 3871148U, 3865361U, 3859481U, 3853785U,
    3848747U, 3843658U, 3839345U, 3834617U, 3830063U,
    3825797U, 3821820U, 3818363U, 3815035U, 3811115U,
    3807426U, 3804383U, 3801472U, 3798268U, 3794935U,
    3791601U, 3787789U, 3783618U, 3779183U, 3774521U,
    3769970U, 3765259U, 3760259U, 3755580U, 3751617U,
    3747965U, 3743986U, 3739581U, 3734156U, 3727489U,
    3721270U, 3715374U, 3707921U, 3700611U, 3696039U,
    3694701U, 3693658U, 3691991U, 3689935U, 3684304U,
    3666941U, 3631783U, 3578157U, 3507050U, 3393304U,
    3143984U,
};

uint32_t ocvMvToPercent(uint32_t mv)
{
    const uint32_t uv = mv * 1000U;
    if (uv >= kOcvTableUv[0]) {
        return 100U;
    }
    if (uv <= kOcvTableUv[100]) {
        return 0U;
    }
    for (uint32_t i = 0U; i < 100U; ++i) {
        if (uv >= kOcvTableUv[i + 1U]) {
            const uint32_t hi = kOcvTableUv[i];
            const uint32_t lo = kOcvTableUv[i + 1U];
            const uint32_t pct_lo = 100U - (i + 1U);
            if (hi > lo && (uv - lo) * 2U >= (hi - lo)) {
                return pct_lo + 1U;
            }
            return pct_lo;
        }
    }
    return 0U;
}

bool auxadcPmicRead(void *, uint32_t reg, uint32_t *out_val)
{
    return merlinx_pmic_read(reg, out_val);
}

bool auxadcPmicWrite(void *, uint32_t reg, uint32_t val)
{
    return merlinx_pmic_write(reg, val);
}

void auxadcUdelay(void *, uint32_t us)
{
    IODelay(us);
}

const mt6358_auxadc_ops_t kAuxadcOps = {
    .pmic_read  = auxadcPmicRead,
    .pmic_write = auxadcPmicWrite,
    .udelay     = auxadcUdelay,
    .ctx        = nullptr,
};

} // namespace

class MerlinxBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(MerlinxBattery)

    IOWorkLoop         *fWorkLoop   = nullptr;
    IOTimerEventSource *fPollTimer  = nullptr;
    bool                fPublished  = false;
    bool                fExternal   = false;
    uint32_t            fSmoothMv   = 0U;
    uint32_t            fLogTicks   = 0U;

    void setNumProp(const char *key, int64_t val)
    {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(val), 32);
        if (sym && num) {
            setPSProperty(sym, num);
        }
        OSSafeReleaseNULL(num);
        OSSafeReleaseNULL(sym);
    }

    void setFlagProp(const char *key, bool val)
    {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym) {
            setPSProperty(sym, val ? kOSBooleanTrue : kOSBooleanFalse);
        }
        OSSafeReleaseNULL(sym);
    }

    void setStrProp(const char *key, const char *val)
    {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSString *str = OSString::withCString(val);
        if (sym && str) {
            setPSProperty(sym, str);
        }
        OSSafeReleaseNULL(str);
        OSSafeReleaseNULL(sym);
    }

    void publishAdapterDetails(bool external)
    {
        OSDictionary *adapter = OSDictionary::withCapacity(5);
        if (!adapter) {
            return;
        }
        OSNumber *family = OSNumber::withNumber(external ? kUsbHostAdapterFamily : 0U, 32);
        if (family) {
            adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, family);
            family->release();
        }
        if (external) {
            OSNumber *w  = OSNumber::withNumber(kUsbAdapterWatts, 32);
            OSNumber *mv = OSNumber::withNumber(kUsbAdapterMv, 32);
            OSNumber *ma = OSNumber::withNumber(kUsbAdapterMa, 32);
            if (w) {
                adapter->setObject(kIOPMPSAdapterDetailsWattsKey, w);
                w->release();
            }
            if (mv) {
                adapter->setObject(kIOPMPSAdapterDetailsVoltage, mv);
                mv->release();
            }
            if (ma) {
                adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, ma);
                ma->release();
            }
        }
        const OSSymbol *key = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
        if (key) {
            setPSProperty(key, adapter);
        }
        OSSafeReleaseNULL(key);
        adapter->release();
    }

    void pollAndPublish(bool initialLog)
    {
        uint32_t vbatMv = 0U;
        uint32_t vcdtMv = 0U;
        uint32_t vtempMv = 0U;

        if (!mt6358_auxadc_read_mv(&kAuxadcOps, MT6358_AUXADC_CH_BATADC, &vbatMv, nullptr)) {
            return;
        }
        const bool haveVcdt = mt6358_auxadc_read_mv(&kAuxadcOps, MT6358_AUXADC_CH_VCDT, &vcdtMv, nullptr);
        const bool haveTemp = mt6358_auxadc_read_mv(&kAuxadcOps, MT6358_AUXADC_CH_BAT_TEMP, &vtempMv, nullptr);

        /* Smooth VBAT with 1/4 EMA to avoid instant load-dip percentage jitter */
        if (fSmoothMv == 0U) {
            fSmoothMv = vbatMv;
        } else {
            fSmoothMv = (fSmoothMv * 3U + vbatMv + 2U) / 4U;
        }

        const uint32_t pct = ocvMvToPercent(fSmoothMv);
        if (haveVcdt) {
            fExternal = fExternal ? (vcdtMv >= kVcdtDisconnectMv) : (vcdtMv >= kVcdtConnectMv);
        }
        const bool charging     = fExternal && (pct < 100U);
        const bool fullyCharged = fExternal && (pct >= 100U);
        const bool critical     = !fExternal && (pct <= 2U);
        const int32_t estMa     = charging ? 500 : (fExternal ? 0 : -250);

        int32_t tempMc = 0;
        bool tempValid = false;
        if (haveTemp && mt6358_ntc_ncp03wf104_mcelsius(vtempMv, kNtcPullupMv, kNtcPullupOhm, &tempMc)) {
            if (tempMc >= -40000 && tempMc <= 90000) {
                tempValid = true;
            }
        }

        setBatteryInstalled(true);
        setExternalConnected(fExternal);
        setExternalChargeCapable(fExternal);
        setFlagProp("AppleRawExternalConnected", fExternal);
        setIsCharging(charging);
        setAtCriticalLevel(critical);
        setCurrentCapacity(pct);
        setMaxCapacity(100U);
        setVoltage(fSmoothMv);
        setAmperage(estMa);
        setCycleCount(1U);
        setTimeRemaining(0xffff);
        setFlagProp("FullyCharged", fullyCharged);
        setNumProp("InstantAmperage", estMa);
        setNumProp("AppleRawBatteryVoltage", fSmoothMv);
        setNumProp("DesignCapacity", kDesignCapacityMah);
        setNumProp("AppleRawMaxCapacity", kDesignCapacityMah);
        setNumProp("NominalChargeCapacity", kDesignCapacityMah);
        setNumProp("AppleRawCurrentCapacity", (pct * kDesignCapacityMah) / 100U);
        setStrProp(kIOPMPSSerialKey, "MERLINX-BATT-001");
        if (tempValid) {
            /* IOPMPowerSource Temperature is in hundredths of a degree C */
            setNumProp("Temperature", tempMc / 10);
        }
        publishAdapterDetails(fExternal);

        if (!fPublished) {
            /* Flush properties to IORegistry before registerService() so first match sees them */
            updateStatus();
            fPublished = true;
            registerService();
            updateStatus();
            if (merlinx_usb_log_line) {
                OSDictionary *match = IOService::serviceMatching("IOPMPowerSource");
                IOService *found = match ? IOService::waitForMatchingService(match, 0ULL) : nullptr;
                const bool matchedSelf = (found == this);
                OSSafeReleaseNULL(found);
                OSSafeReleaseNULL(match);
                merlinx_usb_log_line(
                    "[BATT] published match=%d reg=%d cast=%d\n",
                    matchedSelf ? 1 : 0,
                    (getState() & kIOServiceRegisteredState) ? 1 : 0,
                    metaCast("IOPMPowerSource") ? 1 : 0);
            }
        } else {
            updateStatus();
        }

        if (merlinx_usb_log_line && (initialLog || ++fLogTicks >= kLogEveryTicks)) {
            fLogTicks = 0U;
            const int32_t tWhole = tempValid ? (tempMc / 1000) : 0;
            const int32_t tFrac  = tempValid ? ((tempMc < 0 ? -tempMc : tempMc) % 1000) / 100 : 0;
            merlinx_usb_log_line(
                "[BATT] %u%% VBAT=%u mV (raw=%u mV) VCDT=%u mV ext=%d chg=%d T=%s%d.%d C\n",
                pct, fSmoothMv, vbatMv, haveVcdt ? vcdtMv : 0U,
                fExternal ? 1 : 0, charging ? 1 : 0,
                tempValid ? "" : "N/A ", tWhole, tFrac);
        }
    }

    static void onPollTimer(OSObject *owner, IOTimerEventSource *sender)
    {
        MerlinxBattery *self = OSDynamicCast(MerlinxBattery, owner);
        if (!self) {
            return;
        }
        self->pollAndPublish(false);
        if (sender) {
            sender->setTimeoutMS(kPollIntervalMs);
        }
    }

public:
    bool startBattery()
    {
        fWorkLoop = IOWorkLoop::workLoop();
        if (!fWorkLoop) {
            return false;
        }
        fPollTimer = IOTimerEventSource::timerEventSource(this, &MerlinxBattery::onPollTimer);
        if (!fPollTimer || fWorkLoop->addEventSource(fPollTimer) != kIOReturnSuccess) {
            return false;
        }

        pollAndPublish(true);
        fPollTimer->setTimeoutMS(kPollIntervalMs);
        return true;
    }
};

OSDefineMetaClassAndStructors(MerlinxBattery, IOPMPowerSource)

static bool gBatteryStarted = false;

extern "C" void merlinx_battery_start(void)
{
    if (gBatteryStarted) {
        return;
    }
    unsigned enable = 1U;
    (void)PE_parse_boot_argn("merlinx-battery", &enable, sizeof(enable));
    if (enable == 0U) {
        if (merlinx_usb_log_line) {
            merlinx_usb_log_line("[BATT] disabled via merlinx-battery=0\n");
        }
        return;
    }

    IOPlatformExpert *platform = IOService::getPlatform();
    if (!platform) {
        return;
    }

    MerlinxBattery *batt = OSTypeAlloc(MerlinxBattery);
    if (!batt || !batt->init() || !batt->attach(platform)) {
        if (batt) {
            batt->release();
        }
        return;
    }
    if (!batt->startBattery()) {
        batt->detach(platform);
        batt->release();
        return;
    }
    batt->release(); /* platform attachment holds the service */
    gBatteryStarted = true;
}
