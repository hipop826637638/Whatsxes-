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
 *   asuskbl color <c>     set the colour (RRGGBB or a name), remembered
 *   asuskbl daemon        per-user agent: F7 cycles off/low/medium/high,
 *                         light off during sleep and display sleep,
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
#include <strings.h>
#include <unistd.h>

static const int kVendorASUS = 0x0B05, kVendorPage = 0xFF31, kReportID = 0x5A;
static const CGKeyCode kKeyF7 = 98;
static IOHIDManagerRef gHID;
static int gLevel = 2;
static uint32_t gColor = 0xFEFFFF; /* white; #FFFFFF renders yellowish on this keyboard */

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
/* UX7602ZM (0b05:8854, RGB): every command is a 64-byte SET_REPORT on
 * feature report 0x5C (wValue 0x035C), whatever its first byte - facts from
 * the zenauracore USB capture (github.com/Novaryu/zenauracore). The keyboard
 * stays dark at any brightness until a colour is set; #FFFFFF renders
 * yellowish, so white is #FEFFFF. */
static IOReturn sendRaw(IOHIDDeviceRef dev, const uint8_t *data, size_t len) {
    uint8_t buf[64] = {0};
    memcpy(buf, data, len < sizeof(buf) ? len : sizeof(buf));
    return IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature, 0x5C, buf, sizeof(buf));
}
static IOReturn sendReport(IOHIDDeviceRef dev, const uint8_t *data, size_t len) { return sendRaw(dev, data, len); }

static int applyLevel(int level, int verbose) {
    static const uint8_t init[] = {0x5A, 'A','S','U','S',' ','T','e','c','h','.','I','n','c','.'};
    const uint8_t r = (uint8_t)(gColor >> 16), g = (uint8_t)(gColor >> 8), b = (uint8_t)gColor;
    const uint8_t white0[] = {0x5C, 0xA0, 0x00, 0x00, r, g, b};
    const uint8_t white1[] = {0x5C, 0xA5, 0x00, 0x00, r, g, b};
    const uint8_t bright[] = {0x5A, 0xBA, 0xC5, 0xC4, (uint8_t)level};
    CFSetRef devs = IOHIDManagerCopyDevices(gHID);
    CFIndex n = devs ? CFSetGetCount(devs) : 0;
    int ok = 0;
    if (n > 0) {
        IOHIDDeviceRef *list = calloc((size_t)n, sizeof(*list));
        CFSetGetValues(devs, (const void **)list);
        for (CFIndex i = 0; i < n; ++i) {
            IOReturn r0 = sendRaw(list[i], init, sizeof(init));
            IOReturn r1 = sendRaw(list[i], white0, sizeof(white0));
            IOReturn r2 = sendRaw(list[i], white1, sizeof(white1));
            IOReturn r3 = sendRaw(list[i], bright, sizeof(bright));
            if (verbose) fprintf(stderr, "asuskbl: interface %ld: init 0x%x, colour %06x 0x%x/0x%x, level %d 0x%x\n", (long)i, r0, (unsigned)gColor, r1, r2, level, r3);
            if (r3 == kIOReturnSuccess) ok = 1;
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
static void saveColor(void) {
    int c = (int)gColor; CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &c);
    CFPreferencesSetAppValue(CFSTR("color"), n, kApp); CFPreferencesAppSynchronize(kApp); CFRelease(n);
}
/* Re-read on every apply so `asuskbl color` / `set` from Terminal reach the
 * running daemon's next key press or wake. */
static void loadLevel(void) {
    CFPreferencesAppSynchronize(kApp);
    Boolean ok = false; CFIndex v = CFPreferencesGetAppIntegerValue(CFSTR("level"), kApp, &ok);
    gLevel = (ok && v >= 0 && v <= 3) ? (int)v : 2;
    ok = false; CFIndex c = CFPreferencesGetAppIntegerValue(CFSTR("color"), kApp, &ok);
    gColor = (ok && c >= 0 && c <= 0xFFFFFF) ? (uint32_t)c : 0xFEFFFF;
}
static int parseColor(const char *arg, uint32_t *out) {
    static const struct { const char *name; uint32_t rgb; } named[] = {
        {"white",0xFEFFFF},{"red",0xFF0000},{"green",0x00FF00},{"blue",0x0000FF},{"cyan",0x00FFFF},
        {"magenta",0xFF00FF},{"yellow",0xFFFF00},{"orange",0xFF8000},{"pink",0xFF4080},{"purple",0x8000FF},{"gold",0xFFB000}};
    for (size_t i = 0; i < sizeof(named)/sizeof(named[0]); ++i) if (!strcasecmp(arg, named[i].name)) { *out = named[i].rgb; return 1; }
    if (arg[0] == '#') ++arg;
    char *end = NULL; unsigned long v = strtoul(arg, &end, 16);
    if (strlen(arg) != 6 || !end || *end || v > 0xFFFFFF) return 0;
    *out = (v == 0xFFFFFF) ? 0xFEFFFF : (uint32_t)v;
    return 1;
}

static CFMachPortRef gTap;
static CGEventRef onKey(CGEventTapProxy proxy, CGEventType type, CGEventRef ev, void *ctx) {
    (void)proxy; (void)ctx;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) { CGEventTapEnable(gTap, true); return ev; }
    if (CGEventGetIntegerValueField(ev, kCGKeyboardEventKeycode) != kKeyF7) return ev;
    if (type == kCGEventKeyDown && !CGEventGetIntegerValueField(ev, kCGKeyboardEventAutorepeat)) {
        loadLevel(); gLevel = (gLevel + 1) % 4; applyLevel(gLevel, 0); saveLevel();
    }
    return NULL; /* swallow F7 */
}

static void reapply(CFRunLoopTimerRef t, void *info) { (void)t; (void)info; loadLevel(); applyLevel(gLevel, 0); }
static void reapplySoon(double seconds) {
    CFRunLoopTimerRef t = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + seconds, 0, 0, 0, reapply, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), t, kCFRunLoopCommonModes); CFRelease(t);
}
static void onMatched(void *ctx, IOReturn r, void *sender, IOHIDDeviceRef dev) { (void)ctx; (void)r; (void)sender; (void)dev; reapplySoon(0.5); }

