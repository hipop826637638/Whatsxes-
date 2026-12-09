/*
 * AsusFan: fan speed readout and fan mode (Standard / Whisper / Performance)
 * for ASUS laptops whose ATK WMI device exposes the "Vivo" thermal policy
 * (device 0x00110019), such as the Zenbook Pro 16X UX7602ZM.
 *
 * Talks to the firmware the same way MyASUS and Linux asus-wmi do: through
 * \_SB.ATKD.WMNB with DSTS (read) and DEVS (write).
 *
 *   0x00110013  CPU fan, DSTS returns 0x10000 + rpm/100
 *   0x00110014  second fan, same format, 0 when absent
 *   0x00110019  thermal policy, 0 standard, 1 whisper, 2 performance
 *
 * Mode 3, "cool", is ours: the firmware's Performance policy plus a
 * temperature rule. When the CPU package reaches FanBoostOn degrees the fans
 * are switched to full speed (DEVS 0x00110013 = 1, the switch Linux asus-wmi
 * uses for pwm1_enable 0); at FanBoostOff they go back to the firmware's own
 * control. The firmware offers no finer curve than that on this model.
 * Mode 4, "max", is Performance with the fans held at full speed until
 * another mode is chosen (re-applied after wake).
 * Leaving the mode, stopping, sleeping or shutting down always hands the fans
 * back to the firmware.
 *
 *   0x00120057  battery charge limit (DEVS with a percentage, as MyASUS
 *               "battery care" and Linux charge_control_end_threshold do).
 *               The EC can forget it, so it is applied at boot and again
 *               after every wake. 100 means no limit. On the UX7602ZM the
 *               EC only honours the MyASUS presets 60 / 80 / 100 and
 *               silently ignores other values, so only those are accepted.
 *
 * Registry properties (ioreg -rc AsusFan):
 *   CPUFanRPM, GPUFanRPM, CPUTemp, FanMode, FanModeName, FanBoostOn,
 *   FanBoostOff, FanFullSpeed, ChargeLimit
 * Set from user space with IORegistryEntrySetCFProperties: "FanMode" (0-4 or
 * a name), "FanBoostOn" / "FanBoostOff" (degrees C), "ChargeLimit" (60, 80 or 100)
 * - tools/asusfan/asusfan.c.
 * Boot arguments: asusfan=N picks the mode at boot, asusfanon=/asusfanoff=
 * the thresholds, asuschg=N the charge limit (60, 80 or 100).
 */

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <i386/proc_reg.h>

#define LOG(fmt, ...) IOLog("AsusFan: " fmt "\n", ##__VA_ARGS__)

static const uint32_t kDSTS = 0x53545344;
static const uint32_t kDEVS = 0x53564544;
static const uint32_t kDevCpuFan = 0x00110013;
static const uint32_t kDevGpuFan = 0x00110014;
static const uint32_t kDevPolicy = 0x00110019;
static const uint32_t kDevChargeLimit = 0x00120057;
static const uint32_t kPollMs = 2000;
static const uint32_t kModeCool = 3;
static const uint32_t kModeMax = 4;   // Performance + fans held at full speed
static const uint32_t kMsrTempTarget = 0x1A2;
static const uint32_t kMsrPkgThermStatus = 0x1B1;

static const char *modeName(uint32_t m) {
    switch (m) {
        case 0: return "standard";
        case 1: return "whisper";
        case 2: return "performance";
        case 3: return "cool";
        case 4: return "max";
        default: return "unknown";
    }
}

class AsusFan : public IOService {
    OSDeclareDefaultStructors(AsusFan)

    IOACPIPlatformDevice *atk {nullptr};
    IOWorkLoop *loop {nullptr};
    IOTimerEventSource *timer {nullptr};
    IOCommandGate *gate {nullptr};
    bool hasPolicy {false};
    uint32_t mode {0};          // what we report: 0-2 firmware, 3 cool
    bool fullSpeed {false};
    uint32_t boostOn {75}, boostOff {65};
    uint32_t tjMax {100};
    uint32_t chargeLimit {0};   // 0: never set, leave the firmware alone
    volatile bool chargePending {false};

