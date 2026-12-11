// SPDX-License-Identifier: BSD-2-Clause-Patent
// CoreAudio AudioServerPlugIn for Xiaomi Redmi Note 9 (merlinx, MT6768).
// Self-contained iOS ARM64 C implementation (no macOS-only CoreAudio headers).
// Connects to MerlinxAudioService via IOKit IOUserClient + zero-copy DMA ring,
// with host-time clock fallback so mediaserverd stays stable even if HW is disabled.
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "MerlinxAudioABI.h"

/* Minimal IOKit & COM user-space declarations (no macOS-only headers required) */
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef int32_t     mx_HRESULT;
typedef uint32_t    mx_ULONG;

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t masterPort, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask,
                                   uint32_t type, io_connect_t *connect);
extern kern_return_t IOServiceClose(io_connect_t connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallScalarMethod(io_connect_t connection, uint32_t selector,
                                               const uint64_t *input, uint32_t inputCnt,
                                               uint64_t *output, uint32_t *outputCnt);
extern kern_return_t IOConnectMapMemory64(io_connect_t connect, uint32_t memoryType,
                                          task_port_t intoTask, mach_vm_address_t *atAddress,
                                          mach_vm_size_t *ofSize, uint32_t options);
extern kern_return_t IOConnectUnmapMemory64(io_connect_t connect, uint32_t memoryType,
                                            task_port_t fromTask, mach_vm_address_t atAddress);

/* Apple AudioServerPlugIn / CoreAudio standard FourCC & ABI definitions */
typedef uint32_t AudioObjectID;
typedef uint32_t AudioClassID;
typedef uint32_t AudioObjectPropertySelector;
typedef uint32_t AudioObjectPropertyScope;
typedef uint32_t AudioObjectPropertyElement;
typedef int32_t  OSStatus;

#define kAudioHardwareNoError                   0
#define kAudioHardwareNotRunningError           0x73746F70 /* 'stop' */
#define kAudioHardwareUnspecifiedError          0x77686174 /* 'what' */
#define kAudioHardwareUnknownPropertyError      0x77686F3F /* 'who?' */
#define kAudioHardwareBadPropertySizeError      0x2173697A /* '!siz' */
#define kAudioHardwareIllegalOperationError     0x6E6F7065 /* 'nope' */
#define kAudioHardwareBadObjectError            0x216F626A /* '!obj' */
#define kAudioHardwareUnsupportedOperationError 0x756E6F70 /* 'unop' */

#define kAudioObjectUnknown                     0U
#define kAudioObjectPlugInObject                1U
#define kObjectID_Device                        2U
#define kObjectID_Stream_Output                 3U
#define kObjectID_Volume_Output_Master          4U
#define kObjectID_Mute_Output_Master            5U

#define kAudioObjectPropertyScopeGlobal         0x676C6F62 /* 'glob' */
#define kAudioObjectPropertyScopeInput          0x696E7074 /* 'inpt' */
#define kAudioObjectPropertyScopeOutput         0x6F757470 /* 'outp' */
#define kAudioObjectPropertyElementMain         0U

/* Class IDs */
#define kAudioObjectClassID                     0x616F626A /* 'aobj' */
#define kAudioPlugInClassID                     0x61706C67 /* 'aplg' */
#define kAudioDeviceClassID                     0x61646576 /* 'adev' */
#define kAudioStreamClassID                     0x61737472 /* 'astr' */
#define kAudioControlClassID                    0x6163746C /* 'actl' */
#define kAudioLevelControlClassID               0x6C65766C /* 'levl' */
#define kAudioVolumeControlClassID              0x766C6D65 /* 'vlme' */
#define kAudioBooleanControlClassID             0x746F676C /* 'togl' */
#define kAudioMuteControlClassID                0x6D757465 /* 'mute' */

/* Object / PlugIn / Device / Stream / Control property selectors */
#define kAudioObjectPropertyBaseClass           0x62636C73 /* 'bcls' */
#define kAudioObjectPropertyClass               0x636C6173 /* 'clas' */
#define kAudioObjectPropertyOwner               0x73746476 /* 'stdv' */
#define kAudioObjectPropertyName                0x6C6E616D /* 'lnam' */
#define kAudioObjectPropertyManufacturer        0x6C6D616B /* 'lmak' */
#define kAudioObjectPropertyOwnedObjects        0x6F776E64 /* 'ownd' */
#define kAudioObjectPropertyControlList         0x6374726C /* 'ctrl' */

#define kAudioPlugInPropertyDeviceList          0x64657623 /* 'dev#' */
#define kAudioPlugInPropertyTranslateUIDToDevice 0x75696464 /* 'uidd' */
#define kAudioPlugInPropertyResourceBundle      0x72737263 /* 'rsrc' */

#define kAudioDevicePropertyDeviceUID           0x75696420 /* 'uid ' */
#define kAudioDevicePropertyModelUID            0x6D756964 /* 'muid' */
#define kAudioDevicePropertyTransportType       0x7472616E /* 'tran' */
#define kAudioDevicePropertyRelatedDevices      0x616B696E /* 'akin' */
#define kAudioDevicePropertyClockDomain         0x636C6B64 /* 'clkd' */
#define kAudioDevicePropertyDeviceIsAlive       0x6C69766E /* 'livn' */
#define kAudioDevicePropertyDeviceIsRunning     0x676F696E /* 'goin' */
#define kAudioDevicePropertyDeviceCanBeDefaultDevice 0x64666C74 /* 'dflt' */
#define kAudioDevicePropertyDeviceCanBeDefaultSystemDevice 0x73666C74 /* 'sflt' */
#define kAudioDevicePropertyLatency             0x6C746E63 /* 'ltnc' */
#define kAudioDevicePropertyStreams             0x73746D23 /* 'stm#' */
#define kAudioDevicePropertySafetyOffset        0x73616674 /* 'saft' */
#define kAudioDevicePropertyNominalSampleRate   0x6E737274 /* 'nsrt' */
#define kAudioDevicePropertyAvailableNominalSampleRates 0x6E737223 /* 'nsr#' */
#define kAudioDevicePropertyIsHidden            0x6869646E /* 'hidn' */
#define kAudioDevicePropertyZeroTimeStampPeriod 0x72696E67 /* 'ring' */
#define kAudioDevicePropertyPreferredChannelsForStereo 0x64636832 /* 'dch2' */
#define kAudioDevicePropertyPreferredChannelLayout 0x73726E64 /* 'srnd' */

#define kAudioStreamPropertyIsActive            0x73616374 /* 'sact' */
#define kAudioStreamPropertyDirection           0x73646972 /* 'sdir' */
#define kAudioStreamPropertyTerminalType        0x7465726D /* 'term' */
#define kAudioStreamPropertyStartingChannel     0x7363686E /* 'schn' */
#define kAudioStreamPropertyLatency             0x6C746E63 /* 'ltnc' */
#define kAudioStreamPropertyVirtualFormat       0x73666D74 /* 'sfmt' */
#define kAudioStreamPropertyPhysicalFormat      0x70667420 /* 'pft ' */
#define kAudioStreamPropertyAvailableVirtualFormats  0x73666D61 /* 'sfma' */
#define kAudioStreamPropertyAvailablePhysicalFormats 0x70667461 /* 'pfta' */

#define kAudioControlPropertyScope              0x63736370 /* 'cscp' */
#define kAudioControlPropertyElement            0x63656C6D /* 'celm' */
#define kAudioLevelControlPropertyScalarValue   0x6C637376 /* 'lcsv' */
#define kAudioLevelControlPropertyDecibelValue  0x6C636476 /* 'lcdv' */
#define kAudioLevelControlPropertyDecibelRange  0x6C636472 /* 'lcdr' */
#define kAudioLevelControlPropertyConvertScalarToDecibels 0x6C637364 /* 'lcsd' */
#define kAudioLevelControlPropertyConvertDecibelsToScalar 0x6C636473 /* 'lcds' */
#define kAudioBooleanControlPropertyValue       0x6263766C /* 'bcvl' */

#define kAudioDeviceTransportTypeBuiltIn        0x626C746E /* 'bltn' */
#define kAudioStreamTerminalTypeSpeaker         0x73706B72 /* 'spkr' */
#define kAudioFormatLinearPCM                   0x6C70636D /* 'lpcm' */
#define kAudioFormatFlagIsFloat                 (1U << 0)
#define kAudioFormatFlagIsPacked                (1U << 3)

#define kAudioServerPlugInIOOperationWriteMix   0x6D697820 /* 'mix ' */

typedef struct AudioObjectPropertyAddress {
    AudioObjectPropertySelector mSelector;
    AudioObjectPropertyScope    mScope;
    AudioObjectPropertyElement  mElement;
} AudioObjectPropertyAddress;

typedef struct AudioValueRange {
    double mMinimum;
    double mMaximum;
} AudioValueRange;

typedef struct AudioStreamBasicDescription {
    double   mSampleRate;
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
} AudioStreamBasicDescription;

typedef struct AudioStreamRangedDescription {
    AudioStreamBasicDescription mFormat;
    AudioValueRange             mSampleRateRange;
} AudioStreamRangedDescription;

typedef struct AudioTimeStamp {
    double   mSampleTime;
    uint64_t mHostTime;
    double   mRateScalar;
    uint64_t mWordClockTime;
    uint8_t  mSMPTETime[24];
    uint32_t mFlags;
    uint32_t mReserved;
} AudioTimeStamp;

typedef struct AudioServerPlugInIOCycleInfo {
    uint64_t       mIOCycleCounter;
    uint32_t       mNominalIOBufferFrameSize;
    AudioTimeStamp mCurrentTime;
    AudioTimeStamp mInputTime;
    AudioTimeStamp mOutputTime;
    double         mMasterHostTicksPerFrame;
    double         mDeviceHostTicksPerFrame;
} AudioServerPlugInIOCycleInfo;

typedef struct AudioServerPlugInClientInfo {
    uint32_t    mClientID;
    pid_t       mProcessID;
    Boolean     mIsNativeEndian;
    CFStringRef mBundleID;
} AudioServerPlugInClientInfo;

typedef struct AudioServerPlugInHostInterface {
    OSStatus (*PropertiesChanged)(const struct AudioServerPlugInHostInterface *inHost,
                                  AudioObjectID inObjectID,
                                  uint32_t inNumberAddresses,
                                  const AudioObjectPropertyAddress *inAddresses);
    OSStatus (*CopyFromStorage)(const struct AudioServerPlugInHostInterface *inHost,
                                CFStringRef inKey, CFPropertyListRef *outData);
    OSStatus (*WriteToStorage)(const struct AudioServerPlugInHostInterface *inHost,
                               CFStringRef inKey, CFPropertyListRef inData);
    OSStatus (*DeleteFromStorage)(const struct AudioServerPlugInHostInterface *inHost,
                                  CFStringRef inKey);
    OSStatus (*RequestDeviceConfigurationChange)(const struct AudioServerPlugInHostInterface *inHost,
                                                 AudioObjectID inDeviceObjectID,
                                                 uint64_t inChangeAction,
                                                 void *inChangeInfo);
} AudioServerPlugInHostInterface;

typedef const AudioServerPlugInHostInterface *AudioServerPlugInHostRef;

struct AudioServerPlugInDriverInterface;
typedef struct AudioServerPlugInDriverInterface **AudioServerPlugInDriverRef;

typedef struct AudioServerPlugInDriverInterface {
    void *_reserved;
    mx_HRESULT (*QueryInterface)(void *inDriver, CFUUIDBytes inUUID, void **outInterface);
    mx_ULONG (*AddRef)(void *inDriver);
    mx_ULONG (*Release)(void *inDriver);
    OSStatus (*Initialize)(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
    OSStatus (*CreateDevice)(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription,
                             const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID);
    OSStatus (*DestroyDevice)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
    OSStatus (*AddDeviceClient)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                const AudioServerPlugInClientInfo *inClientInfo);
    OSStatus (*RemoveDeviceClient)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                   const AudioServerPlugInClientInfo *inClientInfo);
    OSStatus (*PerformDeviceConfigurationChange)(AudioServerPlugInDriverRef inDriver,
                                                 AudioObjectID inDeviceObjectID,
                                                 uint64_t inChangeAction, void *inChangeInfo);
    OSStatus (*AbortDeviceConfigurationChange)(AudioServerPlugInDriverRef inDriver,
                                               AudioObjectID inDeviceObjectID,
                                               uint64_t inChangeAction, void *inChangeInfo);
    Boolean (*HasProperty)(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                           pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress);
    OSStatus (*IsPropertySettable)(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                   pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                   Boolean *outIsSettable);
    OSStatus (*GetPropertyDataSize)(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                    pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                    uint32_t inQualifierDataSize, const void *inQualifierData,
                                    uint32_t *outDataSize);
    OSStatus (*GetPropertyData)(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                uint32_t inQualifierDataSize, const void *inQualifierData,
                                uint32_t inDataSize, uint32_t *outDataSize, void *outData);
    OSStatus (*SetPropertyData)(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                uint32_t inQualifierDataSize, const void *inQualifierData,
                                uint32_t inDataSize, const void *inData);
    OSStatus (*StartIO)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                        uint32_t inClientID);
    OSStatus (*StopIO)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                       uint32_t inClientID);
    OSStatus (*GetZeroTimeStamp)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                 uint32_t inClientID, double *outSampleTime, uint64_t *outHostTime,
                                 uint64_t *outSeed);
    OSStatus (*WillDoIOOperation)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                  uint32_t inClientID, uint32_t inOperationID, Boolean *outWillDo,
                                  Boolean *outWillDoInPlace);
    OSStatus (*BeginIOOperation)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                 uint32_t inClientID, uint32_t inOperationID,
                                 uint32_t inIOBufferFrameSize,
                                 const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
    OSStatus (*DoIOOperation)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                              AudioObjectID inStreamObjectID, uint32_t inClientID,
                              uint32_t inOperationID, uint32_t inIOBufferFrameSize,
                              const AudioServerPlugInIOCycleInfo *inIOCycleInfo,
                              void *ioMainBuffer, void *ioSecondaryBuffer);
    OSStatus (*EndIOOperation)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                               uint32_t inClientID, uint32_t inOperationID,
                               uint32_t inIOBufferFrameSize,
                               const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
} AudioServerPlugInDriverInterface;