/* The keyboard keeps USB power while the system sleeps and while the display
 * is off, so the light has to be switched off explicitly. The saved level is
 * left alone and put back on wake / display on. */
static int gDark; /* light switched off for sleep or display sleep */
static void lightOff(void) { gDark = 1; applyLevel(0, 0); }

static io_connect_t gPower;
static void onPower(void *ref, io_service_t s, uint32_t msg, void *arg) {
    (void)ref; (void)s;
    if (msg == kIOMessageSystemWillSleep) { lightOff(); IOAllowPowerChange(gPower, (long)(intptr_t)arg); }
    else if (msg == kIOMessageCanSystemSleep) IOAllowPowerChange(gPower, (long)(intptr_t)arg);
    else if (msg == kIOMessageSystemHasPoweredOn) { gDark = 0; reapplySoon(1.5); reapplySoon(4.0); }
}

static void watchDisplay(CFRunLoopTimerRef t, void *info) {
    (void)t; (void)info;
    int asleep = CGDisplayIsAsleep(CGMainDisplayID());
    if (asleep && !gDark) lightOff();
    else if (!asleep && gDark) { gDark = 0; reapply(NULL, NULL); }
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
        loadLevel(); gLevel = (int)v; saveLevel();
        return applyLevel(gLevel, 1);
    }
    if (argc == 3 && !strcmp(argv[1], "color")) {
        uint32_t c = 0;
        if (!parseColor(argv[2], &c)) { fprintf(stderr, "usage: asuskbl color <RRGGBB | white red green blue cyan magenta yellow orange pink purple gold>\n"); return 2; }
        if (openHID()) return 1;
        loadLevel(); gColor = c; saveColor();
        if (gLevel == 0) { gLevel = 2; saveLevel(); }
        return applyLevel(gLevel, 1);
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
        CFRunLoopTimerRef dt = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 2, 1.0, 0, 0, watchDisplay, NULL);
        CFRunLoopAddTimer(CFRunLoopGetCurrent(), dt, kCFRunLoopCommonModes);
        CFRunLoopRun();
        return 0;
    }
    fprintf(stderr, "usage: asuskbl probe | asuskbl set <0-3> | asuskbl color <RRGGBB|name> | asuskbl daemon\n");
    return 2;
}
