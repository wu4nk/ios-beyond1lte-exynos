/*
 * HakiosAudio.driver: the output device of Darwin on this machine.
 *
 * Audio devices reach the audio server's hardware layer (the "HAL" of CoreAudio, inside
 * mediaserverd) in two ways: kernel drivers through IOAudio2 -- that is how an iPhone's own
 * speaker, codec and microphones arrive, and none of it exists here -- and plug-ins in
 * /System/Library/Audio/Plug-Ins/HAL, which is how Bluetooth, AirPlay, CarPlay and USB audio
 * arrive. This is such a plug-in. Its interface is the one macOS documents for user-space
 * audio drivers (AudioServerPlugIn: a CFPlugIn with one COM-style table of functions; the HAL
 * asks for objects and their properties, then runs the I/O); the Darwin SDK has no header for it,
 * so what is needed of it is declared below.
 *
 * Above the HAL sits the virtual audio device (/Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin),
 * through which everything in Darwin is routed. It knows an iPhone's own devices by their names
 * (their UIDs) and makes a port of each: "Speaker" becomes the speaker port, the route an iPhone
 * with nothing plugged in plays through, with a volume, the volume display and the place in
 * Control Center that go with it. So this presents four devices under those names:
 *
 *   "Speaker"   a stereo output whose samples are written to /dev/hakios-audio, where the
 *               kernel takes them to whatever can play them (see sys/hakios.audio.h), and a
 *               stereo input that is always silent (on an iPhone: what the amplifiers measure)
 *   "Hawking"   one silent input and nothing else. The virtual audio device will not build the
 *               speaker route without a second virtual device of its own (its type 'vhaw', a
 *               mandatory companion of the default one in the iPhone X's routing tables) whose
 *               only port is this input; without it everything stays on the null port.
 *   "Actuator"  one output of one channel: the iPhone's Taptic Engine, on which Darwin plays its
 *               haptics as waveforms (through the chain 'd22_actuator_general'); its samples go to
 *               the kernel's motor driver, /dev/hakios-haptic (see actuator_write())
 *   "Codec"     one input of one channel: on an iPhone, the audio codec that the built-in
 *               microphones are on, of which the virtual audio device makes the built-in microphone
 *               port; its samples come from the kernel, /dev/hakios-mic (the phone's main
 *               microphone, boot-arg mic=4), which listens only while this input runs (see codec_read())
 *
 * The headphone jack (only where the kernel says where the sound goes: ioctl HAKIOS_AUDIO_GET_ROUTE, the
 * Galaxy S9 with boot-arg cs47l93_hp=1): the kernel itself sends what is written to the headphones while
 * they are plugged in, and the speaker device says so to the HAL the way a Mac's built-in output does,
 * with kAudioDevicePropertyJackIsConnected, and its change (PropertiesChanged) when it changes; see
 * route_watch(). Whether the virtual audio device then shows Darwin a headphones route of its own is
 * the test in hakios-starlte's AUDIO.md, "The headphones" (not seen yet).
 *
 * CoreAudio's own null device ("Null_Device", described in the framework's Info.plist, playing
 * into nowhere) stays as it is: it is the only device the virtual audio device takes while it
 * starts, and ours are taken a moment later, when it says it allows all devices.
 *
 * What is played through the speaker port passes the iPhone X's chain of effects for its own
 * speakers first ('d22_speaker_general', from /Library/Audio/Tunings/D22: equalisers,
 * compressors, speaker protection), at the volume Darwin has set.
 *
 * The device has no clock but the system's: it claims to play exactly HAKIOS_AUDIO_RATE frames
 * a second of mach_absolute_time(), and the HAL's I/O thread paces itself by that.
 *
 * The speaker's output has a volume control, as the iPhone's own speaker has: what is set on it
 * goes to the kernel (ioctl HAKIOS_AUDIO_SET_VOLUME), which sets the amplifiers' level by it -- on
 * the phone, so far under the loudest it allows. Its scale is 48 dB in a straight line of
 * decibels, 3 dB for each of Darwin's sixteen steps; 0 is silence. What Darwin does with it (the phone,
 * 15 October): the virtual audio device sets it once, to its top (0 dB), when it takes the
 * device, and leaves it there -- its routing tables keep the iPhone X's speaker in software volume
 * mode, so the volume buttons and Control Center scale the samples themselves, and at 0 what is
 * written is silence (on which the kernel keeps the amplifiers off).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <CoreAudioTypes/CoreAudioTypes.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <math.h>
#include <sys/ioctl.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "hakios.audio.h"
#include "voice_call.h"

/* ---- the AudioServerPlugIn interface (macOS: CoreAudio/AudioServerPlugIn.h, AudioHardwareBase.h) ---- */

typedef UInt32 AudioObjectID;
typedef struct {
	UInt32 mSelector, mScope, mElement;
} AudioObjectPropertyAddress;
typedef struct {
	AudioStreamBasicDescription mFormat;
	AudioValueRange mSampleRateRange;
} AudioStreamRangedDescription;
typedef struct {
	UInt32 mClientID;
	pid_t mProcessID;
	Boolean mIsNativeEndian;
	CFStringRef mBundleID;
} AudioServerPlugInClientInfo;
typedef struct {
	UInt64 mIOCycleCounter;
	UInt32 mNominalIOBufferFrameSize;
	AudioTimeStamp mCurrentTime, mInputTime, mOutputTime;
	Float64 mMasterHostTicksPerFrame, mDeviceHostTicksPerFrame;
} AudioServerPlugInIOCycleInfo;

typedef struct AudioServerPlugInHostInterface AudioServerPlugInHostInterface;
typedef const AudioServerPlugInHostInterface *AudioServerPlugInHostRef;
struct AudioServerPlugInHostInterface {
	OSStatus (*PropertiesChanged)(AudioServerPlugInHostRef, AudioObjectID, UInt32, const AudioObjectPropertyAddress *);
	OSStatus (*CopyFromStorage)(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef *);
	OSStatus (*WriteToStorage)(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef);
	OSStatus (*DeleteFromStorage)(AudioServerPlugInHostRef, CFStringRef);
	OSStatus (*RequestDeviceConfigurationChange)(AudioServerPlugInHostRef, AudioObjectID, UInt64, void *);
};

typedef struct AudioServerPlugInDriverInterface AudioServerPlugInDriverInterface;
typedef AudioServerPlugInDriverInterface **AudioServerPlugInDriverRef;
struct AudioServerPlugInDriverInterface {
	void *_reserved;
	HRESULT (*QueryInterface)(void *, REFIID, LPVOID *);
	ULONG (*AddRef)(void *);
	ULONG (*Release)(void *);
	OSStatus (*Initialize)(AudioServerPlugInDriverRef, AudioServerPlugInHostRef);
	OSStatus (*CreateDevice)(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo *, AudioObjectID *);
	OSStatus (*DestroyDevice)(AudioServerPlugInDriverRef, AudioObjectID);
	OSStatus (*AddDeviceClient)(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
	OSStatus (*RemoveDeviceClient)(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
	OSStatus (*PerformDeviceConfigurationChange)(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
	OSStatus (*AbortDeviceConfigurationChange)(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
	Boolean (*HasProperty)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *);
	OSStatus (*IsPropertySettable)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, Boolean *);
	OSStatus (*GetPropertyDataSize)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32 *);
	OSStatus (*GetPropertyData)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32, UInt32 *, void *);
	OSStatus (*SetPropertyData)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32, const void *);
	OSStatus (*StartIO)(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
	OSStatus (*StopIO)(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
	OSStatus (*GetZeroTimeStamp)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, Float64 *, UInt64 *, UInt64 *);
	OSStatus (*WillDoIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, Boolean *, Boolean *);
	OSStatus (*BeginIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
	    const AudioServerPlugInIOCycleInfo *);
	OSStatus (*DoIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, AudioObjectID, UInt32, UInt32, UInt32,
	    const AudioServerPlugInIOCycleInfo *, void *, void *);
	OSStatus (*EndIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32,
	    const AudioServerPlugInIOCycleInfo *);
};

#define kAudioServerPlugInTypeUUID CFUUIDGetConstantUUIDWithBytes(NULL, 0x44, 0x3A, 0xBA, 0xB8, 0xE7, 0xB3, 0x49, 0x1A, \
	    0xB9, 0x85, 0xBE, 0xB9, 0x18, 0x70, 0x30, 0xDB)
#define kAudioServerPlugInDriverInterfaceUUID CFUUIDGetConstantUUIDWithBytes(NULL, 0xEE, 0xA5, 0x77, 0x3D, 0xCC, 0x43, \
	    0x49, 0xF1, 0x8E, 0x00, 0x8F, 0x96, 0xE7, 0xD2, 0x3B, 0x17)

enum {
	kAudioHardwareUnknownPropertyError = 'who?', kAudioHardwareBadPropertySizeError = '!siz',
	kAudioHardwareIllegalOperationError = 'nope', kAudioHardwareBadObjectError = '!obj',
	kAudioHardwareUnsupportedOperationError = 'unop', kAudioDeviceUnsupportedFormatError = '!dat',

	kAudioObjectPropertyScopeGlobal = 'glob', kAudioObjectPropertyScopeInput = 'inpt', kAudioObjectPropertyScopeOutput = 'outp',

