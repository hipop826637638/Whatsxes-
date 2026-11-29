/*
 * asuskbl - keyboard backlight helper for ASUS laptops running AsusSMC.
 *
 * AsusSMC exposes the keyboard backlight as the SMC key LKSB (two bytes;
 * level L in 0..255 is written as {L, 0}) and forwards writes to the
 * firmware through ATKD.SKBV. macOS never writes LKSB on T2-model SMBIOS,
 * so this tool does:
 *
 *   asuskbl set <0-255>   write one level
 *   asuskbl daemon        per-user agent: F7 cycles off/low/medium/high,
 *                         the level is remembered and re-applied at start
 *                         and after wake
 *
 * Installed setuid root because AppleSMC refuses unprivileged writes. The
 * daemon drops to the invoking user immediately and only regains root for
 * the SMC write itself. The event tap needs Accessibility permission.
 */
#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <IOKit/IOMessage.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct { char major, minor, build, reserved; uint16_t release; } SMCVersion;
typedef struct { uint16_t version, length; uint32_t cpuPLimit, gpuPLimit, memPLimit; } SMCPLimit;
typedef struct { uint32_t dataSize, dataType; uint8_t dataAttributes; } SMCKeyInfo;
typedef struct {
    uint32_t key; SMCVersion vers; SMCPLimit pLimit; SMCKeyInfo keyInfo;
    uint8_t result, status, data8; uint32_t data32; uint8_t bytes[32];
} SMCKeyData;

enum { kSMCUserClient = 2, kSMCReadKeyInfo = 9, kSMCWriteBytes = 6 };
static const uint8_t kLevels[] = {0x00, 0x40, 0x99, 0xFF}; /* off, low, medium, high */
static const CGKeyCode kKeyF7 = 98;
static int gIndex = 0;
static uid_t gUser;

static int smcWriteLKSB(uint8_t level) {
    int rc = 1;
    if (seteuid(0) != 0) { fprintf(stderr, "asuskbl: not installed setuid root\n"); return 1; }
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSMC"));
    io_connect_t conn = 0;
    if (svc && IOServiceOpen(svc, mach_task_self(), 0, &conn) == KERN_SUCCESS) {
        SMCKeyData in, out; size_t outSize = sizeof(out);
        memset(&in, 0, sizeof(in)); memset(&out, 0, sizeof(out));
        in.key = ('L' << 24) | ('K' << 16) | ('S' << 8) | 'B';
        in.data8 = kSMCReadKeyInfo;
        if (IOConnectCallStructMethod(conn, kSMCUserClient, &in, sizeof(in), &out, &outSize) == KERN_SUCCESS &&
            out.result == 0 && out.keyInfo.dataSize == 2) {
            in.data8 = kSMCWriteBytes;
            in.keyInfo.dataSize = 2;
            in.bytes[0] = level; in.bytes[1] = 0;
            outSize = sizeof(out); memset(&out, 0, sizeof(out));
            if (IOConnectCallStructMethod(conn, kSMCUserClient, &in, sizeof(in), &out, &outSize) == KERN_SUCCESS &&
                out.result == 0) rc = 0;
        }
        if (rc) fprintf(stderr, "asuskbl: SMC key LKSB not writable (is AsusSMC loaded?)\n");
        IOServiceClose(conn);
    } else fprintf(stderr, "asuskbl: AppleSMC not available\n");
    if (svc) IOObjectRelease(svc);
    if (seteuid(gUser) != 0) _exit(1);
    return rc;
}

static CFStringRef kApp = CFSTR("local.asuskbl");
static void saveIndex(void) {
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &gIndex);
    CFPreferencesSetAppValue(CFSTR("level"), n, kApp); CFPreferencesAppSynchronize(kApp); CFRelease(n);
}
static void loadIndex(void) {
    Boolean ok = false; CFIndex v = CFPreferencesGetAppIntegerValue(CFSTR("level"), kApp, &ok);
    gIndex = (ok && v >= 0 && v < (CFIndex)sizeof(kLevels)) ? (int)v : 2;
}

static CFMachPortRef gTap;
static CGEventRef onKey(CGEventTapProxy proxy, CGEventType type, CGEventRef ev, void *ctx) {
    (void)proxy; (void)ctx;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        CGEventTapEnable(gTap, true); return ev;
    }
    if (CGEventGetIntegerValueField(ev, kCGKeyboardEventKeycode) != kKeyF7) return ev;
    if (type == kCGEventKeyDown && !CGEventGetIntegerValueField(ev, kCGKeyboardEventAutorepeat)) {
        gIndex = (gIndex + 1) % (int)sizeof(kLevels);
        smcWriteLKSB(kLevels[gIndex]); saveIndex();
    }
    return NULL; /* swallow F7 */
}

static io_connect_t gPower;
static void onPower(void *ref, io_service_t s, natural_t msg, void *arg) {
    (void)ref; (void)s;
    if (msg == kIOMessageCanSystemSleep || msg == kIOMessageSystemWillSleep) IOAllowPowerChange(gPower, (long)arg);
    else if (msg == kIOMessageSystemHasPoweredOn) { sleep(1); smcWriteLKSB(kLevels[gIndex]); }
}

int main(int argc, char **argv) {
    gUser = getuid();
    if (seteuid(gUser) != 0) return 1;
    if (argc == 3 && !strcmp(argv[1], "set")) {
        char *end = NULL; long v = strtol(argv[2], &end, 10);
        if (!end || *end || v < 0 || v > 255) { fprintf(stderr, "usage: asuskbl set <0-255>\n"); return 2; }
        return smcWriteLKSB((uint8_t)v);
    }
    if (argc == 2 && !strcmp(argv[1], "daemon")) {
        loadIndex(); smcWriteLKSB(kLevels[gIndex]);
        IONotificationPortRef port = NULL; io_object_t notifier = 0;
        gPower = IORegisterForSystemPower(NULL, &port, onPower, &notifier);
        if (gPower) CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(port), kCFRunLoopDefaultMode);
        gTap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                                CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp), onKey, NULL);
        if (!gTap) { fprintf(stderr, "asuskbl: no event tap - allow /usr/local/bin/asuskbl in Accessibility\n"); return 3; }
        CFRunLoopSourceRef src = CFMachPortCreateRunLoopSource(NULL, gTap, 0);
        CFRunLoopAddSource(CFRunLoopGetCurrent(), src, kCFRunLoopCommonModes);
        CGEventTapEnable(gTap, true);
        CFRunLoopRun();
        return 0;
    }
    fprintf(stderr, "usage: asuskbl set <0-255> | asuskbl daemon\n");
    return 2;
}
