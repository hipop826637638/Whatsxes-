/*
 * asusfan: show fan speeds and switch the ASUS fan mode through AsusFan.kext.
 *
 *   asusfan                      show CPU/GPU fan rpm and the current mode
 *   asusfan watch                show them every 2 s (Ctrl-C to stop)
 *   asusfan standard|whisper|performance
 *                                switch the firmware mode (as MyASUS does)
 *   asusfan cool [ON OFF]        Performance, plus fans at full speed from ON
 *                                degrees C until the CPU is back at OFF
 *                                (default 75 / 65)
 *   asusfan max                  Performance with the fans at full speed until
 *                                another mode is chosen
 *   asusfan charge N             stop charging the battery at N %: 60, 80 or
 *                                100 (no limit), the MyASUS presets - the EC
 *                                ignores other values; add asuschg=N to
 *                                boot-args to keep it after a restart
 *
 * The mode lasts until the next restart; add asusfan=0/1/2/3 to boot-args to
 * pick it at boot (0 standard, 1 whisper, 2 performance, 3 cool, 4 max), and
 * asusfanon=/asusfanoff= for the cool thresholds.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>

static io_service_t findDriver(void) {
    io_service_t s = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("AsusFan"));
    if (!s) fprintf(stderr, "AsusFan.kext is not loaded (check OpenCore Kernel > Add)\n");
    return s;
}

static long numProp(io_service_t s, const char *key) {
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFTypeRef v = IORegistryEntryCreateCFProperty(s, k, NULL, 0);
    CFRelease(k);
    long out = -1;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberLongType, &out);
    if (v) CFRelease(v);
    return out;
}

static void strProp(io_service_t s, const char *key, char *buf, size_t len) {
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFTypeRef v = IORegistryEntryCreateCFProperty(s, k, NULL, 0);
    CFRelease(k);
    snprintf(buf, len, "?");
    if (v && CFGetTypeID(v) == CFStringGetTypeID()) CFStringGetCString(v, buf, (CFIndex)len, kCFStringEncodingUTF8);
    if (v) CFRelease(v);
}

static void show(io_service_t s) {
    char name[32];
    strProp(s, "FanModeName", name, sizeof(name));
    long cpu = numProp(s, "CPUFanRPM"), gpu = numProp(s, "GPUFanRPM"), t = numProp(s, "CPUTemp");
    printf("CPU %3ld C   CPU fan %5ld rpm   GPU fan %5ld rpm   mode %s", t, cpu, gpu, name);
    if (!strcmp(name, "cool")) {
        CFStringRef k = CFSTR("FanFullSpeed");
        CFTypeRef v = IORegistryEntryCreateCFProperty(s, k, NULL, 0);
        printf("  (full speed at %ld C, back at %ld C%s)", numProp(s, "FanBoostOn"), numProp(s, "FanBoostOff"),
               v == kCFBooleanTrue ? ", fans at FULL now" : "");
        if (v) CFRelease(v);
    }
    long chg = numProp(s, "ChargeLimit");
    if (chg > 0) printf("   charge limit %ld%%", chg);
    printf("\n");
}

int main(int argc, char **argv) {
    io_service_t s = findDriver();
    if (!s) return 1;
    if (argc == 1) { show(s); IOObjectRelease(s); return 0; }
    if (argc == 2 && !strcmp(argv[1], "watch")) {
        for (;;) { show(s); fflush(stdout); sleep(2); }
    }
    if (argc == 3 && !strcmp(argv[1], "charge")) {
        int pct = atoi(argv[2]);
        if (pct != 60 && pct != 80 && pct != 100) { fprintf(stderr, "charge limit: 60, 80 or 100 (the only values this laptop's battery controller accepts; 100 = no limit)\n"); IOObjectRelease(s); return 2; }
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &pct);
        CFDictionarySetValue(d, CFSTR("ChargeLimit"), n);
        CFRelease(n);
        kern_return_t r = IORegistryEntrySetCFProperties(s, d);
        CFRelease(d);
        if (r != KERN_SUCCESS) { fprintf(stderr, "could not set the charge limit (0x%x)\n", r); IOObjectRelease(s); return 1; }
        usleep(300000);
        show(s);
        IOObjectRelease(s);
        return 0;
    }
    static const char *modes[] = {"standard", "whisper", "performance", "cool", "max"};
    for (int m = 0; m < 5; m++) {
        if ((argc == 2 || (m == 3 && argc == 4)) && !strcmp(argv[1], modes[m])) {
            CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &m);
            CFDictionarySetValue(d, CFSTR("FanMode"), n);
            CFRelease(n);
            if (argc == 4) {
                int on = atoi(argv[2]), off = atoi(argv[3]);
                if (on < 50 || on > 95 || off < 40 || off + 3 > on) {
                    fprintf(stderr, "thresholds: ON 50-95, OFF at least 3 below ON (e.g. asusfan cool 72 62)\n");
                    CFRelease(d); IOObjectRelease(s); return 2;
                }
                CFNumberRef a = CFNumberCreate(NULL, kCFNumberIntType, &on), b = CFNumberCreate(NULL, kCFNumberIntType, &off);
                CFDictionarySetValue(d, CFSTR("FanBoostOn"), a);
                CFDictionarySetValue(d, CFSTR("FanBoostOff"), b);
                CFRelease(a); CFRelease(b);
            }
            kern_return_t r = IORegistryEntrySetCFProperties(s, d);
            CFRelease(d);
            if (r != KERN_SUCCESS) { fprintf(stderr, "could not set mode (0x%x)\n", r); IOObjectRelease(s); return 1; }
            usleep(300000);
            show(s);
            IOObjectRelease(s);
            return 0;
        }
    }
    fprintf(stderr, "usage: asusfan [watch | standard | whisper | performance | cool [ON OFF] | max | charge N]\n");
    IOObjectRelease(s);
    return 2;
}
