/*
 * AndroidPhoneAudio.c -- a minimal, modern AudioServerPlugIn that publishes two
 *                 virtual audio devices backed by POSIX shared memory:
 *
 *   "Android Phone Microphone"     input only  (1 stream, 2 ch, 48 kHz, float32)
 *                     apps record from it; the host process writes phone
 *                     microphone PCM into  /lwmmic.mic
 *
 *   "Android Phone Speaker" output only (1 stream, 2 ch, 48 kHz, float32)
 *                     apps play to it; the plug-in writes PCM into
 *                     /lwmmic.speaker for the host process to read
 *
 * Derived from Apple's NullAudio sample (MIT, see ../../src/Apple-NullAudio)
 * and the CoreAudio AudioServerPlugIn.h contract.  See FINDINGS.md.
 *
 * Hard rules obeyed here:
 *   - never call the CoreAudio *client* API (only the host callbacks)
 *   - the IO thread path allocates nothing, locks nothing (except the
 *     zero-timestamp anchor mutex inherited from Apple's design), and makes
 *     no syscalls after the rings are mapped
 *   - all object IDs are fixed and known a priori
 */

#include <CoreAudio/AudioServerPlugIn.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syslog.h>
#include <fcntl.h>
#include <unistd.h>

#include "A2PCRing.h"

//==================================================================================================
#pragma mark - Macros
//==================================================================================================

#if DEBUG
    #define DebugMsg(inFormat, ...) fprintf(stderr, "AndroidPhoneAudio: " inFormat "\n", ## __VA_ARGS__)
    #define FailIf(inCondition, inHandler, inMessage)                                   \
            if(inCondition) { DebugMsg(inMessage); goto inHandler; }
    #define FailWithAction(inCondition, inAction, inHandler, inMessage)                 \
            if(inCondition) { DebugMsg(inMessage); { inAction; } goto inHandler; }
#else
    #define DebugMsg(inFormat, ...)
    #define FailIf(inCondition, inHandler, inMessage)                                   \
            if(inCondition) { goto inHandler; }
    #define FailWithAction(inCondition, inAction, inHandler, inMessage)                 \
            if(inCondition) { { inAction; } goto inHandler; }
#endif

#define A2PC_LOG(fmt, ...) syslog(LOG_NOTICE, "AndroidPhoneAudio: " fmt, ## __VA_ARGS__)

//==================================================================================================
#pragma mark - Object model
//==================================================================================================

enum
{
    kObjectID_PlugIn            = kAudioObjectPlugInObject,   // 1, fixed by the HAL
    kObjectID_System            = 1,   /* kAudioObjectSystemObject */
    kObjectID_Box               = 2,
    kObjectID_Device_Mic        = 3,
    kObjectID_Stream_Mic        = 4,
    kObjectID_Device_Speaker    = 5,
    kObjectID_Stream_Speaker    = 6
};

#define kPlugIn_BundleID            "com.android2pc.androidphoneaudio.driver"
#define kBox_UID                    "AndroidPhoneAudioBox_UID"
#define kBox_Name                   "AndroidPhoneAudio"

#define kDevice_Mic_UID             "AndroidPhoneMic_UID"
#define kDevice_Mic_Name            "Android Phone Microphone"
#define kDevice_Mic_ModelUID        "AndroidPhoneMic_ModelUID"

#define kDevice_Speaker_UID         "AndroidPhoneSpeaker_UID"
#define kDevice_Speaker_Name        "Android Phone Speaker"
#define kDevice_Speaker_ModelUID    "AndroidPhoneSpeaker_ModelUID"

#define kManufacturer_Name          "Android2PC"

/* 48 kHz / stereo / float32 everywhere.  Keep these in sync with the host. */
static const Float64    kDevice_SampleRate            = 48000.0;
static const UInt32     kDevice_Channels              = 2;
static const UInt32     kDevice_ZeroTimeStampPeriod   = 4096;   /* frames */
static const UInt32     kRing_CapacityFrames          = 8192;   /* ~170 ms at 48 kHz */

/* POSIX shm names.  Overridable at build time for multi-instance testing. */
#ifndef A2PC_MIC_SHM_NAME
    #define A2PC_MIC_SHM_NAME       "/lwmmic.mic"
#endif
#ifndef A2PC_SPK_SHM_NAME
    #define A2PC_SPK_SHM_NAME       "/lwmmic.speaker"
#endif

/* The volume/mute/IsRunningSomewhere selectors are declared in the client
 * header <CoreAudio/AudioHardware.h>, which a plug-in must not use.  The
 * four-character codes below are the ABI, so declare them locally. */
enum
{
    kA2PC_PropertyVolumeScalar            = 'volm',
    kA2PC_PropertyMute                    = 'mute',
    kA2PC_PropertyDeviceIsRunningSomewhere= 'gone'
};

//==================================================================================================
#pragma mark - Shared memory plumbing (NOT real-time; called from setup paths only)
//==================================================================================================

typedef struct A2PCRingHandle
{
    const char*     name;
    int             fd;
    _Atomic(A2PCRing*) ring;   /* published to / read from the IO thread */
    size_t          bytes;
    dev_t           dev;
    ino_t           ino;
} A2PCRingHandle;

static A2PCRingHandle   gMicRing    = { A2PC_MIC_SHM_NAME, -1, NULL, 0, 0, 0 };
static A2PCRingHandle   gSpeakerRing= { A2PC_SPK_SHM_NAME, -1, NULL, 0, 0, 0 };

/* Retired mappings are never unmapped immediately: the real-time IO thread may
 * still be dereferencing the previous pointer.  Leaking one 64 KB mapping per
 * host restart is far cheaper than a use-after-unmap in coreaudiod. */
static void*    gRetired[8];
static size_t   gRetiredBytes[8];
static int      gRetiredCount = 0;

static void RingRetire(void* base, size_t bytes)
{
    if(base == NULL) return;
    if(gRetiredCount < 8)
    {
        gRetired[gRetiredCount]      = base;
        gRetiredBytes[gRetiredCount] = bytes;
        ++gRetiredCount;
    }
    else
    {
        /* Eight restarts in one plug-in lifetime: old enough to be safe. */
        munmap(gRetired[0], gRetiredBytes[0]);
        memmove(gRetired, gRetired + 1, sizeof(gRetired) - sizeof(gRetired[0]));
        memmove(gRetiredBytes, gRetiredBytes + 1, sizeof(gRetiredBytes) - sizeof(gRetiredBytes[0]));
        gRetired[7]      = base;
        gRetiredBytes[7] = bytes;
    }
}

static inline A2PCRing* RingGet(const A2PCRingHandle* h)
{
    return atomic_load_explicit(&h->ring, memory_order_acquire);
}

static void RingDetach(A2PCRingHandle* h)
{
    A2PCRing* theOld = atomic_exchange_explicit(&h->ring, NULL, memory_order_acq_rel);
    RingRetire((void*)theOld, h->bytes);
    if(h->fd >= 0) { close(h->fd); h->fd = -1; }
    h->bytes = 0; h->dev = 0; h->ino = 0;
}

/* Attach to the ring, creating it if it does not exist yet.
 *
 * Who owns creation?  Whoever runs first.  In practice that is the plug-in:
 * coreaudiod loads the bundle at login and Initialize() runs long before the
 * Python bridge starts.  Creating from C is also the only reliable option --
 * see FINDINGS.md, "POSIX shm created from Python is unusable": a mode
 * argument passed through ctypes never reaches the kernel on macOS 27/arm64,
 * so the object ends up with mode 0 and no other process can open it.
 *
 * The object is never destroyed here: it belongs to the bridge, survives
 * coreaudiod restarts, and is unlinked by the host (or `ringtool destroy`).
 */
static Boolean RingAttach(A2PCRingHandle* h, Boolean isConsumer, uint32_t channels)
{
    if(RingGet(h) != NULL) return true;

    Boolean created = false;
    int fd = shm_open(h->name, O_RDWR, 0);
    if(fd < 0 && errno == ENOENT)
    {
        fd = shm_open(h->name, O_RDWR | O_CREAT | O_EXCL, 0666);
        created = (fd >= 0);
    }
    if(fd < 0) return false;

    const size_t wantBytes = A2PCRingByteSize(kRing_CapacityFrames, channels);
    if(created && ftruncate(fd, (off_t)wantBytes) != 0)
    {
        close(fd);
        shm_unlink(h->name);
        return false;
    }

    struct stat st;
    if(fstat(fd, &st) != 0 || (size_t)st.st_size < (size_t)A2PC_RING_DATA_OFF)
    {
        close(fd);
        if(created) shm_unlink(h->name);
        return false;
    }

    void* base = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if(base == MAP_FAILED) { close(fd); if(created) shm_unlink(h->name); return false; }

    A2PCRing* ring = (A2PCRing*)base;
    if(created)
    {
        A2PCRingInit(ring, kRing_CapacityFrames, channels, (uint32_t)kDevice_SampleRate,
                     mach_absolute_time());
    }

    if(!A2PCRingValidate(ring) || ring->hdr.channels != channels ||
       (size_t)st.st_size < A2PCRingByteSize(ring->hdr.capacity_frames, ring->hdr.channels))
    {
        munmap(base, (size_t)st.st_size); close(fd);
        if(created) shm_unlink(h->name);
        return false;
    }

    h->fd    = fd;
    h->bytes = (size_t)st.st_size;

    if(isConsumer) {
        ring->hdr.consumer_pid = (uint32_t)getpid();
        ring->hdr.flags |= A2PC_FLAG_CONSUMER_LIVE;
    } else {
        ring->hdr.producer_pid = (uint32_t)getpid();
        ring->hdr.flags |= A2PC_FLAG_PRODUCER_LIVE;
    }
    atomic_store_explicit(&h->ring, ring, memory_order_release);

    A2PC_LOG("%s %s (%u frames, %u ch)", created ? "created" : "attached to", h->name,
             ring->hdr.capacity_frames, ring->hdr.channels);
    return true;
}

