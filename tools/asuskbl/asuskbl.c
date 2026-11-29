/*
 * asuskbl - keyboard backlight helper for ASUS laptops with an internal USB
 * "N-KEY" keyboard (e.g. Zenbook Pro 16X UX7602ZM).
 *
 * These keyboards own their backlight; the firmware's WMI status for the
 * ACPI keyboard backlight (0x00050021) reports it absent. As Linux hid-asus
 * does (register facts only; independent implementation), the level is set
 * with feature report 0x5A on the vendor collection (usage page 0xFF31):
 *   init  : 5A "ASUS Tech.Inc." 00
 *   level : 5A BA C5 C4 <0..3>
 *
 *   asuskbl probe         list matching HID interfaces
 *   asuskbl set <0-3>     set one level (0 off, 1 low, 2 medium, 3 high)
 *   asuskbl daemon        per-user agent: F7 cycles off/low/medium/high,
 *                         remembers the level, re-applies it at start, after
 *                         wake and when the keyboard re-enumerates
 *
 * No root needed. The daemon's F7 event tap needs Accessibility permission;
 * opening the keyboard may need Input Monitoring.
 */
#include <ApplicationServices/ApplicationServices.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <IOKit/IOMessage.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const int kVendorASUS = 0x0B05, kVendorPage = 0xFF31, kReportID = 0x5A;
static const CGKeyCode kKeyF7 = 98;
static IOHIDManagerRef gHID;
static int gLevel = 2;

static void setMatch(IOHIDManagerRef m) {
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef v = CFNumberCreate(NULL, kCFNumberIntType, &kVendorASUS);
    CFNumberRef p = CFNumberCreate(NULL, kCFNumberIntType, &kVendorPage);
    CFDictionarySetValue(d, CFSTR(kIOHIDVendorIDKey), v);
    CFDictionarySetValue(d, CFSTR(kIOHIDPrimaryUsagePageKey), p);
    IOHIDManagerSetDeviceMatching(m, d);
    CFRelease(v); CFRelease(p); CFRelease(d);
}

static long featureSize(IOHIDDeviceRef dev) {
    long size = 0; CFTypeRef v = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDMaxFeatureReportSizeKey));
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberLongType, &size);
    return (size >= 16 && size <= 256) ? size : 16;
}
static long intProp(IOHIDDeviceRef dev, CFStringRef key) {
    long x = -1; CFTypeRef v = IOHIDDeviceGetProperty(dev, key);
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberLongType, &x);
    return x;
}
/* Report buffers start with the report ID and are padded to the device's
 * feature report size (Linux uses 16; some keyboards declare 64). */
static IOReturn sendReport(IOHIDDeviceRef dev, const uint8_t *data, size_t len) {
    uint8_t buf[256] = {0}; long size = featureSize(dev);
    memcpy(buf, data, len < (size_t)size ? len : (size_t)size);
    return IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature, data[0], buf, size);
}

static int applyLevel(int level, int verbose) {
    static const uint8_t init[] = {0x5A, 'A','S','U','S',' ','T','e','c','h','.','I','n','c','.', 0x00};
    static const uint8_t init5d[] = {0x5D, 'A','S','U','S',' ','T','e','c','h','.','I','n','c','.', 0x00};
    static const uint8_t init5e[] = {0x5E, 'A','S','U','S',' ','T','e','c','h','.','I','n','c','.', 0x00};
    const uint8_t set[] = {0x5A, 0xBA, 0xC5, 0xC4, (uint8_t)level};
    CFSetRef devs = IOHIDManagerCopyDevices(gHID);
    CFIndex n = devs ? CFSetGetCount(devs) : 0;
    int ok = 0;
    if (n > 0) {
        IOHIDDeviceRef *list = calloc((size_t)n, sizeof(*list));
        CFSetGetValues(devs, (const void **)list);
        for (CFIndex i = 0; i < n; ++i) {
            /* N-KEY keyboards also expect the LED report IDs initialised. */
            sendReport(list[i], init5d, sizeof(init5d));
            sendReport(list[i], init5e, sizeof(init5e));
            IOReturn r1 = sendReport(list[i], init, sizeof(init));
            IOReturn r2 = sendReport(list[i], set, sizeof(set));
            if (verbose) fprintf(stderr, "asuskbl: interface %ld: init 0x%x, level 0x%x\n", (long)i, r1, r2);
            if (r2 == kIOReturnSuccess) ok = 1;
        }
        free(list);
    }
    if (devs) CFRelease(devs);
    if (!ok && verbose) fprintf(stderr, "asuskbl: no ASUS vendor HID interface accepted the report (%ld found)\n", (long)n);
    return ok ? 0 : 1;
}

static int openHID(void) {
    gHID = IOHIDManagerCreate(NULL, kIOHIDOptionsTypeNone);
    setMatch(gHID);
    IOReturn r = IOHIDManagerOpen(gHID, kIOHIDOptionsTypeNone);
    if (r != kIOReturnSuccess) { fprintf(stderr, "asuskbl: cannot open HID (0x%x) - allow asuskbl in Input Monitoring\n", r); return 1; }
    return 0;
}

static CFStringRef kApp = CFSTR("local.asuskbl");
static void saveLevel(void) {
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &gLevel);
    CFPreferencesSetAppValue(CFSTR("level"), n, kApp); CFPreferencesAppSynchronize(kApp); CFRelease(n);
}
static void loadLevel(void) {
    Boolean ok = false; CFIndex v = CFPreferencesGetAppIntegerValue(CFSTR("level"), kApp, &ok);
    gLevel = (ok && v >= 0 && v <= 3) ? (int)v : 2;
}