    uint32_t cpuTemp();
    void setFullSpeed(bool on);
    IOReturn setThresholds(uint32_t on, uint32_t off);
    static IOReturn gatedThresholds(OSObject *owner, void *a0, void *a1, void *, void *);
    IOReturn sleepGated() { fullSpeed = true; setFullSpeed(false); return kIOReturnSuccess; }

    bool wmi(uint32_t method, uint32_t a0, uint32_t a1, uint32_t *out);
    uint32_t fanRpm(uint32_t dev);
    void refresh();
    IOReturn setModeGated(uint32_t mode);
    IOReturn setChargeLimit(uint32_t pct);
    static IOReturn gatedCharge(OSObject *owner, void *a0, void *, void *, void *);
    static void onTimer(OSObject *owner, IOTimerEventSource *sender);
    static IOReturn gatedSetMode(OSObject *owner, void *arg0, void *, void *, void *);

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setProperties(OSObject *properties) override;
    IOReturn setPowerState(unsigned long state, IOService *device) override;
    void systemWillShutdown(IOOptionBits spec) override;
};

OSDefineMetaClassAndStructors(AsusFan, IOService)

bool AsusFan::wmi(uint32_t method, uint32_t a0, uint32_t a1, uint32_t *out) {
    uint32_t args[2] = {a0, a1};
    OSObject *params[3] = {
        OSNumber::withNumber(0ULL, 32),
        OSNumber::withNumber(method, 32),
        OSData::withBytes(args, sizeof(args)),
    };
    UInt32 val = 0;
    IOReturn r = atk->evaluateInteger("WMNB", &val, params, 3);
    for (auto p : params) if (p) p->release();
    if (r != kIOReturnSuccess) return false;
    if (out) *out = val;
    return true;
}

uint32_t AsusFan::fanRpm(uint32_t dev) {
    uint32_t v = 0;
    if (!wmi(kDSTS, dev, 0, &v) || !(v & 0x10000)) return 0;
    return (v & 0xFFFF) * 100;
}

uint32_t AsusFan::cpuTemp() {
    uint64_t st = rdmsr64(kMsrPkgThermStatus);
    if (!(st & (1ULL << 31))) return 0;            // reading not valid
    uint32_t below = (uint32_t)((st >> 16) & 0x7F);
    return below < tjMax ? tjMax - below : 0;
}

void AsusFan::setFullSpeed(bool on) {
    if (on == fullSpeed) return;
    uint32_t res = 0;
    if (wmi(kDEVS, kDevCpuFan, on ? 1 : 0, &res)) {
        fullSpeed = on;
        LOG("fans %s (firmware answered %u)", on ? "full speed" : "back to firmware control", res);
    }
}

void AsusFan::refresh() {
    uint32_t t = cpuTemp();
    setProperty("CPUTemp", t, 32);
    setProperty("CPUFanRPM", fanRpm(kDevCpuFan), 32);
    setProperty("GPUFanRPM", fanRpm(kDevGpuFan), 32);
    if (mode == kModeMax && !fullSpeed) setFullSpeed(true);   // also re-applies after wake
    if (chargePending && chargeLimit) setChargeLimit(chargeLimit);  // after wake
    if (mode == kModeCool && t) {
        if (!fullSpeed && t >= boostOn) setFullSpeed(true);
        else if (fullSpeed && t <= boostOff) setFullSpeed(false);
    }
    if (hasPolicy && mode != kModeCool && mode != kModeMax) {
        uint32_t v = 0;
        if (wmi(kDSTS, kDevPolicy, 0, &v)) mode = v & 0xFF;
    }
    setProperty("FanMode", mode, 32);
    setProperty("FanModeName", modeName(mode));
    setProperty("FanFullSpeed", fullSpeed);
    setProperty("FanBoostOn", boostOn, 32);
    setProperty("FanBoostOff", boostOff, 32);
}

void AsusFan::onTimer(OSObject *owner, IOTimerEventSource *sender) {
    auto self = OSDynamicCast(AsusFan, owner);
    if (!self) return;
    self->refresh();
    sender->setTimeoutMS(kPollMs);
}