/* Cheap staleness test used by the 2 s supervisor: host gone or recreated? */
static Boolean RingIsStale(const A2PCRingHandle* h, uint64_t now, Boolean weAreConsumer)
{
    A2PCRing* theRing = RingGet(h);
    if(theRing == NULL) return true;
    uint64_t beat = weAreConsumer ? atomic_load_explicit(&theRing->producer_host_time, memory_order_relaxed)
                                  : atomic_load_explicit(&theRing->consumer_host_time, memory_order_relaxed);
    if(beat == 0) return false;   /* peer never showed up yet: nothing to refresh */
    /* mach ticks -> ns, only for a rough 2 s threshold */
    static mach_timebase_info_data_t tb;
    if(tb.denom == 0) mach_timebase_info(&tb);
    uint64_t age_ns = (uint64_t)((double)(now - beat) * (double)tb.numer / (double)tb.denom);
    return age_ns > 2000000000ull;
}

static void RingSupervise(void)
{
    uint64_t now = mach_absolute_time();

    if(RingGet(&gMicRing) == NULL)                       RingAttach(&gMicRing, true, kDevice_Channels);
    else if(RingIsStale(&gMicRing, now, true))         { RingDetach(&gMicRing); RingAttach(&gMicRing, true, kDevice_Channels); }

    if(RingGet(&gSpeakerRing) == NULL)                   RingAttach(&gSpeakerRing, false, kDevice_Channels);
    else if(RingIsStale(&gSpeakerRing, now, false))    { RingDetach(&gSpeakerRing); RingAttach(&gSpeakerRing, false, kDevice_Channels); }
}

//==================================================================================================
#pragma mark - State
//==================================================================================================

typedef struct A2PCDeviceState
{
    AudioObjectID   deviceID;
    AudioObjectID   streamID;
    const char*     uid;
    const char*     name;
    const char*     modelUID;
    Boolean         isInput;
    A2PCRingHandle* ring;

    pthread_mutex_t ioMutex;
    UInt64          ioIsRunning;
    UInt64          numberTimeStamps;
    Float64         anchorSampleTime;
    UInt64          anchorHostTime;
    Float64         hostTicksPerFrame;

    /* output gain, applied inside WriteMix */
    Float32         volumeScalar;
    Boolean         muted;
} A2PCDeviceState;

static pthread_mutex_t      gPlugIn_StateMutex  = PTHREAD_MUTEX_INITIALIZER;
static UInt32               gPlugIn_RefCount    = 0;
static AudioServerPlugInHostRef gPlugIn_Host    = NULL;

static CFStringRef          gBox_Name           = NULL;
static Boolean              gBox_Acquired       = true;

static A2PCDeviceState      gDevices[2];
static const UInt32         kDevice_Count       = 2;

//==================================================================================================
#pragma mark - Prototypes
//==================================================================================================

void*               AndroidPhoneAudio_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID);
static HRESULT      AndroidPhoneAudio_QueryInterface(void* inDriver, REFIID inUUID, LPVOID* outInterface);
static ULONG        AndroidPhoneAudio_AddRef(void* inDriver);
static ULONG        AndroidPhoneAudio_Release(void* inDriver);
static OSStatus     AndroidPhoneAudio_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus     AndroidPhoneAudio_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo* inClientInfo, AudioObjectID* outDeviceObjectID);
static OSStatus     AndroidPhoneAudio_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
static OSStatus     AndroidPhoneAudio_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo* inClientInfo);
static OSStatus     AndroidPhoneAudio_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo* inClientInfo);
static OSStatus     AndroidPhoneAudio_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void* inChangeInfo);
static OSStatus     AndroidPhoneAudio_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void* inChangeInfo);
static Boolean      AndroidPhoneAudio_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress);
static OSStatus     AndroidPhoneAudio_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable);
static OSStatus     AndroidPhoneAudio_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* outDataSize);
static OSStatus     AndroidPhoneAudio_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, UInt32* outDataSize, void* outData);
static OSStatus     AndroidPhoneAudio_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress, UInt32 inQualifierDataSize, const void* inQualifierData, UInt32 inDataSize, const void* inData);
static OSStatus     AndroidPhoneAudio_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus     AndroidPhoneAudio_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus     AndroidPhoneAudio_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed);
static OSStatus     AndroidPhoneAudio_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean* outWillDo, Boolean* outWillDoInPlace);
static OSStatus     AndroidPhoneAudio_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo);
static OSStatus     AndroidPhoneAudio_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo, void* ioMainBuffer, void* ioSecondaryBuffer);
static OSStatus     AndroidPhoneAudio_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo);

static Boolean      AndroidPhoneAudio_HasPlugInProperty(AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress);
static OSStatus     AndroidPhoneAudio_IsPlugInPropertySettable(const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable);
static OSStatus     AndroidPhoneAudio_GetPlugInPropertyDataSize(const AudioObjectPropertyAddress* inAddress, UInt32* outDataSize);
static OSStatus     AndroidPhoneAudio_GetPlugInPropertyData(const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize, UInt32* outDataSize, void* outData);
static OSStatus     AndroidPhoneAudio_SetPlugInPropertyData(const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize, const void* inData);

static Boolean      AndroidPhoneAudio_HasBoxProperty(const AudioObjectPropertyAddress* inAddress);
static OSStatus     AndroidPhoneAudio_IsBoxPropertySettable(const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable);
static OSStatus     AndroidPhoneAudio_GetBoxPropertyDataSize(const AudioObjectPropertyAddress* inAddress, UInt32* outDataSize);
static OSStatus     AndroidPhoneAudio_GetBoxPropertyData(const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize, UInt32* outDataSize, void* outData);
static OSStatus     AndroidPhoneAudio_SetBoxPropertyData(const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize, const void* inData);

static A2PCDeviceState* DeviceForObject(AudioObjectID inObjectID);
static A2PCDeviceState* DeviceForStream(AudioObjectID inObjectID);
static Boolean      AndroidPhoneAudio_HasDeviceProperty(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress);
static OSStatus     AndroidPhoneAudio_IsDevicePropertySettable(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable);
static OSStatus     AndroidPhoneAudio_GetDevicePropertyDataSize(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress, UInt32* outDataSize);
static OSStatus     AndroidPhoneAudio_GetDevicePropertyData(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize, UInt32* outDataSize, void* outData);
static OSStatus     AndroidPhoneAudio_SetDevicePropertyData(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize, const void* inData);

static Boolean      AndroidPhoneAudio_HasStreamProperty(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress);
static OSStatus     AndroidPhoneAudio_GetStreamPropertyDataSize(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress, UInt32* outDataSize);
static OSStatus     AndroidPhoneAudio_GetStreamPropertyData(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize, UInt32* outDataSize, void* outData);
static OSStatus     AndroidPhoneAudio_SetStreamPropertyData(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize, const void* inData);

//==================================================================================================
#pragma mark - Helpers
//==================================================================================================

static void FillStreamFormat(AudioStreamBasicDescription* outFormat)
{
    memset(outFormat, 0, sizeof(*outFormat));
    outFormat->mSampleRate       = kDevice_SampleRate;
    outFormat->mFormatID         = kAudioFormatLinearPCM;
    outFormat->mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    outFormat->mBytesPerPacket   = kDevice_Channels * (UInt32)sizeof(Float32);
    outFormat->mFramesPerPacket  = 1;
    outFormat->mBytesPerFrame    = kDevice_Channels * (UInt32)sizeof(Float32);
    outFormat->mChannelsPerFrame = kDevice_Channels;
    outFormat->mBitsPerChannel   = 32;
    outFormat->mReserved         = 0;
}

