// cfplugin_harness.m — loads a CoreMediaIO DAL .plugin bundle the same way
// CoreMediaIO does (CFPlugIn), and calls into its CMIOHardwarePlugInInterface.
// Used to test whether a given code signature survives hardened-runtime
// library validation in a client process.
//
// Build: clang -fobjc-arc -o cfplugin_harness cfplugin_harness.m -framework CoreFoundation -framework CoreMediaIO
// Usage: ./cfplugin_harness /path/to/X.plugin <factory-uuid>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMediaIO/CMIOHardwarePlugIn.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s <plugin> <factory-uuid>\n", argv[0]); return 2; }
    CFStringRef path = CFStringCreateWithCString(NULL, argv[1], kCFStringEncodingUTF8);
    CFURLRef url = CFURLCreateWithFileSystemPath(NULL, path, kCFURLPOSIXPathStyle, true);
    CFStringRef facStr = CFStringCreateWithCString(NULL, argv[2], kCFStringEncodingUTF8);
    CFUUIDRef factory = CFUUIDCreateFromString(NULL, facStr);

    CFBundleRef bundle = CFBundleCreate(NULL, url);
    if (!bundle) { fprintf(stderr, "CFBundleCreate failed\n"); return 3; }
    CFErrorRef err = NULL;
    if (!CFBundleLoadExecutableAndReturnError(bundle, &err)) {
        fprintf(stderr, "CFBundleLoadExecutable failed: %s\n",
                err ? CFStringGetCStringPtr(CFStringCreateCopy(NULL, CFErrorCopyDescription(err)), kCFStringEncodingUTF8) : "?");
        return 4;
    }
    CFPlugInRef plugin = CFPlugInCreate(NULL, url);
    if (!plugin) { fprintf(stderr, "CFPlugInCreate failed\n"); return 5; }
    printf("plugin loaded: %s\n", argv[1]);

    void *raw = CFPlugInInstanceCreate(NULL, factory, kCMIOHardwarePlugInTypeID);
    if (!raw) { fprintf(stderr, "CFPlugInInstanceCreate returned NULL (factory not found / refused)\n"); return 6; }
    printf("factory returned %p\n", raw);

    CMIOHardwarePlugInRef ref = (CMIOHardwarePlugInRef)raw;
    CMIOHardwarePlugInInterface **iface = NULL;
    HRESULT hr = (*ref)->QueryInterface(ref, CFUUIDGetUUIDBytes(kCMIOHardwarePlugInInterfaceID), (LPVOID *)&iface);
    printf("QueryInterface hr=0x%x iface=%p\n", (unsigned)hr, (void *)iface);
    if (hr != 0 || !iface) return 7;
    printf("AddRef=%lu\n", (unsigned long)(*iface)->AddRef(iface));
    return 0;
}
