// SPDX-License-Identifier: BSD-2-Clause-Patent
// CoreAudio AudioServerPlugIn for Xiaomi Redmi Note 9 (merlinx, MT6768).
// Self-contained iOS ARM64 C implementation (no macOS-only CoreAudio headers).
// Publishes the 4 BuiltIn devices expected by iPhone X (D221AP) iOS 16
// VirtualAudio.plugin ("Speaker", "Hawking", "Actuator", "Codec") and routes
// Speaker playback + volume/mute to MerlinxAudioService via IOUserClient DMA.
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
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
#define kAudioDeviceUnsupportedFormatError      0x21646174 /* '!dat' */

#define kAudioObjectUnknown                     0U
#define kAudioObjectPlugInObject                1U

/* Static object IDs for the 4 iPhone X VirtualAudio.plugin BuiltIn devices */
enum {
    kObj_Speaker          = 2U,
    kObj_Speaker_Out      = 3U,
    kObj_Speaker_In       = 4U,
    kObj_Speaker_Vol      = 5U,
    kObj_Speaker_Mute     = 6U,
    kObj_Hawking          = 7U,
    kObj_Hawking_In       = 8U,
    kObj_Actuator         = 9U,
    kObj_Actuator_Out     = 10U,
    kObj_Codec            = 11U,
    kObj_Codec_In         = 12U,
    kObj_Codec_DataSource = 13U,
    kObj_MaxID            = 13U,
};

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
#define kAudioSelectorControlClassID            0x736C6374 /* 'slct' */
#define kAudioDataSourceControlClassID          0x64737263 /* 'dsrc' */

/* Object / PlugIn / Device / Stream / Control property selectors */
#define kAudioObjectPropertyBaseClass           0x62636C73 /* 'bcls' */
#define kAudioObjectPropertyClass               0x636C6173 /* 'clas' */
#define kAudioObjectPropertyOwner               0x73746476 /* 'stdv' */
#define kAudioObjectPropertyName                0x6C6E616D /* 'lnam' */
#define kAudioObjectPropertyManufacturer        0x6C6D616B /* 'lmak' */
#define kAudioObjectPropertyOwnedObjects        0x6F776E64 /* 'ownd' */
#define kAudioObjectPropertyControlList         0x6374726C /* 'ctrl' */
#define kAudioObjectPropertyModelName           0x6C6D6F64 /* 'lmod' */
#define kAudioObjectPropertySerialNumber        0x736E756D /* 'snum' */
#define kAudioObjectPropertyFirmwareVersion     0x6677766E /* 'fwvn' */
#define kAudioObjectPropertyIdentify            0x6964656E /* 'iden' */
#define kAudioObjectPropertyElementName         0x6C63686E /* 'lchn' */
#define kAudioObjectPropertyCustomPropertyInfoList 0x63757374 /* 'cust' */

#define kAudioPlugInPropertyBoxList             0x626F7823 /* 'box#' */
#define kAudioPlugInPropertyTranslateUIDToBox   0x75696462 /* 'uidb' */
#define kAudioPlugInPropertyClockDeviceList     0x636C6B23 /* 'clk#' */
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
#define kAudioDevicePropertyClockIsStable       0x63737462 /* 'cstb' */
#define kAudioDevicePropertyClockAlgorithm      0x636C6B61 /* 'clka' */
#define kAudioDeviceClockAlgorithmRaw           0x72617720 /* 'raw ' */
#define kAudioDevicePropertyConfigurationApplication 0x63617070 /* 'capp' */
#define kAudioDevicePropertyPrivateAccs         0x61636373 /* 'accs' */
#define kAudioDevicePropertyPrivateAuto         0x6175746F /* 'auto' */
#define kAudioDevicePropertyPreferredChannelsForStereo 0x64636832 /* 'dch2' */
#define kAudioDevicePropertyPreferredChannelLayout 0x73726E64 /* 'srnd' */

#define kAudioChannelLayoutTag_UseChannelDescriptions 0U
#define kAudioChannelLabel_Left                 1U
#define kAudioChannelLabel_Right                2U
#define kAudioChannelLabel_Mono                 42U

#define kAudioStreamPropertyIsActive            0x73616374 /* 'sact' */
#define kAudioStreamPropertyDirection           0x73646972 /* 'sdir' */
#define kAudioStreamPropertyTerminalType        0x7465726D /* 'term' */
#define kAudioStreamPropertyStartingChannel     0x7363686E /* 'schn' */
#define kAudioStreamPropertyLatency             0x6C746E63 /* 'ltnc' */
#define kAudioStreamPropertyVirtualFormat       0x73666D74 /* 'sfmt' */
#define kAudioStreamPropertyPhysicalFormat      0x70667420 /* 'pft ' */
#define kAudioStreamPropertyAvailableVirtualFormats  0x73666D61 /* 'sfma' */
#define kAudioStreamPropertyAvailablePhysicalFormats 0x70667461 /* 'pfta' */
#define kAudioStreamPropertyTaps                0x74617073 /* 'taps' */