static A2PCDeviceState* DeviceForObject(AudioObjectID inObjectID)
{
    for(UInt32 i = 0; i < kDevice_Count; ++i)
    {
        if(gDevices[i].deviceID == inObjectID) return &gDevices[i];
    }
    return NULL;
}

static A2PCDeviceState* DeviceForStream(AudioObjectID inObjectID)
{
    for(UInt32 i = 0; i < kDevice_Count; ++i)
    {
        if(gDevices[i].streamID == inObjectID) return &gDevices[i];
    }
    return NULL;
}

//==================================================================================================
#pragma mark - The Interface
//==================================================================================================

static AudioServerPlugInDriverInterface gAudioServerPlugInDriverInterface =
{
    ._reserved                      = NULL,
    .QueryInterface                 = AndroidPhoneAudio_QueryInterface,
    .AddRef                         = AndroidPhoneAudio_AddRef,
    .Release                        = AndroidPhoneAudio_Release,
    .Initialize                     = AndroidPhoneAudio_Initialize,
    .CreateDevice                   = AndroidPhoneAudio_CreateDevice,
    .DestroyDevice                  = AndroidPhoneAudio_DestroyDevice,
    .AddDeviceClient                = AndroidPhoneAudio_AddDeviceClient,
    .RemoveDeviceClient             = AndroidPhoneAudio_RemoveDeviceClient,
    .PerformDeviceConfigurationChange = AndroidPhoneAudio_PerformDeviceConfigurationChange,
    .AbortDeviceConfigurationChange = AndroidPhoneAudio_AbortDeviceConfigurationChange,
    .HasProperty                    = AndroidPhoneAudio_HasProperty,
    .IsPropertySettable             = AndroidPhoneAudio_IsPropertySettable,
    .GetPropertyDataSize            = AndroidPhoneAudio_GetPropertyDataSize,
    .GetPropertyData                = AndroidPhoneAudio_GetPropertyData,
    .SetPropertyData                = AndroidPhoneAudio_SetPropertyData,
    .StartIO                        = AndroidPhoneAudio_StartIO,
    .StopIO                         = AndroidPhoneAudio_StopIO,
    .GetZeroTimeStamp               = AndroidPhoneAudio_GetZeroTimeStamp,
    .WillDoIOOperation              = AndroidPhoneAudio_WillDoIOOperation,
    .BeginIOOperation               = AndroidPhoneAudio_BeginIOOperation,
    .DoIOOperation                  = AndroidPhoneAudio_DoIOOperation,
    .EndIOOperation                 = AndroidPhoneAudio_EndIOOperation
};

static AudioServerPlugInDriverInterface*   gAudioServerPlugInDriverInterfacePtr = &gAudioServerPlugInDriverInterface;
static AudioServerPlugInDriverRef          gAudioServerPlugInDriverRef            = &gAudioServerPlugInDriverInterfacePtr;

/* The HAL checks nothing about this, but keeping the vtable honest at compile
 * time costs nothing and catches SDK drift early. */
_Static_assert(offsetof(AudioServerPlugInDriverInterface, Initialize)  == 4 * sizeof(void*), "vtable layout");
_Static_assert(offsetof(AudioServerPlugInDriverInterface, HasProperty) == 11 * sizeof(void*), "vtable layout");
_Static_assert(offsetof(AudioServerPlugInDriverInterface, StartIO)     == 16 * sizeof(void*), "vtable layout");
_Static_assert(offsetof(AudioServerPlugInDriverInterface, DoIOOperation) == 21 * sizeof(void*), "vtable layout");

//==================================================================================================
#pragma mark - Factory / IUnknown
//==================================================================================================

void* AndroidPhoneAudio_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID)
{
    #pragma unused(inAllocator)
    void* theAnswer = NULL;
    if(CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID))
    {
        theAnswer = gAudioServerPlugInDriverRef;
    }
    return theAnswer;
}

static HRESULT AndroidPhoneAudio_QueryInterface(void* inDriver, REFIID inUUID, LPVOID* outInterface)
{
    if(inDriver != gAudioServerPlugInDriverRef || outInterface == NULL) return EINVAL;
    CFUUIDRef theUUID = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    HRESULT theAnswer = S_OK;
    if(CFEqual(theUUID, kAudioServerPlugInDriverInterfaceUUID))
    {
        *outInterface = gAudioServerPlugInDriverRef;
    }
    else
    {
        *outInterface = NULL;
        theAnswer = ENOENT;
    }
    CFRelease(theUUID);
    return theAnswer;
}

static ULONG AndroidPhoneAudio_AddRef(void* inDriver)
{
    if(inDriver != gAudioServerPlugInDriverRef) return 0;
    pthread_mutex_lock(&gPlugIn_StateMutex);
    ++gPlugIn_RefCount;
    ULONG theAnswer = gPlugIn_RefCount;
    pthread_mutex_unlock(&gPlugIn_StateMutex);
    return theAnswer;
}

static ULONG AndroidPhoneAudio_Release(void* inDriver)
{
    if(inDriver != gAudioServerPlugInDriverRef) return 0;
    pthread_mutex_lock(&gPlugIn_StateMutex);
    if(gPlugIn_RefCount > 0) --gPlugIn_RefCount;
    ULONG theAnswer = gPlugIn_RefCount;
    pthread_mutex_unlock(&gPlugIn_StateMutex);
    return theAnswer;
}

//==================================================================================================
#pragma mark - Initialize
//==================================================================================================

static OSStatus AndroidPhoneAudio_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost)
{
    OSStatus theAnswer = 0;
    FailWithAction(inDriver != gAudioServerPlugInDriverRef, theAnswer = kAudioHardwareBadObjectError, Done,
                   "Initialize: bad driver reference");

    gPlugIn_Host = inHost;

    struct mach_timebase_info theTimeBaseInfo;
    mach_timebase_info(&theTimeBaseInfo);
    Float64 theHostClockFrequency = (Float64)theTimeBaseInfo.denom / (Float64)theTimeBaseInfo.numer;
    theHostClockFrequency *= 1000000000.0;

    /* Mic */
    gDevices[0].deviceID      = kObjectID_Device_Mic;
    gDevices[0].streamID      = kObjectID_Stream_Mic;
    gDevices[0].uid           = kDevice_Mic_UID;
    gDevices[0].name          = kDevice_Mic_Name;
    gDevices[0].modelUID      = kDevice_Mic_ModelUID;
    gDevices[0].isInput       = true;
    gDevices[0].ring          = &gMicRing;

    /* Speaker */
    gDevices[1].deviceID      = kObjectID_Device_Speaker;
    gDevices[1].streamID      = kObjectID_Stream_Speaker;
    gDevices[1].uid           = kDevice_Speaker_UID;
    gDevices[1].name          = kDevice_Speaker_Name;
    gDevices[1].modelUID      = kDevice_Speaker_ModelUID;
    gDevices[1].isInput       = false;
    gDevices[1].ring          = &gSpeakerRing;

    for(UInt32 i = 0; i < kDevice_Count; ++i)
    {
        pthread_mutex_init(&gDevices[i].ioMutex, NULL);
        gDevices[i].hostTicksPerFrame = theHostClockFrequency / kDevice_SampleRate;
        gDevices[i].volumeScalar      = 1.0f;
        gDevices[i].muted             = false;
        gDevices[i].ioIsRunning       = 0;
        gDevices[i].numberTimeStamps  = 0;
        gDevices[i].anchorSampleTime  = 0.0;
        gDevices[i].anchorHostTime    = mach_absolute_time();
    }

    gBox_Name = CFSTR("AndroidPhoneAudio Box");

    /* Try to attach right away; if the host is not running we simply stay
     * silent and the supervisor timer below picks the rings up later. */
    RingAttach(&gMicRing, true, kDevice_Channels);
    RingAttach(&gSpeakerRing, false, kDevice_Channels);

    /* A 2 s supervisor keeps the mappings fresh across host restarts without
     * ever touching the real-time IO path. */
    static dispatch_source_t sTimer = NULL;
    if(sTimer == NULL)
    {
        sTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        if(sTimer != NULL)
        {
            dispatch_source_set_timer(sTimer, dispatch_time(DISPATCH_TIME_NOW, 2ull * NSEC_PER_SEC),
                                      2ull * NSEC_PER_SEC, 100ull * NSEC_PER_MSEC);
            dispatch_source_set_event_handler(sTimer, ^{ RingSupervise(); });
            dispatch_resume(sTimer);
        }
    }

Done:
    return theAnswer;
}

//==================================================================================================
#pragma mark - Device lifecycle
//==================================================================================================