/* Plugin global state */
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static AudioServerPlugInHostRef gHost = NULL;
static uint32_t gIOClients = 0U;
static uint64_t gStartHostTime = 0ULL;
static double gHostTicksPerFrame = 0.0;
static float gVolumeScalar = 0.75f;
static uint32_t gMuted = 0U;

static io_connect_t gConn = 0;
static mach_vm_address_t gShmAddr = 0;
static struct MerlinxAudioSharedHeader *gHdr = NULL;
static int16_t *gRingPcm = NULL;

static const float kMinDb = -60.0f;
static const float kMaxDb = 0.0f;

static float scalarToDb(float s)
{
    if (s <= 0.0f) return kMinDb;
    if (s >= 1.0f) return kMaxDb;
    return kMinDb + s * (kMaxDb - kMinDb);
}

static float dbToScalar(float db)
{
    if (db <= kMinDb) return 0.0f;
    if (db >= kMaxDb) return 1.0f;
    return (db - kMinDb) / (kMaxDb - kMinDb);
}

static void openKernelServiceLocked(void)
{
    if (gConn != 0) {
        return;
    }
    CFMutableDictionaryRef matching = IOServiceMatching(MERLINX_AUDIO_SERVICE_NAME);
    if (!matching) {
        return;
    }
    io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, matching);
    if (svc == 0) {
        return;
    }
    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != 0 || conn == 0) {
        return;
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    kr = IOConnectMapMemory64(conn, 0, mach_task_self(), &addr, &size, 0x00000001U /* kIOMapAnywhere */);
    if (kr != 0 || addr == 0 || size < MERLINX_AUDIO_SHM_TOTAL_BYTES) {
        IOServiceClose(conn);
        return;
    }
    struct MerlinxAudioSharedHeader *hdr = (struct MerlinxAudioSharedHeader *)(uintptr_t)addr;
    if (hdr->magic != MERLINX_AUDIO_SHM_MAGIC) {
        IOConnectUnmapMemory64(conn, 0, mach_task_self(), addr);
        IOServiceClose(conn);
        return;
    }
    gConn = conn;
    gShmAddr = addr;
    gHdr = hdr;
    gRingPcm = (int16_t *)((uintptr_t)addr + MERLINX_AUDIO_RING_OFFSET);
}