IOReturn AsusFan::setModeGated(uint32_t newMode) {
    if (!hasPolicy) return kIOReturnUnsupported;
    if (newMode > kModeMax) return kIOReturnBadArgument;
    uint32_t policy = newMode >= kModeCool ? 2 : newMode;
    uint32_t res = 0;
    if (!wmi(kDEVS, kDevPolicy, policy, &res)) return kIOReturnError;
    mode = newMode;
    if (newMode == kModeMax) setFullSpeed(true);
    else if (newMode != kModeCool) setFullSpeed(false);
    LOG("fan mode -> %s (firmware answered %u)", modeName(mode), res);
    refresh();
    return kIOReturnSuccess;
}

IOReturn AsusFan::setThresholds(uint32_t on, uint32_t off) {
    if (on < 50 || on > 95 || off < 40 || off + 3 > on) return kIOReturnBadArgument;
    boostOn = on; boostOff = off;
    LOG("cool mode thresholds: full speed at %u C, back at %u C", on, off);
    refresh();
    return kIOReturnSuccess;
}

IOReturn AsusFan::gatedThresholds(OSObject *owner, void *a0, void *a1, void *, void *) {
    auto self = OSDynamicCast(AsusFan, owner);
    if (!self) return kIOReturnError;
    return self->setThresholds((uint32_t)(uintptr_t)a0, (uint32_t)(uintptr_t)a1);
}

IOReturn AsusFan::setPowerState(unsigned long state, IOService *) {
    // Hand the fans back to the firmware across sleep; refresh() re-applies
    // the cool rule and the charge limit after wake.
    if (state == 0 && gate) gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &AsusFan::sleepGated));
    else if (state != 0) chargePending = true;
    return kIOPMAckImplied;
}

IOReturn AsusFan::setChargeLimit(uint32_t pct) {
    if (pct != 60 && pct != 80 && pct != 100) return kIOReturnBadArgument;
    uint32_t res = 0;
    chargePending = false;
    if (!wmi(kDEVS, kDevChargeLimit, pct, &res)) {
        LOG("charge limit %u%%: WMNB call failed", pct);
        return kIOReturnError;
    }
    if (pct != chargeLimit) LOG("charge limit -> %u%% (firmware answered %u)", pct, res);
    chargeLimit = pct;
    setProperty("ChargeLimit", chargeLimit, 32);
    return kIOReturnSuccess;
}

IOReturn AsusFan::gatedCharge(OSObject *owner, void *a0, void *, void *, void *) {
    auto self = OSDynamicCast(AsusFan, owner);
    if (!self) return kIOReturnError;
    return self->setChargeLimit((uint32_t)(uintptr_t)a0);
}

void AsusFan::systemWillShutdown(IOOptionBits spec) {
    if (gate) gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &AsusFan::sleepGated));
    IOService::systemWillShutdown(spec);
}

IOReturn AsusFan::gatedSetMode(OSObject *owner, void *arg0, void *, void *, void *) {
    auto self = OSDynamicCast(AsusFan, owner);
    if (!self) return kIOReturnError;
    return self->setModeGated(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg0)));
}

IOService *AsusFan::probe(IOService *provider, SInt32 *score) {
    auto dev = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!dev || dev->validateObject("WMNB") != kIOReturnSuccess) return nullptr;
    OSObject *uid = nullptr;
    if (dev->evaluateObject("_UID", &uid) == kIOReturnSuccess && uid) {
        auto s = OSDynamicCast(OSString, uid);
        bool ok = s && s->isEqualTo("ATK");
        uid->release();
        if (!ok) return nullptr;
    }
    return IOService::probe(provider, score);
}