static OSStatus AndroidPhoneAudio_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription,
                                         const AudioServerPlugInClientInfo* inClientInfo, AudioObjectID* outDeviceObjectID)
{
    #pragma unused(inDescription, inClientInfo, outDeviceObjectID)
    if(inDriver != gAudioServerPlugInDriverRef) return kAudioHardwareBadObjectError;
    /* This driver publishes a fixed set of devices; it does not offer
     * "driver"-style dynamic device creation. */
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus AndroidPhoneAudio_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID)
{
    #pragma unused(inDeviceObjectID)
    if(inDriver != gAudioServerPlugInDriverRef) return kAudioHardwareBadObjectError;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus AndroidPhoneAudio_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                            const AudioServerPlugInClientInfo* inClientInfo)
{
    #pragma unused(inClientInfo)
    if(inDriver != gAudioServerPlugInDriverRef) return kAudioHardwareBadObjectError;
    if(DeviceForObject(inDeviceObjectID) == NULL) return kAudioHardwareBadObjectError;
    return 0;
}

static OSStatus AndroidPhoneAudio_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                               const AudioServerPlugInClientInfo* inClientInfo)
{
    #pragma unused(inClientInfo)
    if(inDriver != gAudioServerPlugInDriverRef) return kAudioHardwareBadObjectError;
    if(DeviceForObject(inDeviceObjectID) == NULL) return kAudioHardwareBadObjectError;
    return 0;
}

static OSStatus AndroidPhoneAudio_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                             UInt64 inChangeAction, void* inChangeInfo)
{
    #pragma unused(inChangeAction, inChangeInfo)
    if(inDriver != gAudioServerPlugInDriverRef) return kAudioHardwareBadObjectError;
    if(DeviceForObject(inDeviceObjectID) == NULL) return kAudioHardwareBadObjectError;
    return 0;
}

static OSStatus AndroidPhoneAudio_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                           UInt64 inChangeAction, void* inChangeInfo)
{
    #pragma unused(inChangeAction, inChangeInfo)
    if(inDriver != gAudioServerPlugInDriverRef) return kAudioHardwareBadObjectError;
    if(DeviceForObject(inDeviceObjectID) == NULL) return kAudioHardwareBadObjectError;
    return 0;
}

//==================================================================================================
#pragma mark - Property dispatch
//==================================================================================================

static Boolean AndroidPhoneAudio_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                       pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress)
{
    #pragma unused(inClientProcessID)
    if(inDriver != gAudioServerPlugInDriverRef || inAddress == NULL) return false;

    switch(inObjectID)
    {
        case kObjectID_PlugIn:  return AndroidPhoneAudio_HasPlugInProperty(inObjectID, inAddress);
        case kObjectID_Box:     return AndroidPhoneAudio_HasBoxProperty(inAddress);
        default:                break;
    }

    A2PCDeviceState* theDevice = DeviceForObject(inObjectID);
    if(theDevice != NULL) return AndroidPhoneAudio_HasDeviceProperty(theDevice, inAddress);

    theDevice = DeviceForStream(inObjectID);
    if(theDevice != NULL) return AndroidPhoneAudio_HasStreamProperty(theDevice, inAddress);

    return false;
}

static OSStatus AndroidPhoneAudio_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                               pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress,
                                               Boolean* outIsSettable)
{
    #pragma unused(inClientProcessID)
    if(inDriver != gAudioServerPlugInDriverRef || inAddress == NULL || outIsSettable == NULL)
        return kAudioHardwareBadObjectError;
    *outIsSettable = false;

    switch(inObjectID)
    {
        case kObjectID_PlugIn:  return AndroidPhoneAudio_IsPlugInPropertySettable(inAddress, outIsSettable);
        case kObjectID_Box:     return AndroidPhoneAudio_IsBoxPropertySettable(inAddress, outIsSettable);
        default:                break;
    }

    A2PCDeviceState* theDevice = DeviceForObject(inObjectID);
    if(theDevice != NULL) return AndroidPhoneAudio_IsDevicePropertySettable(theDevice, inAddress, outIsSettable);

    if(DeviceForStream(inObjectID) != NULL) return 0;

    return kAudioHardwareBadObjectError;
}

static OSStatus AndroidPhoneAudio_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                                pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress,
                                                UInt32 inQualifierDataSize, const void* inQualifierData, UInt32* outDataSize)
{
    #pragma unused(inClientProcessID, inQualifierDataSize, inQualifierData)
    if(inDriver != gAudioServerPlugInDriverRef || inAddress == NULL || outDataSize == NULL)
        return kAudioHardwareBadObjectError;

    switch(inObjectID)
    {
        case kObjectID_PlugIn:  return AndroidPhoneAudio_GetPlugInPropertyDataSize(inAddress, outDataSize);
        case kObjectID_Box:     return AndroidPhoneAudio_GetBoxPropertyDataSize(inAddress, outDataSize);
        default:                break;
    }

    A2PCDeviceState* theDevice = DeviceForObject(inObjectID);
    if(theDevice != NULL) return AndroidPhoneAudio_GetDevicePropertyDataSize(theDevice, inAddress, outDataSize);

    theDevice = DeviceForStream(inObjectID);
    if(theDevice != NULL) return AndroidPhoneAudio_GetStreamPropertyDataSize(theDevice, inAddress, outDataSize);

    return kAudioHardwareBadObjectError;
}

static OSStatus AndroidPhoneAudio_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                            pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress,
                                            UInt32 inQualifierDataSize, const void* inQualifierData,
                                            UInt32 inDataSize, UInt32* outDataSize, void* outData)
{
    #pragma unused(inClientProcessID)
    if(inDriver != gAudioServerPlugInDriverRef || inAddress == NULL) return kAudioHardwareBadObjectError;

    /* UID -> object translation needs the qualifier, so it is handled here
     * rather than in the per-object helpers. */
    if(inObjectID == kObjectID_PlugIn &&
       (inAddress->mSelector == kAudioPlugInPropertyTranslateUIDToDevice ||
        inAddress->mSelector == kAudioPlugInPropertyTranslateUIDToBox))
    {
        if(outDataSize == NULL || outData == NULL) return kAudioHardwareBadObjectError;
        if(inDataSize < sizeof(AudioObjectID))      return kAudioHardwareBadPropertySizeError;
        if(inQualifierDataSize != sizeof(CFStringRef) || inQualifierData == NULL)
            return kAudioHardwareBadPropertySizeError;

        CFStringRef theUID = *(const CFStringRef*)inQualifierData;
        AudioObjectID theAnswer = kAudioObjectUnknown;
        if(inAddress->mSelector == kAudioPlugInPropertyTranslateUIDToDevice)
        {
            for(UInt32 i = 0; i < kDevice_Count; ++i)
            {
                CFStringRef theDeviceUID = CFStringCreateWithCString(NULL, gDevices[i].uid, kCFStringEncodingUTF8);
                if(theDeviceUID != NULL)
                {
                    if(CFStringCompare(theUID, theDeviceUID, 0) == kCFCompareEqualTo) theAnswer = gDevices[i].deviceID;
                    CFRelease(theDeviceUID);
                }
            }
        }
        else if(CFStringCompare(theUID, CFSTR(kBox_UID), 0) == kCFCompareEqualTo)
        {
            theAnswer = kObjectID_Box;
        }

        *(AudioObjectID*)outData = theAnswer;
        *outDataSize = sizeof(AudioObjectID);
        return 0;
    }

    switch(inObjectID)
    {
        case kObjectID_PlugIn:  return AndroidPhoneAudio_GetPlugInPropertyData(inAddress, inDataSize, outDataSize, outData);
        case kObjectID_Box:     return AndroidPhoneAudio_GetBoxPropertyData(inAddress, inDataSize, outDataSize, outData);
        default:                break;
    }

    A2PCDeviceState* theDevice = DeviceForObject(inObjectID);
    if(theDevice != NULL) return AndroidPhoneAudio_GetDevicePropertyData(theDevice, inAddress, inDataSize, outDataSize, outData);

    theDevice = DeviceForStream(inObjectID);
    if(theDevice != NULL) return AndroidPhoneAudio_GetStreamPropertyData(theDevice, inAddress, inDataSize, outDataSize, outData);

    return kAudioHardwareBadObjectError;
}

static OSStatus AndroidPhoneAudio_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                            pid_t inClientProcessID, const AudioObjectPropertyAddress* inAddress,
                                            UInt32 inQualifierDataSize, const void* inQualifierData,
                                            UInt32 inDataSize, const void* inData)
{
    #pragma unused(inClientProcessID, inQualifierDataSize, inQualifierData)
    if(inDriver != gAudioServerPlugInDriverRef || inAddress == NULL || inData == NULL)
        return kAudioHardwareBadObjectError;

    switch(inObjectID)
    {
        case kObjectID_PlugIn:  return AndroidPhoneAudio_SetPlugInPropertyData(inAddress, inDataSize, inData);
        case kObjectID_Box:     return AndroidPhoneAudio_SetBoxPropertyData(inAddress, inDataSize, inData);
        default:                break;
    }

    A2PCDeviceState* theDevice = DeviceForObject(inObjectID);
    if(theDevice != NULL) return AndroidPhoneAudio_SetDevicePropertyData(theDevice, inAddress, inDataSize, inData);

    theDevice = DeviceForStream(inObjectID);
    if(theDevice != NULL) return AndroidPhoneAudio_SetStreamPropertyData(theDevice, inAddress, inDataSize, inData);

    return kAudioHardwareBadObjectError;
}