static void pushVolumeToKernelLocked(void)
{
    if (gConn == 0) {
        return;
    }
    uint64_t in[2];
    float s = gVolumeScalar;
    if (s < 0.0f) s = 0.0f;
    if (s > 1.0f) s = 1.0f;
    in[0] = (uint64_t)(s * 65536.0f);
    in[1] = (uint64_t)(gMuted ? 1U : 0U);
    IOConnectCallScalarMethod(gConn, MERLINX_AUDIO_SEL_SET_VOLUME, in, 2, NULL, NULL);
}

static void fillStreamDesc(AudioStreamBasicDescription *d)
{
    memset(d, 0, sizeof(*d));
    d->mSampleRate = (double)MERLINX_AUDIO_SAMPLE_RATE;
    d->mFormatID = kAudioFormatLinearPCM;
    d->mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    d->mBytesPerPacket = 8U;
    d->mFramesPerPacket = 1U;
    d->mBytesPerFrame = 8U;
    d->mChannelsPerFrame = MERLINX_AUDIO_CHANNELS;
    d->mBitsPerChannel = 32U;
}

/* COM IUnknown */
static mx_HRESULT mxQueryInterface(void *inDriver, CFUUIDBytes inUUID, void **outInterface)
{
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    /* IUnknownUUID: 00000000-0000-0000-C000-000000000046 */
    CFUUIDRef unk = CFUUIDGetConstantUUIDWithBytes(NULL,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46);
    /* kAudioServerPlugInDriverInterfaceUUID: EEA5773D-CC43-49F1-8E00-8F96E7D23B17 */
    CFUUIDRef drv = CFUUIDGetConstantUUIDWithBytes(NULL,
        0xEE,0xA5,0x77,0x3D,0xCC,0x43,0x49,0xF1,0x8E,0x00,0x8F,0x96,0xE7,0xD2,0x3B,0x17);
    Boolean match = CFEqual(req, unk) || CFEqual(req, drv);
    CFRelease(req);
    if (match) {
        if (outInterface) *outInterface = inDriver;
        return 0; /* S_OK */
    }
    if (outInterface) *outInterface = NULL;
    return (mx_HRESULT)0x80004002U; /* E_NOINTERFACE */
}