bool AsusFan::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    atk = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!atk) return false;
    atk->retain();

    uint32_t v = 0;
    hasPolicy = wmi(kDSTS, kDevPolicy, 0, &v) && (v & 0x10000);
    setProperty("FanModeSupported", hasPolicy);
    LOG("started, thermal policy %s (DSTS 0x%x), CPU fan %u rpm",
        hasPolicy ? "present" : "absent", v, fanRpm(kDevCpuFan));

    uint32_t tj = (uint32_t)((rdmsr64(kMsrTempTarget) >> 16) & 0xFF);
    if (tj >= 70 && tj <= 125) tjMax = tj;
    uint32_t arg = 0;
    if (PE_parse_boot_argn("asusfanon", &arg, sizeof(arg))) boostOn = arg;
    if (PE_parse_boot_argn("asusfanoff", &arg, sizeof(arg))) boostOff = arg;
    if (boostOn < 50 || boostOn > 95 || boostOff < 40 || boostOff + 3 > boostOn) { boostOn = 75; boostOff = 65; }
    LOG("TjMax %u C, package now %u C", tjMax, cpuTemp());

    loop = IOWorkLoop::workLoop();
    if (!loop) return false;
    gate = IOCommandGate::commandGate(this);
    timer = IOTimerEventSource::timerEventSource(this, &AsusFan::onTimer);
    if (!gate || !timer || loop->addEventSource(gate) != kIOReturnSuccess ||
        loop->addEventSource(timer) != kIOReturnSuccess) {
        LOG("work loop setup failed");
        return false;
    }

    uint32_t bootMode = 0;
    if (hasPolicy) {
        uint32_t v = 0;
        if (wmi(kDSTS, kDevPolicy, 0, &v)) mode = v & 0xFF;
    }
    if (hasPolicy && PE_parse_boot_argn("asusfan", &bootMode, sizeof(bootMode)) && bootMode <= kModeMax)
        gate->runAction(&AsusFan::gatedSetMode, reinterpret_cast<void *>(static_cast<uintptr_t>(bootMode)));
    uint32_t chg = 0;
    if (PE_parse_boot_argn("asuschg", &chg, sizeof(chg)) && (chg == 60 || chg == 80 || chg == 100))
        gate->runAction(&AsusFan::gatedCharge, (void *)(uintptr_t)chg);

    static IOPMPowerState states[2] = {
        {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {kIOPMPowerStateVersion1, kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    PMinit();
    provider->joinPMtree(this);
    registerPowerDriver(this, states, 2);

    refresh();
    timer->setTimeoutMS(kPollMs);
    registerService();
    return true;
}

void AsusFan::stop(IOService *provider) {
    if (gate) gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &AsusFan::sleepGated));
    PMstop();
    if (timer) {
        timer->cancelTimeout();
        if (loop) loop->removeEventSource(timer);
        OSSafeReleaseNULL(timer);
    }
    if (gate) {
        if (loop) loop->removeEventSource(gate);
        OSSafeReleaseNULL(gate);
    }
    OSSafeReleaseNULL(loop);
    OSSafeReleaseNULL(atk);
    IOService::stop(provider);
}

IOReturn AsusFan::setProperties(OSObject *properties) {
    auto dict = OSDynamicCast(OSDictionary, properties);
    if (!dict) return kIOReturnBadArgument;
    if (auto c = OSDynamicCast(OSNumber, dict->getObject("ChargeLimit"))) {
        IOReturn r = gate->runAction(&AsusFan::gatedCharge, (void *)(uintptr_t)c->unsigned32BitValue());
        if (r != kIOReturnSuccess || (!dict->getObject("FanMode") && !dict->getObject("FanBoostOn") && !dict->getObject("FanBoostOff"))) return r;
    }
    auto on = OSDynamicCast(OSNumber, dict->getObject("FanBoostOn"));
    auto off = OSDynamicCast(OSNumber, dict->getObject("FanBoostOff"));
    if (on || off) {
        uint32_t a = on ? on->unsigned32BitValue() : boostOn, b = off ? off->unsigned32BitValue() : boostOff;
        IOReturn r = gate->runAction(&AsusFan::gatedThresholds, (void *)(uintptr_t)a, (void *)(uintptr_t)b);
        if (r != kIOReturnSuccess || !dict->getObject("FanMode")) return r;
    }
    uint32_t mode = 0xFF;
    if (auto n = OSDynamicCast(OSNumber, dict->getObject("FanMode"))) {
        mode = n->unsigned32BitValue();
    } else if (auto s = OSDynamicCast(OSString, dict->getObject("FanMode"))) {
        for (uint32_t m = 0; m <= kModeMax; m++)
            if (s->isEqualTo(modeName(m))) mode = m;
    } else {
        return kIOReturnUnsupported;
    }
    if (mode > kModeMax) return kIOReturnBadArgument;
    return gate->runAction(&AsusFan::gatedSetMode, reinterpret_cast<void *>(static_cast<uintptr_t>(mode)));
}