//==================================================================================================
#pragma mark - Plug-in object properties
//==================================================================================================

static Boolean AndroidPhoneAudio_HasPlugInProperty(AudioObjectID inObjectID, const AudioObjectPropertyAddress* inAddress)
{
    #pragma unused(inObjectID)
    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyBoxList:
        case kAudioPlugInPropertyTranslateUIDToBox:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
            return true;
        default:
            return false;
    }
}

static OSStatus AndroidPhoneAudio_IsPlugInPropertySettable(const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable)
{
    #pragma unused(inAddress)
    if(outIsSettable == NULL) return kAudioHardwareBadObjectError;
    *outIsSettable = false;
    return 0;
}

static OSStatus AndroidPhoneAudio_GetPlugInPropertyDataSize(const AudioObjectPropertyAddress* inAddress, UInt32* outDataSize)
{
    if(outDataSize == NULL) return kAudioHardwareBadObjectError;
    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:  *outDataSize = sizeof(AudioClassID); break;
        case kAudioObjectPropertyClass:      *outDataSize = sizeof(AudioClassID); break;
        case kAudioObjectPropertyOwner:      *outDataSize = sizeof(AudioObjectID); break;
        case kAudioObjectPropertyName:       *outDataSize = sizeof(CFStringRef); break;
        case kAudioObjectPropertyManufacturer: *outDataSize = sizeof(CFStringRef); break;
        case kAudioObjectPropertyOwnedObjects:
            *outDataSize = (1 + kDevice_Count) * sizeof(AudioObjectID);
            break;
        case kAudioPlugInPropertyBoxList:    *outDataSize = 1 * sizeof(AudioObjectID); break;
        case kAudioPlugInPropertyDeviceList: *outDataSize = kDevice_Count * sizeof(AudioObjectID); break;
        case kAudioPlugInPropertyTranslateUIDToBox:
        case kAudioPlugInPropertyTranslateUIDToDevice:
            *outDataSize = sizeof(AudioObjectID); break;
        default:
            return kAudioHardwareUnknownPropertyError;
    }
    return 0;
}

static OSStatus AndroidPhoneAudio_GetPlugInPropertyData(const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize,
                                                  UInt32* outDataSize, void* outData)
{
    if(outDataSize == NULL) return kAudioHardwareBadObjectError;

    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
            if(outData == NULL) return kAudioHardwareBadObjectError;
            if(inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID*)outData = kAudioPlugInClassID;
            *outDataSize = sizeof(AudioClassID);
            break;

        case kAudioObjectPropertyOwner:
            if(outData == NULL) return kAudioHardwareBadObjectError;
            if(inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID*)outData = kObjectID_System;
            *outDataSize = sizeof(AudioObjectID);
            break;

        case kAudioObjectPropertyName:
            if(outData == NULL) return kAudioHardwareBadObjectError;
            if(inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef*)outData = CFSTR("Android2PC Audio Bridge");
            *outDataSize = sizeof(CFStringRef);
            break;

        case kAudioObjectPropertyManufacturer:
            if(outData == NULL) return kAudioHardwareBadObjectError;
            if(inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef*)outData = CFSTR(kManufacturer_Name);
            *outDataSize = sizeof(CFStringRef);
            break;

        case kAudioObjectPropertyOwnedObjects:
        {
            if(outData == NULL) return kAudioHardwareBadObjectError;
            AudioObjectID* theList = (AudioObjectID*)outData;
            UInt32 theNumberItems = 0;
            if(inDataSize >= (UInt32)((1 + kDevice_Count) * sizeof(AudioObjectID)))
            {
                theList[theNumberItems++] = kObjectID_Box;
                for(UInt32 i = 0; i < kDevice_Count; ++i) theList[theNumberItems++] = gDevices[i].deviceID;
                *outDataSize = theNumberItems * sizeof(AudioObjectID);
            }
            else
            {
                *outDataSize = 0;
            }
            break;
        }

        case kAudioPlugInPropertyBoxList:
            if(outData == NULL) return kAudioHardwareBadObjectError;
            if(inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            ((AudioObjectID*)outData)[0] = kObjectID_Box;
            *outDataSize = sizeof(AudioObjectID);
            break;

        case kAudioPlugInPropertyDeviceList:
            if(outData == NULL) return kAudioHardwareBadObjectError;
            if(inDataSize < kDevice_Count * sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            for(UInt32 i = 0; i < kDevice_Count; ++i) ((AudioObjectID*)outData)[i] = gDevices[i].deviceID;
            *outDataSize = kDevice_Count * sizeof(AudioObjectID);
            break;

        default:
            return kAudioHardwareUnknownPropertyError;
    }
    return 0;
}

static OSStatus AndroidPhoneAudio_SetPlugInPropertyData(const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize, const void* inData)
{
    #pragma unused(inAddress, inDataSize, inData)
    return kAudioHardwareUnknownPropertyError;
}

//==================================================================================================
#pragma mark - Box object properties
//==================================================================================================

static Boolean AndroidPhoneAudio_HasBoxProperty(const AudioObjectPropertyAddress* inAddress)
{
    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioBoxPropertyBoxUID:
        case kAudioBoxPropertyTransportType:
        case kAudioBoxPropertyHasAudio:
        case kAudioBoxPropertyHasVideo:
        case kAudioBoxPropertyHasMIDI:
        case kAudioBoxPropertyIsProtected:
        case kAudioBoxPropertyAcquired:
        case kAudioBoxPropertyAcquisitionFailed:
        case kAudioBoxPropertyDeviceList:
        case kAudioBoxPropertyClockDeviceList:
            return true;
        default:
            return false;
    }
}

static OSStatus AndroidPhoneAudio_IsBoxPropertySettable(const AudioObjectPropertyAddress* inAddress, Boolean* outIsSettable)
{
    if(outIsSettable == NULL) return kAudioHardwareBadObjectError;
    *outIsSettable = false;
    switch(inAddress->mSelector)
    {
        case kAudioBoxPropertyAcquired:
            *outIsSettable = true;
            break;
        default:
            break;
    }
    return 0;
}

static OSStatus AndroidPhoneAudio_GetBoxPropertyDataSize(const AudioObjectPropertyAddress* inAddress, UInt32* outDataSize)
{
    if(outDataSize == NULL) return kAudioHardwareBadObjectError;
    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:     *outDataSize = sizeof(AudioClassID); break;
        case kAudioObjectPropertyOwner:     *outDataSize = sizeof(AudioObjectID); break;
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioBoxPropertyBoxUID:       *outDataSize = sizeof(CFStringRef); break;
        case kAudioBoxPropertyTransportType:
        case kAudioBoxPropertyHasAudio:
        case kAudioBoxPropertyHasVideo:
        case kAudioBoxPropertyHasMIDI:
        case kAudioBoxPropertyIsProtected:
        case kAudioBoxPropertyAcquired:
        case kAudioBoxPropertyAcquisitionFailed: *outDataSize = sizeof(UInt32); break;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioBoxPropertyDeviceList:
        case kAudioBoxPropertyClockDeviceList:  *outDataSize = 0; break;
        default:
            return kAudioHardwareUnknownPropertyError;
    }
    return 0;
}

static OSStatus AndroidPhoneAudio_GetBoxPropertyData(const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize,
                                               UInt32* outDataSize, void* outData)
{
    if(outDataSize == NULL) return kAudioHardwareBadObjectError;
    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
            if(outData == NULL || inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID*)outData = kAudioBoxClassID;
            *outDataSize = sizeof(AudioClassID);
            break;
        case kAudioObjectPropertyOwner:
            if(outData == NULL || inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID*)outData = kObjectID_PlugIn;
            *outDataSize = sizeof(AudioObjectID);
            break;
        case kAudioObjectPropertyName:
            if(outData == NULL || inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef*)outData = gBox_Name != NULL ? gBox_Name : CFSTR(kBox_Name);
            *outDataSize = sizeof(CFStringRef);
            break;
        case kAudioObjectPropertyManufacturer:
            if(outData == NULL || inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef*)outData = CFSTR(kManufacturer_Name);
            *outDataSize = sizeof(CFStringRef);
            break;
        case kAudioBoxPropertyBoxUID:
            if(outData == NULL || inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef*)outData = CFSTR(kBox_UID);
            *outDataSize = sizeof(CFStringRef);
            break;
        case kAudioBoxPropertyTransportType:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = kAudioDeviceTransportTypeVirtual;
            *outDataSize = sizeof(UInt32);
            break;
        case kAudioBoxPropertyHasAudio:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = 1;
            *outDataSize = sizeof(UInt32);
            break;
        case kAudioBoxPropertyHasVideo:
        case kAudioBoxPropertyHasMIDI:
        case kAudioBoxPropertyIsProtected:
        case kAudioBoxPropertyAcquisitionFailed:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = 0;
            *outDataSize = sizeof(UInt32);
            break;
        case kAudioBoxPropertyAcquired:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = gBox_Acquired ? 1 : 0;
            *outDataSize = sizeof(UInt32);
            break;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioBoxPropertyDeviceList:
        case kAudioBoxPropertyClockDeviceList:
            *outDataSize = 0;
            break;
        default:
            return kAudioHardwareUnknownPropertyError;
    }
    return 0;
}