static mx_ULONG mxAddRef(void *inDriver) { (void)inDriver; return 1U; }
static mx_ULONG mxRelease(void *inDriver) { (void)inDriver; return 1U; }

static OSStatus mxInitialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost)
{
    (void)inDriver;
    pthread_mutex_lock(&gLock);
    gHost = inHost;
    mach_timebase_info_data_t tb = {1, 1};
    mach_timebase_info(&tb);
    /* ticks per second = 1e9 * denom / numer */
    double ticksPerSec = (1000000000.0 * (double)tb.denom) / (double)tb.numer;
    gHostTicksPerFrame = ticksPerSec / (double)MERLINX_AUDIO_SAMPLE_RATE;
    openKernelServiceLocked();
    pushVolumeToKernelLocked();
    pthread_mutex_unlock(&gLock);
    return kAudioHardwareNoError;
}

static OSStatus mxCreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc,
                               const AudioServerPlugInClientInfo *ci, AudioObjectID *outID)
{ (void)d; (void)desc; (void)ci; (void)outID; return kAudioHardwareUnsupportedOperationError; }

static OSStatus mxDestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID id)
{ (void)d; (void)id; return kAudioHardwareUnsupportedOperationError; }

static OSStatus mxAddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id,
                                  const AudioServerPlugInClientInfo *ci)
{ (void)d; (void)id; (void)ci; return kAudioHardwareNoError; }