	kAudioObjectClassID = 'aobj', kAudioPlugInClassID = 'aplg', kAudioDeviceClassID = 'adev', kAudioStreamClassID = 'astr',

	kAudioObjectPropertyBaseClass = 'bcls', kAudioObjectPropertyClass = 'clas', kAudioObjectPropertyOwner = 'stdv',
	kAudioObjectPropertyName = 'lnam', kAudioObjectPropertyManufacturer = 'lmak', kAudioObjectPropertyOwnedObjects = 'ownd',

	kAudioPlugInPropertyBoxList = 'box#', kAudioPlugInPropertyTranslateUIDToBox = 'uidb',
	kAudioPlugInPropertyDeviceList = 'dev#', kAudioPlugInPropertyTranslateUIDToDevice = 'uidd',
	kAudioPlugInPropertyResourceBundle = 'rsrc',

	kAudioDevicePropertyJackIsConnected = 'jack',
	kAudioDevicePropertyDeviceUID = 'uid ', kAudioDevicePropertyModelUID = 'muid', kAudioDevicePropertyTransportType = 'tran',
	kAudioDevicePropertyRelatedDevices = 'akin', kAudioDevicePropertyClockDomain = 'clkd',
	kAudioDevicePropertyDeviceIsAlive = 'livn', kAudioDevicePropertyDeviceIsRunning = 'goin',
	kAudioDevicePropertyDeviceCanBeDefaultDevice = 'dflt', kAudioDevicePropertyDeviceCanBeDefaultSystemDevice = 'sflt',
	kAudioDevicePropertyLatency = 'ltnc', kAudioDevicePropertyStreams = 'stm#', kAudioObjectPropertyControlList = 'ctrl',
	kAudioDevicePropertySafetyOffset = 'saft', kAudioDevicePropertyNominalSampleRate = 'nsrt',
	kAudioDevicePropertyAvailableNominalSampleRates = 'nsr#', kAudioDevicePropertyIsHidden = 'hidn',
	kAudioDevicePropertyPreferredChannelsForStereo = 'dch2', kAudioDevicePropertyZeroTimeStampPeriod = 'ring',
	kAudioSelectorControlClassID = 'slct', kAudioDataSourceControlClassID = 'dsrc',
	kAudioSelectorControlPropertyCurrentItem = 'scci', kAudioSelectorControlPropertyAvailableItems = 'scai',
	kAudioSelectorControlPropertyItemName = 'scin', kAudioSelectorControlPropertyItemKind = 'clkk',

	kAudioStreamPropertyIsActive = 'sact', kAudioStreamPropertyDirection = 'sdir', kAudioStreamPropertyTerminalType = 'term',
	kAudioStreamPropertyStartingChannel = 'schn', kAudioStreamPropertyLatency = 'ltnc',
	kAudioStreamPropertyVirtualFormat = 'sfmt', kAudioStreamPropertyAvailableVirtualFormats = 'sfma',
	kAudioStreamPropertyPhysicalFormat = 'pft ', kAudioStreamPropertyAvailablePhysicalFormats = 'pfta',

	kAudioStreamTerminalTypeSpeaker = 'spkr', kAudioStreamTerminalTypeMicrophone = 'micr',

	kAudioServerPlugInIOOperationReadInput = 'read', kAudioServerPlugInIOOperationWriteMix = 'rite',

	kAudioLevelControlClassID = 'levl', kAudioVolumeControlClassID = 'vlme',
	kAudioControlPropertyScope = 'cscp', kAudioControlPropertyElement = 'celm',
	kAudioLevelControlPropertyScalarValue = 'lcsv', kAudioLevelControlPropertyDecibelValue = 'lcdv',
	kAudioLevelControlPropertyDecibelRange = 'lcdr', kAudioLevelControlPropertyConvertScalarToDecibels = 'lcsd',
	kAudioLevelControlPropertyConvertDecibelsToScalar = 'lcds',
	kAudioBooleanControlClassID = 'togl', kAudioMuteControlClassID = 'mute', kAudioBooleanControlPropertyValue = 'bcvl',
	kAudioJackControlClassID = 'jack',
	kAudioObjectPropertyCustomPropertyInfoList = 'cust', kAudioServerPlugInCustomPropertyDataTypeCFPropertyList = 'plst',
	/*
	 * b1v189: VirtualAudio's 'head' (global scope) on the device whose jack has something in it: a dictionary that
	 * describes the headset ("earpiece design" 1-8 are Apple's own); asked of a device as soon as its jack is connected
	 * (HALJackStateHandler), and without it the jack's "descriptor" is 0: "Unknown HALJackStateHandler::JackDescriptor"
	 * (run v189u) and no headphones. An empty one gives 'jdhp', plain wired headphones. The HAL passes a selector of
	 * its own to the plug-in only when the device lists it in 'cust'.
	 */
	SELECTOR_HEADSET = 'head',
	kAudioDevicePropertyMute = 'mute',
};

/* ---- the devices ---------------------------------------------------------------------------------- */

/*
 * Object numbers are ours to choose. A device's streams follow it: its output (if it has one),
 * then its input.
 */
enum {
	OBJECT_PLUGIN = 1,
	OBJECT_SPEAKER, OBJECT_SPEAKER_OUTPUT, OBJECT_SPEAKER_INPUT,
	OBJECT_HAWKING, OBJECT_HAWKING_INPUT,
	OBJECT_ACTUATOR, OBJECT_ACTUATOR_OUTPUT,
	OBJECT_CODEC, OBJECT_CODEC_INPUT,
	OBJECT_SPEAKER_VOLUME,          /* the speaker output's volume control */
	OBJECT_CODEC_SOURCE,            /* the codec input's data source control: its microphones */
	OBJECT_BASEBAND, OBJECT_BASEBAND_OUTPUT, OBJECT_BASEBAND_INPUT,
	OBJECT_CODEC_OUTPUT,            /* the codec's output: its channel 3 is the receiver (the earpiece) */
	OBJECT_CODEC_MUTE,              /* the mute control on that channel, by which VirtualAudio makes the receiver port */
	OBJECT_CODEC_HP_MUTE,           /* b1v164: the same on channel 1, the wired headphones' (channels 1-2 their L/R) */
	OBJECT_HEADPHONES, OBJECT_HEADPHONES_OUTPUT,    /* the 3.5 mm jack's, while something is in it (b1v160) */
	/*
	 * b1v189: the codec output's jack control. The HAL answers a device's kAudioDevicePropertyJackIsConnected itself,
	 * from a 'jack' boolean control the device owns (scope and element as asked), and never asks the plug-in (run
	 * v189t: not one question about 'jack' came here). Without it VirtualAudio's AudioObjectHasProperty({'jack', 'outp',
	 * 0}) was false and it made no wired headphones port: iOS kept showing the speaker with headphones in.
	 */
	OBJECT_CODEC_JACK,
	/*
	 * b1v189: the headphones channels' volume control (scope output, element 1, as their mute). The tuning gives the
	 * wired headphones route a hardware volume of -30..+2 dB, which the HAL answers from such a control
	 * (kAudioDevicePropertyVolumeRangeDecibels); without one VirtualAudio threw "Non-zero HW volume {-30, 2} configured
	 * but physical device does not support HW volume" and "Route change failed: nort" (run v189v): the Wired Headphones
	 * port was made, and dropped. The gain is put on channels 1-2 here (receiver_write()).
	 */
	OBJECT_CODEC_HP_VOLUME,
	OBJECT_LAST = OBJECT_CODEC_HP_VOLUME
};

#define VOLUME_RANGE_DB         48.0    /* from the loudest the kernel allows down to the quietest step above 0 */

struct device {
	AudioObjectID object;
	CFStringRef uid;                /* the name the virtual audio device knows it by */
	AudioObjectID output, input;    /* its streams; 0 = none */
	UInt32 output_channels, input_channels;
	/* its clock, running while anybody does I/O */
	unsigned running;               /* how many clients have started I/O */
	UInt64 anchor;                  /* mach_absolute_time() when the first of them did */
	UInt64 periods;                 /* whole timestamp periods since */
};

static struct device devices[] = {
	{ .object = OBJECT_SPEAKER, .uid = CFSTR("Speaker"), .output = OBJECT_SPEAKER_OUTPUT, .input = OBJECT_SPEAKER_INPUT,
	  .output_channels = HAKIOS_AUDIO_CHANNELS, .input_channels = 2 },
	{ .object = OBJECT_HAWKING, .uid = CFSTR("Hawking"), .input = OBJECT_HAWKING_INPUT, .input_channels = 1 },
	{ .object = OBJECT_ACTUATOR, .uid = CFSTR("Actuator"), .output = OBJECT_ACTUATOR_OUTPUT, .output_channels = 1 },
	/*
	 * The codec's output (b1v146): VirtualAudio's codec device makes its ports from the output's mute controls
	 * (AudioObjectHasProperty({'mute', 'outp', element}): element 3 the receiver, 4 the speaker). Without one there
	 * was no receiver port: a call had the speaker only and nothing to switch it to. What the receiver plays goes to
	 * the same sink as the speaker's (the S10's top amplifier is one of the two the kernel drives).
	 */
	{ .object = OBJECT_CODEC, .uid = CFSTR("Codec"), .output = OBJECT_CODEC_OUTPUT, .input = OBJECT_CODEC_INPUT,
	  .output_channels = 4, .input_channels = 1 },     /* (2 while the jack has something in it: codec_shape()) */
	/*
	 * "Baseband Voice" (S10, b1v144): the phone call's audio device, VirtualAudio's Device_Baseband_Voice (its streams
	 * "Baseband Downlink" and "Baseband Uplink"). Without it a call's session (category PhoneCall) is "Not routable"
	 * (-12986): no route at all, so the call screen's audio button stays grey and nothing can be picked. Its downlink is
	 * silence and its uplink goes nowhere until the voice comes from the modem's own path (ABOX).
	 */
	{ .object = OBJECT_BASEBAND, .uid = CFSTR("Baseband Voice"), .output = OBJECT_BASEBAND_OUTPUT,
	  .input = OBJECT_BASEBAND_INPUT, .output_channels = 1, .input_channels = 1 },
	/* (b1v160-163 had a USB-transport "Headphones" device here: VirtualAudio dropped it, "who?" on 'lcID', in both) */
};
#define DEVICES                 (sizeof(devices) / sizeof(devices[0]))