static OSStatus AndroidPhoneAudio_SetBoxPropertyData(const AudioObjectPropertyAddress* inAddress, UInt32 inDataSize, const void* inData)
{
    if(inAddress->mSelector == kAudioBoxPropertyAcquired)
    {
        if(inData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        gBox_Acquired = (*(const UInt32*)inData) != 0;
        return 0;
    }
    return kAudioHardwareUnknownPropertyError;
}

//==================================================================================================
#pragma mark - Device object properties
//==================================================================================================

static Boolean AndroidPhoneAudio_HasDeviceProperty(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress)
{
    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyElementName:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyControlList:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kA2PC_PropertyDeviceIsRunningSomewhere:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyPreferredChannelsForStereo:
        case kAudioDevicePropertyPreferredChannelLayout:
            return true;

        /* Volume / mute live on the output device, main element, output scope. */
        case kA2PC_PropertyVolumeScalar:
        case kA2PC_PropertyMute:
            if(inDevice->isInput) return false;
            if(inAddress->mScope != kAudioObjectPropertyScopeOutput &&
               inAddress->mScope != kAudioObjectPropertyScopeGlobal) return false;
            return inAddress->mElement == kAudioObjectPropertyElementMain;

        default:
            return false;
    }
}

static OSStatus AndroidPhoneAudio_IsDevicePropertySettable(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress,
                                                     Boolean* outIsSettable)
{
    if(outIsSettable == NULL) return kAudioHardwareBadObjectError;
    *outIsSettable = false;

    switch(inAddress->mSelector)
    {
        case kAudioDevicePropertyNominalSampleRate:
            *outIsSettable = true;
            break;
        case kA2PC_PropertyVolumeScalar:
        case kA2PC_PropertyMute:
            if(!inDevice->isInput &&
               (inAddress->mScope == kAudioObjectPropertyScopeOutput || inAddress->mScope == kAudioObjectPropertyScopeGlobal) &&
               inAddress->mElement == kAudioObjectPropertyElementMain)
            {
                *outIsSettable = true;
            }
            break;
        default:
            break;
    }
    return 0;
}

static OSStatus AndroidPhoneAudio_GetDevicePropertyDataSize(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress,
                                                      UInt32* outDataSize)
{
    if(outDataSize == NULL) return kAudioHardwareBadObjectError;

    Boolean isInputScope  = (inAddress->mScope == kAudioObjectPropertyScopeInput);
    Boolean isOutputScope = (inAddress->mScope == kAudioObjectPropertyScopeOutput);

    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:     *outDataSize = sizeof(AudioClassID); break;
        case kAudioObjectPropertyOwner:     *outDataSize = sizeof(AudioObjectID); break;
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyElementName:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:  *outDataSize = sizeof(CFStringRef); break;
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kA2PC_PropertyDeviceIsRunningSomewhere:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kA2PC_PropertyMute:      *outDataSize = sizeof(UInt32); break;
        case kA2PC_PropertyVolumeScalar: *outDataSize = sizeof(Float32); break;
        case kAudioDevicePropertyNominalSampleRate: *outDataSize = sizeof(Float64); break;
        case kAudioDevicePropertyAvailableNominalSampleRates: *outDataSize = sizeof(AudioValueRange); break;
        case kAudioDevicePropertyRelatedDevices: *outDataSize = (kDevice_Count - 1) * sizeof(AudioObjectID); break;
        case kAudioDevicePropertyPreferredChannelsForStereo: *outDataSize = 2 * sizeof(UInt32); break;
        case kAudioDevicePropertyPreferredChannelLayout:
            *outDataSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                    (kDevice_Channels * sizeof(AudioChannelDescription)));
            break;
        case kAudioObjectPropertyControlList:
            *outDataSize = 0;
            break;
        case kAudioObjectPropertyOwnedObjects:
            *outDataSize = ((!isInputScope && !isOutputScope) ||
                            (isInputScope && inDevice->isInput) ||
                            (isOutputScope && !inDevice->isInput)) ? sizeof(AudioObjectID) : 0;
            break;
        case kAudioDevicePropertyStreams:
            *outDataSize = ((!isInputScope && !isOutputScope) ||
                            (isInputScope && inDevice->isInput) ||
                            (isOutputScope && !inDevice->isInput)) ? sizeof(AudioObjectID) : 0;
            break;
        default:
            return kAudioHardwareUnknownPropertyError;
    }
    return 0;
}

static OSStatus AndroidPhoneAudio_GetDevicePropertyData(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress,
                                                  UInt32 inDataSize, UInt32* outDataSize, void* outData)
{
    if(outDataSize == NULL) return kAudioHardwareBadObjectError;

    Boolean isInputScope  = (inAddress->mScope == kAudioObjectPropertyScopeInput);
    Boolean isOutputScope = (inAddress->mScope == kAudioObjectPropertyScopeOutput);
    Boolean scopeMatches  = ((!isInputScope && !isOutputScope) ||
                             (isInputScope && inDevice->isInput) ||
                             (isOutputScope && !inDevice->isInput));

    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:
            if(outData == NULL || inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID*)outData = kAudioDeviceClassID;
            *outDataSize = sizeof(AudioClassID);
            break;

        case kAudioObjectPropertyClass:
            if(outData == NULL || inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID*)outData = kAudioDeviceClassID;
            *outDataSize = sizeof(AudioClassID);
            break;

        case kAudioObjectPropertyOwner:
            if(outData == NULL || inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID*)outData = kObjectID_PlugIn;
            *outDataSize = sizeof(AudioObjectID);
            break;

        case kAudioObjectPropertyName:
        case kAudioObjectPropertyElementName:
            if(outData == NULL || inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef*)outData = CFStringCreateWithCString(NULL, inDevice->name, kCFStringEncodingUTF8);
            *outDataSize = sizeof(CFStringRef);
            break;

        case kAudioObjectPropertyManufacturer:
            if(outData == NULL || inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef*)outData = CFSTR(kManufacturer_Name);
            *outDataSize = sizeof(CFStringRef);
            break;

        case kAudioDevicePropertyDeviceUID:
            if(outData == NULL || inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef*)outData = CFStringCreateWithCString(NULL, inDevice->uid, kCFStringEncodingUTF8);
            *outDataSize = sizeof(CFStringRef);
            break;

        case kAudioDevicePropertyModelUID:
            if(outData == NULL || inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef*)outData = CFStringCreateWithCString(NULL, inDevice->modelUID, kCFStringEncodingUTF8);
            *outDataSize = sizeof(CFStringRef);
            break;

        case kAudioDevicePropertyTransportType:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = kAudioDeviceTransportTypeVirtual;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioDevicePropertyRelatedDevices:
        {
            if(outData == NULL) return kAudioHardwareBadObjectError;
            UInt32 theNumberItems = 0;
            if(inDataSize >= (UInt32)((kDevice_Count - 1) * sizeof(AudioObjectID)))
            {
                for(UInt32 i = 0; i < kDevice_Count; ++i)
                {
                    if(gDevices[i].deviceID != inDevice->deviceID)
                        ((AudioObjectID*)outData)[theNumberItems++] = gDevices[i].deviceID;
                }
            }
            *outDataSize = theNumberItems * sizeof(AudioObjectID);
            break;
        }

        case kAudioDevicePropertyClockDomain:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = 0;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioDevicePropertyDeviceIsAlive:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = 1;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioDevicePropertyDeviceIsRunning:
        case kA2PC_PropertyDeviceIsRunningSomewhere:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            pthread_mutex_lock(&inDevice->ioMutex);
            *(UInt32*)outData = inDevice->ioIsRunning > 0 ? 1 : 0;
            pthread_mutex_unlock(&inDevice->ioMutex);
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = scopeMatches ? 1 : 0;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = (!inDevice->isInput && (isOutputScope || (!isInputScope && !isOutputScope))) ? 1 : 0;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = 0;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioDevicePropertyStreams:
        case kAudioObjectPropertyOwnedObjects:
        {
            if(outData == NULL) return kAudioHardwareBadObjectError;
            UInt32 theNumberItems = 0;
            if(scopeMatches && inDataSize >= sizeof(AudioObjectID))
            {
                ((AudioObjectID*)outData)[theNumberItems++] = inDevice->streamID;
            }
            *outDataSize = theNumberItems * sizeof(AudioObjectID);
            break;
        }

        case kAudioObjectPropertyControlList:
            *outDataSize = 0;
            break;

        case kAudioDevicePropertyNominalSampleRate:
            if(outData == NULL || inDataSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
            *(Float64*)outData = kDevice_SampleRate;
            *outDataSize = sizeof(Float64);
            break;

        case kAudioDevicePropertyAvailableNominalSampleRates:
            if(outData == NULL || inDataSize < sizeof(AudioValueRange)) return kAudioHardwareBadPropertySizeError;
            ((AudioValueRange*)outData)[0].mMinimum = kDevice_SampleRate;
            ((AudioValueRange*)outData)[0].mMaximum = kDevice_SampleRate;
            *outDataSize = sizeof(AudioValueRange);
            break;

        case kAudioDevicePropertyIsHidden:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = 0;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioDevicePropertyZeroTimeStampPeriod:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = kDevice_ZeroTimeStampPeriod;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioDevicePropertyPreferredChannelsForStereo:
            if(outData == NULL || inDataSize < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            ((UInt32*)outData)[0] = 1;
            ((UInt32*)outData)[1] = 2;
            *outDataSize = 2 * sizeof(UInt32);
            break;

        case kAudioDevicePropertyPreferredChannelLayout:
        {
            UInt32 theSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                      (kDevice_Channels * sizeof(AudioChannelDescription)));
            if(outData == NULL || inDataSize < theSize) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout* theLayout = (AudioChannelLayout*)outData;
            memset(theLayout, 0, theSize);
            theLayout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            theLayout->mNumberChannelDescriptions = kDevice_Channels;
            theLayout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            theLayout->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = theSize;
            break;
        }

        case kA2PC_PropertyVolumeScalar:
            if(outData == NULL || inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32*)outData = inDevice->muted ? 0.0f : inDevice->volumeScalar;
            *outDataSize = sizeof(Float32);
            break;

        case kA2PC_PropertyMute:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = inDevice->muted ? 1 : 0;
            *outDataSize = sizeof(UInt32);
            break;

        default:
            return kAudioHardwareUnknownPropertyError;
    }
    return 0;
}