#define kAudioControlPropertyScope              0x63736370 /* 'cscp' */
#define kAudioControlPropertyElement            0x63656C6D /* 'celm' */
#define kAudioLevelControlPropertyScalarValue   0x6C637376 /* 'lcsv' */
#define kAudioLevelControlPropertyDecibelValue  0x6C636476 /* 'lcdv' */
#define kAudioLevelControlPropertyDecibelRange  0x6C636472 /* 'lcdr' */
#define kAudioLevelControlPropertyConvertScalarToDecibels 0x6C637364 /* 'lcsd' */
#define kAudioLevelControlPropertyConvertDecibelsToScalar 0x6C636473 /* 'lcds' */
#define kAudioBooleanControlPropertyValue       0x6263766C /* 'bcvl' */
#define kAudioSelectorControlPropertyCurrentItem    0x73636369 /* 'scci' */
#define kAudioSelectorControlPropertyAvailableItems 0x73636169 /* 'scai' */
#define kAudioSelectorControlPropertyItemName       0x7363696E /* 'scin' */
#define kAudioSelectorControlPropertyItemKind       0x636C6B6B /* 'clkk' */

#define kAudioDeviceTransportTypeBuiltIn        0x626C746E /* 'bltn' */
#define kAudioStreamTerminalTypeSpeaker         0x73706B72 /* 'spkr' */
#define kAudioStreamTerminalTypeMicrophone      0x6D696372 /* 'micr' */
#define kAudioDataSourceBuiltInMic              0x696D6963 /* 'imic' */
#define kAudioFormatLinearPCM                   0x6C70636D /* 'lpcm' */
#define kAudioFormatFlagIsFloat                 (1U << 0)
#define kAudioFormatFlagIsPacked                (1U << 3)

/* CoreAudio AudioServerPlugIn IOOperation IDs */
#define kAudioServerPlugInIOOperationReadInput  0x72656164 /* 'read' */
#define kAudioServerPlugInIOOperationWriteMix   0x72697465 /* 'rite' */

typedef struct AudioObjectPropertyAddress {
    AudioObjectPropertySelector mSelector;
    AudioObjectPropertyScope    mScope;
    AudioObjectPropertyElement  mElement;
} AudioObjectPropertyAddress;

typedef struct AudioValueRange {
    double mMinimum;
    double mMaximum;
} AudioValueRange;

typedef struct AudioChannelDescription {
    uint32_t mChannelLabel;
    uint32_t mChannelFlags;
    float    mCoordinates[3];
} AudioChannelDescription;

typedef struct AudioChannelLayout {
    uint32_t                mChannelLayoutTag;
    uint32_t                mChannelBitmap;
    uint32_t                mNumberChannelDescriptions;
    AudioChannelDescription mChannelDescriptions[1];
} AudioChannelLayout;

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

/* Device descriptor table for iPhone X VirtualAudio.plugin */
typedef struct MxDeviceDesc {
    AudioObjectID devID;
    const char   *uid;
    AudioObjectID outStreamID;
    uint32_t      outChannels;
    AudioObjectID inStreamID;
    uint32_t      inChannels;
    AudioObjectID volCtrlID;
    AudioObjectID muteCtrlID;
    AudioObjectID dataSrcCtrlID;
} MxDeviceDesc;

static const MxDeviceDesc kDevices[4] = {
    { kObj_Speaker,  "Speaker",  kObj_Speaker_Out,  2U, kObj_Speaker_In, 2U, kObj_Speaker_Vol, kObj_Speaker_Mute, 0U },
    { kObj_Hawking,  "Hawking",  0U,                0U, kObj_Hawking_In, 1U, 0U,               0U,                0U },
    { kObj_Actuator, "Actuator", kObj_Actuator_Out, 1U, 0U,              0U, 0U,               0U,                0U },
    { kObj_Codec,    "Codec",    0U,                0U, kObj_Codec_In,   1U, 0U,               0U,                kObj_Codec_DataSource },
};

static int deviceIndexForID(AudioObjectID obj)
{
    for (int i = 0; i < 4; ++i) {
        if (kDevices[i].devID == obj) {
            return i;
        }
    }
    return -1;
}

static int deviceIndexForStream(AudioObjectID streamID, Boolean *outIsInput, uint32_t *outChannels)
{
    for (int i = 0; i < 4; ++i) {
        if (kDevices[i].outStreamID == streamID) {
            if (outIsInput) *outIsInput = false;
            if (outChannels) *outChannels = kDevices[i].outChannels;
            return i;
        }
        if (kDevices[i].inStreamID == streamID) {
            if (outIsInput) *outIsInput = true;
            if (outChannels) *outChannels = kDevices[i].inChannels;
            return i;
        }
    }
    return -1;
}