#define TRANSPORT_BUILT_IN      'bltn'
#define TRANSPORT_USB           'usb '
/*
 * The codec's input has data sources, one for each microphone, and the virtual audio device will not
 * take a codec without them (VirtualAudio asks for kAudioDevicePropertyDataSources on its input, and
 * keeps those it knows: 'imic', 'smic', 'fmic', 'lmic', 'tmic', 'umic', 'imi1' to 'imi4'). A plug-in
 * has them as a data source control on the input, which the HAL answers those properties from. There
 * is one microphone here, at the bottom: 'imic', the iPhone's internal (bottom) one.
 */
#define MIC_SOURCE              'imic'
#define MANUFACTURER            CFSTR("redwood")
/* how often a device says where its clock is, in frames: also the largest I/O buffer the HAL will use */
#define TIMESTAMP_PERIOD        16384

static AudioServerPlugInHostRef host;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int sink = -1;                   /* /dev/hakios-audio */
static Float64 ticks_per_frame;
static UInt64 written, refused;         /* frames since the speaker's I/O started */
static Boolean inactive[OBJECT_LAST + 1];       /* streams the HAL has switched off */
static Float32 volume = 1.0f;           /* the speaker's volume control, 0 to 1 (Darwin sets it once it routes there) */
static UInt32 receiver_muted;           /* the receiver channel's mute control */
static UInt32 hp_muted;                 /* the headphones channels' (b1v164) */
#define HP_DB_MIN               -30.0f
#define HP_DB_MAX               2.0f
static Float32 hp_db = -12.0f;          /* their volume (b1v189), in dB; and as a factor (receiver_write()) */
static Float32 hp_gain = 0.2512f;
static Boolean route_known;             /* the kernel answers HAKIOS_AUDIO_GET_ROUTE: the speaker has a jack */
static struct hakios_audio_route route; /* what it answered last */

/* every device is there always but the headphones', there while the kernel says something is in the jack */
static Boolean
present(const struct device *d)
{
	return d->object != OBJECT_HEADPHONES || (route_known && route.jack != 0);
}

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
	/*
	 * b1v191: and to os_log, kept on /private/var: mediaserverd's standard error goes to the console, which the
	 * kernel's log (klogd) never has -- not one of these lines came back from a run where mediaserverd crashed
	 */
	os_log(OS_LOG_DEFAULT, "%{public}s", line);
}

/*
 * b1v191: mediaserverd died the moment the codec device's I/O started (the wired headphones' route): nine times in a
 * run, every app's player gone with it, and no crash report (no ReportCrash here). Where it died, to os_log: the
 * signal, the fault address, pc/lr, and the frame pointers' chain, each as image+offset (symbol).
 */
static void
crash_frame(const char *what, unsigned k, uintptr_t pc)
{
	Dl_info info;

	if (pc != 0 && dladdr((void *)pc, &info) && info.dli_fname != NULL) {
		const char *image = strrchr(info.dli_fname, '/');

		os_log_error(OS_LOG_DEFAULT, "hakios: audio: crash: %{public}s %u: %{public}s+%#lx (%{public}s+%#lx)", what, k,
		    image != NULL ? image + 1 : info.dli_fname, (unsigned long)(pc - (uintptr_t)info.dli_fbase),
		    info.dli_sname != NULL ? info.dli_sname : "?",
		    info.dli_saddr != NULL ? (unsigned long)(pc - (uintptr_t)info.dli_saddr) : 0ul);
	} else {
		os_log_error(OS_LOG_DEFAULT, "hakios: audio: crash: %{public}s %u: %#lx", what, k, (unsigned long)pc);
	}
}

static void
on_crash(int sig, siginfo_t *si, void *context)
{
	ucontext_t *uc = context;
	uintptr_t pc = 0, lr = 0, fp = 0;

	if (uc != NULL && uc->uc_mcontext != NULL) {
		pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
		lr = (uintptr_t)uc->uc_mcontext->__ss.__lr;
		fp = (uintptr_t)uc->uc_mcontext->__ss.__fp;
	}
	os_log_error(OS_LOG_DEFAULT, "hakios: audio: crash: signal %d (code %d) at address %p, in thread %p", sig,
	    si != NULL ? si->si_code : 0, si != NULL ? si->si_addr : NULL, (void *)pthread_self());
	crash_frame("pc", 0, pc);
	crash_frame("lr", 0, lr);
	for (unsigned k = 1; k <= 24 && fp != 0 && (fp & 7) == 0; k++) {
		uintptr_t *frame = (uintptr_t *)fp;
		uintptr_t next = frame[0], ret = frame[1] & 0x0000000fffffffffull;  /* (pointer authentication bits off) */

		crash_frame("frame", k, ret);
		if (next <= fp) {
			break;
		}
		fp = next;
	}
	/* (and the way here, should the frame chain be broken: backtrace() from the handler) */
	void *bt[32];
	int n = backtrace(bt, 32);

	for (int k = 0; k < n; k++) {
		crash_frame("bt", (unsigned)k, (uintptr_t)bt[k]);
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static void
crash_watch(void)
{
	static const int signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGABRT, SIGFPE };
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_crash;
	sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigemptyset(&sa.sa_mask);
	for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
		sigaction(signals[i], &sa, NULL);
	}
}

/* The volume control's scale: a straight line of decibels over VOLUME_RANGE_DB. */
static Float32
scalar_to_db(Float32 scalar)
{
	scalar = scalar < 0 ? 0 : scalar > 1 ? 1 : scalar;
	return (Float32)(-VOLUME_RANGE_DB * (1.0 - scalar));
}

static Float32
db_to_scalar(Float32 db)
{
	Float32 scalar = (Float32)(1.0 + db / VOLUME_RANGE_DB);

	return scalar < 0 ? 0 : scalar > 1 ? 1 : scalar;
}

/* The volume, to the kernel. With the lock held. */
static void
volume_to_kernel(void)
{
	struct hakios_audio_volume v = { (uint32_t)lround(-scalar_to_db(volume) * 8), volume <= 0 };

	if (sink < 0 || ioctl(sink, HAKIOS_AUDIO_SET_VOLUME, &v) < 0) {
		say("hakios: audio: the volume %.3f could not be given to the kernel (%s)\n", volume, strerror(errno));
		return;
	}
	say("hakios: audio: the volume is %.3f: %s%.1f dB under the loudest\n", volume, v.muted ? "silence, " : "",
	    v.below / 8.0);
}

/* The device with this object number, or the one this stream belongs to; NULL = neither. */
static struct device *
device_of(AudioObjectID object)
{
	for (unsigned i = 0; i < DEVICES; i++) {
		if (object == devices[i].object || (object != 0 && (object == devices[i].output || object == devices[i].input))) {
			return &devices[i];
		}
	}
	return NULL;
}

/* The one format of a stream: 16-bit samples at HAKIOS_AUDIO_RATE, so many channels. */
static AudioStreamBasicDescription
format_of(AudioObjectID stream)
{
	const struct device *d = device_of(stream);
	UInt32 channels = stream == d->output ? d->output_channels : d->input_channels;

	return (AudioStreamBasicDescription) {
		       .mSampleRate = HAKIOS_AUDIO_RATE, .mFormatID = kAudioFormatLinearPCM,
		       .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
		       .mBytesPerPacket = 2 * channels, .mFramesPerPacket = 1, .mBytesPerFrame = 2 * channels,
		       .mChannelsPerFrame = channels, .mBitsPerChannel = 16,
	};
}

/*
 * b1v192: the codec output's channels, 2 while the jack has something in it, else 4. VirtualAudio's wired headphones
 * route (DSPChainConfig "headset_general": 'voli' then 'splm', AUSPLMeter, its software volume) is set up on all of
 * the codec output's channels, and AUSPLMeter takes no more than two: "Processor initialization of type 'splm' failed
 * with error: -10868" (kAudioUnitErr_FormatNotSupported, at 32/48000/4), and the moment the route's I/O started,
 * mediaserverd died in libAudioDSP (pc GetAudioDSPManager+0xCC1D4, address 0: the meter never set up) -- 14 times in
 * run b1v191-crash, every player with it: YouTube's error, SoundCloud stopped, recordings not played, calls ended
 * with the headphones in. With the headphones the receiver (channel 3) is no route of iOS's anyway. The HAL changes
 * the format between I/O (RequestDeviceConfigurationChange, then PerformDeviceConfigurationChange here).
 */