static CFMachPortRef gTap;
static CGEventRef onKey(CGEventTapProxy proxy, CGEventType type, CGEventRef ev, void *ctx) {
    (void)proxy; (void)ctx;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) { CGEventTapEnable(gTap, true); return ev; }
    if (CGEventGetIntegerValueField(ev, kCGKeyboardEventKeycode) != kKeyF7) return ev;
    if (type == kCGEventKeyDown && !CGEventGetIntegerValueField(ev, kCGKeyboardEventAutorepeat)) {
        gLevel = (gLevel + 1) % 4; applyLevel(gLevel, 0); saveLevel();
    }
    return NULL; /* swallow F7 */
}

static void reapply(CFRunLoopTimerRef t, void *info) { (void)t; (void)info; applyLevel(gLevel, 0); }
static void reapplySoon(double seconds) {
    CFRunLoopTimerRef t = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + seconds, 0, 0, 0, reapply, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), t, kCFRunLoopCommonModes); CFRelease(t);
}
static void onMatched(void *ctx, IOReturn r, void *sender, IOHIDDeviceRef dev) { (void)ctx; (void)r; (void)sender; (void)dev; reapplySoon(0.5); }

static io_connect_t gPower;
static void onPower(void *ref, io_service_t s, uint32_t msg, void *arg) {
    (void)ref; (void)s;
    if (msg == kIOMessageCanSystemSleep || msg == kIOMessageSystemWillSleep) IOAllowPowerChange(gPower, (long)(intptr_t)arg);
    else if (msg == kIOMessageSystemHasPoweredOn) { reapplySoon(1.5); reapplySoon(4.0); }
}

int main(int argc, char **argv) {
    if (geteuid() == 0 && getuid() != 0) { if (seteuid(getuid()) != 0) return 1; } /* never keep setuid */
    if (argc == 2 && !strcmp(argv[1], "probe")) {
        if (openHID()) return 1;
        CFSetRef devs = IOHIDManagerCopyDevices(gHID);
        CFIndex n = devs ? CFSetGetCount(devs) : 0;
        printf("ASUS vendor HID interfaces: %ld\n", (long)n);
        if (n > 0) {
            IOHIDDeviceRef *list = calloc((size_t)n, sizeof(*list));
            CFSetGetValues(devs, (const void **)list);
            for (CFIndex i = 0; i < n; ++i) {
                static const uint8_t init[] = {0x5A, 'A','S','U','S',' ','T','e','c','h','.','I','n','c','.', 0x00};
                static const uint8_t query[] = {0x5A, 0x05, 0x20, 0x31, 0x00, 0x08};
                printf(" [%ld] product 0x%04lx usage 0x%lx:0x%lx featureSize %ld\n", (long)i,
                       intProp(list[i], CFSTR(kIOHIDProductIDKey)), intProp(list[i], CFSTR(kIOHIDPrimaryUsagePageKey)),
                       intProp(list[i], CFSTR(kIOHIDPrimaryUsageKey)), featureSize(list[i]));
                sendReport(list[i], init, sizeof(init));
                IOReturn w = sendReport(list[i], query, sizeof(query));
                uint8_t rd[256] = {0x5A}; CFIndex rl = featureSize(list[i]);
                IOReturn g = IOHIDDeviceGetReport(list[i], kIOHIDReportTypeFeature, 0x5A, rd, &rl);
                printf("     functions query: set 0x%x get 0x%x len %ld:", w, g, (long)rl);
                for (CFIndex b = 0; b < rl && b < 16; ++b) printf(" %02x", rd[b]);
                printf("\n");
            }
            free(list);
        }
        if (devs) CFRelease(devs);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "set")) {
        char *end = NULL; long v = strtol(argv[2], &end, 10);
        if (!end || *end || v < 0 || v > 3) { fprintf(stderr, "usage: asuskbl set <0-3>\n"); return 2; }
        if (openHID()) return 1;
        return applyLevel((int)v, 1);
    }
    if (argc == 2 && !strcmp(argv[1], "daemon")) {
        if (openHID()) return 1;
        loadLevel();
        IOHIDManagerRegisterDeviceMatchingCallback(gHID, onMatched, NULL);
        IOHIDManagerScheduleWithRunLoop(gHID, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
        IONotificationPortRef port = NULL; io_object_t notifier = 0;
        gPower = IORegisterForSystemPower(NULL, &port, onPower, &notifier);
        if (gPower) CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(port), kCFRunLoopDefaultMode);
        gTap = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                                CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventKeyUp), onKey, NULL);
        if (!gTap) { fprintf(stderr, "asuskbl: no event tap - allow /usr/local/bin/asuskbl in Accessibility\n"); return 3; }
        CFRunLoopSourceRef src = CFMachPortCreateRunLoopSource(NULL, gTap, 0);
        CFRunLoopAddSource(CFRunLoopGetCurrent(), src, kCFRunLoopCommonModes);
        CGEventTapEnable(gTap, true);
        reapplySoon(0.5);
        CFRunLoopRun();
        return 0;
    }
    fprintf(stderr, "usage: asuskbl probe | asuskbl set <0-3> | asuskbl daemon\n");
    return 2;
}
