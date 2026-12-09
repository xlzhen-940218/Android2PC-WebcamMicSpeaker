// cmio_probe.c — enumerate CoreMediaIO devices and print identifying properties.
// Build: clang -O2 -o cmio_probe cmio_probe.c -framework CoreMediaIO -framework CoreFoundation
// Usage: ./cmio_probe [-v]
#include <CoreMediaIO/CoreMediaIO.h>
#include <CoreMediaIO/CMIOHardware.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static CFStringRef copyStringProp(CMIOObjectID obj, CMIOObjectPropertySelector sel) {
    CMIOObjectPropertyAddress addr = { sel, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain };
    UInt32 size = 0;
    if (CMIOObjectGetPropertyDataSize(obj, &addr, 0, NULL, &size) != kCMIOHardwareNoError || size != sizeof(CFStringRef))
        return NULL;
    CFStringRef s = NULL;
    UInt32 used = 0;
    if (CMIOObjectGetPropertyData(obj, &addr, 0, NULL, size, &used, &s) != kCMIOHardwareNoError)
        return NULL;
    return s;
}

static UInt32 getU32(CMIOObjectID obj, CMIOObjectPropertySelector sel) {
    CMIOObjectPropertyAddress addr = { sel, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain };
    UInt32 val = 0, used = 0;
    if (CMIOObjectGetPropertyData(obj, &addr, 0, NULL, sizeof(val), &used, &val) != kCMIOHardwareNoError)
        return 0;
    return val;
}

int main(int argc, char **argv) {
    int verbose = (argc > 1);
    CMIOObjectPropertyAddress addr = { kCMIOHardwarePropertyDevices, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain };
    UInt32 size = 0;
    OSStatus err = CMIOObjectGetPropertyDataSize(kCMIOObjectSystemObject, &addr, 0, NULL, &size);
    if (err != kCMIOHardwareNoError) { fprintf(stderr, "CMIOObjectGetPropertyDataSize err %d\n", (int)err); return 1; }
    UInt32 count = size / sizeof(CMIODeviceID);
    CMIODeviceID *devs = calloc(count ? count : 1, sizeof(CMIODeviceID));
    UInt32 used = 0;
    err = CMIOObjectGetPropertyData(kCMIOObjectSystemObject, &addr, 0, NULL, size, &used, devs);
    if (err != kCMIOHardwareNoError) { fprintf(stderr, "get devices err %d\n", (int)err); return 1; }
    count = used / sizeof(CMIODeviceID);
    printf("device count: %u\n", count);
    for (UInt32 i = 0; i < count; i++) {
        CMIOObjectID d = devs[i];
        CFStringRef name = copyStringProp(d, kCMIOObjectPropertyName);
        CFStringRef uid = copyStringProp(d, kCMIODevicePropertyDeviceUID);
        CFStringRef model = copyStringProp(d, kCMIODevicePropertyModelUID);
        UInt32 transport = getU32(d, kCMIODevicePropertyTransportType);
        printf("[%u] objectID=%u name=%s uid=%s model=%s transport=%u\n", i, d,
               name ? CFStringGetCStringPtr(name, kCFStringEncodingUTF8) : "(null)",
               uid ? CFStringGetCStringPtr(uid, kCFStringEncodingUTF8) : "(null)",
               model ? CFStringGetCStringPtr(model, kCFStringEncodingUTF8) : "(null)", transport);
        if (name && !CFStringGetCStringPtr(name, kCFStringEncodingUTF8)) {
            char buf[512]; if (CFStringGetCString(name, buf, sizeof buf, kCFStringEncodingUTF8)) printf("    name(utf8)=%s\n", buf);
        }
        if (verbose) {
            CMIOObjectPropertyAddress sa = { kCMIODevicePropertyStreams, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain };
            UInt32 ssz = 0;
            if (CMIOObjectGetPropertyDataSize(d, &sa, 0, NULL, &ssz) == kCMIOHardwareNoError && ssz) {
                CMIOStreamID st[8]; UInt32 su = 0;
                if (CMIOObjectGetPropertyData(d, &sa, 0, NULL, ssz, &su, st) == kCMIOHardwareNoError)
                    printf("    streams: %u\n", su / sizeof(CMIOStreamID));
            }
            CMIOObjectID plugin = 0; UInt32 pu = 0;
            CMIOObjectPropertyAddress pa = { kCMIODevicePropertyPlugIn, kCMIOObjectPropertyScopeGlobal, kCMIOObjectPropertyElementMain };
            if (CMIOObjectGetPropertyData(d, &pa, 0, NULL, sizeof(plugin), &pu, &plugin) == kCMIOHardwareNoError) {
                CFStringRef bid = copyStringProp(plugin, kCMIOPlugInPropertyBundleID);
                if (bid) { char buf[512]; if (CFStringGetCString(bid, buf, sizeof buf, kCFStringEncodingUTF8)) printf("    plugin.bundleID=%s\n", buf); }
            }
        }
        if (name) CFRelease(name);
        if (uid) CFRelease(uid);
        if (model) CFRelease(model);
    }
    free(devs);
    return 0;
}