#define CODEC_CHANGE_CHANNELS   'chan'
static volatile unsigned codec_reshaped;        /* how many changes the HAL has made */

static UInt32
codec_shape(void)
{
	return route_known && route.jack != 0 ? 2 : 4;
}

static HRESULT
query_interface(void *driver, REFIID uuid, LPVOID *interface)
{
	CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
	Boolean ours = CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID);

	CFRelease(requested);
	if (interface == NULL || !ours) {
		return E_NOINTERFACE;
	}
	*interface = driver;            /* one driver, never freed: no counting */
	return S_OK;
}

static ULONG
add_ref(__unused void *driver)
{
	return 1;
}

static ULONG
release(__unused void *driver)
{
	return 1;
}

/*
 * The jack, watched: the kernel asked twice a second where the sound goes (HAKIOS_AUDIO_GET_ROUTE); on a change the HAL
 * is told that the speaker's kAudioDevicePropertyJackIsConnected has changed, in both its scopes.
 */
static void *
route_watch(__unused void *unused)
{
	for (;;) {
		struct hakios_audio_route now;
		Boolean changed;

		usleep(500000);
		if (ioctl(sink, HAKIOS_AUDIO_GET_ROUTE, &now) < 0) {
			continue;
		}
		pthread_mutex_lock(&lock);
		changed = now.generation != route.generation || !route_known;
		route = now;
		route_known = true;     /* (b1v160: the kernel may learn of the jack after the HAL has started) */
		pthread_mutex_unlock(&lock);
		if (changed) {
			const AudioObjectPropertyAddress jack[2] = {
				{ kAudioDevicePropertyJackIsConnected, kAudioObjectPropertyScopeGlobal, 0 },
				{ kAudioDevicePropertyJackIsConnected, kAudioObjectPropertyScopeOutput, 0 },
			};

			say("hakios: audio: the jack: %s; the kernel sends the sound to the %s\n", now.jack ? "plugged in" : "empty",
			    now.headphones ? "headphones" : "speakers");
			if (host != NULL) {
				const AudioObjectPropertyAddress list[2] = {
					{ kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, 0 },
					{ kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, 0 },
				};

				const AudioObjectPropertyAddress value = { kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, 0 };
				struct device *c = device_of(OBJECT_CODEC);

				/* b1v192: the codec's channels first (2 with headphones), then the jack: VirtualAudio makes the
				 * headphones' route as soon as it hears of the jack */
				if (c != NULL && c->output_channels != codec_shape()) {
					unsigned before = codec_reshaped;
					OSStatus r = host->RequestDeviceConfigurationChange(host, OBJECT_CODEC, CODEC_CHANGE_CHANNELS, NULL);

					for (int t = 0; r == 0 && t < 200 && codec_reshaped == before; t++) {
						usleep(10000);
					}
					say("hakios: audio: the codec's output asked to be of %u channels (%d): it is of %u\n",
					    (unsigned)codec_shape(), (int)r, (unsigned)c->output_channels);
				}
				OSStatus a = host->PropertiesChanged(host, OBJECT_CODEC_JACK, 1, &value);
				OSStatus b = host->PropertiesChanged(host, OBJECT_CODEC, 2, jack);

				say("hakios: audio: the HAL told of the jack (its control %d, the codec %d)\n", (int)a, (int)b);
				(void)list;
			}
		}
	}
	return NULL;
}

static OSStatus
initialize(__unused AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef the_host)
{
	mach_timebase_info_data_t timebase;
	pthread_t watcher;

	host = the_host;
	crash_watch();
	voice_init(say);
	mach_timebase_info(&timebase);
	ticks_per_frame = 1e9 * timebase.denom / timebase.numer / HAKIOS_AUDIO_RATE;
	sink = open(HAKIOS_AUDIO_DEVICE, O_WRONLY);
	say("hakios: audio: the speaker is with the HAL (%s: %s)\n", HAKIOS_AUDIO_DEVICE, sink < 0 ? strerror(errno) : "open");
	/* the jack: only where the kernel knows one, and says where the sound goes */
	if (sink >= 0 && ioctl(sink, HAKIOS_AUDIO_GET_ROUTE, &route) == 0) {
		route_known = true;
		say("hakios: audio: the speaker has a jack (%s)\n", route.jack ? "plugged in" : "empty");
		device_of(OBJECT_CODEC)->output_channels = codec_shape();       /* b1v192: before the HAL has asked anything */
	}
	if (sink >= 0 && pthread_create(&watcher, NULL, route_watch, NULL) == 0) {
		pthread_detach(watcher);        /* (always: ENOTTY now may be an answer later) */
	}
	return 0;
}