static CFStringRef cfStringForUid(const char *uid)
{
    if (strcmp(uid, "Speaker") == 0)  return CFSTR("Speaker");
    if (strcmp(uid, "Hawking") == 0)  return CFSTR("Hawking");
    if (strcmp(uid, "Actuator") == 0) return CFSTR("Actuator");
    if (strcmp(uid, "Codec") == 0)    return CFSTR("Codec");
    return CFSTR("Speaker");
}

/* Plugin global state */
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint gRefs = 1U;
static AudioServerPlugInHostRef gHost = NULL;
static uint32_t gDevIOClients[4] = { 0U, 0U, 0U, 0U };
static uint64_t gDevStartHostTime[4] = { 0ULL, 0ULL, 0ULL, 0ULL };
static double gHostTicksPerFrame = 0.0;
static float gVolumeScalar = 0.75f;
static uint32_t gMuted = 0U;

static io_connect_t gConn = 0;
static mach_vm_address_t gShmAddr = 0;
static struct MerlinxAudioSharedHeader *gHdr = NULL;
static int16_t *gRingPcm = NULL;

static const float kMinDb = -36.0f;
static const float kMaxDb = 0.0f;

static float scalarToDb(float s)
{
    if (s <= 0.0f) return kMinDb;
    if (s >= 1.0f) return kMaxDb;
    float d = 1.0f - s;
    return kMinDb * d * d;
}

static float dbToScalar(float db)
{
    if (db <= kMinDb) return 0.0f;
    if (db >= kMaxDb) return 1.0f;
    return 1.0f - sqrtf(db / kMinDb);
}

#define MX_UNK_LOG_CAP 32U
static struct {
    AudioObjectID obj;
    uint32_t sel;
    uint32_t op;
} gUnkSeen[MX_UNK_LOG_CAP];
static uint32_t gUnkCount = 0U;

static void logUnknownProperty(AudioObjectID obj, uint32_t sel, uint32_t scope, uint32_t op)
{
    pthread_mutex_lock(&gLock);
    io_connect_t conn = gConn;
    if (conn == 0 || gUnkCount >= MX_UNK_LOG_CAP) {
        pthread_mutex_unlock(&gLock);
        return;
    }
    for (uint32_t i = 0U; i < gUnkCount; ++i) {
        if (gUnkSeen[i].obj == obj && gUnkSeen[i].sel == sel && gUnkSeen[i].op == op) {
            pthread_mutex_unlock(&gLock);
            return;
        }
    }
    gUnkSeen[gUnkCount].obj = obj;
    gUnkSeen[gUnkCount].sel = sel;
    gUnkSeen[gUnkCount].op = op;
    gUnkCount++;
    pthread_mutex_unlock(&gLock);

    uint64_t in[4] = { (uint64_t)obj, (uint64_t)sel, (uint64_t)scope, (uint64_t)op };
    IOConnectCallScalarMethod(conn, MERLINX_AUDIO_SEL_LOG_UNKNOWN, in, 4, NULL, NULL);
}

static void initTimebaseLocked(void)
{
    if (gHostTicksPerFrame > 0.0) {
        return;
    }
    mach_timebase_info_data_t tb = {1, 1};
    mach_timebase_info(&tb);
    double ticksPerSec = (1000000000.0 * (double)tb.denom) / (double)tb.numer;
    gHostTicksPerFrame = ticksPerSec / (double)MERLINX_AUDIO_SAMPLE_RATE;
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

static void fillStreamDesc(AudioStreamBasicDescription *d, uint32_t channels)
{
    memset(d, 0, sizeof(*d));
    d->mSampleRate = (double)MERLINX_AUDIO_SAMPLE_RATE;
    d->mFormatID = kAudioFormatLinearPCM;
    d->mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    d->mBytesPerPacket = channels * 4U;
    d->mFramesPerPacket = 1U;
    d->mBytesPerFrame = channels * 4U;
    d->mChannelsPerFrame = channels;
    d->mBitsPerChannel = 32U;
}

#define MX_REPLY(type, val)                                         \
    do {                                                            \
        if (inSize < sizeof(type)) {                                \
            return kAudioHardwareBadPropertySizeError;              \
        }                                                           \
        *(type *)outData = (val);                                   \
        *outSize = (uint32_t)sizeof(type);                          \
        return kAudioHardwareNoError;                               \
    } while (0)

#define MX_REPLY_STR(lit) MX_REPLY(CFStringRef, CFSTR(lit))

/* COM IUnknown */
static mx_ULONG mxAddRef(void *inDriver)
{
    (void)inDriver;
    return atomic_fetch_add(&gRefs, 1U) + 1U;
}

static mx_ULONG mxRelease(void *inDriver)
{
    (void)inDriver;
    uint32_t r = atomic_load(&gRefs);
    if (r > 0U) {
        r = atomic_fetch_sub(&gRefs, 1U) - 1U;
    }
    return r;
}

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
        mxAddRef(inDriver);
        if (outInterface) *outInterface = inDriver;
        return 0; /* S_OK */
    }
    if (outInterface) *outInterface = NULL;
    return (mx_HRESULT)0x80004002U; /* E_NOINTERFACE */
}