static OSStatus mxRemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id,
                                     const AudioServerPlugInClientInfo *ci)
{ (void)d; (void)id; (void)ci; return kAudioHardwareNoError; }

static OSStatus mxPerformConfigChange(AudioServerPlugInDriverRef d, AudioObjectID id,
                                      uint64_t act, void *info)
{ (void)d; (void)id; (void)act; (void)info; return kAudioHardwareNoError; }

static OSStatus mxAbortConfigChange(AudioServerPlugInDriverRef d, AudioObjectID id,
                                    uint64_t act, void *info)
{ (void)d; (void)id; (void)act; (void)info; return kAudioHardwareNoError; }

static Boolean mxHasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj,
                             pid_t pid, const AudioObjectPropertyAddress *addr)
{
    (void)d; (void)pid;
    if (!addr) return false;
    switch (obj) {
    case kAudioObjectPlugInObject:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
            return true;
        default:
            return false;
        }
    case kObjectID_Device:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyControlList:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyPreferredChannelsForStereo:
            return true;
        default:
            return false;
        }
    case kObjectID_Stream_Output:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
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
    case kObjectID_Volume_Output_Master:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyDecibelRange:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            return true;
        default:
            return false;
        }
    case kObjectID_Mute_Output_Master:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            return true;
        default:
            return false;
        }
    default:
        return false;
    }
}

