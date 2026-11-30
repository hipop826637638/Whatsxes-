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
 * Registry properties (ioreg -rc AsusFan):
 *   CPUFanRPM, GPUFanRPM, FanMode, FanModeName
 * Set the mode from user space with IORegistryEntrySetCFProperty
 * (key "FanMode", number 0-2) - tools/asusfan/asusfan.c does this.
 * Boot argument asusfan=N picks the mode at boot.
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

#define LOG(fmt, ...) IOLog("AsusFan: " fmt "\n", ##__VA_ARGS__)

static const uint32_t kDSTS = 0x53545344;
static const uint32_t kDEVS = 0x53564544;
static const uint32_t kDevCpuFan = 0x00110013;
static const uint32_t kDevGpuFan = 0x00110014;
static const uint32_t kDevPolicy = 0x00110019;
static const uint32_t kPollMs = 2000;

static const char *modeName(uint32_t m) {
    switch (m) {
        case 0: return "standard";
        case 1: return "whisper";
        case 2: return "performance";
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

    bool wmi(uint32_t method, uint32_t a0, uint32_t a1, uint32_t *out);
    uint32_t fanRpm(uint32_t dev);
    void refresh();
    IOReturn setModeGated(uint32_t mode);
    static void onTimer(OSObject *owner, IOTimerEventSource *sender);
    static IOReturn gatedSetMode(OSObject *owner, void *arg0, void *, void *, void *);

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setProperties(OSObject *properties) override;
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

void AsusFan::refresh() {
    setProperty("CPUFanRPM", fanRpm(kDevCpuFan), 32);
    setProperty("GPUFanRPM", fanRpm(kDevGpuFan), 32);
    if (hasPolicy) {
        uint32_t v = 0;
        if (wmi(kDSTS, kDevPolicy, 0, &v)) {
            uint32_t mode = v & 0xFF;
            setProperty("FanMode", mode, 32);
            setProperty("FanModeName", modeName(mode));
        }
    }
}

void AsusFan::onTimer(OSObject *owner, IOTimerEventSource *sender) {
    auto self = OSDynamicCast(AsusFan, owner);
    if (!self) return;
    self->refresh();
    sender->setTimeoutMS(kPollMs);
}

IOReturn AsusFan::setModeGated(uint32_t mode) {
    if (!hasPolicy) return kIOReturnUnsupported;
    if (mode > 2) return kIOReturnBadArgument;
    uint32_t res = 0;
    if (!wmi(kDEVS, kDevPolicy, mode, &res)) return kIOReturnError;
    LOG("fan mode -> %s (firmware answered %u)", modeName(mode), res);
    refresh();
    return kIOReturnSuccess;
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
    if (hasPolicy && PE_parse_boot_argn("asusfan", &bootMode, sizeof(bootMode)) && bootMode <= 2)
        gate->runAction(&AsusFan::gatedSetMode, reinterpret_cast<void *>(static_cast<uintptr_t>(bootMode)));

    refresh();
    timer->setTimeoutMS(kPollMs);
    registerService();
    return true;
}

void AsusFan::stop(IOService *provider) {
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
    uint32_t mode = 0xFF;
    if (auto n = OSDynamicCast(OSNumber, dict->getObject("FanMode"))) {
        mode = n->unsigned32BitValue();
    } else if (auto s = OSDynamicCast(OSString, dict->getObject("FanMode"))) {
        for (uint32_t m = 0; m <= 2; m++)
            if (s->isEqualTo(modeName(m))) mode = m;
    } else {
        return kIOReturnUnsupported;
    }
    if (mode > 2) return kIOReturnBadArgument;
    return gate->runAction(&AsusFan::gatedSetMode, reinterpret_cast<void *>(static_cast<uintptr_t>(mode)));
}