static OSStatus mxInitialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost)
{
    (void)inDriver;
    pthread_mutex_lock(&gLock);
    gHost = inHost;
    initTimebaseLocked();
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

static OSStatus mxGetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                  pid_t pid, const AudioObjectPropertyAddress *addr,
                                  uint32_t qSize, const void *qData,
                                  uint32_t inSize, uint32_t *outSize, void *outData);

static OSStatus mxGetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                      pid_t pid, const AudioObjectPropertyAddress *addr,
                                      uint32_t qSize, const void *qData, uint32_t *outSize)
{
    if (!addr || !outSize) return kAudioHardwareIllegalOperationError;
    uint8_t scratch[512];
    memset(scratch, 0, sizeof(scratch));
    uint32_t written = 0U;
    OSStatus r = mxGetPropertyData(d, obj, pid, addr, qSize, qData,
                                   (uint32_t)sizeof(scratch), &written, scratch);
    if (r == kAudioHardwareNoError) {
        *outSize = written;
    }
    return r;
}

static Boolean mxHasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj,
                             pid_t pid, const AudioObjectPropertyAddress *addr)
{
    uint32_t size = 0U;
    return mxGetPropertyDataSize(d, obj, pid, addr, 0U, NULL, &size) == kAudioHardwareNoError;
}