static OSStatus AndroidPhoneAudio_SetDevicePropertyData(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress,
                                                  UInt32 inDataSize, const void* inData)
{
    OSStatus theAnswer = 0;
    AudioObjectPropertyAddress theChanged[2];
    UInt32 theNumberChanged = 0;

    switch(inAddress->mSelector)
    {
        case kAudioDevicePropertyNominalSampleRate:
            if(inData == NULL || inDataSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
            /* 48 kHz is the only rate this bridge runs at.  The HAL validates
             * against AvailableNominalSampleRates before calling us, so this
             * is just belt and braces. */
            if(*(const Float64*)inData != kDevice_SampleRate) theAnswer = kAudioHardwareIllegalOperationError;
            break;

        case kA2PC_PropertyVolumeScalar:
        {
            if(inDevice->isInput) return kAudioHardwareUnknownPropertyError;
            if(inData == NULL || inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            Float32 theValue = *(const Float32*)inData;
            if(theValue < 0.0f) theValue = 0.0f;
            if(theValue > 1.0f) theValue = 1.0f;
            inDevice->volumeScalar = theValue;
            theChanged[theNumberChanged++] = *inAddress;
            break;
        }

        case kA2PC_PropertyMute:
        {
            if(inDevice->isInput) return kAudioHardwareUnknownPropertyError;
            if(inData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            inDevice->muted = (*(const UInt32*)inData) != 0;
            theChanged[theNumberChanged++] = *inAddress;
            break;
        }

        default:
            return kAudioHardwareUnknownPropertyError;
    }

    if(theAnswer == 0 && theNumberChanged > 0 && gPlugIn_Host != NULL)
    {
        gPlugIn_Host->PropertiesChanged(gPlugIn_Host, inDevice->deviceID, theNumberChanged, theChanged);
    }
    return theAnswer;
}

//==================================================================================================
#pragma mark - Stream object properties
//==================================================================================================

static Boolean AndroidPhoneAudio_HasStreamProperty(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress)
{
    #pragma unused(inDevice)
    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        default:
            return false;
    }
}

static OSStatus AndroidPhoneAudio_GetStreamPropertyDataSize(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress,
                                                      UInt32* outDataSize)
{
    #pragma unused(inDevice)
    if(outDataSize == NULL) return kAudioHardwareBadObjectError;
    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:     *outDataSize = sizeof(AudioClassID); break;
        case kAudioObjectPropertyOwner:     *outDataSize = sizeof(AudioObjectID); break;
        case kAudioObjectPropertyName:      *outDataSize = sizeof(CFStringRef); break;
        case kAudioObjectPropertyOwnedObjects: *outDataSize = 0; break;
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:   *outDataSize = sizeof(UInt32); break;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: *outDataSize = sizeof(AudioStreamBasicDescription); break;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: *outDataSize = sizeof(AudioStreamRangedDescription); break;
        default:
            return kAudioHardwareUnknownPropertyError;
    }
    return 0;
}

static OSStatus AndroidPhoneAudio_GetStreamPropertyData(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress,
                                                  UInt32 inDataSize, UInt32* outDataSize, void* outData)
{
    if(outDataSize == NULL) return kAudioHardwareBadObjectError;

    switch(inAddress->mSelector)
    {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
            if(outData == NULL || inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID*)outData = kAudioStreamClassID;
            *outDataSize = sizeof(AudioClassID);
            break;

        case kAudioObjectPropertyOwner:
            if(outData == NULL || inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID*)outData = inDevice->deviceID;
            *outDataSize = sizeof(AudioObjectID);
            break;

        case kAudioObjectPropertyName:
            if(outData == NULL || inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef*)outData = CFStringCreateWithCString(NULL, inDevice->name, kCFStringEncodingUTF8);
            *outDataSize = sizeof(CFStringRef);
            break;

        case kAudioObjectPropertyOwnedObjects:
            *outDataSize = 0;
            break;

        case kAudioStreamPropertyIsActive:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = 1;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioStreamPropertyDirection:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = inDevice->isInput ? 1 : 0;   /* 1 = input, 0 = output */
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioStreamPropertyTerminalType:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = inDevice->isInput ? kAudioStreamTerminalTypeMicrophone
                                                  : kAudioStreamTerminalTypeSpeaker;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioStreamPropertyStartingChannel:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = 1;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioStreamPropertyLatency:
            if(outData == NULL || inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            *(UInt32*)outData = 0;
            *outDataSize = sizeof(UInt32);
            break;

        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            if(outData == NULL || inDataSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
            FillStreamFormat((AudioStreamBasicDescription*)outData);
            *outDataSize = sizeof(AudioStreamBasicDescription);
            break;

        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
        {
            if(outData == NULL || inDataSize < sizeof(AudioStreamRangedDescription)) return kAudioHardwareBadPropertySizeError;
            AudioStreamRangedDescription* theDescription = (AudioStreamRangedDescription*)outData;
            memset(theDescription, 0, sizeof(*theDescription));
            FillStreamFormat(&theDescription->mFormat);
            theDescription->mSampleRateRange.mMinimum = kDevice_SampleRate;
            theDescription->mSampleRateRange.mMaximum = kDevice_SampleRate;
            *outDataSize = sizeof(AudioStreamRangedDescription);
            break;
        }

        default:
            return kAudioHardwareUnknownPropertyError;
    }
    return 0;
}

static OSStatus AndroidPhoneAudio_SetStreamPropertyData(A2PCDeviceState* inDevice, const AudioObjectPropertyAddress* inAddress,
                                                  UInt32 inDataSize, const void* inData)
{
    #pragma unused(inDevice)
    switch(inAddress->mSelector)
    {
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        {
            if(inData == NULL || inDataSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
            const AudioStreamBasicDescription* theFormat = (const AudioStreamBasicDescription*)inData;
            AudioStreamBasicDescription theSupported;
            FillStreamFormat(&theSupported);
            if(memcmp(theFormat, &theSupported, sizeof(theSupported)) != 0)
                return kAudioDeviceUnsupportedFormatError;
            return 0;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
    }
}

//==================================================================================================
#pragma mark - IO
//==================================================================================================

static OSStatus AndroidPhoneAudio_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID)
{
    #pragma unused(inClientID)
    OSStatus theAnswer = 0;
    FailWithAction(inDriver != gAudioServerPlugInDriverRef, theAnswer = kAudioHardwareBadObjectError, Done,
                   "StartIO: bad driver reference");

    A2PCDeviceState* theDevice = DeviceForObject(inDeviceObjectID);
    FailWithAction(theDevice == NULL, theAnswer = kAudioHardwareBadObjectError, Done, "StartIO: bad device ID");

    pthread_mutex_lock(&theDevice->ioMutex);
    if(theDevice->ioIsRunning == UINT64_MAX)
    {
        theAnswer = kAudioHardwareIllegalOperationError;
    }
    else if(theDevice->ioIsRunning == 0)
    {
        theDevice->ioIsRunning      = 1;
        theDevice->numberTimeStamps = 0;
        theDevice->anchorSampleTime = 0;
        theDevice->anchorHostTime   = mach_absolute_time();
    }
    else
    {
        ++theDevice->ioIsRunning;
    }
    pthread_mutex_unlock(&theDevice->ioMutex);

    /* StartIO is not on the real-time deadline path, so it is safe to hit the
     * filesystem here to (re)attach the ring. */
    RingAttach(theDevice->ring, theDevice->isInput, kDevice_Channels);

Done:
    return theAnswer;
}

static OSStatus AndroidPhoneAudio_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID)
{
    #pragma unused(inClientID)
    OSStatus theAnswer = 0;
    FailWithAction(inDriver != gAudioServerPlugInDriverRef, theAnswer = kAudioHardwareBadObjectError, Done,
                   "StopIO: bad driver reference");

    A2PCDeviceState* theDevice = DeviceForObject(inDeviceObjectID);
    FailWithAction(theDevice == NULL, theAnswer = kAudioHardwareBadObjectError, Done, "StopIO: bad device ID");

    pthread_mutex_lock(&theDevice->ioMutex);
    if(theDevice->ioIsRunning == 0)          theAnswer = kAudioHardwareIllegalOperationError;
    else if(theDevice->ioIsRunning == 1)     theDevice->ioIsRunning = 0;
    else                                     --theDevice->ioIsRunning;
    pthread_mutex_unlock(&theDevice->ioMutex);

Done:
    return theAnswer;
}

static OSStatus AndroidPhoneAudio_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                             UInt32 inClientID, Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed)
{
    #pragma unused(inClientID)
    OSStatus theAnswer = 0;
    UInt64 theCurrentHostTime;
    Float64 theHostTicksPerRingBuffer;
    Float64 theHostTickOffset;
    UInt64 theNextHostTime;

    FailWithAction(inDriver != gAudioServerPlugInDriverRef, theAnswer = kAudioHardwareBadObjectError, Done,
                   "GetZeroTimeStamp: bad driver reference");

    A2PCDeviceState* theDevice = DeviceForObject(inDeviceObjectID);
    FailWithAction(theDevice == NULL, theAnswer = kAudioHardwareBadObjectError, Done, "GetZeroTimeStamp: bad device ID");
    FailWithAction(outSampleTime == NULL || outHostTime == NULL || outSeed == NULL,
                   theAnswer = kAudioHardwareBadObjectError, Done, "GetZeroTimeStamp: null out parameter");

    pthread_mutex_lock(&theDevice->ioMutex);

    theCurrentHostTime = mach_absolute_time();
    theHostTicksPerRingBuffer = theDevice->hostTicksPerFrame * ((Float64)kDevice_ZeroTimeStampPeriod);
    theHostTickOffset = ((Float64)(theDevice->numberTimeStamps + 1)) * theHostTicksPerRingBuffer;
    theNextHostTime = theDevice->anchorHostTime + ((UInt64)theHostTickOffset);

    if(theNextHostTime <= theCurrentHostTime)
    {
        ++theDevice->numberTimeStamps;
    }

    *outSampleTime = theDevice->numberTimeStamps * kDevice_ZeroTimeStampPeriod;
    *outHostTime   = theDevice->anchorHostTime +
                     (((Float64)theDevice->numberTimeStamps) * theHostTicksPerRingBuffer);
    *outSeed       = 1;

    pthread_mutex_unlock(&theDevice->ioMutex);

Done:
    return theAnswer;
}

static OSStatus AndroidPhoneAudio_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                              UInt32 inClientID, UInt32 inOperationID,
                                              Boolean* outWillDo, Boolean* outWillDoInPlace)
{
    #pragma unused(inClientID)
    OSStatus theAnswer = 0;
    FailWithAction(inDriver != gAudioServerPlugInDriverRef, theAnswer = kAudioHardwareBadObjectError, Done,
                   "WillDoIOOperation: bad driver reference");

    A2PCDeviceState* theDevice = DeviceForObject(inDeviceObjectID);
    FailWithAction(theDevice == NULL, theAnswer = kAudioHardwareBadObjectError, Done, "WillDoIOOperation: bad device ID");

    Boolean willDo = false;
    Boolean willDoInPlace = true;

    if(inOperationID == kAudioServerPlugInIOOperationReadInput)   willDo = theDevice->isInput;
    if(inOperationID == kAudioServerPlugInIOOperationWriteMix)    willDo = !theDevice->isInput;

    if(outWillDo != NULL)         *outWillDo = willDo;
    if(outWillDoInPlace != NULL)  *outWillDoInPlace = willDoInPlace;

Done:
    return theAnswer;
}

static OSStatus AndroidPhoneAudio_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                             UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                             const AudioServerPlugInIOCycleInfo* inIOCycleInfo)
{
    #pragma unused(inClientID, inOperationID, inIOBufferFrameSize, inIOCycleInfo)
    OSStatus theAnswer = 0;
    FailWithAction(inDriver != gAudioServerPlugInDriverRef, theAnswer = kAudioHardwareBadObjectError, Done,
                   "BeginIOOperation: bad driver reference");
    FailWithAction(DeviceForObject(inDeviceObjectID) == NULL, theAnswer = kAudioHardwareBadObjectError, Done,
                   "BeginIOOperation: bad device ID");
Done:
    return theAnswer;
}