static OSStatus mxIsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                     pid_t pid, const AudioObjectPropertyAddress *addr,
                                     Boolean *outSettable)
{
    (void)d; (void)pid;
    if (!addr || !outSettable) return kAudioHardwareIllegalOperationError;
    *outSettable = false;
    if (obj == kObjectID_Volume_Output_Master &&
        (addr->mSelector == kAudioLevelControlPropertyScalarValue ||
         addr->mSelector == kAudioLevelControlPropertyDecibelValue)) {
        *outSettable = true;
    } else if (obj == kObjectID_Mute_Output_Master &&
               addr->mSelector == kAudioBooleanControlPropertyValue) {
        *outSettable = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus mxGetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                      pid_t pid, const AudioObjectPropertyAddress *addr,
                                      uint32_t qSize, const void *qData, uint32_t *outSize)
{
    (void)d; (void)pid; (void)qSize; (void)qData;
    if (!addr || !outSize) return kAudioHardwareIllegalOperationError;
    switch (obj) {
    case kAudioObjectPlugInObject:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioPlugInPropertyTranslateUIDToDevice:
            *outSize = sizeof(uint32_t);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
        case kAudioPlugInPropertyResourceBundle:
            *outSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            *outSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    case kObjectID_Device:
        switch (addr->mSelector) {
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
            *outSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            *outSize = (addr->mScope == kAudioObjectPropertyScopeInput) ? 0U : (3U * sizeof(AudioObjectID));
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            *outSize = (addr->mScope == kAudioObjectPropertyScopeInput) ? 0U : (2U * sizeof(AudioObjectID));
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            *outSize = (addr->mScope == kAudioObjectPropertyScopeInput) ? 0U : sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate:
            *outSize = sizeof(double);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates:
            *outSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            *outSize = 2U * sizeof(uint32_t);
            return kAudioHardwareNoError;
        default:
            *outSize = sizeof(uint32_t);
            return kAudioHardwareNoError;
        }
    case kObjectID_Stream_Output:
        switch (addr->mSelector) {
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *outSize = sizeof(AudioStreamBasicDescription);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            *outSize = sizeof(AudioStreamRangedDescription);
            return kAudioHardwareNoError;
        default:
            *outSize = sizeof(uint32_t);
            return kAudioHardwareNoError;
        }
    case kObjectID_Volume_Output_Master:
        switch (addr->mSelector) {
        case kAudioLevelControlPropertyDecibelRange:
            *outSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            *outSize = sizeof(float);
            return kAudioHardwareNoError;
        default:
            *outSize = sizeof(uint32_t);
            return kAudioHardwareNoError;
        }
    case kObjectID_Mute_Output_Master:
        *outSize = sizeof(uint32_t);
        return kAudioHardwareNoError;
    default:
        return kAudioHardwareBadObjectError;
    }
}

static OSStatus mxGetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                  pid_t pid, const AudioObjectPropertyAddress *addr,
                                  uint32_t qSize, const void *qData,
                                  uint32_t inSize, uint32_t *outSize, void *outData)
{
    (void)d; (void)pid; (void)qSize;
    if (!addr || !outSize || !outData) return kAudioHardwareIllegalOperationError;

    switch (obj) {
    case kAudioObjectPlugInObject:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioPlugInClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kAudioObjectUnknown; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            *(CFStringRef *)outData = CFSTR("Xiaomi / UniXNU"); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioPlugInPropertyResourceBundle:
            *(CFStringRef *)outData = CFSTR(""); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            if (inSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)outData = kObjectID_Device; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioPlugInPropertyTranslateUIDToDevice:
            if (qData && CFEqual(*(const CFStringRef *)qData, CFSTR("MerlinxAudio-BuiltIn-0"))) {
                *(AudioObjectID *)outData = kObjectID_Device;
            } else {
                *(AudioObjectID *)outData = kAudioObjectUnknown;
            }
            *outSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    case kObjectID_Device:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioDeviceClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kAudioObjectPlugInObject; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
            *(CFStringRef *)outData = CFSTR("Merlinx Audio"); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            *(CFStringRef *)outData = CFSTR("Xiaomi / MT6768"); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceUID:
            *(CFStringRef *)outData = CFSTR("MerlinxAudio-BuiltIn-0"); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyModelUID:
            *(CFStringRef *)outData = CFSTR("MerlinxAudio-MT6768"); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyTransportType:
            *(uint32_t *)outData = kAudioDeviceTransportTypeBuiltIn; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *(AudioObjectID *)outData = kObjectID_Device; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioDevicePropertyClockDomain:
            *(uint32_t *)outData = 0U; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsAlive:
            *(uint32_t *)outData = 1U; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsRunning:
            pthread_mutex_lock(&gLock);
            *(uint32_t *)outData = (gIOClients > 0U) ? 1U : 0U;
            pthread_mutex_unlock(&gLock);
            *outSize = sizeof(uint32_t);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            *(uint32_t *)outData = (addr->mScope == kAudioObjectPropertyScopeInput) ? 0U : 1U;
            *outSize = sizeof(uint32_t);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyLatency:
            *(uint32_t *)outData = 256U; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioDevicePropertySafetyOffset:
            *(uint32_t *)outData = 128U; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioDevicePropertyIsHidden:
            *(uint32_t *)outData = 0U; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioDevicePropertyZeroTimeStampPeriod:
            *(uint32_t *)outData = MERLINX_AUDIO_RING_FRAMES; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate:
            *(double *)outData = (double)MERLINX_AUDIO_SAMPLE_RATE; *outSize = sizeof(double); return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r = { (double)MERLINX_AUDIO_SAMPLE_RATE, (double)MERLINX_AUDIO_SAMPLE_RATE };
            memcpy(outData, &r, sizeof(r));
            *outSize = sizeof(r);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            uint32_t ch[2] = { 1U, 2U };
            memcpy(outData, ch, sizeof(ch));
            *outSize = sizeof(ch);
            return kAudioHardwareNoError;
        }
        case kAudioObjectPropertyOwnedObjects:
            if (addr->mScope == kAudioObjectPropertyScopeInput) { *outSize = 0U; return kAudioHardwareNoError; }
            {
                AudioObjectID objs[3] = { kObjectID_Stream_Output, kObjectID_Volume_Output_Master, kObjectID_Mute_Output_Master };
                uint32_t n = inSize / sizeof(AudioObjectID);
                if (n > 3U) n = 3U;
                memcpy(outData, objs, n * sizeof(AudioObjectID));
                *outSize = n * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
        case kAudioObjectPropertyControlList:
            if (addr->mScope == kAudioObjectPropertyScopeInput) { *outSize = 0U; return kAudioHardwareNoError; }
            {
                AudioObjectID ctrls[2] = { kObjectID_Volume_Output_Master, kObjectID_Mute_Output_Master };
                uint32_t n = inSize / sizeof(AudioObjectID);
                if (n > 2U) n = 2U;
                memcpy(outData, ctrls, n * sizeof(AudioObjectID));
                *outSize = n * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
        case kAudioDevicePropertyStreams:
            if (addr->mScope == kAudioObjectPropertyScopeInput) { *outSize = 0U; return kAudioHardwareNoError; }
            *(AudioObjectID *)outData = kObjectID_Stream_Output;
            *outSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    case kObjectID_Stream_Output:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioStreamClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioStreamPropertyIsActive:
            *(uint32_t *)outData = 1U; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioStreamPropertyDirection:
            *(uint32_t *)outData = 0U; /* 0 = output */ *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioStreamPropertyTerminalType:
            *(uint32_t *)outData = kAudioStreamTerminalTypeSpeaker; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioStreamPropertyStartingChannel:
            *(uint32_t *)outData = 1U; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioStreamPropertyLatency:
            *(uint32_t *)outData = 0U; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            fillStreamDesc((AudioStreamBasicDescription *)outData);
            *outSize = sizeof(AudioStreamBasicDescription);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription rd;
            fillStreamDesc(&rd.mFormat);
            rd.mSampleRateRange.mMinimum = (double)MERLINX_AUDIO_SAMPLE_RATE;
            rd.mSampleRateRange.mMaximum = (double)MERLINX_AUDIO_SAMPLE_RATE;
            memcpy(outData, &rd, sizeof(rd));
            *outSize = sizeof(rd);
            return kAudioHardwareNoError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    case kObjectID_Volume_Output_Master:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioLevelControlClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioVolumeControlClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioControlPropertyElement:
            *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
            pthread_mutex_lock(&gLock);
            *(float *)outData = gVolumeScalar;
            pthread_mutex_unlock(&gLock);
            *outSize = sizeof(float);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelValue:
            pthread_mutex_lock(&gLock);
            *(float *)outData = scalarToDb(gVolumeScalar);
            pthread_mutex_unlock(&gLock);
            *outSize = sizeof(float);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelRange: {
            AudioValueRange r = { (double)kMinDb, (double)kMaxDb };
            memcpy(outData, &r, sizeof(r));
            *outSize = sizeof(r);
            return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            *(float *)outData = scalarToDb(*(const float *)outData);
            *outSize = sizeof(float);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            *(float *)outData = dbToScalar(*(const float *)outData);
            *outSize = sizeof(float);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    case kObjectID_Mute_Output_Master:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioBooleanControlClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioMuteControlClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioControlPropertyElement:
            *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outSize = sizeof(uint32_t); return kAudioHardwareNoError;
        case kAudioBooleanControlPropertyValue:
            pthread_mutex_lock(&gLock);
            *(uint32_t *)outData = gMuted;
            pthread_mutex_unlock(&gLock);
            *outSize = sizeof(uint32_t);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    default:
        return kAudioHardwareBadObjectError;
    }
}

static OSStatus mxSetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                  pid_t pid, const AudioObjectPropertyAddress *addr,
                                  uint32_t qSize, const void *qData,
                                  uint32_t inSize, const void *inData)
{
    (void)d; (void)pid; (void)qSize; (void)qData;
    if (!addr || !inData) return kAudioHardwareIllegalOperationError;

    if (obj == kObjectID_Volume_Output_Master && inSize == sizeof(float)) {
        float newScalar = gVolumeScalar;
        if (addr->mSelector == kAudioLevelControlPropertyScalarValue) {
            newScalar = *(const float *)inData;
        } else if (addr->mSelector == kAudioLevelControlPropertyDecibelValue) {
            newScalar = dbToScalar(*(const float *)inData);
        } else {
            return kAudioHardwareUnknownPropertyError;
        }
        if (newScalar < 0.0f) newScalar = 0.0f;
        if (newScalar > 1.0f) newScalar = 1.0f;
        pthread_mutex_lock(&gLock);
        gVolumeScalar = newScalar;
        pushVolumeToKernelLocked();
        AudioServerPlugInHostRef host = gHost;
        pthread_mutex_unlock(&gLock);
        if (host && host->PropertiesChanged) {
            AudioObjectPropertyAddress chg[2] = {
                { kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain }
            };
            host->PropertiesChanged(host, kObjectID_Volume_Output_Master, 2, chg);
        }
        return kAudioHardwareNoError;
    }
    if (obj == kObjectID_Mute_Output_Master && inSize == sizeof(uint32_t) &&
        addr->mSelector == kAudioBooleanControlPropertyValue) {
        uint32_t m = (*(const uint32_t *)inData) ? 1U : 0U;
        pthread_mutex_lock(&gLock);
        gMuted = m;
        pushVolumeToKernelLocked();
        AudioServerPlugInHostRef host = gHost;
        pthread_mutex_unlock(&gLock);
        if (host && host->PropertiesChanged) {
            AudioObjectPropertyAddress chg = {
                kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
            };
            host->PropertiesChanged(host, kObjectID_Mute_Output_Master, 1, &chg);
        }
        return kAudioHardwareNoError;
    }
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus mxStartIO(AudioServerPlugInDriverRef d, AudioObjectID obj, uint32_t clientID)
{
    (void)d; (void)clientID;
    if (obj != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (gIOClients == 0U) {
        openKernelServiceLocked();
        gStartHostTime = mach_absolute_time();
        if (gConn != 0) {
            uint64_t in[2] = {
                MERLINX_AUDIO_SAMPLE_RATE,
                MERLINX_AUDIO_ROUTE_SPEAKER | MERLINX_AUDIO_ROUTE_HEADPHONE
            };
            IOConnectCallScalarMethod(gConn, MERLINX_AUDIO_SEL_START, in, 2, NULL, NULL);
            pushVolumeToKernelLocked();
        }
    }
    gIOClients++;
    pthread_mutex_unlock(&gLock);
    return kAudioHardwareNoError;
}

static OSStatus mxStopIO(AudioServerPlugInDriverRef d, AudioObjectID obj, uint32_t clientID)
{
    (void)d; (void)clientID;
    if (obj != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (gIOClients > 0U) {
        gIOClients--;
        if (gIOClients == 0U && gConn != 0) {
            IOConnectCallScalarMethod(gConn, MERLINX_AUDIO_SEL_STOP, NULL, 0, NULL, NULL);
        }
    }
    pthread_mutex_unlock(&gLock);
    return kAudioHardwareNoError;
}

static OSStatus mxGetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                   uint32_t clientID, double *outSampleTime,
                                   uint64_t *outHostTime, uint64_t *outSeed)
{
    (void)d; (void)clientID;
    if (obj != kObjectID_Device) return kAudioHardwareBadObjectError;

    uint64_t now = mach_absolute_time();
    double ticksPerRing = gHostTicksPerFrame * (double)MERLINX_AUDIO_RING_FRAMES;
    if (ticksPerRing <= 0.0) {
        ticksPerRing = 4096000.0;
    }
    uint64_t elapsed = (now >= gStartHostTime) ? (now - gStartHostTime) : 0ULL;
    uint64_t cycles = (uint64_t)((double)elapsed / ticksPerRing);

    if (outSampleTime) {
        *outSampleTime = (double)(cycles * (uint64_t)MERLINX_AUDIO_RING_FRAMES);
    }
    if (outHostTime) {
        *outHostTime = gStartHostTime + (uint64_t)((double)cycles * ticksPerRing);
    }
    if (outSeed) {
        *outSeed = 1ULL;
    }
    return kAudioHardwareNoError;
}

static OSStatus mxWillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                    uint32_t clientID, uint32_t opID,
                                    Boolean *outWillDo, Boolean *outWillDoInPlace)
{
    (void)d; (void)obj; (void)clientID;
    Boolean will = (opID == kAudioServerPlugInIOOperationWriteMix);
    if (outWillDo) *outWillDo = will;
    if (outWillDoInPlace) *outWillDoInPlace = true;
    return kAudioHardwareNoError;
}

static OSStatus mxBeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                   uint32_t cid, uint32_t op, uint32_t frames,
                                   const AudioServerPlugInIOCycleInfo *info)
{ (void)d; (void)obj; (void)cid; (void)op; (void)frames; (void)info; return kAudioHardwareNoError; }

static OSStatus mxDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                AudioObjectID streamID, uint32_t cid, uint32_t opID,
                                uint32_t frames, const AudioServerPlugInIOCycleInfo *info,
                                void *ioMainBuffer, void *ioSecondaryBuffer)
{
    (void)d; (void)obj; (void)streamID; (void)cid; (void)ioSecondaryBuffer;
    if (opID != kAudioServerPlugInIOOperationWriteMix || !ioMainBuffer || !info) {
        return kAudioHardwareNoError;
    }
    int16_t *ring = gRingPcm;
    if (!ring) {
        return kAudioHardwareNoError;
    }
    const float *src = (const float *)ioMainBuffer;
    float gain = gMuted ? 0.0f : gVolumeScalar;
    uint64_t samplePos = (uint64_t)info->mOutputTime.mSampleTime;

    for (uint32_t i = 0; i < frames; ++i) {
        uint32_t idx = (uint32_t)((samplePos + i) & (MERLINX_AUDIO_RING_FRAMES - 1U));
        float l = src[i * 2U] * gain;
        float r = src[i * 2U + 1U] * gain;
        if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
        if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
        ring[idx * 2U] = (int16_t)(l * 32767.0f);
        ring[idx * 2U + 1U] = (int16_t)(r * 32767.0f);
    }
    __asm__ volatile("dmb ishst" ::: "memory");
    if (gHdr) {
        gHdr->write_frame_pos = samplePos + frames;
    }
    return kAudioHardwareNoError;
}