static OSStatus mxIsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                     pid_t pid, const AudioObjectPropertyAddress *addr,
                                     Boolean *outSettable)
{
    if (!addr || !outSettable) return kAudioHardwareIllegalOperationError;
    if (!mxHasProperty(d, obj, pid, addr)) {
        *outSettable = false;
        return kAudioHardwareUnknownPropertyError;
    }
    int devIdx = deviceIndexForID(obj);
    int stIdx = deviceIndexForStream(obj, NULL, NULL);
    *outSettable =
        (obj == kObj_Speaker_Vol &&
         (addr->mSelector == kAudioLevelControlPropertyScalarValue ||
          addr->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
        (obj == kObj_Speaker_Mute &&
         addr->mSelector == kAudioBooleanControlPropertyValue) ||
        (obj == kObj_Codec_DataSource &&
         addr->mSelector == kAudioSelectorControlPropertyCurrentItem) ||
        (stIdx >= 0 &&
         (addr->mSelector == kAudioStreamPropertyVirtualFormat ||
          addr->mSelector == kAudioStreamPropertyPhysicalFormat ||
          addr->mSelector == kAudioStreamPropertyIsActive)) ||
        (devIdx >= 0 &&
         addr->mSelector == kAudioDevicePropertyNominalSampleRate);
    return kAudioHardwareNoError;
}

static OSStatus getDeviceProperty(int devIdx, const AudioObjectPropertyAddress *addr,
                                  uint32_t inSize, uint32_t *outSize, void *outData)
{
    const MxDeviceDesc *dev = &kDevices[devIdx];
    switch (addr->mSelector) {
    case kAudioObjectPropertyBaseClass:
        MX_REPLY(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass:
        MX_REPLY(AudioClassID, kAudioDeviceClassID);
    case kAudioObjectPropertyOwner:
        MX_REPLY(AudioObjectID, kAudioObjectPlugInObject);
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyModelName:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:
        MX_REPLY(CFStringRef, cfStringForUid(dev->uid));
    case kAudioObjectPropertyManufacturer:
        MX_REPLY_STR("UniXNU");
    case kAudioObjectPropertySerialNumber:
        MX_REPLY_STR("0001");
    case kAudioObjectPropertyFirmwareVersion:
        MX_REPLY_STR("1.0");
    case kAudioObjectPropertyIdentify:
    case kAudioDevicePropertyPrivateAccs:
    case kAudioDevicePropertyPrivateAuto:
        MX_REPLY(uint32_t, 0U);
    case kAudioObjectPropertyElementName:
        MX_REPLY_STR("");
    case kAudioDevicePropertyConfigurationApplication:
        MX_REPLY_STR("com.apple.Preferences");
    case kAudioDevicePropertyTransportType:
        MX_REPLY(uint32_t, kAudioDeviceTransportTypeBuiltIn);
    case kAudioDevicePropertyRelatedDevices:
        MX_REPLY(AudioObjectID, dev->devID);
    case kAudioDevicePropertyClockDomain:
        MX_REPLY(uint32_t, 0U);
    case kAudioDevicePropertyDeviceIsAlive:
        MX_REPLY(uint32_t, 1U);
    case kAudioDevicePropertyDeviceIsRunning: {
        pthread_mutex_lock(&gLock);
        uint32_t running = (gDevIOClients[devIdx] > 0U) ? 1U : 0U;
        pthread_mutex_unlock(&gLock);
        MX_REPLY(uint32_t, running);
    }
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: {
        uint32_t canDef = 0U;
        if (addr->mScope == kAudioObjectPropertyScopeInput) {
            canDef = (dev->inStreamID != 0U) ? 1U : 0U;
        } else if (addr->mScope == kAudioObjectPropertyScopeOutput) {
            canDef = (dev->outStreamID != 0U) ? 1U : 0U;
        } else {
            canDef = 1U;
        }
        MX_REPLY(uint32_t, canDef);
    }
    case kAudioDevicePropertyLatency:
        MX_REPLY(uint32_t, 256U);
    case kAudioDevicePropertySafetyOffset:
        MX_REPLY(uint32_t, 128U);
    case kAudioDevicePropertyIsHidden:
        MX_REPLY(uint32_t, 0U);
    case kAudioDevicePropertyZeroTimeStampPeriod:
        MX_REPLY(uint32_t, MERLINX_AUDIO_RING_FRAMES);
    case kAudioDevicePropertyClockIsStable:
        MX_REPLY(uint32_t, 1U);
    case kAudioDevicePropertyClockAlgorithm:
        MX_REPLY(uint32_t, kAudioDeviceClockAlgorithmRaw);
    case kAudioDevicePropertyNominalSampleRate:
        MX_REPLY(double, (double)MERLINX_AUDIO_SAMPLE_RATE);
    case kAudioDevicePropertyAvailableNominalSampleRates: {
        AudioValueRange r = { (double)MERLINX_AUDIO_SAMPLE_RATE, (double)MERLINX_AUDIO_SAMPLE_RATE };
        if (inSize < sizeof(r)) return kAudioHardwareBadPropertySizeError;
        memcpy(outData, &r, sizeof(r));
        *outSize = sizeof(r);
        return kAudioHardwareNoError;
    }
    case kAudioDevicePropertyPreferredChannelsForStereo: {
        uint32_t chCount = (addr->mScope == kAudioObjectPropertyScopeInput)
            ? (dev->inChannels ? dev->inChannels : 1U)
            : (dev->outChannels ? dev->outChannels : 1U);
        uint32_t ch[2] = { 1U, (chCount >= 2U) ? 2U : 1U };
        if (inSize < sizeof(ch)) return kAudioHardwareBadPropertySizeError;
        memcpy(outData, ch, sizeof(ch));
        *outSize = sizeof(ch);
        return kAudioHardwareNoError;
    }
    case kAudioDevicePropertyPreferredChannelLayout: {
        uint32_t chCount = (addr->mScope == kAudioObjectPropertyScopeInput)
            ? (dev->inChannels ? dev->inChannels : 1U)
            : (dev->outChannels ? dev->outChannels : 1U);
        const uint32_t bytes = (uint32_t)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                          chCount * sizeof(AudioChannelDescription));
        if (inSize < bytes) return kAudioHardwareBadPropertySizeError;
        AudioChannelLayout *l = (AudioChannelLayout *)outData;
        memset(l, 0, bytes);
        l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
        l->mNumberChannelDescriptions = chCount;
        if (chCount == 1U) {
            l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
        } else {
            l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
        }
        *outSize = bytes;
        return kAudioHardwareNoError;
    }
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyStreams:
    case kAudioObjectPropertyControlList: {
        AudioObjectID list[6];
        uint32_t total = 0U;
        Boolean wantStreams = (addr->mSelector != kAudioObjectPropertyControlList);
        Boolean wantCtrls = (addr->mSelector != kAudioDevicePropertyStreams);
        if (wantStreams) {
            if (dev->outStreamID && addr->mScope != kAudioObjectPropertyScopeInput) {
                list[total++] = dev->outStreamID;
            }
            if (dev->inStreamID && addr->mScope != kAudioObjectPropertyScopeOutput) {
                list[total++] = dev->inStreamID;
            }
        }
        if (wantCtrls) {
            if (dev->volCtrlID && addr->mScope != kAudioObjectPropertyScopeInput) {
                list[total++] = dev->volCtrlID;
            }
            if (dev->muteCtrlID && addr->mScope != kAudioObjectPropertyScopeInput) {
                list[total++] = dev->muteCtrlID;
            }
            if (dev->dataSrcCtrlID && addr->mScope != kAudioObjectPropertyScopeOutput) {
                list[total++] = dev->dataSrcCtrlID;
            }
        }
        uint32_t cap = inSize / sizeof(AudioObjectID);
        if (total > cap) total = cap;
        if (total > 0U) {
            memcpy(outData, list, total * sizeof(AudioObjectID));
        }
        *outSize = total * (uint32_t)sizeof(AudioObjectID);
        return kAudioHardwareNoError;
    }
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus getStreamProperty(int devIdx, Boolean isInput, uint32_t channels,
                                  const AudioObjectPropertyAddress *addr,
                                  uint32_t inSize, uint32_t *outSize, void *outData)
{
    const MxDeviceDesc *dev = &kDevices[devIdx];
    switch (addr->mSelector) {
    case kAudioObjectPropertyBaseClass:
        MX_REPLY(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass:
        MX_REPLY(AudioClassID, kAudioStreamClassID);
    case kAudioObjectPropertyOwner:
        MX_REPLY(AudioObjectID, dev->devID);
    case kAudioObjectPropertyName:
        MX_REPLY(CFStringRef, cfStringForUid(dev->uid));
    case kAudioObjectPropertyOwnedObjects:
    case kAudioStreamPropertyTaps:
        *outSize = 0U;
        return kAudioHardwareNoError;
    case kAudioStreamPropertyIsActive:
        MX_REPLY(uint32_t, 1U);
    case kAudioStreamPropertyDirection:
        MX_REPLY(uint32_t, isInput ? 1U : 0U); /* 0 = output, 1 = input */
    case kAudioStreamPropertyTerminalType:
        MX_REPLY(uint32_t, isInput ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
    case kAudioStreamPropertyStartingChannel:
        MX_REPLY(uint32_t, 1U);
    case kAudioStreamPropertyLatency:
        MX_REPLY(uint32_t, 0U);
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
        if (inSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        fillStreamDesc((AudioStreamBasicDescription *)outData, channels);
        *outSize = sizeof(AudioStreamBasicDescription);
        return kAudioHardwareNoError;
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats: {
        AudioStreamRangedDescription rd;
        if (inSize < sizeof(rd)) return kAudioHardwareBadPropertySizeError;
        fillStreamDesc(&rd.mFormat, channels);
        rd.mSampleRateRange.mMinimum = (double)MERLINX_AUDIO_SAMPLE_RATE;
        rd.mSampleRateRange.mMaximum = (double)MERLINX_AUDIO_SAMPLE_RATE;
        memcpy(outData, &rd, sizeof(rd));
        *outSize = sizeof(rd);
        return kAudioHardwareNoError;
    }
    default:
        return kAudioHardwareUnknownPropertyError;
    }
}

static OSStatus mxGetPropertyDataInner(AudioObjectID obj,
                                       const AudioObjectPropertyAddress *addr,
                                       uint32_t qSize, const void *qData,
                                       uint32_t inSize, uint32_t *outSize, void *outData)
{
    if (obj >= kAudioObjectPlugInObject && obj <= kObj_MaxID) {
        const AudioObjectPropertySelector sel = addr->mSelector;
        if (sel == kAudioObjectPropertyCustomPropertyInfoList ||
            (obj == kAudioObjectPlugInObject &&
             (sel == kAudioPlugInPropertyBoxList || sel == kAudioPlugInPropertyClockDeviceList))) {
            *outSize = 0U;
            return kAudioHardwareNoError;
        }
    }

    if (obj == kAudioObjectPlugInObject) {
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            MX_REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:
            MX_REPLY(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner:
            MX_REPLY(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer:
            MX_REPLY_STR("UniXNU");
        case kAudioPlugInPropertyResourceBundle:
            MX_REPLY_STR("");
        case kAudioPlugInPropertyTranslateUIDToBox:
            MX_REPLY(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: {
            AudioObjectID devs[4] = { kObj_Speaker, kObj_Hawking, kObj_Actuator, kObj_Codec };
            uint32_t cap = inSize / sizeof(AudioObjectID);
            uint32_t n = (cap < 4U) ? cap : 4U;
            if (n > 0U) {
                memcpy(outData, devs, n * sizeof(AudioObjectID));
            }
            *outSize = n * (uint32_t)sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            CFStringRef uid = (qData && qSize >= sizeof(CFStringRef))
                ? *(const CFStringRef *)qData : NULL;
            AudioObjectID res = kAudioObjectUnknown;
            if (uid) {
                for (int i = 0; i < 4; ++i) {
                    if (CFEqual(uid, cfStringForUid(kDevices[i].uid))) {
                        res = kDevices[i].devID;
                        break;
                    }
                }
            }
            MX_REPLY(AudioObjectID, res);
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    int devIdx = deviceIndexForID(obj);
    if (devIdx >= 0) {
        return getDeviceProperty(devIdx, addr, inSize, outSize, outData);
    }

    Boolean isInput = false;
    uint32_t channels = 0U;
    int stIdx = deviceIndexForStream(obj, &isInput, &channels);
    if (stIdx >= 0) {
        return getStreamProperty(stIdx, isInput, channels, addr, inSize, outSize, outData);
    }

    if (obj == kObj_Speaker_Vol) {
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            MX_REPLY(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass:
            MX_REPLY(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner:
            MX_REPLY(AudioObjectID, kObj_Speaker);
        case kAudioObjectPropertyOwnedObjects:
            *outSize = 0U;
            return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            MX_REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement:
            MX_REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue: {
            pthread_mutex_lock(&gLock);
            float v = gVolumeScalar;
            pthread_mutex_unlock(&gLock);
            MX_REPLY(float, v);
        }
        case kAudioLevelControlPropertyDecibelValue: {
            pthread_mutex_lock(&gLock);
            float db = scalarToDb(gVolumeScalar);
            pthread_mutex_unlock(&gLock);
            MX_REPLY(float, db);
        }
        case kAudioLevelControlPropertyDecibelRange: {
            AudioValueRange r = { (double)kMinDb, (double)kMaxDb };
            if (inSize < sizeof(r)) return kAudioHardwareBadPropertySizeError;
            memcpy(outData, &r, sizeof(r));
            *outSize = sizeof(r);
            return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            if (inSize < sizeof(float)) return kAudioHardwareBadPropertySizeError;
            *(float *)outData = scalarToDb(*(const float *)outData);
            *outSize = sizeof(float);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            if (inSize < sizeof(float)) return kAudioHardwareBadPropertySizeError;
            *(float *)outData = dbToScalar(*(const float *)outData);
            *outSize = sizeof(float);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (obj == kObj_Speaker_Mute) {
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            MX_REPLY(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass:
            MX_REPLY(AudioClassID, kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner:
            MX_REPLY(AudioObjectID, kObj_Speaker);
        case kAudioObjectPropertyOwnedObjects:
            *outSize = 0U;
            return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            MX_REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement:
            MX_REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue: {
            pthread_mutex_lock(&gLock);
            uint32_t m = gMuted;
            pthread_mutex_unlock(&gLock);
            MX_REPLY(uint32_t, m);
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (obj == kObj_Codec_DataSource) {
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
            MX_REPLY(AudioClassID, kAudioSelectorControlClassID);
        case kAudioObjectPropertyClass:
            MX_REPLY(AudioClassID, kAudioDataSourceControlClassID);
        case kAudioObjectPropertyOwner:
            MX_REPLY(AudioObjectID, kObj_Codec);
        case kAudioObjectPropertyOwnedObjects:
            *outSize = 0U;
            return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            MX_REPLY(AudioObjectPropertyScope, kAudioObjectPropertyScopeInput);
        case kAudioControlPropertyElement:
            MX_REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioSelectorControlPropertyCurrentItem:
        case kAudioSelectorControlPropertyAvailableItems:
            MX_REPLY(uint32_t, kAudioDataSourceBuiltInMic);
        case kAudioSelectorControlPropertyItemName:
            MX_REPLY_STR("Internal Microphone");
        case kAudioSelectorControlPropertyItemKind:
            MX_REPLY(uint32_t, 0U);
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

static OSStatus mxGetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                  pid_t pid, const AudioObjectPropertyAddress *addr,
                                  uint32_t qSize, const void *qData,
                                  uint32_t inSize, uint32_t *outSize, void *outData)
{
    (void)d; (void)pid;
    if (!addr || !outSize || !outData) return kAudioHardwareIllegalOperationError;
    OSStatus r = mxGetPropertyDataInner(obj, addr, qSize, qData, inSize, outSize, outData);
    if (r == kAudioHardwareUnknownPropertyError) {
        logUnknownProperty(obj, addr->mSelector, addr->mScope, 0U);
    }
    return r;
}

static OSStatus mxSetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj,
                                  pid_t pid, const AudioObjectPropertyAddress *addr,
                                  uint32_t qSize, const void *qData,
                                  uint32_t inSize, const void *inData)
{
    (void)d; (void)pid; (void)qSize; (void)qData;
    if (!addr || !inData) return kAudioHardwareIllegalOperationError;

    if (obj == kObj_Speaker_Vol && inSize >= sizeof(float)) {
        float newScalar = gVolumeScalar;
        if (addr->mSelector == kAudioLevelControlPropertyScalarValue) {
            newScalar = *(const float *)inData;
        } else if (addr->mSelector == kAudioLevelControlPropertyDecibelValue) {
            newScalar = dbToScalar(*(const float *)inData);
        } else {
            logUnknownProperty(obj, addr->mSelector, addr->mScope, 1U);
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
            host->PropertiesChanged(host, kObj_Speaker_Vol, 2, chg);
        }
        return kAudioHardwareNoError;
    }
    if (obj == kObj_Speaker_Mute && inSize >= sizeof(uint32_t) &&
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
            host->PropertiesChanged(host, kObj_Speaker_Mute, 1, &chg);
        }
        return kAudioHardwareNoError;
    }
    if (obj == kObj_Codec_DataSource && addr->mSelector == kAudioSelectorControlPropertyCurrentItem) {
        return (inSize >= sizeof(uint32_t)) ? kAudioHardwareNoError : kAudioHardwareBadPropertySizeError;
    }

    uint32_t channels = 0U;
    if (deviceIndexForStream(obj, NULL, &channels) >= 0) {
        if (addr->mSelector == kAudioStreamPropertyVirtualFormat ||
            addr->mSelector == kAudioStreamPropertyPhysicalFormat) {
            if (inSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
            const AudioStreamBasicDescription *f = (const AudioStreamBasicDescription *)inData;
            return (f->mSampleRate == (double)MERLINX_AUDIO_SAMPLE_RATE &&
                    f->mChannelsPerFrame == channels)
                ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
        }
        if (addr->mSelector == kAudioStreamPropertyIsActive) {
            return (inSize >= sizeof(uint32_t)) ? kAudioHardwareNoError : kAudioHardwareBadPropertySizeError;
        }
    }
    if (deviceIndexForID(obj) >= 0 && addr->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inSize < sizeof(double)) return kAudioHardwareBadPropertySizeError;
        return (*(const double *)inData == (double)MERLINX_AUDIO_SAMPLE_RATE)
            ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
    }

    logUnknownProperty(obj, addr->mSelector, addr->mScope, 1U);
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus mxStartIO(AudioServerPlugInDriverRef d, AudioObjectID obj, uint32_t clientID)
{
    (void)d; (void)clientID;
    int devIdx = deviceIndexForID(obj);
    if (devIdx < 0) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (gDevIOClients[devIdx] == 0U) {
        initTimebaseLocked();
        gDevStartHostTime[devIdx] = mach_absolute_time();
        if (obj == kObj_Speaker) {
            openKernelServiceLocked();
            if (gConn != 0) {
                uint64_t in[2] = {
                    MERLINX_AUDIO_SAMPLE_RATE,
                    MERLINX_AUDIO_ROUTE_SPEAKER | MERLINX_AUDIO_ROUTE_HEADPHONE
                };
                IOConnectCallScalarMethod(gConn, MERLINX_AUDIO_SEL_START, in, 2, NULL, NULL);
                pushVolumeToKernelLocked();
            }
        }
    }
    gDevIOClients[devIdx]++;
    pthread_mutex_unlock(&gLock);
    return kAudioHardwareNoError;
}

static OSStatus mxStopIO(AudioServerPlugInDriverRef d, AudioObjectID obj, uint32_t clientID)
{
    (void)d; (void)clientID;
    int devIdx = deviceIndexForID(obj);
    if (devIdx < 0) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gLock);
    if (gDevIOClients[devIdx] > 0U) {
        gDevIOClients[devIdx]--;
        if (gDevIOClients[devIdx] == 0U && obj == kObj_Speaker && gConn != 0) {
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
    int devIdx = deviceIndexForID(obj);
    if (devIdx < 0) return kAudioHardwareBadObjectError;

    uint64_t now = mach_absolute_time();
    uint64_t startHost = gDevStartHostTime[devIdx];
    double ticksPerRing = gHostTicksPerFrame * (double)MERLINX_AUDIO_RING_FRAMES;
    if (ticksPerRing <= 0.0) {
        ticksPerRing = 2218666.0;
    }
    uint64_t elapsed = (now >= startHost) ? (now - startHost) : 0ULL;
    uint64_t cycles = (uint64_t)((double)elapsed / ticksPerRing);

    if (outSampleTime) {
        *outSampleTime = (double)(cycles * (uint64_t)MERLINX_AUDIO_RING_FRAMES);
    }
    if (outHostTime) {
        *outHostTime = startHost + (uint64_t)((double)cycles * ticksPerRing);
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
    (void)d; (void)clientID;
    int devIdx = deviceIndexForID(obj);
    if (devIdx < 0) return kAudioHardwareBadObjectError;
    const MxDeviceDesc *dev = &kDevices[devIdx];
    Boolean will = false;
    if (opID == kAudioServerPlugInIOOperationWriteMix && dev->outStreamID != 0U) {
        will = true;
    } else if (opID == kAudioServerPlugInIOOperationReadInput && dev->inStreamID != 0U) {
        will = true;
    }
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
    (void)d; (void)cid; (void)ioSecondaryBuffer;
    if (!ioMainBuffer || !info) {
        return kAudioHardwareNoError;
    }
    if (opID == kAudioServerPlugInIOOperationReadInput) {
        uint32_t ch = 1U;
        if (deviceIndexForStream(streamID, NULL, &ch) < 0) {
            int devIdx = deviceIndexForID(obj);
            if (devIdx >= 0 && kDevices[devIdx].inChannels > 0U) {
                ch = kDevices[devIdx].inChannels;
            }
        }
        memset(ioMainBuffer, 0, (size_t)frames * (size_t)ch * sizeof(float));
        return kAudioHardwareNoError;
    }
    if (opID != kAudioServerPlugInIOOperationWriteMix || obj != kObj_Speaker) {
        return kAudioHardwareNoError;
    }
    int16_t *ring = gRingPcm;
    if (!ring) {
        return kAudioHardwareNoError;
    }
    const float *src = (const float *)ioMainBuffer;
    float gain = (gMuted || gVolumeScalar <= 0.0f) ? 0.0f : powf(10.0f, scalarToDb(gVolumeScalar) / 20.0f);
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
        pthread_mutex_lock(&gLock);
        initTimebaseLocked();
        pthread_mutex_unlock(&gLock);
        return &gDriverInterfacePtr;
    }
    return NULL;
}