static OSStatus AndroidPhoneAudio_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                          AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID,
                                          UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo* inIOCycleInfo,
                                          void* ioMainBuffer, void* ioSecondaryBuffer)
{
    #pragma unused(inClientID, inIOCycleInfo, ioSecondaryBuffer)
    OSStatus theAnswer = 0;
    FailWithAction(inDriver != gAudioServerPlugInDriverRef, theAnswer = kAudioHardwareBadObjectError, Done,
                   "DoIOOperation: bad driver reference");

    A2PCDeviceState* theDevice = DeviceForObject(inDeviceObjectID);
    FailWithAction(theDevice == NULL, theAnswer = kAudioHardwareBadObjectError, Done, "DoIOOperation: bad device ID");
    FailWithAction(inStreamObjectID != theDevice->streamID, theAnswer = kAudioHardwareBadObjectError, Done,
                   "DoIOOperation: bad stream ID");
    FailIf(ioMainBuffer == NULL || inIOBufferFrameSize == 0, Done, "DoIOOperation: null buffer");

    if(inOperationID == kAudioServerPlugInIOOperationReadInput && theDevice->isInput)
    {
        /* Phone -> Mac.  The host is the producer; we are the consumer.
         * A missing/empty ring yields silence, which is exactly what a
         * microphone with no phone attached should sound like. */
        A2PCRing* theRing = RingGet(theDevice->ring);
        if(theRing != NULL)
        {
            A2PCRingRead(theRing, (float*)ioMainBuffer, inIOBufferFrameSize);
        }
        else
        {
            memset(ioMainBuffer, 0, (size_t)inIOBufferFrameSize * kDevice_Channels * sizeof(Float32));
        }
    }
    else if(inOperationID == kAudioServerPlugInIOOperationWriteMix && !theDevice->isInput)
    {
        /* Mac -> phone.  We are the producer; the host is the consumer. */
        Float32 theGain = theDevice->muted ? 0.0f : theDevice->volumeScalar;
        float*  theBuffer = (float*)ioMainBuffer;

        if(theGain != 1.0f)
        {
            size_t theSampleCount = (size_t)inIOBufferFrameSize * kDevice_Channels;
            for(size_t i = 0; i < theSampleCount; ++i) theBuffer[i] *= theGain;
        }

        A2PCRing* theRing = RingGet(theDevice->ring);
        if(theRing != NULL)
        {
            A2PCRingWrite(theRing, theBuffer, inIOBufferFrameSize);
        }
        /* else: nobody listening, drop the audio (never block the IO thread). */
    }

Done:
    return theAnswer;
}

static OSStatus AndroidPhoneAudio_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                           UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                           const AudioServerPlugInIOCycleInfo* inIOCycleInfo)
{
    #pragma unused(inClientID, inOperationID, inIOBufferFrameSize, inIOCycleInfo)
    OSStatus theAnswer = 0;
    FailWithAction(inDriver != gAudioServerPlugInDriverRef, theAnswer = kAudioHardwareBadObjectError, Done,
                   "EndIOOperation: bad driver reference");
    FailWithAction(DeviceForObject(inDeviceObjectID) == NULL, theAnswer = kAudioHardwareBadObjectError, Done,
                   "EndIOOperation: bad device ID");
Done:
    return theAnswer;
}
