/*
 * asusfan: show fan speeds and switch the ASUS fan mode through AsusFan.kext.
 *
 *   asusfan                      show CPU/GPU fan rpm and the current mode
 *   asusfan watch                show them every 2 s (Ctrl-C to stop)
 *   asusfan standard|whisper|performance
 *                                switch the mode (as MyASUS does)
 *
 * The mode lasts until the next restart; add asusfan=0/1/2 to boot-args to
 * pick it at boot (0 standard, 1 whisper, 2 performance).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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
    long cpu = numProp(s, "CPUFanRPM"), gpu = numProp(s, "GPUFanRPM");
    printf("CPU fan %5ld rpm   GPU fan %5ld rpm   mode %s\n", cpu, gpu, name);
}

int main(int argc, char **argv) {
    io_service_t s = findDriver();
    if (!s) return 1;
    if (argc == 1) { show(s); IOObjectRelease(s); return 0; }
    if (argc == 2 && !strcmp(argv[1], "watch")) {
        for (;;) { show(s); fflush(stdout); sleep(2); }
    }
    static const char *modes[] = {"standard", "whisper", "performance"};
    for (int m = 0; m < 3; m++) {
        if (argc == 2 && !strcmp(argv[1], modes[m])) {
            CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &m);
            kern_return_t r = IORegistryEntrySetCFProperty(s, CFSTR("FanMode"), n);
            CFRelease(n);
            if (r != KERN_SUCCESS) { fprintf(stderr, "could not set mode (0x%x)\n", r); IOObjectRelease(s); return 1; }
            usleep(300000);
            show(s);
            IOObjectRelease(s);
            return 0;
        }
    }
    fprintf(stderr, "usage: asusfan [watch | standard | whisper | performance]\n");
    IOObjectRelease(s);
    return 2;
}