static OSStatus
create_device(__unused AudioServerPlugInDriverRef driver, __unused CFDictionaryRef description,
    __unused const AudioServerPlugInClientInfo *client, __unused AudioObjectID *object)
{
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus
destroy_device(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object)
{
	return kAudioHardwareUnsupportedOperationError;
}

static OSStatus
device_client(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object,
    __unused const AudioServerPlugInClientInfo *client)
{
	return 0;
}

static OSStatus
configuration_change(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, __unused UInt64 action,
    __unused void *info)
{
	return 0;
}

/* b1v192: the HAL's go for the codec's change of channels (no I/O runs now) */
static OSStatus
perform_configuration_change(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, UInt64 action,
    __unused void *info)
{
	if (object == OBJECT_CODEC && action == CODEC_CHANGE_CHANNELS) {
		struct device *c = device_of(OBJECT_CODEC);

		pthread_mutex_lock(&lock);
		c->output_channels = codec_shape();
		pthread_mutex_unlock(&lock);
		codec_reshaped++;
	}
	return 0;
}

/* A property's value: `size` bytes of it, or a list with nothing in it, or (neither) no such property. */
struct value {
	UInt32 size;
	bool empty;
	bool string;                    /* a CFString: whoever is given it gets a reference of their own */
	union {
		UInt32 words[4];
		Float64 number;
		Float32 decimal;
		CFStringRef string;
		AudioValueRange range;
		AudioStreamBasicDescription format;
		AudioStreamRangedDescription ranged;
	} u;
};

static struct value
property(AudioObjectID object, const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier)
{
	UInt32 selector = address->mSelector, scope = address->mScope;
	const struct device *d = device_of(object);
	struct value v;

	memset(&v, 0, sizeof(v));
#define WORD(x)         (v.u.words[0] = (x), v.size = sizeof(UInt32))
#define LIST(x)         (v.u.words[v.size / sizeof(UInt32)] = (x), v.size += sizeof(UInt32))
#define STRING(x)       (v.u.string = (x), v.string = true, v.size = sizeof(CFStringRef))
#define FLOAT(x)        (v.u.decimal = (x), v.size = sizeof(Float32))
	if (object == OBJECT_SPEAKER_VOLUME) {
		switch (selector) {
		case kAudioObjectPropertyBaseClass:
			WORD(kAudioLevelControlClassID);
			break;
		case kAudioObjectPropertyClass:
			WORD(kAudioVolumeControlClassID);
			break;
		case kAudioObjectPropertyOwner:
			WORD(OBJECT_SPEAKER);
			break;
		case kAudioObjectPropertyOwnedObjects:
			v.empty = true;
			break;
		case kAudioControlPropertyScope:
			WORD(kAudioObjectPropertyScopeOutput);
			break;
		case kAudioControlPropertyElement:
			WORD(0);
			break;
		case kAudioLevelControlPropertyScalarValue:
			FLOAT(volume);
			break;
		case kAudioLevelControlPropertyDecibelValue:
			FLOAT(scalar_to_db(volume));
			break;
		case kAudioLevelControlPropertyDecibelRange:
			v.u.range.mMinimum = -VOLUME_RANGE_DB;
			v.u.range.mMaximum = 0;
			v.size = sizeof(AudioValueRange);
			break;
		case kAudioLevelControlPropertyConvertScalarToDecibels:
		case kAudioLevelControlPropertyConvertDecibelsToScalar:
			FLOAT(0);       /* (converts what it is given: get_property_data()) */
			break;
		}
		return v;
	}
	if (object == OBJECT_CODEC_HP_VOLUME) {
		switch (selector) {
		case kAudioObjectPropertyBaseClass:
			WORD(kAudioLevelControlClassID);
			break;
		case kAudioObjectPropertyClass:
			WORD(kAudioVolumeControlClassID);
			break;
		case kAudioObjectPropertyOwner:
			WORD(OBJECT_CODEC);
			break;
		case kAudioObjectPropertyOwnedObjects:
			v.empty = true;
			break;
		case kAudioControlPropertyScope:
			WORD(kAudioObjectPropertyScopeOutput);
			break;
		case kAudioControlPropertyElement:
			WORD(1);
			break;
		case kAudioLevelControlPropertyScalarValue:
			FLOAT((hp_db - HP_DB_MIN) / (HP_DB_MAX - HP_DB_MIN));
			break;
		case kAudioLevelControlPropertyDecibelValue:
			FLOAT(hp_db);
			break;
		case kAudioLevelControlPropertyDecibelRange:
			v.u.range.mMinimum = HP_DB_MIN;
			v.u.range.mMaximum = HP_DB_MAX;
			v.size = sizeof(AudioValueRange);
			break;
		case kAudioLevelControlPropertyConvertScalarToDecibels:
		case kAudioLevelControlPropertyConvertDecibelsToScalar:
			FLOAT(0);       /* (converts what it is given: get_property_data()) */
			break;
		}
		return v;
	}
	if (object == OBJECT_CODEC_JACK) {
		switch (selector) {
		case kAudioObjectPropertyBaseClass:
			WORD(kAudioBooleanControlClassID);
			break;
		case kAudioObjectPropertyClass:
			WORD(kAudioJackControlClassID);
			break;
		case kAudioObjectPropertyOwner:
			WORD(OBJECT_CODEC);
			break;
		case kAudioObjectPropertyOwnedObjects:
			v.empty = true;
			break;
		case kAudioControlPropertyScope:
			WORD(kAudioObjectPropertyScopeOutput);
			break;
		case kAudioControlPropertyElement:
			WORD(0);
			break;
		case kAudioBooleanControlPropertyValue:
			WORD(route_known && route.jack != 0);
			break;
		}
		return v;
	}
	if (object == OBJECT_CODEC_MUTE || object == OBJECT_CODEC_HP_MUTE) {
		switch (selector) {
		case kAudioObjectPropertyBaseClass:
			WORD(kAudioBooleanControlClassID);
			break;
		case kAudioObjectPropertyClass:
			WORD(kAudioMuteControlClassID);
			break;
		case kAudioObjectPropertyOwner:
			WORD(OBJECT_CODEC);
			break;
		case kAudioObjectPropertyOwnedObjects:
			v.empty = true;
			break;
		case kAudioControlPropertyScope:
			WORD(kAudioObjectPropertyScopeOutput);
			break;
		case kAudioControlPropertyElement:
			WORD(object == OBJECT_CODEC_MUTE ? 3 : 1);
			break;
		case kAudioBooleanControlPropertyValue:
			WORD(object == OBJECT_CODEC_MUTE ? receiver_muted : hp_muted);
			break;
		}
		return v;
	}
	if (object == OBJECT_CODEC_SOURCE) {
		switch (selector) {
		case kAudioObjectPropertyBaseClass:
			WORD(kAudioSelectorControlClassID);
			break;
		case kAudioObjectPropertyClass:
			WORD(kAudioDataSourceControlClassID);
			break;
		case kAudioObjectPropertyOwner:
			WORD(OBJECT_CODEC);
			break;
		case kAudioObjectPropertyOwnedObjects:
			v.empty = true;
			break;
		case kAudioControlPropertyScope:
			WORD(kAudioObjectPropertyScopeInput);
			break;
		case kAudioControlPropertyElement:
			WORD(0);
			break;
		case kAudioSelectorControlPropertyCurrentItem:
		case kAudioSelectorControlPropertyAvailableItems:
			WORD(MIC_SOURCE);
			break;
		case kAudioSelectorControlPropertyItemName:
			if (qualifier_size == sizeof(UInt32) && qualifier != NULL && *(const UInt32 *)qualifier == MIC_SOURCE) {
				STRING(CFSTR("Bottom"));
			} else {
				STRING(CFSTR(""));
			}
			break;
		}
		return v;
	}
	if (object != OBJECT_PLUGIN && d == NULL) {
		return v;
	}
	switch (selector) {
	case kAudioObjectPropertyBaseClass:
		WORD(kAudioObjectClassID);
		return v;
	case kAudioObjectPropertyClass:
		WORD(object == OBJECT_PLUGIN ? kAudioPlugInClassID : object == d->object ? kAudioDeviceClassID : kAudioStreamClassID);
		return v;
	case kAudioObjectPropertyOwner:
		WORD(object == OBJECT_PLUGIN ? 0 : object == d->object ? OBJECT_PLUGIN : d->object);
		return v;
	}
	if (object == OBJECT_PLUGIN) {
		switch (selector) {
		case kAudioObjectPropertyManufacturer:
			STRING(MANUFACTURER);
			break;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList:
			for (unsigned i = 0; i < DEVICES; i++) {
				if (present(&devices[i])) {
					LIST(devices[i].object);
				}
			}
			break;
		case kAudioPlugInPropertyBoxList:
			v.empty = true;
			break;
		case kAudioPlugInPropertyTranslateUIDToBox:
			WORD(0);
			break;
		case kAudioPlugInPropertyTranslateUIDToDevice:
			WORD(0);
			for (unsigned i = 0; i < DEVICES; i++) {
				if (present(&devices[i]) && qualifier_size == sizeof(CFStringRef) && qualifier != NULL &&
				    *(const CFStringRef *)qualifier != NULL && CFEqual(*(const CFStringRef *)qualifier, devices[i].uid)) {
					WORD(devices[i].object);
				}
			}
			break;
		case kAudioPlugInPropertyResourceBundle:
			STRING(CFSTR(""));
			break;
		}
	} else if (object == d->object) {
		switch (selector) {
		case kAudioObjectPropertyManufacturer:
			STRING(MANUFACTURER);
			break;
		case kAudioObjectPropertyName:
		case kAudioDevicePropertyDeviceUID:
		case kAudioDevicePropertyModelUID:
			STRING(d->uid);
			break;
		case kAudioDevicePropertyTransportType:
			WORD(d->object == OBJECT_HEADPHONES ? TRANSPORT_USB : TRANSPORT_BUILT_IN);
			break;
		case 'lcID':
			/*
			 * b1v163: a USB device's location ID. Without it VirtualAudio threw "who?" (CAException 2003332927) on
			 * 'lcID' and dropped the Headphones device ("Could not add PhysicalDevice ... UID: Headphones"): no
			 * headphones port, so iOS kept showing the speaker
			 */
			if (d->object == OBJECT_HEADPHONES) {
				WORD(0x14100000);
			}
			break;
		case kAudioDevicePropertyRelatedDevices:
			WORD(d->object);
			break;
		case kAudioDevicePropertyClockDomain:
		case kAudioDevicePropertyLatency:
		case kAudioDevicePropertySafetyOffset:
		case kAudioDevicePropertyIsHidden:
			WORD(0);
			break;
		case kAudioDevicePropertyDeviceIsAlive:
			WORD(1);
			break;
		case kAudioObjectPropertyCustomPropertyInfoList:
			if (d->object == OBJECT_CODEC) {
				/* AudioServerPlugInCustomPropertyInfo: selector, data type, qualifier type (none) */
				LIST(SELECTOR_HEADSET);
				LIST(kAudioServerPlugInCustomPropertyDataTypeCFPropertyList);
				LIST(0);
			} else {
				v.empty = true;
			}
			break;
		case SELECTOR_HEADSET:
			if (d->object == OBJECT_CODEC) {
				static CFDictionaryRef headset;

				if (headset == NULL) {
					headset = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
					    &kCFTypeDictionaryValueCallBacks);
				}
				STRING((CFStringRef)headset);   /* (a CF object, retained for whoever gets it as a string is) */
			}
			break;
		case kAudioDevicePropertyJackIsConnected:
			if ((d->object == OBJECT_SPEAKER || d->object == OBJECT_CODEC) && route_known &&
			    scope != kAudioObjectPropertyScopeInput) {
				WORD(route.jack != 0);  /* b1v164: the codec's too: VirtualAudio's HALJackStateHandler listens there */
			}
			break;
		case kAudioDevicePropertyDeviceCanBeDefaultDevice:
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
			WORD(d->output != 0 && d->object != OBJECT_BASEBAND && d->object != OBJECT_CODEC);
			break;
		case kAudioDevicePropertyMute:
			/* the codec's receiver channel only (and the HAL's own view of its control) */
			if (d->object == OBJECT_CODEC && scope == kAudioObjectPropertyScopeOutput && address->mElement == 3) {
				WORD(receiver_muted);
			}
			if (d->object == OBJECT_CODEC && scope == kAudioObjectPropertyScopeOutput && address->mElement == 1) {
				WORD(hp_muted);         /* b1v164: VirtualAudio's codec device: element 1 = the wired headphones port */
			}
			break;
		case kAudioDevicePropertyDeviceIsRunning:
			WORD(d->running != 0);
			break;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioDevicePropertyStreams:
			/* the streams of one direction, or of both (and the speaker's volume control, which it owns) */
			if (scope != kAudioObjectPropertyScopeInput && d->output != 0) {
				LIST(d->output);
			}
			if (scope != kAudioObjectPropertyScopeOutput && d->input != 0) {
				LIST(d->input);
			}
			if (selector == kAudioObjectPropertyOwnedObjects && d->object == OBJECT_SPEAKER) {
				LIST(OBJECT_SPEAKER_VOLUME);
			}
			if (selector == kAudioObjectPropertyOwnedObjects && d->object == OBJECT_CODEC && scope != kAudioObjectPropertyScopeOutput) {
				LIST(OBJECT_CODEC_SOURCE);
			}
			if (selector == kAudioObjectPropertyOwnedObjects && d->object == OBJECT_CODEC && scope != kAudioObjectPropertyScopeInput) {
				LIST(OBJECT_CODEC_MUTE);
				LIST(OBJECT_CODEC_HP_MUTE);
				LIST(OBJECT_CODEC_JACK);
				LIST(OBJECT_CODEC_HP_VOLUME);
			}
			v.empty = v.size == 0;
			break;
		case kAudioObjectPropertyControlList:
			if (d->object == OBJECT_SPEAKER) {
				LIST(OBJECT_SPEAKER_VOLUME);
			}
			if (d->object == OBJECT_CODEC) {
				LIST(OBJECT_CODEC_SOURCE);
				LIST(OBJECT_CODEC_MUTE);
				LIST(OBJECT_CODEC_HP_MUTE);
				LIST(OBJECT_CODEC_JACK);
				LIST(OBJECT_CODEC_HP_VOLUME);
			}
			v.empty = v.size == 0;
			break;
		case kAudioDevicePropertyNominalSampleRate:
			v.u.number = HAKIOS_AUDIO_RATE;
			v.size = sizeof(Float64);
			break;
		case kAudioDevicePropertyAvailableNominalSampleRates:
			v.u.range.mMinimum = v.u.range.mMaximum = HAKIOS_AUDIO_RATE;
			v.size = sizeof(AudioValueRange);
			break;
		case kAudioDevicePropertyPreferredChannelsForStereo:
			v.u.words[0] = 1;
			v.u.words[1] = 2;
			v.size = 2 * sizeof(UInt32);
			break;
		case kAudioDevicePropertyZeroTimeStampPeriod:
			WORD(TIMESTAMP_PERIOD);
			break;
		}
	} else {
		switch (selector) {
		case kAudioStreamPropertyIsActive:
			WORD(!inactive[object]);
			break;
		case kAudioStreamPropertyDirection:
			WORD(object == d->input);
			break;
		case kAudioStreamPropertyTerminalType:
			WORD(object == d->input ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
			break;
		case kAudioStreamPropertyStartingChannel:
			WORD(1);
			break;
		case kAudioStreamPropertyLatency:
			WORD(0);
			break;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat:
			v.u.format = format_of(object);
			v.size = sizeof(AudioStreamBasicDescription);
			break;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats:
			v.u.ranged.mFormat = format_of(object);
			v.u.ranged.mSampleRateRange.mMinimum = v.u.ranged.mSampleRateRange.mMaximum = HAKIOS_AUDIO_RATE;
			v.size = sizeof(AudioStreamRangedDescription);
			break;
		}
	}
#undef WORD
#undef LIST
#undef STRING
#undef FLOAT
	return v;
}

/*
 * What the HAL (or the virtual audio device through it) asks of an object that it does not have,
 * the first times for each object, selector and scope: what a device it will not take may lack.
 */
#define UNKNOWN_TOLD            64
static UInt32 unknown_told[UNKNOWN_TOLD][3];
static unsigned unknown_count;

static void
unknown(AudioObjectID object, const AudioObjectPropertyAddress *address)
{
	UInt32 s = address->mSelector, c = address->mScope;

	for (unsigned i = 0; i < unknown_count; i++) {
		if (unknown_told[i][0] == object && unknown_told[i][1] == s && unknown_told[i][2] == c) {
			return;
		}
	}
	if (unknown_count >= UNKNOWN_TOLD) {
		return;
	}
	unknown_told[unknown_count][0] = object;
	unknown_told[unknown_count][1] = s;
	unknown_told[unknown_count][2] = c;
	unknown_count++;
	say("hakios: audio: asked of object %u (%s) what it does not have: '%c%c%c%c' (%#x), scope '%c%c%c%c', element %u\n",
	    (unsigned)object, device_of(object) ? CFStringGetCStringPtr(device_of(object)->uid, kCFStringEncodingUTF8) : "-",
	    (int)(s >> 24 & 0xff), (int)(s >> 16 & 0xff), (int)(s >> 8 & 0xff), (int)(s & 0xff), (unsigned)s,
	    (int)(c >> 24 & 0xff), (int)(c >> 16 & 0xff), (int)(c >> 8 & 0xff), (int)(c & 0xff), (unsigned)address->mElement);
}

/*
 * b1v189: every question about the jack, the first 60 (VirtualAudio decides once, for the whole process, whether
 * there is a wired headphones port: AudioObjectHasProperty({'jack', 'outp', 0}) on the first device it asks; run
 * v188t made none, and the HAL never asked anything here about the jack that a device did not have).
 */
static unsigned jack_told;

static void
jack_asked(const char *how, AudioObjectID object, const AudioObjectPropertyAddress *address, const struct value *v,
    pid_t client)
{
	UInt32 c = address->mScope;

	if (address->mSelector != kAudioDevicePropertyJackIsConnected || jack_told >= 60) {
		return;
	}
	jack_told++;
	say("hakios: audio: %s 'jack' of object %u (%s), scope '%c%c%c%c', element %u, by pid %d: %s%u\n", how,
	    (unsigned)object, device_of(object) ? CFStringGetCStringPtr(device_of(object)->uid, kCFStringEncodingUTF8) : "-",
	    (int)(c >> 24 & 0xff), (int)(c >> 16 & 0xff), (int)(c >> 8 & 0xff), (int)(c & 0xff), (unsigned)address->mElement,
	    (int)client, v->size != 0 ? "has it, " : "has it not, ", v->size != 0 ? v->u.words[0] : 0);
}

static Boolean
has_property(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused pid_t client,
    const AudioObjectPropertyAddress *address)
{
	struct value v;

	if (address == NULL) {
		return false;
	}
	v = property(object, address, 0, NULL);
	if (v.size == 0 && !v.empty) {
		unknown(object, address);
	}
	jack_asked("has", object, address, &v, client);
	return v.size != 0 || v.empty;
}

static OSStatus
is_property_settable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, Boolean *settable)
{
	const struct device *d = device_of(object);

	if (address == NULL || settable == NULL || !has_property(driver, object, client, address)) {
		return kAudioHardwareUnknownPropertyError;
	}
	/* the rate and the formats can be "set", to the ones there are; the volume can be set */
	if (object == OBJECT_SPEAKER_VOLUME) {
		*settable = address->mSelector == kAudioLevelControlPropertyScalarValue ||
		    address->mSelector == kAudioLevelControlPropertyDecibelValue;
	} else if (object == OBJECT_CODEC_SOURCE) {
		*settable = address->mSelector == kAudioSelectorControlPropertyCurrentItem;
	} else if (object == OBJECT_CODEC_MUTE || object == OBJECT_CODEC_HP_MUTE) {
		*settable = address->mSelector == kAudioBooleanControlPropertyValue;
	} else if (object == OBJECT_CODEC_HP_VOLUME) {
		*settable = address->mSelector == kAudioLevelControlPropertyScalarValue ||
		    address->mSelector == kAudioLevelControlPropertyDecibelValue;
	} else if (object == OBJECT_CODEC_JACK) {
		*settable = false;              /* (what is in the jack is not the HAL's to say) */
	} else if (object == d->object && address->mSelector == kAudioDevicePropertyMute) {
		*settable = true;
	} else if (object == OBJECT_PLUGIN) {
		*settable = false;
	} else if (object == d->object) {
		*settable = address->mSelector == kAudioDevicePropertyNominalSampleRate;
	} else {
		*settable = address->mSelector == kAudioStreamPropertyIsActive ||
		    address->mSelector == kAudioStreamPropertyVirtualFormat || address->mSelector == kAudioStreamPropertyPhysicalFormat;
	}
	return 0;
}