static OSStatus mxEndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                 uint32_t cid, uint32_t op, uint32_t frames,
                                 const AudioServerPlugInIOCycleInfo *info)
{ (void)d; (void)obj; (void)cid; (void)op; (void)frames; (void)info; return kAudioHardwareNoError; }

static AudioServerPlugInDriverInterface gDriverInterface = {
    NULL,
    mxQueryInterface,
    mxAddRef,
    mxRelease,
    mxInitialize,
    mxCreateDevice,
    mxDestroyDevice,
    mxAddDeviceClient,
    mxRemoveDeviceClient,
    mxPerformConfigChange,
    mxAbortConfigChange,
    mxHasProperty,
    mxIsPropertySettable,
    mxGetPropertyDataSize,
    mxGetPropertyData,
    mxSetPropertyData,
    mxStartIO,
    mxStopIO,
    mxGetZeroTimeStamp,
    mxWillDoIOOperation,
    mxBeginIOOperation,
    mxDoIOOperation,
    mxEndIOOperation
};

static AudioServerPlugInDriverInterface *gDriverInterfacePtr = &gDriverInterface;

__attribute__((visibility("default")))
void *MerlinxAudioCreate(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID)
{
    (void)inAllocator;
    /* kAudioServerPlugInTypeUUID: 443ABAB8-E7B3-491A-B985-BEB9187030DB */
    CFUUIDRef pluginType = CFUUIDGetConstantUUIDWithBytes(NULL,
        0x44,0x3A,0xBA,0xB8,0xE7,0xB3,0x49,0x1A,0xB9,0x85,0xBE,0xB9,0x18,0x70,0x30,0xDB);
    if (inRequestedTypeUUID && CFEqual(inRequestedTypeUUID, pluginType)) {
        return &gDriverInterfacePtr;
    }
    return NULL;
}