static OSStatus
get_property_data_size(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 *size)
{
	if (address == NULL || size == NULL || !has_property(driver, object, client, address)) {
		return object < OBJECT_PLUGIN || object > OBJECT_LAST ? kAudioHardwareBadObjectError : kAudioHardwareUnknownPropertyError;
	}
	*size = property(object, address, qualifier_size, qualifier).size;
	return 0;
}

static OSStatus
get_property_data(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, UInt32 qualifier_size, const void *qualifier, UInt32 room, UInt32 *size,
    void *data)
{
	struct value v;

	if (address == NULL || size == NULL || data == NULL || !has_property(driver, object, client, address)) {
		return object < OBJECT_PLUGIN || object > OBJECT_LAST ? kAudioHardwareBadObjectError : kAudioHardwareUnknownPropertyError;
	}
	if (object == OBJECT_CODEC_HP_VOLUME && (address->mSelector == kAudioLevelControlPropertyConvertScalarToDecibels ||
	    address->mSelector == kAudioLevelControlPropertyConvertDecibelsToScalar)) {
		Float32 x;

		if (room < sizeof(Float32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		x = *(Float32 *)data;
		if (address->mSelector == kAudioLevelControlPropertyConvertScalarToDecibels) {
			x = x < 0 ? 0 : x > 1 ? 1 : x;
			*(Float32 *)data = HP_DB_MIN + x * (HP_DB_MAX - HP_DB_MIN);
		} else {
			x = x < HP_DB_MIN ? HP_DB_MIN : x > HP_DB_MAX ? HP_DB_MAX : x;
			*(Float32 *)data = (x - HP_DB_MIN) / (HP_DB_MAX - HP_DB_MIN);
		}
		*size = sizeof(Float32);
		return 0;
	}
	if (object == OBJECT_SPEAKER_VOLUME && (address->mSelector == kAudioLevelControlPropertyConvertScalarToDecibels ||
	    address->mSelector == kAudioLevelControlPropertyConvertDecibelsToScalar)) {
		/* what is in the buffer, converted where it is */
		if (room < sizeof(Float32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		*(Float32 *)data = address->mSelector == kAudioLevelControlPropertyConvertScalarToDecibels ?
		    scalar_to_db(*(Float32 *)data) : db_to_scalar(*(Float32 *)data);
		*size = sizeof(Float32);
		return 0;
	}
	pthread_mutex_lock(&lock);
	v = property(object, address, qualifier_size, qualifier);
	pthread_mutex_unlock(&lock);
	jack_asked("get", object, address, &v, client);
	if (v.size > room) {
		/* a list may be asked for in part; anything else must fit */
		if (address->mSelector != kAudioObjectPropertyOwnedObjects && address->mSelector != kAudioDevicePropertyStreams &&
		    address->mSelector != kAudioPlugInPropertyDeviceList) {
			return kAudioHardwareBadPropertySizeError;
		}
		v.size = room - room % sizeof(UInt32);
	}
	memcpy(data, &v.u, v.size);
	if (v.string) {
		CFRetain(v.u.string);
	}
	*size = v.size;
	return 0;
}

static OSStatus
set_property_data(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
    const AudioObjectPropertyAddress *address, __unused UInt32 qualifier_size, __unused const void *qualifier, UInt32 size,
    const void *data)
{
	Boolean settable = false;

	if (address == NULL || data == NULL || is_property_settable(driver, object, client, address, &settable) != 0) {
		return kAudioHardwareUnknownPropertyError;
	}
	if (!settable) {
		return kAudioHardwareIllegalOperationError;
	}
	if (object == OBJECT_SPEAKER_VOLUME) {
		AudioObjectPropertyAddress changed[2] = {
			{ kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, 0 },
			{ kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, 0 },
		};
		Float32 wanted;

		if (size != sizeof(Float32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		wanted = *(const Float32 *)data;
		wanted = address->mSelector == kAudioLevelControlPropertyDecibelValue ? db_to_scalar(wanted) :
		    wanted < 0 ? 0 : wanted > 1 ? 1 : wanted;
		pthread_mutex_lock(&lock);
		volume = wanted;
		volume_to_kernel();
		pthread_mutex_unlock(&lock);
		if (host != NULL) {
			host->PropertiesChanged(host, OBJECT_SPEAKER_VOLUME, 2, changed);
		}
		return 0;
	}
	if (object == OBJECT_CODEC_HP_VOLUME) {
		AudioObjectPropertyAddress changed[2] = {
			{ kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, 0 },
			{ kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, 0 },
		};
		Float32 db;

		if (size != sizeof(Float32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		db = *(const Float32 *)data;
		if (address->mSelector == kAudioLevelControlPropertyScalarValue) {
			db = HP_DB_MIN + (db < 0 ? 0 : db > 1 ? 1 : db) * (HP_DB_MAX - HP_DB_MIN);
		}
		db = db < HP_DB_MIN ? HP_DB_MIN : db > HP_DB_MAX ? HP_DB_MAX : db;
		pthread_mutex_lock(&lock);
		hp_db = db;
		hp_gain = powf(10.0f, db / 20.0f);
		pthread_mutex_unlock(&lock);
		say("hakios: audio: the headphones' volume is %.1f dB\n", db);
		if (host != NULL) {
			host->PropertiesChanged(host, OBJECT_CODEC_HP_VOLUME, 2, changed);
		}
		return 0;
	}
	if (object == OBJECT_CODEC_MUTE || object == OBJECT_CODEC_HP_MUTE || address->mSelector == kAudioDevicePropertyMute) {
		AudioObjectPropertyAddress changed = { kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, 0 };
		bool hp = object == OBJECT_CODEC_HP_MUTE || (object != OBJECT_CODEC_MUTE && address->mElement == 1);

		if (size != sizeof(UInt32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		if (hp) {
			hp_muted = *(const UInt32 *)data != 0;
		} else {
			receiver_muted = *(const UInt32 *)data != 0;
		}
		if (host != NULL) {
			host->PropertiesChanged(host, hp ? OBJECT_CODEC_HP_MUTE : OBJECT_CODEC_MUTE, 1, &changed);
		}
		return 0;
	}
	if (object == OBJECT_CODEC_SOURCE) {
		/* the one microphone there is */
		return size == sizeof(UInt32) ? (*(const UInt32 *)data == MIC_SOURCE ? 0 : kAudioHardwareIllegalOperationError) :
		       kAudioHardwareBadPropertySizeError;
	}
	if (address->mSelector == kAudioStreamPropertyIsActive) {
		if (size != sizeof(UInt32)) {
			return kAudioHardwareBadPropertySizeError;
		}
		pthread_mutex_lock(&lock);
		inactive[object] = *(const UInt32 *)data == 0;
		pthread_mutex_unlock(&lock);
		return 0;
	}
	if (address->mSelector == kAudioDevicePropertyNominalSampleRate) {
		return size == sizeof(Float64) && *(const Float64 *)data == HAKIOS_AUDIO_RATE ? 0 : kAudioDeviceUnsupportedFormatError;
	}
	/* a format: the one we have, or nothing */
	if (size != sizeof(AudioStreamBasicDescription)) {
		return kAudioHardwareBadPropertySizeError;
	} else {
		const AudioStreamBasicDescription *wanted = data, format = format_of(object);

		return wanted->mSampleRate == format.mSampleRate && wanted->mFormatID == format.mFormatID &&
		       wanted->mChannelsPerFrame == format.mChannelsPerFrame && wanted->mBitsPerChannel == format.mBitsPerChannel &&
		       (wanted->mFormatFlags & kAudioFormatFlagIsSignedInteger) ? 0 : kAudioDeviceUnsupportedFormatError;
	}
}

/*
 * The microphone (the device "Codec"): /dev/hakios-mic is open while the input runs, and the kernel
 * listens only while it is open. A read gives what has come and never waits; what it does not
 * give is silence. Said when it starts and stops, with how much came.
 */
static int mic = -1;
static UInt64 mic_frames, mic_heard, mic_short;
static int mic_peak;

static void
codec_open(void)
{
	mic = open("/dev/hakios-mic", O_RDONLY | O_NONBLOCK);
	mic_frames = mic_heard = mic_short = 0;
	mic_peak = 0;
	say("hakios: audio: the microphone is listened to (/dev/hakios-mic: %s)\n", mic < 0 ? strerror(errno) : "open");
}

static void
codec_close(void)
{
	say("hakios: audio: the microphone stops: %llu.%02llu s asked for, %llu.%02llu s of it from the kernel (peak %d of 32768), "
	    "%llu reads short\n", mic_frames / HAKIOS_AUDIO_RATE, mic_frames % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE,
	    mic_heard / HAKIOS_AUDIO_RATE, mic_heard % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE, mic_peak, mic_short);
	if (mic >= 0) {
		close(mic);
	}
	mic = -1;
}

static void
codec_read(int16_t *samples, UInt32 frames)
{
	ssize_t got = mic >= 0 ? read(mic, samples, (size_t)frames * 2) : -1;
	UInt32 have = got > 0 ? (UInt32)got / 2 : 0;

	if (have > 0 && mic_heard == 0) {
		say("hakios: audio: the microphone's first samples, %llu.%02llu s after the input started\n",
		    mic_frames / HAKIOS_AUDIO_RATE, mic_frames % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE);
	}
	for (UInt32 i = 0; i < have; i++) {
		int v = samples[i] < 0 ? -samples[i] : samples[i];

		mic_peak = v > mic_peak ? v : mic_peak;
	}
	if (have < frames) {
		memset(samples + have, 0, (size_t)(frames - have) * 2);
		mic_short += mic_heard > 0;
	}
	mic_frames += frames;
	mic_heard += have;
}

static OSStatus
start_io(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused UInt32 client)
{
	struct device *d = device_of(object);

	if (d == NULL || object != d->object) {
		return kAudioHardwareBadObjectError;
	}
	pthread_mutex_lock(&lock);
	if (d->running++ == 0) {
		d->anchor = mach_absolute_time();
		d->periods = 0;
		if (d->output != 0) {
			written = refused = 0;
			say("hakios: audio: playing (%s)\n", d->object == OBJECT_SPEAKER ? "the speaker" : "the actuator: haptics only");
		}
		if (d->object == OBJECT_CODEC) {
			codec_open();
		}
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

static OSStatus
stop_io(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused UInt32 client)
{
	struct device *d = device_of(object);

	if (d == NULL || object != d->object) {
		return kAudioHardwareBadObjectError;
	}
	pthread_mutex_lock(&lock);
	if (d->running != 0 && --d->running == 0) {
		if (d->object == OBJECT_CODEC) {
			codec_close();
		} else if (d->output != 0) {
			say("hakios: audio: stopped after %llu.%02llu s (%llu frames not taken by %s)\n", written / HAKIOS_AUDIO_RATE,
			    written % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE, refused, HAKIOS_AUDIO_DEVICE);
		}
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

/* Where the device's clock was last at a multiple of TIMESTAMP_PERIOD frames, and when. */
static OSStatus
get_zero_time_stamp(__unused AudioServerPlugInDriverRef driver, AudioObjectID object, __unused UInt32 client,
    Float64 *sample_time, UInt64 *host_time, UInt64 *seed)
{
	Float64 ticks_per_period = ticks_per_frame * TIMESTAMP_PERIOD;
	UInt64 now = mach_absolute_time();
	struct device *d = device_of(object);

	if (d == NULL) {
		return kAudioHardwareBadObjectError;
	}
	pthread_mutex_lock(&lock);
	while (now >= d->anchor + (UInt64)((Float64)(d->periods + 1) * ticks_per_period)) {
		d->periods++;
	}
	*sample_time = (Float64)d->periods * TIMESTAMP_PERIOD;
	*host_time = d->anchor + (UInt64)((Float64)d->periods * ticks_per_period);
	*seed = 1;
	pthread_mutex_unlock(&lock);
	return 0;
}

static OSStatus
will_do_io_operation(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, __unused UInt32 client,
    UInt32 operation, Boolean *will_do, Boolean *in_place)
{
	*will_do = operation == kAudioServerPlugInIOOperationReadInput || operation == kAudioServerPlugInIOOperationWriteMix;
	*in_place = true;
	return 0;
}

static OSStatus
begin_end_io_operation(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, __unused UInt32 client,
    __unused UInt32 operation, __unused UInt32 frames, __unused const AudioServerPlugInIOCycleInfo *cycle)
{
	return 0;
}

/*
 * What Darwin plays on the actuator -- the haptics: the system's feedbacks and the ringer's vibration,
 * CoreHaptics' patterns, UIKit's feedbacks, as waveforms of one channel -- goes to the kernel's motor
 * driver (/dev/hakios-haptic, drivers/haptic/hakios.haptic.c, haptic=5), which plays Android's own
 * waveforms on the phone's motor by it. (Darwin plays on this device at all only because the device
 * tree says the phone's haptics are "closed-loop": see mkidentity.py.) Said the first times, with
 * how loud.
 */
static int haptic = -1;          /* the motor driver; -2: not there (the kernel runs without haptic=5) */
static unsigned haptic_said;

static void
actuator_write(const int16_t *samples, UInt32 frames)
{
	int peak = 0;

	for (UInt32 i = 0; i < frames; i++) {
		int v = samples[i] < 0 ? -samples[i] : samples[i];

		peak = v > peak ? v : peak;
	}
	if (haptic == -1) {
		haptic = open("/dev/hakios-haptic", O_WRONLY | O_NONBLOCK);
		haptic = haptic >= 0 ? haptic : -2;
	}
	if (haptic >= 0) {
		(void)write(haptic, samples, (size_t)frames * 2);
	}
	if (peak > 0 && haptic_said < 12) {
		haptic_said++;
		say("hakios: audio: the actuator plays: %u frames, peak %d of 32768%s\n", (unsigned)frames, peak,
		    haptic >= 0 ? "" : " (no /dev/hakios-haptic: not felt)");
	}
}

/*
 * b1v181: when the codec's output is heard (the receiver or the headphones: a call), the speaker device's silence is not
 * written: both go to the one sink, and its frames between the call's made the voice choppy (twice the frames it plays)
 */
static UInt64 codec_heard_at;           /* mach_absolute_time() of the codec output's last write to the sink */

/* b1v189: the codec device doing I/O (lock not needed: a word read) */
static bool
codec_running(void)
{
	for (size_t i = 0; i < DEVICES; i++) {
		if (devices[i].object == OBJECT_CODEC) {
			return devices[i].running != 0;
		}
	}
	return false;
}

static bool
silent(const SInt16 *buffer, UInt32 samples)
{
	for (UInt32 i = 0; i < samples; i++) {
		if (buffer[i] != 0) {
			return false;
		}
	}
	return true;
}

/* The receiver: the codec output's channel 3, as both channels of the sink (b1v146) */
static void
receiver_write(const void *buffer, UInt32 frames)
{
	const SInt16 *in = buffer;
	SInt16 out[2 * 512];
	UInt32 ch = device_of(OBJECT_CODEC)->output_channels;   /* b1v192: 2 with the headphones in, 4 without */

	if ((receiver_muted && hp_muted) || sink < 0) {
		return;
	}
	codec_heard_at = mach_absolute_time();
	while (frames > 0) {
		UInt32 n = frames < 512 ? frames : 512;

		for (UInt32 i = 0; i < n; i++) {
			/* b1v164: channels 1-2 the wired headphones' L/R, 3 the receiver: what is not muted, summed */
			int r = receiver_muted || ch < 3 ? 0 : in[ch * i + 2];
			int l = r + (hp_muted ? 0 : (int)lrintf(in[ch * i] * hp_gain));
			int rr = r + (hp_muted ? 0 : (int)lrintf(in[ch * i + 1] * hp_gain));

			out[2 * i] = (SInt16)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
			out[2 * i + 1] = (SInt16)(rr > 32767 ? 32767 : rr < -32768 ? -32768 : rr);
		}
		(void)write(sink, out, (size_t)n * HAKIOS_AUDIO_FRAME);
		in += ch * n;
		frames -= n;
	}
}

static OSStatus
do_io_operation(__unused AudioServerPlugInDriverRef driver, __unused AudioObjectID object, AudioObjectID stream,
    __unused UInt32 client, UInt32 operation, UInt32 frames, __unused const AudioServerPlugInIOCycleInfo *cycle, void *buffer,
    __unused void *secondary)
{
	const struct device *d = device_of(stream);

	if (d == NULL) {
		return kAudioHardwareBadObjectError;
	}
	if (operation == kAudioServerPlugInIOOperationReadInput && stream == OBJECT_CODEC_INPUT) {
		codec_read(buffer, frames);
		/* b1v181: a VoLTE call's uplink, when the audio server does not give it to the Baseband Voice device */
		voice_uplink(VOICE_CODEC, buffer, frames, 1);
	} else if (operation == kAudioServerPlugInIOOperationReadInput && stream == OBJECT_BASEBAND_INPUT) {
		/* b1v181: a VoLTE call's downlink (the far end's voice), or silence */
		memset(buffer, 0, (size_t)frames * 2);
		voice_downlink(VOICE_BASEBAND, buffer, frames, 1, 1, false);
	} else if (operation == kAudioServerPlugInIOOperationReadInput) {
		/* the speaker's and Hawking's inputs: silence */
		memset(buffer, 0, (size_t)frames * 2 * d->input_channels);
	} else if (operation == kAudioServerPlugInIOOperationWriteMix && stream == OBJECT_ACTUATOR_OUTPUT) {
		actuator_write(buffer, frames);
	} else if (operation == kAudioServerPlugInIOOperationWriteMix && stream == OBJECT_CODEC_OUTPUT) {
		/* b1v181: a VoLTE call's downlink mixed in here when the audio server does not play it (receiver channel 3,
		 * headphones 1-2, whichever is not muted) */
		UInt32 ch = d->output_channels;

		voice_played(VOICE_CODEC, buffer, frames, ch);
		voice_downlink(VOICE_CODEC, buffer, frames, ch, (receiver_muted || ch < 3 ? 0u : 4u) | (hp_muted ? 0u : 3u), true);
		receiver_write(buffer, frames);
	} else if (operation == kAudioServerPlugInIOOperationWriteMix && stream == OBJECT_BASEBAND_OUTPUT) {
		/* the call's uplink: to the modem (b1v181: a VoLTE call's, encoded) */
		voice_uplink(VOICE_BASEBAND, buffer, frames, 1);
	} else if (operation == kAudioServerPlugInIOOperationWriteMix && stream == d->output) {
		if (stream != OBJECT_ACTUATOR_OUTPUT) {
			voice_played(VOICE_SPEAKER, buffer, frames, d->output_channels);
			voice_downlink(VOICE_SPEAKER, buffer, frames, d->output_channels, (1u << d->output_channels) - 1, true);
			/*
			 * (the codec's output is what plays now.) b1v189: with the wired headphones a route of their own (the
			 * codec's channels 1-2) the speaker device runs as well -- its "Wired Headphones Reference" port -- and
			 * what it wrote went into the one sink between the codec's writes: "âm thanh tai nghe bị ngắt quãng".
			 * While the codec does I/O with the headphones its route, the speaker's writes are dropped, silent or
			 * not: v189x dropped them only once the codec had written sound, and the speaker's first cycles of a
			 * start still went in ("tạch phát khi mới mở nhạc").
			 */
			UInt64 now = mach_absolute_time();
			Float64 window = ticks_per_frame * HAKIOS_AUDIO_RATE / 20;

			if (stream == OBJECT_SPEAKER_OUTPUT && ((!hp_muted && route_known && route.jack != 0 && codec_running()) ||
			    (codec_heard_at != 0 && (Float64)(now - codec_heard_at) < window &&
			    silent(buffer, frames * d->output_channels)))) {
				written += frames;
				return 0;
			}
		}
		/* the kernel takes it all or leaves it: this thread must not wait */
		if (sink < 0 || write(sink, buffer, (size_t)frames * HAKIOS_AUDIO_FRAME) < 0) {
			refused += frames;
		}
		written += frames;
	}
	return 0;
}

static AudioServerPlugInDriverInterface interface = {
	NULL, query_interface, add_ref, release, initialize, create_device, destroy_device, device_client, device_client,
	perform_configuration_change, configuration_change, has_property, is_property_settable, get_property_data_size,
	get_property_data, set_property_data, start_io, stop_io, get_zero_time_stamp, will_do_io_operation,
	begin_end_io_operation, do_io_operation, begin_end_io_operation,
};
static AudioServerPlugInDriverInterface *driver = &interface;

/* The factory named in the bundle's Info.plist. */
void *
HakiosAudio_Create(__unused CFAllocatorRef allocator, CFUUIDRef type)
{
	return CFEqual(type, kAudioServerPlugInTypeUUID) ? &driver : NULL;
}
