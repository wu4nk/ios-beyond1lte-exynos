/*
 * hakios-ccd: CoreTelephony's server, in place of CommCenter (which needs Apple's own baseband and does not run here).
 *
 * Every CoreTelephony client (SpringBoard, Preferences, the Phone app, Control Center ...) talks NSXPC to the Mach
 * service com.apple.commcenter.coretelephony.xpc with the protocol CTXPCServiceInterface, which is only the sum of
 * the protocols it adopts (CTXPCServiceBaseInterface, ...RegistrationInterface, ...SubscriberInterface and some
 * forty more: iOS 16.5, 20F66). Here that protocol is taken from CoreTelephony itself at run time, and every one of
 * its methods is answered through -forwardInvocation:: the reply block (the method's last argument) is called with
 * the kernel's modem state where the method is one of those known below, and with nils and zeros otherwise. Each
 * method's first call is said in the log, so the next ones to answer can be found.
 *
 * The state is the kernel's (drivers/modem/hakios.shannon.c): sysctl kern.hakios.cellular_* for the first SIM,
 * kern.hakios.cellular2_* for the second, kern.hakios.cellular_sims, kern.hakios.cellular_imei. The IMEI is never
 * written to the log.
 *
 * A guard: SpringBoard (libhakios.sb.dylib) counts its starts in /var/tmp/hakios-sb.starts and clears the count once
 * it has run a minute. Three or more starts without that minute and connections are refused here, so a reply that
 * makes a client crash cannot keep the phone from coming up: CoreTelephony is then as absent as it was before.
 */
#import <Foundation/Foundation.h>
#import <CallKit/CallKit.h>
#include <dlfcn.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
/* libxpc, which the iOS SDK has no header for: its objects as plain pointers here (released by hand) */
typedef void *xpc_object_t;
typedef xpc_object_t xpc_connection_t;
struct _xpc_type_s;
extern int proc_name(int pid, void *buffer, uint32_t buffersize);
extern const struct _xpc_type_s _xpc_type_connection, _xpc_type_dictionary;
#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1 << 0)
extern xpc_connection_t xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags);
extern void xpc_connection_set_event_handler(xpc_connection_t connection, void (^handler)(xpc_object_t object));
extern void xpc_connection_resume(xpc_connection_t connection);
extern const struct _xpc_type_s *xpc_get_type(xpc_object_t object);
extern pid_t xpc_connection_get_pid(xpc_connection_t connection);
extern char *xpc_copy_description(xpc_object_t object);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t original);
extern void xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message);
extern xpc_object_t xpc_retain(xpc_object_t object);
extern const char *xpc_dictionary_get_string(xpc_object_t dictionary, const char *key);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t dictionary, const char *key);
extern void xpc_dictionary_set_string(xpc_object_t dictionary, const char *key, const char *value);
extern void xpc_dictionary_set_int64(xpc_object_t dictionary, const char *key, int64_t value);
extern void xpc_dictionary_set_bool(xpc_object_t dictionary, const char *key, bool value);
extern void xpc_dictionary_set_value(xpc_object_t dictionary, const char *key, xpc_object_t value);
extern xpc_object_t xpc_dictionary_create(const char *const *keys, const xpc_object_t *values, size_t count);
extern xpc_object_t xpc_array_create(const xpc_object_t *objects, size_t count);
extern void xpc_array_append_value(xpc_object_t array, xpc_object_t value);
extern bool xpc_dictionary_apply(xpc_object_t dictionary, bool (^applier)(const char *key, xpc_object_t value));
extern const struct _xpc_type_s _xpc_type_string;
#define XPC_TYPE_STRING (&_xpc_type_string)
extern const struct _xpc_type_s _xpc_type_bool;
#define XPC_TYPE_BOOL (&_xpc_type_bool)
extern bool xpc_bool_get_value(xpc_object_t value);
extern const struct _xpc_type_s _xpc_type_int64;
#define XPC_TYPE_INT64 (&_xpc_type_int64)
extern int64_t xpc_int64_get_value(xpc_object_t value);
extern const char *xpc_string_get_string_ptr(xpc_object_t string);
extern const void *xpc_dictionary_get_data(xpc_object_t dictionary, const char *key, size_t *length);
extern void xpc_release(xpc_object_t object);
extern int64_t xpc_dictionary_get_int64(xpc_object_t dictionary, const char *key);
extern void xpc_dictionary_set_data(xpc_object_t dictionary, const char *key, const void *bytes, size_t length);
extern xpc_object_t xpc_int64_create(int64_t value);
#include <objc/message.h>
#include <os/log.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/time.h>

extern const char *_protocol_getMethodTypeEncoding(Protocol *p, SEL sel, BOOL isRequiredMethod, BOOL isInstanceMethod);

/* CoreTelephony's own classes (not in the SDK's headers), as far as they are called here */
@interface NSObject (HKCoreTelephony)
- (id)initWithUUID:(NSUUID *)uuid andSlot:(long)slot;
- (id)initWithUUID:(NSUUID *)uuid andAccountID:(NSString *)account andSlot:(long)slot;
- (id)initWithDescriptors:(NSArray *)descriptors;
- (id)initWithId:(NSString *)unique_id andText:(NSString *)text andDidSetup:(BOOL)did_setup;
+ (id)telephonyDescriptorWithInstance:(NSNumber *)instance;
- (long)slotID;
- (NSNumber *)instance;
@end

#define SERVICE         "com.apple.commcenter.coretelephony.xpc"
#define SB_STARTS       "/var/tmp/hakios-sb.starts"

static void
say(NSString *format, ...)
{
	va_list ap;

	va_start(ap, format);
	NSString *line = [[NSString alloc] initWithFormat:format arguments:ap];
	va_end(ap);
	fprintf(stderr, "hakios-ccd: %s\n", line.UTF8String);
	/* and into iOS's own log, which reaches the flash (stderr goes nowhere: b1v128 could not say what Control Center asked) */
	os_log(OS_LOG_DEFAULT, "hakios-ccd: %{public}s", line.UTF8String);
}

static int
kint(const char *name)
{
	int value = 0;
	size_t size = sizeof(value);

	if (sysctlbyname(name, &value, &size, NULL, 0) != 0) {
		return 0;
	}
	return value;
}

static NSString *
kstring(const char *name)
{
	char value[64] = "";
	size_t size = sizeof(value) - 1;

	if (sysctlbyname(name, value, &size, NULL, 0) != 0 || value[0] == 0) {
		return nil;
	}
	return [NSString stringWithUTF8String:value];
}

/* slot 1 or 2: the kernel's names for it */
static int
cell_int(long slot, const char *field)
{
	char name[64];

	snprintf(name, sizeof(name), "kern.hakios.cellular%s_%s", slot == 2 ? "2" : "", field);
	return kint(name);
}

static NSString *
cell_string(long slot, const char *field)
{
	char name[64];

	snprintf(name, sizeof(name), "kern.hakios.cellular%s_%s", slot == 2 ? "2" : "", field);
	return kstring(name);
}

static BOOL
slot_present(long slot)
{
	int sim = cell_int(slot, "sim");

	if (slot == 2 && kint("kern.hakios.cellular_sims") < 2) {
		return NO;
	}
	/* IPC_SEC_PIN_STATUS: 0x80 no card; -1 not said yet: present when registered */
	return cell_int(slot, "registered") > 0 || (sim >= 0 && sim != 0x80);
}

/* the IMEI: 15 digits that pass Luhn's check, out of what the modem gave (IPC_MISC_ME_SN, 17 digits here) */
static NSString *
imei_of(long slot)
{
	NSString *all = kstring(slot == 2 ? "kern.hakios.cellular_imei2" : "kern.hakios.cellular_imei");

	if (all.length < 15) {
		return all;
	}
	for (NSUInteger at = 0; at + 15 <= all.length; at++) {
		NSString *s = [all substringWithRange:NSMakeRange(at, 15)];
		int sum = 0;

		for (int k = 0; k < 15; k++) {
			int d = [s characterAtIndex:14 - k] - '0';

			if (k & 1) {
				d *= 2;
				if (d > 9) {
					d -= 9;
				}
			}
			sum += d;
		}
		if (sum % 10 == 0) {
			return s;
		}
	}
	return [all substringToIndex:15];
}

static NSUUID *
slot_uuid(long slot)
{
	return [[NSUUID alloc] initWithUUIDString:slot == 2 ? @"5A4B4F53-0002-4000-8000-484B494F5332" : @"5A4B4F53-0001-4000-8000-484B494F5331"];
}

static id
make(NSString *class_name)
{
	Class cls = NSClassFromString(class_name);

	return cls ? [cls alloc] : nil;
}

static id
slot_context(long slot)
{
	id context = [make(@"CTXPCServiceSubscriptionContext") initWithUUID:slot_uuid(slot) andSlot:slot];

	[context setValue:slot == 2 ? @"Secondary" : @"Primary" forKey:@"label"];
	[context setValue:slot_uuid(slot).UUIDString forKey:@"labelID"];
	[context setValue:@(slot == 1) forKey:@"userDataPreferred"];
	[context setValue:@(slot == 1) forKey:@"userDefaultVoice"];
	[context setValue:@(slot_present(slot)) forKey:@"isSimPresent"];
	[context setValue:@(slot_present(slot)) forKey:@"isSimGood"];
	return context;
}

static NSArray *
contexts(void)
{
	NSMutableArray *all = [NSMutableArray array];

	/* every slot the phone has, from the start (b1v100 gave none: asked before the modem had read the SIMs, never told) */
	for (long slot = 1; slot <= (kint("kern.hakios.cellular_sims") >= 2 ? 2 : 1); slot++) {
		[all addObject:slot_context(slot)];
	}
	return all;
}

/* the slot an argument names: a subscription context (slotID), a service descriptor (instance) */
static long
slot_of(id argument)
{
	if ([argument respondsToSelector:@selector(slotID)]) {
		long slot = [[argument valueForKey:@"slotID"] longValue];

		return slot == 2 ? 2 : 1;
	}
	if ([argument respondsToSelector:@selector(instance)]) {
		return [[argument valueForKey:@"instance"] longValue] == 2 ? 2 : 1;
	}
	return 1;
}

static NSString *
registration(long slot)
{
	return cell_int(slot, "registered") > 0 ? @"kCTRegistrationStatusRegisteredHome" : @"kCTRegistrationStatusNotRegistered";
}

static NSString *
sim_status(long slot)
{
	int sim = cell_int(slot, "sim");

	if (slot == 2 && kint("kern.hakios.cellular_sims") < 2) {
		return @"kCTSIMSupportSIMStatusNotInserted";
	}
	if (sim == 0x80) {
		return @"kCTSIMSupportSIMStatusNotInserted";
	}
	if (cell_int(slot, "registered") > 0 || sim == 0 || sim == 0x82 || sim == 0x83) {
		return @"kCTSIMSupportSIMStatusReady";
	}
	return @"kCTSIMSupportSIMStatusNotReady";
}

static NSString *
radio_technology(long slot)
{
	switch (cell_int(slot, "radio")) {
	case 8: return @"CTRadioAccessTechnologyLTE";
	case 5: return @"CTRadioAccessTechnologyWCDMA";
	case 4: return @"CTRadioAccessTechnologyEdge";
	default: return nil;
	}
}

static NSString *
plmn_part(long slot, BOOL mnc)
{
	NSString *plmn = cell_string(slot, "plmn");

	if (plmn.length < 5) {
		return nil;
	}
	return mnc ? [plmn substringFromIndex:3] : [plmn substringToIndex:3];
}

/*
 * The answers known: the values the reply block is called with, the NSError last left nil. The arguments before the
 * reply block are given (the context or descriptor, mostly).
 */
static NSArray *
answer(NSString *name, NSArray *arguments)
{
	id first = arguments.count ? arguments[0] : nil;
	long slot = slot_of(first);
	NSNull *none = [NSNull null];

	if ([name isEqualToString:@"getSubscriptionInfo:"]) {
		id info = [make(@"CTXPCServiceSubscriptionInfo") init];
		NSArray *all = contexts();

		[info setValue:all forKey:@"subscriptions"];
		[info setValue:all forKey:@"subscriptionsInUse"];
		[info setValue:all forKey:@"subscriptionsValid"];
		return @[ info ?: none ];
	}
	if ([name isEqualToString:@"getActiveContexts:"]) {
		id active = [make(@"CTXPCContexts") init];

		/* CTXPCContextInfo, not the subscription contexts: SpringBoard's decoder allows only it here, and dropped the whole
		 * reply (b1v127: "value for key 'NS.objects' was of unexpected class 'CTXPCServiceSubscriptionContext'") */
		NSMutableArray *infos = [NSMutableArray array];

		for (long slot = 1; slot <= (kint("kern.hakios.cellular_sims") >= 2 ? 2 : 1); slot++) {
			id ci = [make(@"CTXPCContextInfo") initWithUUID:slot_uuid(slot) andAccountID:slot_uuid(slot).UUIDString andSlot:slot];

			[ci setValue:slot == 2 ? @"Secondary" : @"Primary" forKey:@"label"];
			[ci setValue:slot_uuid(slot).UUIDString forKey:@"labelID"];
			[ci setValue:@"" forKey:@"phoneNumber"];
			if (ci) {
				[infos addObject:ci];
			}
		}
		[active setValue:infos forKey:@"subscriptions"];
		[active setValue:slot_uuid(1) forKey:@"dataPreferred"];
		[active setValue:slot_uuid(1) forKey:@"voicePreferred"];
		return @[ active ?: none ];
	}
	if ([name isEqualToString:@"getDualSimCapability:"]) {
		return @[ @(kint("kern.hakios.cellular_sims") >= 2 ? 1 : 0) ];
	}
	if ([name isEqualToString:@"getDescriptorsForDomain:completion:"]) {
		NSMutableArray *descriptors = [NSMutableArray array];

		for (long s = 1; s <= (kint("kern.hakios.cellular_sims") >= 2 ? 2 : 1); s++) {
			{
				id d = [NSClassFromString(@"CTServiceDescriptor") telephonyDescriptorWithInstance:@(s)];

				if (d) {
					[descriptors addObject:d];
				}
			}
		}
		return @[ [make(@"CTServiceDescriptorContainer") initWithDescriptors:descriptors] ?: none ];
	}
	if ([name isEqualToString:@"copyMobileEquipmentInfo:"]) {
		id list = [make(@"CTMobileEquipmentInfoList") init];
		NSMutableArray *infos = [NSMutableArray array];
		NSString *number = nil;

		for (long s = 1; s <= (kint("kern.hakios.cellular_sims") >= 2 ? 2 : 1); s++) {
			id info = [make(@"CTMobileEquipmentInfo") init];

			[info setValue:@(s) forKey:@"slotId"];
			number = imei_of(s);
			if (number) {
				[info setValue:number forKey:@"IMEI"];
				[info setValue:number forKey:@"currentMobileId"];
			}
			if (info) {
				[infos addObject:info];
			}
		}
		[list setValue:infos forKey:@"meInfoList"];
		return @[ list ?: none ];
	}
	if ([name hasPrefix:@"copyOperatorName:"] || [name hasPrefix:@"copyLocalizedOperatorName:"] ||
	    [name hasPrefix:@"copyAbbreviatedOperatorName:"]) {
		return @[ cell_string(slot, "operator") ?: none ];
	}
	if ([name isEqualToString:@"getUserDefaultVoiceSubscriptionContext:"] ||
	    [name isEqualToString:@"getPreferredDataSubscriptionContext:"] ||
	    [name isEqualToString:@"getCurrentDataSubscriptionContext:"]) {
		return @[ slot_context(1) ];
	}
	/* the SIMs' labels, as Control Center and Settings show them by the bars */
	if ([name hasPrefix:@"getSimLabel:"]) {
		id label = [make(@"CTSimLabel") initWithId:slot_uuid(slot).UUIDString andText:slot == 2 ? @"Secondary" : @"Primary"
		    andDidSetup:YES];

		return @[ label ?: none ];
	}
	if ([name hasPrefix:@"getShortLabel:"]) {
		return @[ slot == 2 ? @"S" : @"P" ];
	}
	/* Settings > General > About's "Network Provider": the carrier bundle's name and version */
	if ([name hasPrefix:@"copyBundleVersion:"]) {
		return @[ @"50.0" ];
	}
	if ([name hasPrefix:@"copyCarrierBundleValue"] && arguments.count >= 2) {
		id key = arguments[1];
		NSString *leaf = [key isKindOfClass:[NSArray class]] ? [key lastObject] : key;
		static NSMutableSet *said;

		if (said == nil) {
			said = [NSMutableSet set];
		}
		if ([leaf isKindOfClass:[NSString class]] && ![said containsObject:leaf] && said.count < 80) {
			[said addObject:leaf];
			say(@"carrier bundle key %@ asked", [key isKindOfClass:[NSArray class]] ? [key componentsJoinedByString:@"/"] : key);
		}
		if ([leaf isKindOfClass:[NSString class]]) {
			NSString *op = cell_string(slot, "operator");

			if ([leaf isEqualToString:@"CFBundleShortVersionString"] || [leaf isEqualToString:@"CFBundleVersion"] ||
			    [leaf isEqualToString:@"CarrierBundleVersion"]) {
				return @[ @"50.0", none ];
			}
			if (op && ([leaf isEqualToString:@"CarrierName"] || [leaf isEqualToString:@"CFBundleDisplayName"] ||
			    [leaf isEqualToString:@"CFBundleName"] || [leaf isEqualToString:@"OperatorName"])) {
				return @[ op, none ];
			}
		}
		if ([name containsString:@"WithDefault:"] && arguments.count >= 3) {
			/* (key, default, bundle type): the default back */
		}
	}
	if ([name hasPrefix:@"copyBundleIdentifier:"]) {
		return @[ [NSString stringWithFormat:@"com.apple.%@", cell_string(slot, "operator") ?: @"Unknown"] ];
	}
	if ([name hasPrefix:@"getCallCapabilities:"]) {
		id caps = [make(@"CTCallCapabilities") init];

		[caps setValue:@(cell_int(slot, "registered") > 0) forKey:@"isCSCallingAvailable"];
		return @[ caps ?: none ];
	}
	if ([name hasPrefix:@"getSIMStatus:"]) {
		return @[ sim_status(slot) ];
	}
	if ([name hasPrefix:@"copyMobileCountryCode:"] || [name hasPrefix:@"copyLastKnownMobileCountryCode:"] ||
	    [name hasPrefix:@"copyMobileSubscriberCountryCode:"] || [name hasPrefix:@"copyLastKnownMobileSubscriberCountryCode:"]) {
		return @[ plmn_part(slot, NO) ?: none ];
	}
	if ([name hasPrefix:@"copyMobileNetworkCode:"] || [name hasPrefix:@"copyMobileSubscriberNetworkCode:"]) {
		return @[ plmn_part(slot, YES) ?: none ];
	}
	if ([name hasPrefix:@"copyServingPlmn:"]) {
		return @[ cell_string(slot, "plmn") ?: none ];
	}
	if ([name hasPrefix:@"copyRegistrationStatus:"]) {
		return @[ registration(slot) ];
	}
	if ([name hasPrefix:@"copyRegistrationDisplayStatus:"]) {
		id status = [make(@"CTRegistrationDisplayStatus") init];

		[status setValue:registration(slot) forKey:@"registrationDisplayStatus"];
		[status setValue:@YES forKey:@"isInHomeCountry"];
		return @[ status ?: none ];
	}
	if ([name hasPrefix:@"copyIsInHomeCountry:"]) {
		return @[ @YES ];
	}
	if ([name hasPrefix:@"getSmsReadyState:"]) {
		return @[ @YES ];
	}
	if ([name hasPrefix:@"getSmscAddress:"]) {
		return @[ @"+84980200030" ];
	}
	if ([name hasPrefix:@"copyRadioAccessTechnology:"] || [name hasPrefix:@"getCurrentRat:"]) {
		return @[ radio_technology(slot) ?: none ];
	}
	/* Settings' Cellular page: the data state of each SIM (no data path yet: attached, not connected) */
	if ([name hasPrefix:@"getDataStatus:"]) {
		id status = [make(@"CTDataStatus") init];
		BOOL registered = cell_int(slot, "registered") > 0;

		[status setValue:@(registered) forKey:@"attached"];
		[status setValue:@(slot == 1) forKey:@"dataSim"];
		[status setValue:@(registered) forKey:@"cellularDataPossible"];
		[status setValue:@YES forKey:@"inHomeCountry"];
		[status setValue:@NO forKey:@"roamAllowed"];
		return @[ status ?: none ];
	}
	if ([name hasPrefix:@"getConnectionState:"]) {
		id status = [make(@"CTDataConnectionStatus") init];

		[status setValue:@0 forKey:@"state"];
		[status setValue:@"v-internet" forKey:@"apnName"];
		return @[ status ?: none ];
	}
	if ([name isEqualToString:@"getCurrentDataServiceDescriptor:"]) {
		return @[ [NSClassFromString(@"CTServiceDescriptor") telephonyDescriptorWithInstance:@1] ?: none ];
	}
	if ([name hasPrefix:@"getPhoneNumberWithCompletion:"]) {
		/* the SIM's own number is not read from it: Settings shows it empty, to be typed in */
		id info = [make(@"CTPhoneNumberInfo") init];

		/*
		 * Every string empty, never nil: locationd (its GNSS code, "#ctcl,#sub,queryPhoneNumberInfoContext") takes the
		 * number as a C string at once, and with nil there it died 2 to 20 log lines after asking -- every 3 to 4 s, 20 times
		 * in two minutes, from b1v123 (when this began to answer) to b1v126; sharingd, chronod, sosd and contextstored
		 * lost their location connection at each death.
		 */
		[info setValue:@"" forKey:@"number"];
		[info setValue:@"" forKey:@"displayPhoneNumber"];
		[info setValue:@"" forKey:@"label"];
		[info setValue:@NO forKey:@"isPresent"];
		[info setValue:@YES forKey:@"isEditable"];
		[info setValue:@YES forKey:@"isRead"];
		return @[ info ?: none ];
	}
	if ([name hasPrefix:@"copyMobileSubscriberIsoCountryCode:"]) {
		return @[ slot_present(slot) ? @"vn" : none ];
	}
	if ([name hasPrefix:@"smartDataMode:"]) {
		return @[ @NO ];
	}
	if ([name hasPrefix:@"isNetworkReselectionNeeded:"] || [name hasPrefix:@"isUnconditionalCallForwardingActive:"] ||
	    [name hasPrefix:@"shouldShowUserWarningWhenDialingCallOnContext:"]) {
		return @[ @NO ];
	}
	if ([name hasPrefix:@"getSignalStrengthInfo:"] || [name hasPrefix:@"getPublicSignalStrength:"]) {
		id info = [make(@"CTSignalStrengthInfo") init];
		int bars = cell_int(slot, "bars");

		[info setValue:@(bars) forKey:@"bars"];
		[info setValue:@(bars) forKey:@"displayBars"];
		[info setValue:@4 forKey:@"maxDisplayBars"];
		return @[ info ?: none ];
	}
	return nil;
}

/* ---- the protocol, as CoreTelephony has it ---------------------------------------------------------------------- */

@interface HKMethod : NSObject
@property (nonatomic) const char *types, *extended;
@end
@implementation HKMethod
@end

static NSMutableDictionary<NSString *, HKMethod *> *methods;

static void
collect(Protocol *protocol)
{
	if (protocol == NULL || protocol == @protocol(NSObject)) {
		return;
	}
	for (int required = 1; required >= 0; required--) {
		unsigned int n = 0;
		struct objc_method_description *list = protocol_copyMethodDescriptionList(protocol, required, YES, &n);

		for (unsigned int k = 0; k < n; k++) {
			NSString *name = NSStringFromSelector(list[k].name);

			if (methods[name] == nil) {
				HKMethod *m = [HKMethod new];

				m.types = list[k].types;
				m.extended = _protocol_getMethodTypeEncoding(protocol, list[k].name, required, YES);
				methods[name] = m;
			}
		}
		free(list);
	}
	unsigned int n = 0;
	Protocol *__unsafe_unretained *adopted = protocol_copyProtocolList(protocol, &n);

	for (unsigned int k = 0; k < n; k++) {
		collect(adopted[k]);
	}
	free(adopted);
}

/* a block's signature, from its descriptor (BLOCK_HAS_SIGNATURE), or NULL */
static const char *
block_types(id block)
{
	struct layout {
		void *isa;
		int flags, reserved;
		void *invoke;
		struct {
			unsigned long reserved, size;
			void *rest[];
		} *descriptor;
	} *b = (__bridge void *)block;

	if (b == NULL || !(b->flags & (1 << 30)) || b->descriptor == NULL) {
		return NULL;
	}
	return (const char *)b->descriptor->rest[(b->flags & (1 << 25)) ? 2 : 0];
}

/* "@?<v@?@\"CTX\"@\"NSError\">" of the extended types, the last argument's, as "v@?@@" */
static NSString *
reply_types(const char *extended)
{
	const char *open = extended ? strrchr(extended, '<') : NULL;
	NSMutableString *out = [NSMutableString string];

	if (open == NULL) {
		return nil;
	}
	for (const char *p = open + 1; *p && *p != '>'; p++) {
		if (*p == '"') {
			p = strchr(p + 1, '"');
			if (p == NULL) {
				return nil;
			}
			continue;
		}
		[out appendFormat:@"%c", *p];
	}
	return out;
}

/* what is told to the clients (their exported CoreTelephonyClientDelegateProxyInterface) when the modem's state changes */
@protocol HKClientNotifications
- (void)subscriptionInfoDidChange;
- (void)activeSubscriptionsDidChange;
- (void)simStatusDidChange:(id)context status:(NSString *)status;
- (void)operatorNameChanged:(id)context name:(NSString *)name;
- (void)displayStatusChanged:(id)context status:(id)status;
- (void)signalStrengthChanged:(id)context info:(id)info;
/* CoreTelephonyClientSMSDelegateInternal: what Messages (imagent) waits on */
- (void)postSMSMessageSent:(id)context success:(BOOL)success messageID:(long long)mid err1:(long long)e1 err2:(long long)e2;
- (void)smsMessageReceived:(id)context msgID:(long long)mid;
- (void)smsReadyStateChanged:(id)context info:(BOOL)ready;
@end


static NSMutableArray<NSXPCConnection *> *clients;

static void
tell_sms(long slot, long long mid, int what)  /* 1 sent, 0 not sent, 2 received */
{
	NSArray *all;

	@synchronized (clients) {
		all = [clients copy];
	}
	for (NSXPCConnection *c in all) {
		id<HKClientNotifications> proxy = [c remoteObjectProxyWithErrorHandler:^(NSError *error) {
		}];
		id context = slot_context(slot);

		if (what == 2) {
			[proxy smsMessageReceived:context msgID:mid];
		} else {
			[proxy postSMSMessageSent:context success:what == 1 messageID:mid err1:what == 1 ? 0 : 1 err2:0];
		}
	}
	say(@"SMS: message %lld %s, %lu NSXPC client(s) told", mid, what == 2 ? "received" : what == 1 ? "sent" : "not sent",
	    (unsigned long)all.count);
}

static NSString *
state_of(long slot)
{
	return [NSString stringWithFormat:@"%@ %d %d %@", sim_status(slot), cell_int(slot, "registered"), cell_int(slot, "bars"),
	    cell_string(slot, "operator") ?: @""];
}

static void
tell_clients(BOOL subscriptions, long slot)
{
	NSArray *all;

	@synchronized (clients) {
		all = [clients copy];
	}
	for (NSXPCConnection *c in all) {
		id<HKClientNotifications> proxy = [c remoteObjectProxyWithErrorHandler:^(NSError *error) {
		}];
		id context = slot_context(slot);

		if (subscriptions) {
			[proxy subscriptionInfoDidChange];
			[proxy activeSubscriptionsDidChange];
		}
		[proxy simStatusDidChange:context status:sim_status(slot)];
		NSString *operator_name = cell_string(slot, "operator");
		if (operator_name) {
			[proxy operatorNameChanged:context name:operator_name];
		}
		NSArray *status = answer(@"copyRegistrationDisplayStatus:completion:", @[ context ]);
		[proxy displayStatusChanged:context status:status.firstObject];
		NSArray *signal = answer(@"getSignalStrengthInfo:completion:", @[ context ]);
		[proxy signalStrengthChanged:context info:signal.firstObject];
	}
}

@interface HKTelephony : NSObject <NSXPCListenerDelegate>
@end

@implementation HKTelephony

- (BOOL)respondsToSelector:(SEL)sel
{
	return methods[NSStringFromSelector(sel)] != nil || [super respondsToSelector:sel];
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
	HKMethod *m = methods[NSStringFromSelector(sel)];

	return m ? [NSMethodSignature signatureWithObjCTypes:m.types] : [super methodSignatureForSelector:sel];
}

- (void)forwardInvocation:(NSInvocation *)invocation
{
	static NSMutableSet *said;
	NSString *name = NSStringFromSelector(invocation.selector);
	HKMethod *m = methods[name];
	NSMethodSignature *signature = invocation.methodSignature;
	NSUInteger count = signature.numberOfArguments;
	NSMutableArray *arguments = [NSMutableArray array];
	__unsafe_unretained id reply = nil;

	if (m == nil) {
		[super forwardInvocation:invocation];
		return;
	}
	for (NSUInteger k = 2; k < count; k++) {
		const char *type = [signature getArgumentTypeAtIndex:k];

		if (type[0] == '@' && type[1] == '?' && k == count - 1) {
			[invocation getArgument:&reply atIndex:k];
		} else if (type[0] == '@') {
			__unsafe_unretained id value = nil;

			[invocation getArgument:&value atIndex:k];
			[arguments addObject:value ?: [NSNull null]];
		}
	}
	NSArray *values = answer(name, arguments);

	@synchronized (self) {
		if (said == nil) {
			said = [NSMutableSet set];
		}
		/* each method once; and, for Settings (what its Cellular page wants), once more from each of its starts */
		pid_t pid = [NSXPCConnection currentConnection].processIdentifier;
		char who[64] = "";
		NSString *key = name;

		if (pid > 0 && proc_name(pid, who, sizeof(who)) > 0 && strcmp(who, "Preferences") == 0) {
			key = [NSString stringWithFormat:@"%d %@", pid, name];
		}
		if (![said containsObject:key]) {
			[said addObject:key];
			say(@"%@ asked%s%s%@", name, key == name ? "" : " by ", key == name ? "" : who,
			    values ? @": answered from the modem" : @" (answered with nothing)");
		}
	}
	if (reply == nil) {
		return;
	}
	NSString *types = reply_types(m.extended);
	NSMethodSignature *block_signature = types ? [NSMethodSignature signatureWithObjCTypes:types.UTF8String] : nil;

	if (block_signature == nil) {
		/*
		 * The protocol did not say the reply's types: the block's own signature (its descriptor's, which NSXPC's reply
		 * proxies carry). Never leave a reply uncalled: a client waiting on a synchronous proxy waits for ever --
		 * the screen frozen, if it is SpringBoard's main thread (Control Center's connectivity module, b1v126).
		 */
		const char *own = block_types(reply);

		block_signature = own ? [NSMethodSignature signatureWithObjCTypes:own] : nil;
		say(@"%@: no reply types in the protocol; the block's own: %s", name, own ? own : "none");
	}
	if (block_signature == nil) {
		return;
	}
	NSInvocation *call = [NSInvocation invocationWithMethodSignature:block_signature];
	NSUInteger value_at = 0;

	call.target = reply;
	for (NSUInteger k = 1; k < block_signature.numberOfArguments; k++) {
		const char *type = [block_signature getArgumentTypeAtIndex:k];
		id value = value_at < values.count ? values[value_at] : nil;

		value_at++;
		if (value == [NSNull null]) {
			value = nil;
		}
		if (type[0] == '@') {
			__unsafe_unretained id object = value;

			[call setArgument:&object atIndex:k];
		} else {
			long long number = [value respondsToSelector:@selector(longLongValue)] ? [value longLongValue] : 0;
			uint8_t buffer[16] = { 0 };
			NSUInteger size = 0;

			NSGetSizeAndAlignment(type, &size, NULL);
			if (size > sizeof(buffer)) {
				size = sizeof(buffer);
			}
			memcpy(buffer, &number, size < sizeof(number) ? size : sizeof(number));
			[call setArgument:buffer atIndex:k];
		}
	}
	[call invokeWithTarget:reply];
}

- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection
{
	static int refused;
	FILE *f = fopen(SB_STARTS, "r");
	int starts = 0;

	if (f) {
		if (fscanf(f, "%d", &starts) != 1) {
			starts = 0;
		}
		fclose(f);
	}
	if (starts >= 3) {
		if (refused++ < 3) {
			say(@"SpringBoard has started %d times without a minute's run: connections refused (pid %d)", starts,
			    connection.processIdentifier);
		}
		return NO;
	}
	Protocol *service = objc_getProtocol("CTXPCServiceInterface");

	connection.exportedInterface = [NSXPCInterface interfaceWithProtocol:service];
	connection.exportedObject = self;
	Protocol *client = objc_getProtocol("CoreTelephonyClientDelegateProxyInterface");
	if (client) {
		connection.remoteObjectInterface = [NSXPCInterface interfaceWithProtocol:client];
	}
	__weak NSXPCConnection *weak = connection;
	connection.invalidationHandler = ^{
		@synchronized (clients) {
			if (weak) {
				[clients removeObject:weak];
			}
		}
	};
	@synchronized (clients) {
		[clients addObject:connection];
	}
	[connection resume];
	return YES;
}

@end

/*
 * com.apple.commcenter.xpc: CommCenter's older, plain XPC service (_CTServerConnectionCreate: SpringBoard, apsd, imagent
 * and the like look it up). Its messages are said in the log (the first 40 kinds, by their keys) and answered with an
 * empty reply, for the next step to know what they ask.
 */
static void
kset_string(const char *name, const char *value)
{
	if (sysctlbyname(name, NULL, NULL, (void *)value, strlen(value) + 1) != 0) {
		say(@"%s not written: %s", name, strerror(errno));
	}
}

static void
kset_int(const char *name, int value)
{
	if (sysctlbyname(name, NULL, NULL, &value, sizeof(value)) != 0) {
		say(@"%s not written: %s", name, strerror(errno));
	}
}

/* the slot a legacy request names (kSubscriberInstance, kInstance ...: 1 or 2), else the first */
static long
legacy_slot(xpc_object_t message)
{
	__block long slot = 1;

	xpc_dictionary_apply(message, ^bool (const char *key, xpc_object_t value) {
		if (strstr(key, "Instance") != NULL || strstr(key, "Slot") != NULL) {
			char *text = xpc_copy_description(value);

			if (text && strstr(text, ": 2")) {
				slot = 2;
			}
			free(text);
		}
		return true;
	});
	return slot;
}

/* a dialled number: kAddress, else the first string value with digits that is not the request's name */
static NSString *
legacy_number(xpc_object_t message)
{
	const char *address = xpc_dictionary_get_string(message, "kAddress");
	__block NSString *found = address ? @(address) : nil;

	if (found == nil) {
		xpc_dictionary_apply(message, ^bool (const char *key, xpc_object_t value) {
			if (xpc_get_type(value) == XPC_TYPE_STRING && strcmp(key, "kRequest") != 0) {
				const char *v = xpc_string_get_string_ptr(value);

				if (v && strpbrk(v, "0123456789") && strlen(v) < 40 && v[0] != 'k') {
					found = @(v);
					return false;
				}
			}
			return true;
		});
	}
	if (found == nil) {
		return nil;
	}
	/* "tel:" and separators left out */
	NSMutableString *digits = [NSMutableString string];
	for (NSUInteger k = 0; k < found.length; k++) {
		unichar ch = [found characterAtIndex:k];

		if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '*' || ch == '#') {
			[digits appendFormat:@"%C", ch];
		}
	}
	return digits.length ? digits : nil;
}

/*
 * SMS out: CoreTelephony's kSmsSendMessage carries the message as CTMMSEncoder encodes it (kSmsMessageBody); decoded
 * here with CoreTelephony's own +[CTMMSEncoder decodeSmsFromData:], made into SMS-SUBMIT TPDUs (UCS-2: Vietnamese
 * as it is; 70 characters in one, 67 in each part of a longer one, joined by an 8-bit concatenation header) and handed
 * to the kernel's modem (kern.hakios.cellular_sms "SLOT:HEX"). Neither the number nor the text is ever logged.
 */
static void
tpdu_append_number(NSMutableData *pdu, NSString *number)
{
	BOOL international = [number hasPrefix:@"+"];
	NSMutableString *digits = [NSMutableString string];

	for (NSUInteger k = 0; k < number.length; k++) {
		unichar ch = [number characterAtIndex:k];

		if (ch >= '0' && ch <= '9') {
			[digits appendFormat:@"%C", ch];
		}
	}
	uint8_t head[2] = { (uint8_t)digits.length, international ? 0x91 : 0x81 };

	[pdu appendBytes:head length:2];
	for (NSUInteger k = 0; k < digits.length; k += 2) {
		uint8_t lo = (uint8_t)([digits characterAtIndex:k] - '0');
		uint8_t hi = k + 1 < digits.length ? (uint8_t)([digits characterAtIndex:k + 1] - '0') : 0xf;
		uint8_t b = (uint8_t)(hi << 4 | lo);

		[pdu appendBytes:&b length:1];
	}
}

static int
sms_send(long slot, NSString *number, NSString *text)
{
	static uint8_t reference;
	NSUInteger total = text.length <= 70 ? 1 : (text.length + 66) / 67, per = total == 1 ? 70 : 67;
	int parts = 0;

	reference++;
	for (NSUInteger part = 0; part < total; part++) {
		NSMutableData *pdu = [NSMutableData data];
		NSUInteger from = part * per, count = MIN(per, text.length - from);
		uint8_t first = total > 1 ? 0x41 : 0x01, mr = 0, pid = 0, dcs = 0x08;
		uint8_t udl = (uint8_t)(count * 2 + (total > 1 ? 6 : 0));

		[pdu appendBytes:&first length:1];
		[pdu appendBytes:&mr length:1];
		tpdu_append_number(pdu, number);
		[pdu appendBytes:&pid length:1];
		[pdu appendBytes:&dcs length:1];
		[pdu appendBytes:&udl length:1];
		if (total > 1) {
			uint8_t udh[6] = { 5, 0, 3, reference, (uint8_t)total, (uint8_t)(part + 1) };

			[pdu appendBytes:udh length:6];
		}
		for (NSUInteger k = 0; k < count; k++) {
			unichar ch = [text characterAtIndex:from + k];
			uint8_t be[2] = { (uint8_t)(ch >> 8), (uint8_t)ch };

			[pdu appendBytes:be length:2];
		}
		NSMutableString *line = [NSMutableString stringWithFormat:@"%ld%@:", slot, part + 1 < total ? @"+" : @""];
		const uint8_t *b = pdu.bytes;

		for (NSUInteger k = 0; k < pdu.length; k++) {
			[line appendFormat:@"%02x", b[k]];
		}
		if (sysctlbyname("kern.hakios.cellular_sms", NULL, NULL, (void *)line.UTF8String, line.length + 1) != 0) {
			say(@"SMS: part %lu of %lu not handed to the modem: %s", (unsigned long)part + 1, (unsigned long)total,
			    strerror(errno));
			return -1;
		}
		parts++;
	}
	say(@"SMS: %d part(s) to the modem on SIM %ld (%lu characters)", parts, slot, (unsigned long)text.length);
	return parts;
}

/* boot-arg ccd_selftest=1: a made-up message (number 0900000001, text "ab") through CTMMSEncoder and back: how the
 * address travels. Nothing is sent; only this fake message is ever printed. */
static void
sms_selftest(void)
{
	Class message = NSClassFromString(@"CTMessage"), number = NSClassFromString(@"CTPhoneNumber");
	Class encoder = NSClassFromString(@"CTMMSEncoder");

	if (!message || !number || !encoder) {
		say(@"selftest: SMS: CoreTelephony classes missing");
		return;
	}
	@try {
		id m = [message new];
		id to = [number performSelector:NSSelectorFromString(@"phoneNumberWithDigits:countryCode:")
		    withObject:@"0900000001" withObject:@"vn"];

		[m performSelector:NSSelectorFromString(@"addPhoneRecipient:") withObject:to];
		[m performSelector:NSSelectorFromString(@"addText:") withObject:@"ab"];
		NSData *body = [encoder performSelector:NSSelectorFromString(@"encodeSms:") withObject:m];
		NSMutableString *hex = [NSMutableString string];

		for (NSUInteger k = 0; k < body.length; k++) {
			[hex appendFormat:@"%02x", ((const uint8_t *)body.bytes)[k]];
		}
		say(@"selftest: SMS: the fake encoded: %lu bytes: %@", (unsigned long)body.length, hex);
		id back = [encoder performSelector:NSSelectorFromString(@"decodeSmsFromData:") withObject:body];

		say(@"selftest: SMS: decoded %@: recipients %@, sender %@ (%@), headers %@, items %lu", NSStringFromClass([back class]),
		    [back valueForKey:@"recipients"], [back valueForKey:@"sender"], NSStringFromClass([[back valueForKey:@"sender"] class]),
		    [back valueForKey:@"rawHeaders"], (unsigned long)[[back valueForKey:@"items"] count]);
	} @catch (NSException *e) {
		say(@"selftest: SMS: %@", e.reason);
	}
}

/*
 * The legacy service's notifications: a client registers each event by number (kRegisterNotification {kEvent}), and is
 * sent {kEvent, kNotificationEvent: the number, kNotificationDict} (CoreTelephony's receiver; the numbers from its
 * event-to-name switch: 29 kCTMessageReceivedNotification, 31 kCTMessageSentNotification, 32 kCTMessageSendError...).
 */
#define EVENT_MESSAGE_RECEIVED 29
#define EVENT_MESSAGE_SENT 31
#define EVENT_MESSAGE_SEND_ERROR 32
static NSMutableArray *registered;      /* { @"peer": NSValue of the connection, @"events": NSMutableSet } */

static void
register_event(xpc_connection_t peer, int64_t event)
{
	say(@"notifications: pid %d registers event %lld", xpc_connection_get_pid(peer), event);
	@synchronized (registered) {
		for (NSDictionary *r in registered) {
			if ([r[@"peer"] pointerValue] == (void *)peer) {
				[r[@"events"] addObject:@(event)];
				return;
			}
		}
		[registered addObject:@{ @"peer": [NSValue valueWithPointer:(void *)peer],
			@"events": [NSMutableSet setWithObject:@(event)] }];
	}
}

/* events: the first of them each client registered is sent it (kCTMessage.. 29/31/32, or kCTSMSMessage.. 23/24/25) */
static int
post_event_any(NSArray<NSNumber *> *events, NSDictionary<NSString *, NSNumber *> *info)
{
	int told = 0;

	@synchronized (registered) {
		for (NSDictionary *r in registered) {
			int64_t event = -1;

			for (NSNumber *e in events) {
				if ([r[@"events"] containsObject:e]) {
					event = e.longLongValue;
					break;
				}
			}
			if (event < 0) {
				continue;
			}
			say(@"notifications: event %lld to pid %d", event,
			    xpc_connection_get_pid((xpc_connection_t)[r[@"peer"] pointerValue]));
			xpc_object_t dict = xpc_dictionary_create(NULL, NULL, 0), message = xpc_dictionary_create(NULL, NULL, 0);

			for (NSString *key in info) {
				xpc_dictionary_set_int64(dict, key.UTF8String, info[key].longLongValue);
			}
			xpc_dictionary_set_int64(message, "kEvent", event);
			xpc_dictionary_set_int64(message, "kNotificationEvent", event);
			xpc_dictionary_set_value(message, "kNotificationDict", dict);
			xpc_connection_send_message((xpc_connection_t)[r[@"peer"] pointerValue], message);
			xpc_release(dict);
			xpc_release(message);
			told++;
		}
	}
	return told;
}

/* the SMS in, kept for kSmsRetrieveMessage: id -> { body (CTMMSEncoder's form: the sender first), slot } */
static NSMutableDictionary<NSNumber *, NSDictionary *> *inbox;
static uint32_t inbox_next = 1;

/*
 * SMS in: the kernel's kern.hakios.cellular_sms_in ("SLOT:HEX", the SCA and an SMS-DELIVER TPDU), decoded (GSM 7-bit,
 * 8-bit, UCS-2; the parts of a long one joined by their concatenation header) and shown as an alert, until the
 * Messages side (kCTMessageReceivedNotification) is done. Neither the sender nor the text is logged.
 */
static NSString *
gsm7_decode(const uint8_t *ud, NSUInteger septets, NSUInteger skip_bits)
{
	static const unichar basic[128] = {
		'@', 0xa3, '$', 0xa5, 0xe8, 0xe9, 0xf9, 0xec, 0xf2, 0xc7, '\n', 0xd8, 0xf8, '\r', 0xc5, 0xe5,
		0x394, '_', 0x3a6, 0x393, 0x39b, 0x3a9, 0x3a0, 0x3a8, 0x3a3, 0x398, 0x39e, 0x1b, 0xc6, 0xe6, 0xdf, 0xc9,
		' ', '!', '"', '#', 0xa4, '%', '&', '\'', '(', ')', '*', '+', ',', '-', '.', '/',
		'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', ':', ';', '<', '=', '>', '?',
		0xa1, 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L', 'M', 'N', 'O',
		'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z', 0xc4, 0xd6, 0xd1, 0xdc, 0xa7,
		0xbf, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o',
		'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z', 0xe4, 0xf6, 0xf1, 0xfc, 0xe0,
	};
	NSMutableString *out = [NSMutableString string];
	BOOL escape = NO;

	for (NSUInteger k = 0; k < septets; k++) {
		NSUInteger bit = skip_bits + k * 7, byte = bit / 8, shift = bit % 8;
		unsigned v = ud[byte] >> shift;

		if (shift > 1) {
			v |= (unsigned)ud[byte + 1] << (8 - shift);
		}
		v &= 0x7f;
		if (escape) {
			escape = NO;
			unichar ch = v == 0x0a ? '\f' : v == 0x14 ? '^' : v == 0x28 ? '{' : v == 0x29 ? '}' : v == 0x2f ? '\\' :
			    v == 0x3c ? '[' : v == 0x3d ? '~' : v == 0x3e ? ']' : v == 0x40 ? '|' : v == 0x65 ? 0x20ac : basic[v];

			[out appendFormat:@"%C", ch];
		} else if (v == 0x1b) {
			escape = YES;
		} else {
			[out appendFormat:@"%C", basic[v]];
		}
	}
	return out;
}

static NSString *
semi_octets(const uint8_t *b, NSUInteger digits)
{
	NSMutableString *s = [NSMutableString string];

	for (NSUInteger k = 0; k < digits; k++) {
		unsigned v = (b[k / 2] >> (k % 2 ? 4 : 0)) & 15;

		if (v < 10) {
			[s appendFormat:@"%u", v];
		}
	}
	return s;
}

static void
sms_alert(NSString *from, NSString *text)
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		typedef void *(*create_fn)(CFAllocatorRef, double, unsigned long, int32_t *, CFDictionaryRef);
		create_fn create = (create_fn)dlsym(RTLD_DEFAULT, "CFUserNotificationCreate");
		NSDictionary *alert = @{ @"AlertHeader": from, @"AlertMessage": text, @"DefaultButtonTitle": @"OK",
			@"SBUserNotificationAlertTopMost": @YES, @"SBUserNotificationDismissOnLock": @NO,
			@"SBUserNotificationDontDismissOnUnlock": @YES };
		int32_t error = -1;
		void *made = create ? create(kCFAllocatorDefault, 0, 3, &error, (__bridge CFDictionaryRef)alert) : NULL;

		say(@"SMS in: the alert %s (error %d)", made ? "made" : "not made", error);
	});
}

static void
sms_deliver(long slot, NSString *from, NSString *text)
{
	/* to Messages: kept, kCTMessageReceivedNotification; an alert only when no one listens */
	NSMutableData *body = [NSMutableData dataWithBytes:"\x80" length:1];

	[body appendData:[from dataUsingEncoding:NSUTF8StringEncoding]];
	[body appendBytes:"" length:1];
	[body appendData:[text dataUsingEncoding:NSUTF8StringEncoding]];
	[body appendBytes:"\0\0" length:3];
	uint32_t mid = inbox_next++;

	@synchronized (registered) {
		if (inbox == nil) {
			inbox = [NSMutableDictionary dictionary];
		}
		inbox[@(mid)] = @{ @"body": body, @"slot": @(slot) };
	}
	tell_sms(slot, mid, 2);
	int told = post_event_any(@[ @EVENT_MESSAGE_RECEIVED, @23 ], @{ @"kCTMessageIdKey": @(mid), @"kCTMessageTypeKey": @1 });

	say(@"SMS in: message %u: %d client(s) told", mid, told);
	if (told == 0) {
		sms_alert(from, text);
	}
}

/*
 * Once a build (the kernel's kern.version, stamped on the data volume), 40 s in: a made-up SMS from "HakiOS" through
 * the same way in (tests Messages' side of it, BlastDoor among it, without anyone sending one).
 */
static void
sms_selftest_in(void)
{
	static const char stamp_path[] = "/private/var/db/hakios-sms-in.stamp";
	char version[256] = "", stamp[256] = "";
	size_t len = sizeof(version) - 1;
	int fd = open(stamp_path, O_RDONLY);

	if (fd >= 0) {
		ssize_t n = read(fd, stamp, sizeof(stamp) - 1);

		stamp[n > 0 ? n : 0] = 0;
		close(fd);
	}
	if (sysctlbyname("kern.version", version, &len, NULL, 0) != 0 || strcmp(version, stamp) == 0) {
		return;
	}
	fd = open(stamp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		(void)write(fd, version, strlen(version));
		close(fd);
	}
	say(@"SMS in: the build's test message");
	sms_deliver(1, @"HakiOS", @"Tin nhắn thử của HakiOS: nếu bạn đọc được, phần nhận tin đã chạy.");
}

static void
sms_in_poll(void)
{
	static NSMutableDictionary *parts;
	char line[2 + 2 * 200 + 2];

	if (parts == nil) {
		parts = [NSMutableDictionary dictionary];
	}
	for (int round = 0; round < 8; round++) {
		size_t len = sizeof(line) - 1;

		memset(line, 0, sizeof(line));
		if (sysctlbyname("kern.hakios.cellular_sms_in", line, &len, NULL, 0) != 0 || line[0] == 0 || line[1] != ':') {
			return;
		}
		uint8_t b[200];
		NSUInteger n = 0;

		for (size_t k = 2; line[k] && line[k + 1] && n < sizeof(b); k += 2) {
			char pair[3] = { line[k], line[k + 1], 0 };

			b[n++] = (uint8_t)strtoul(pair, NULL, 16);
		}
		long slot = line[0] - '0';
		NSUInteger at = 0;

		if (n < 2 || (at = 1u + b[0]) >= n) {   /* the SCA */
			say(@"SMS in: %lu bytes not read", (unsigned long)n);
			continue;
		}
		uint8_t first = b[at++];

		if ((first & 3) != 0) {                 /* not an SMS-DELIVER (a status report): not shown */
			say(@"SMS in: a message of type %u not shown", first & 3);
			continue;
		}
		NSUInteger oa_digits = b[at], oa_type = b[at + 1], oa_bytes = (oa_digits + 1) / 2;
		NSString *from;

		if (at + 2 + oa_bytes + 10 > n) {
			say(@"SMS in: %lu bytes short", (unsigned long)n);
			continue;
		}
		if ((oa_type & 0x70) == 0x50) {          /* alphanumeric (a sender's name): GSM 7-bit */
			from = gsm7_decode(b + at + 2, oa_digits * 4 / 7, 0);
		} else {
			from = [NSString stringWithFormat:@"%@%@", (oa_type & 0x70) == 0x10 ? @"+" : @"", semi_octets(b + at + 2, oa_digits)];
		}
		at += 2 + oa_bytes;
		uint8_t dcs = b[at + 1];

		at += 2 + 7;                            /* PID, DCS, the time stamp */
		NSUInteger udl = b[at++], header = 0;
		uint8_t ref = 0, total = 1, seq = 1;

		if ((first & 0x40) && at < n) {          /* a user data header: the concatenation's */
			header = 1u + b[at];
			for (NSUInteger k = at + 1; k + 1 < at + header && k + 1 < n; k += 2u + b[k + 1]) {
				if (b[k] == 0x00 && b[k + 1] == 3 && k + 4 < n) {
					ref = b[k + 2], total = b[k + 3], seq = b[k + 4];
				}
			}
		}
		NSString *text;
		BOOL ucs2 = (dcs & 0x0c) == 0x08, eight = (dcs & 0x0c) == 0x04;

		if (ucs2 || eight) {
			NSUInteger bytes = MIN(udl, n - at);

			if (header > bytes) {
				header = bytes;
			}
			NSData *data = [NSData dataWithBytes:b + at + header length:bytes - header];
			text = [[NSString alloc] initWithData:data encoding:ucs2 ? NSUTF16BigEndianStringEncoding : NSISOLatin1StringEncoding];
		} else {
			NSUInteger skip = header * 8, fill = header ? (7 - (skip % 7)) % 7 : 0;
			NSUInteger septets = udl - (header ? (skip + fill) / 7 : 0);

			if ((at * 8 + skip + fill + septets * 7 + 7) / 8 > n) {
				septets = ((n - at) * 8 - skip - fill) / 7;
			}
			text = gsm7_decode(b + at, septets, skip + fill);
		}
		text = text ?: @"";
		say(@"SMS in on SIM %ld: part %u of %u, %lu characters", slot, seq, total, (unsigned long)text.length);
		if (total > 1) {
			NSString *key = [NSString stringWithFormat:@"%@/%u", from, ref];
			NSMutableDictionary *have = parts[key] ?: [NSMutableDictionary dictionary];

			have[@(seq)] = text;
			parts[key] = have;
			if (have.count < total) {
				continue;
			}
			NSMutableString *all = [NSMutableString string];

			for (unsigned k = 1; k <= total; k++) {
				[all appendString:have[@(k)] ?: @""];
			}
			[parts removeObjectForKey:key];
			text = all;
		}
		sms_deliver(slot, from, text);
	}
}

static void
sms_from_request(xpc_object_t message, xpc_object_t reply)
{
	size_t length = 0;
	const void *body = xpc_dictionary_get_data(message, "kSmsMessageBody", &length);
	long slot = legacy_slot(message);
	Class encoder = NSClassFromString(@"CTMMSEncoder");
	id decoded = nil;
	int result = -1;

	/*
	 * +[CTMMSEncoder encodeSms:] writes {a short integer (0x80 | n), then four C strings: the recipient (its
	 * canonicalFormat), the text (UTF-8), the SMSC, one more}. Read directly; decodeSmsFromData: is the incoming side's
	 * and gave no recipient (b1v110).
	 */
	if (body && length > 2 && ((const uint8_t *)body)[0] >= 0x80) {
		const char *b = (const char *)body + 1, *end = (const char *)body + length;
		const char *to = b, *to_end = memchr(to, 0, (size_t)(end - to));
		const char *text = to_end ? to_end + 1 : NULL;
		const char *text_end = text && text < end ? memchr(text, 0, (size_t)(end - text)) : NULL;

		if (to_end && text_end && to_end > to && text_end > text) {
			NSString *number = [[NSString alloc] initWithBytes:to length:(NSUInteger)(to_end - to) encoding:NSUTF8StringEncoding];
			NSString *words = [[NSString alloc] initWithBytes:text length:(NSUInteger)(text_end - text)
			    encoding:NSUTF8StringEncoding];

			say(@"SMS: read: a %lu-character address, %lu characters", (unsigned long)number.length,
			    (unsigned long)words.length);
			if (number.length && words.length) {
				int64_t mid = xpc_dictionary_get_int64(message, "kSmsMessageID");

				int sent0 = kint("kern.hakios.cellular_sms_sent"), failed0 = kint("kern.hakios.cellular_sms_failed");

				result = sms_send(slot, number, words) > 0 ? 0 : -1;
				/* the network's result (the kernel's counters: IPC_SMS_SEND_MSG's NOTI), 60 s at most */
				__block int waited = 0;
				__block void (^check)(void);
				check = ^{
					int sent = kint("kern.hakios.cellular_sms_sent") > sent0, failed = kint("kern.hakios.cellular_sms_failed") > failed0;

					if (result == 0 && !sent && !failed && ++waited < 60) {
						dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), check);
						return;
					}
					tell_sms(slot, mid, result == 0 && sent ? 1 : 0);
					int told = post_event_any(result == 0 && sent ? @[ @EVENT_MESSAGE_SENT, @24 ] : @[ @EVENT_MESSAGE_SEND_ERROR, @25 ],
					    @{ @"kCTMessageIdKey": @(mid), @"kCTMessageTypeKey": @1 });

					say(@"SMS: message %lld %s after %d s: %d client(s) told", mid, result == 0 && sent ? "sent" : "not sent",
					    waited, told);
					check = nil;
				};
				dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), check);
				xpc_dictionary_set_bool(reply, "kSmsMessageResult", result == 0);   /* a bool: true = queued (CTMessageCenter send:) */
				return;
			}
		}
	}
	if (body && length && encoder && [encoder respondsToSelector:NSSelectorFromString(@"decodeSmsFromData:")]) {
		@try {
			decoded = [encoder performSelector:NSSelectorFromString(@"decodeSmsFromData:")
			    withObject:[NSData dataWithBytes:body length:length]];
		} @catch (NSException *e) {
			say(@"SMS: not decoded: %@", e.reason);
		}
	}
	if (decoded) {
		NSMutableString *text = [NSMutableString string];

		for (id item in [decoded valueForKey:@"items"]) {
			NSData *data = [item valueForKey:@"data"];
			NSString *type = [item valueForKey:@"contentType"];

			if (data && (type == nil || [type hasPrefix:@"text"])) {
				NSString *piece = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];

				[text appendString:piece ?: @""];
			}
		}
		NSMutableArray *recipients = [NSMutableArray arrayWithArray:[decoded valueForKey:@"recipients"] ?: @[]];
		NSString *source = @"recipients";

		if (recipients.count == 0) {
			/* (decodeSmsFromData: is the receiving side's: the one address it has may be the "sender", or a header) */
			id sender = [decoded valueForKey:@"sender"];
			NSDictionary *headers = [decoded valueForKey:@"rawHeaders"];

			if (sender) {
				[recipients addObject:sender];
				source = @"sender";
			} else {
				for (NSString *key in headers) {
					if ([[key lowercaseString] isEqualToString:@"to"]) {
						[recipients addObject:headers[key]];
						source = @"the To header";
					}
				}
			}
			say(@"SMS: the address from %@ (headers: %@)", source, [headers.allKeys componentsJoinedByString:@","] ?: @"none");
		}

		say(@"SMS: decoded: %lu recipient(s), %lu characters", (unsigned long)recipients.count, (unsigned long)text.length);
		for (id to in recipients) {
			NSString *number = [to isKindOfClass:[NSString class]] ? to :
			    [to respondsToSelector:NSSelectorFromString(@"digits")] ? [to valueForKey:@"digits"] :
			    [to respondsToSelector:NSSelectorFromString(@"canonicalFormat")] ? [to valueForKey:@"canonicalFormat"] :
			    [to respondsToSelector:NSSelectorFromString(@"encodedString")] ? [to valueForKey:@"encodedString"] : nil;

			if ([number isKindOfClass:[NSArray class]]) {
				number = [(NSArray *)number firstObject];
			}
			if (![number isKindOfClass:[NSString class]]) {
				say(@"SMS: an address of class %@ not read", NSStringFromClass([to class]));
				continue;
			}

			if (number.length && text.length) {
				result = sms_send(slot, number, text) > 0 ? 0 : -1;
			}
		}
	} else {
		say(@"SMS: kSmsSendMessage of %zu bytes not decoded", length);
	}
	xpc_dictionary_set_bool(reply, "kSmsMessageResult", result == 0);   /* a bool: true = queued (CTMessageCenter send:) */
}

/*
 * The answers of CommCenter's plain service, by its own key names (CoreTelephony's strings beside each request:
 * kSubscriberGetSimState -> kSubscriberSimState, ...GetMobileEquipmentInfo -> kSubscriberInfoDictionary,
 * ...GetDualSimCapability -> kSubscriberDualSimCapabilityKey, kCallModelGetAllCallInfo -> kCallArray). The calls:
 * kCallModelDial / kCallModelDialService (kAddress) go to the kernel's modem (kern.hakios.cellular_dial), kCallModelEnd
 * and kCallModelAnswer likewise.
 */
/*
 * ---- mobile data (b1v187) ----------------------------------------------------------------------------------------------
 *
 * The kernel brings up the internet context and the interface, pdp_ip0 (drivers/modem/hakios.shannon.c, "mobile data");
 * here, what CommCenter does on an iPhone: the interface's address (point to point, to itself), and configd told of a
 * service on it -- State:/Network/Service/ID/IPv4 and /DNS -- for IPMonitor to route by; ranked "Last", so that Wi-Fi,
 * when there is one, stays the primary service. The user's switch (Control Center, Settings: kPacketSetProperty
 * kEnableCellularData) goes to kern.hakios.cellular_data_enable and is kept on the data volume.
 */
typedef const struct __SCDynamicStore *SCDynamicStoreRef;
extern SCDynamicStoreRef SCDynamicStoreCreate(CFAllocatorRef allocator, CFStringRef name, void *callout, void *context);
extern Boolean SCDynamicStoreSetMultiple(SCDynamicStoreRef store, CFDictionaryRef keysToSet, CFArrayRef keysToRemove,
    CFArrayRef keysToNotify);
extern CFPropertyListRef SCDynamicStoreCopyValue(SCDynamicStoreRef store, CFStringRef key);

#define DATA_SERVICE    "4841414B-494F-5343-454C-4C554C415230"      /* "HAKIOSCELLULAR0" */
#define DATA_STATE_FILE "/var/db/hakios-cellular-data"
#define DATA_IF         "pdp_ip0"

static SCDynamicStoreRef data_store;
static int data_on = 1;

static void
data_switch(int on, const char *who)
{
	FILE *f;

	data_on = on != 0;
	kset_int("kern.hakios.cellular_data_enable", data_on);
	if ((f = fopen(DATA_STATE_FILE, "w")) != NULL) {
		fprintf(f, "%d\n", data_on);
		fclose(f);
	}
	/*
	 * b1v188: kCTCellularDataSettingsChangeNotification (event 167: CoreTelephony's name table, index 41 -> 167; 14
	 * clients register it, Settings among them) -- without it Settings showed the switch's old state until it next asked
	 */
	int told = post_event_any(@[ @167 ], @{ @"kEnableCellularData": @(data_on), @"kCellularDataEnabled": @(data_on) });

	say(@"mobile data: switched %s (%s); %d clients told", data_on ? "on" : "off", who, told);
}

static bool
data_ifaddr(unsigned long request, struct in_addr address)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	bool ok;

	if (s < 0) {
		return false;
	}
	if (request == SIOCAIFADDR) {
		struct ifaliasreq r;

		memset(&r, 0, sizeof(r));
		strlcpy(r.ifra_name, DATA_IF, sizeof(r.ifra_name));
		struct sockaddr_in *a = (struct sockaddr_in *)&r.ifra_addr, *d = (struct sockaddr_in *)&r.ifra_broadaddr,
		    *m = (struct sockaddr_in *)&r.ifra_mask;

		a->sin_len = d->sin_len = m->sin_len = sizeof(*a);
		a->sin_family = d->sin_family = m->sin_family = AF_INET;
		a->sin_addr = d->sin_addr = address;
		m->sin_addr.s_addr = 0xffffffff;
		ok = ioctl(s, SIOCAIFADDR, &r) == 0;
	} else {
		struct ifreq r;
		struct sockaddr_in *a = (struct sockaddr_in *)&r.ifr_addr;

		memset(&r, 0, sizeof(r));
		strlcpy(r.ifr_name, DATA_IF, sizeof(r.ifr_name));
		a->sin_len = sizeof(*a);
		a->sin_family = AF_INET;
		a->sin_addr = address;
		ok = ioctl(s, SIOCDIFADDR, &r) == 0;
	}
	if (!ok) {
		say(@"mobile data: %s on %s: %s", request == SIOCAIFADDR ? "SIOCAIFADDR" : "SIOCDIFADDR", DATA_IF, strerror(errno));
	}
	if (ok && request == SIOCAIFADDR) {
		struct ifreq r;

		memset(&r, 0, sizeof(r));
		strlcpy(r.ifr_name, DATA_IF, sizeof(r.ifr_name));
		if (ioctl(s, SIOCGIFFLAGS, &r) == 0) {
			r.ifr_flags |= IFF_UP;
			(void)ioctl(s, SIOCSIFFLAGS, &r);
		}
	}
	close(s);
	return ok;
}


/*
 * The self test of a test run (boot-arg s10_dt=1, never in the user's images): 20 s after pdp_ip0 is up, through it alone
 * (IP_BOUND_IF, whatever configd made primary): a DNS query to the context's server, a TCP connection to port 80 of what
 * it answered and an HTTP request; then the system's resolver (getaddrinfo) as an application would use it.
 */
static void
data_selftest(const char *dns_server)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	unsigned index = if_nametoindex(DATA_IF);
	static bool done;

	if (done || sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || strstr(args, "s10_dt=") == NULL || index == 0) {
		return;
	}
	done = true;
	NSString *server = @(dns_server);

	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
		static const uint8_t q[] = { 0x48, 0x4b, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o',
			'm', 0, 0, 1, 0, 1 };
		uint8_t a[512];
		struct sockaddr_in to = { .sin_len = sizeof(to), .sin_family = AF_INET, .sin_port = htons(53) };
		struct timeval tv = { .tv_sec = 5 };
		int s = socket(AF_INET, SOCK_DGRAM, 0);
		ssize_t n = -1;
		struct in_addr got = { 0 };

		inet_aton(server.UTF8String, &to.sin_addr);
		setsockopt(s, IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index));
		setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		if (sendto(s, q, sizeof(q), 0, (struct sockaddr *)&to, sizeof(to)) == (ssize_t)sizeof(q)) {
			n = recv(s, a, sizeof(a), 0);
		}
		close(s);
		/* the first A record of the answer (names compressed: skip the question, then each answer's name pointer) */
		if (n > (ssize_t)sizeof(q) + 16) {
			for (ssize_t at = sizeof(q); at + 16 <= n; ) {
				unsigned type = a[at + 2] << 8 | a[at + 3], len = a[at + 10] << 8 | a[at + 11];

				if (type == 1 && len == 4) {
					memcpy(&got, a + at + 12, 4);
					break;
				}
				at += 12 + len;
			}
		}
		say(@"mobile data: self test: DNS through %s: %s%s", DATA_IF, n > 0 ? "answered" : "NO ANSWER",
		    got.s_addr ? " (an address)" : "");
		if (got.s_addr == 0) {
			inet_aton("93.184.215.14", &got);
		}
		struct sockaddr_in web = { .sin_len = sizeof(web), .sin_family = AF_INET, .sin_port = htons(80), .sin_addr = got };
		char reply[1024] = "", where[96] = "";
		const char *ask = "HEAD / HTTP/1.1\r\nHost: example.com\r\nConnection: close\r\n\r\n";

		s = socket(AF_INET, SOCK_STREAM, 0);
		setsockopt(s, IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index));
		setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		int c = connect(s, (struct sockaddr *)&web, sizeof(web));
		if (c == 0 && send(s, ask, strlen(ask), 0) > 0) {
			n = recv(s, reply, sizeof(reply) - 1, 0);
			if (n > 0) {
				reply[n] = 0;
				/* b1v188: where a redirect sends us (its host only, digits masked: a portal's URL may carry the number) */
				char *loc = strcasestr(reply, "\nLocation:");
				if (loc) {
					loc += 10;
					while (*loc == ' ') {
						loc++;
					}
					char *h = strstr(loc, "://");
					h = h ? h + 3 : loc;
					size_t k = 0;
					while (h[k] && h[k] != '/' && h[k] != '\r' && h[k] != '\n' && h[k] != '?' && k < sizeof(where) - 1) {
						where[k] = (h[k] >= '0' && h[k] <= '9') ? '#' : h[k];
						k++;
					}
					where[k] = 0;
				}
				char *e = strpbrk(reply, "\r\n");
				if (e) {
					*e = 0;
				}
			}
		}
		say(@"mobile data: self test: TCP port 80 through %s: %s; the answer: \"%s\"%s%s", DATA_IF, c == 0 ? "connected" :
		    strerror(errno), reply, where[0] ? ", to host " : "", where);
		close(s);
		struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res = NULL;
		int g = getaddrinfo("www.apple.com", "80", &hints, &res);

		say(@"mobile data: self test: the system's resolver: %s", g == 0 ? "answered" : gai_strerror(g));
		if (res) {
			freeaddrinfo(res);
		}
		/*
		 * b1v188: a page bigger than one segment, by the MSS our SYN offers (the kernel's kern.hakios.cellular_data_mss):
		 * 0 (the stack's 1460), 1360, 1200. Run user187 had every connection's first data segment go unanswered.
		 */
		static const char *const sites[] = { "neverssl.com", "www.msftconnecttest.com" };
		int mss_was = 1360;
		size_t ms = sizeof(mss_was);

		sysctlbyname("kern.hakios.cellular_data_mss", &mss_was, &ms, NULL, 0);
		for (unsigned si = 0; si < sizeof(sites) / sizeof(sites[0]); si++) {
			struct addrinfo *r2 = NULL;

			if (getaddrinfo(sites[si], "80", &hints, &r2) != 0 || r2 == NULL) {
				say(@"mobile data: self test: %s: no address", sites[si]);
				continue;
			}
			static const int msses[] = { 0, 1360, 1200 };

			for (unsigned mi = 0; mi < 3; mi++) {
				int want = msses[mi];
				char req[256], got_line[64] = "";
				char *big = malloc(65536);
				size_t total = 0;
				struct timeval t0, t1, tv8 = { .tv_sec = 8 };

				sysctlbyname("kern.hakios.cellular_data_mss", NULL, NULL, &want, sizeof(want));
				snprintf(req, sizeof(req), "GET / HTTP/1.1\r\nHost: %s\r\nUser-Agent: hakios-selftest\r\n"
				    "Connection: close\r\n\r\n", sites[si]);
				s = socket(AF_INET, SOCK_STREAM, 0);
				setsockopt(s, IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index));
				setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv8, sizeof(tv8));
				setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv8, sizeof(tv8));
				gettimeofday(&t0, NULL);
				c = connect(s, r2->ai_addr, r2->ai_addrlen);
				if (c == 0 && send(s, req, strlen(req), 0) > 0 && big != NULL) {
					while (total < 65536) {
						ssize_t k = recv(s, big + total, 65536 - total, 0);

						if (k <= 0) {
							break;
						}
						total += (size_t)k;
					}
				}
				gettimeofday(&t1, NULL);
				if (total > 0 && big != NULL) {
					size_t l = 0;

					while (l < total && l < sizeof(got_line) - 1 && big[l] != '\r' && big[l] != '\n') {
						got_line[l] = big[l];
						l++;
					}
					got_line[l] = 0;
				}
				say(@"mobile data: self test: GET http://%s/ with MSS %s%d: %s, %zu bytes in %ld ms (\"%s\")", sites[si],
				    want ? "<= " : "unchanged, ", want ? want : 1460, c == 0 ? "connected" : strerror(errno), total,
				    (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000), got_line);
				close(s);
				free(big);
			}
			freeaddrinfo(r2);
		}
		sysctlbyname("kern.hakios.cellular_data_mss", NULL, NULL, &mss_was, sizeof(mss_was));
	});
}

/* the kernel's session, configured or taken away (every 3 s, with the slots' state) */
static void
data_watch(void)
{
	static unsigned gen_done = ~0u;
	static struct in_addr have;
	static bool configured;
	char line[128] = "";
	size_t size = sizeof(line) - 1;
	int up = 0;
	unsigned mtu = 0, gen = 0, a[4], d1[4], d2[4];

	if (sysctlbyname("kern.hakios.cellular_data_session", line, &size, NULL, 0) != 0 ||
	    sscanf(line, "%d %u.%u.%u.%u %u.%u.%u.%u %u.%u.%u.%u %u %u", &up, &a[0], &a[1], &a[2], &a[3], &d1[0], &d1[1], &d1[2],
	    &d1[3], &d2[0], &d2[1], &d2[2], &d2[3], &mtu, &gen) != 15 || gen == gen_done) {
		return;
	}
	gen_done = gen;
	if (data_store == NULL) {
		data_store = SCDynamicStoreCreate(NULL, CFSTR("hakios-ccd"), NULL, NULL);
	}
	NSString *base = @"State:/Network/Service/" DATA_SERVICE;
	NSArray *keys = @[ [base stringByAppendingString:@"/IPv4"], [base stringByAppendingString:@"/DNS"],
		[base stringByAppendingString:@"/Service"] ];
	struct in_addr now = { .s_addr = htonl(a[0] << 24 | a[1] << 16 | a[2] << 8 | a[3]) };

	if (configured && (!up || now.s_addr != have.s_addr)) {
		(void)data_ifaddr(SIOCDIFADDR, have);
		configured = false;
	}
	if (!up || now.s_addr == 0) {
		Boolean done = data_store && SCDynamicStoreSetMultiple(data_store, NULL, (__bridge CFArrayRef)keys, NULL);

		say(@"mobile data: down; configd's service taken away (%s)", done ? "done" : "FAILED");
		return;
	}
	NSString *address = [NSString stringWithFormat:@"%u.%u.%u.%u", a[0], a[1], a[2], a[3]];
	NSMutableArray *dns = [NSMutableArray array];

	for (int k = 0; k < 2; k++) {
		const unsigned *v = k ? d2 : d1;

		if (v[0] != 0) {
			[dns addObject:[NSString stringWithFormat:@"%u.%u.%u.%u", v[0], v[1], v[2], v[3]]];
		}
	}
	if (dns.count == 0) {
		[dns addObject:@"8.8.8.8"];
	}
	configured = data_ifaddr(SIOCAIFADDR, now);
	have = now;
	NSDictionary *set = @{
		keys[0]: @{ @"Addresses": @[ address ], @"DestAddresses": @[ address ], @"SubnetMasks": @[ @"255.255.255.255" ],
			    @"InterfaceName": @DATA_IF, @"Router": address, @"ConfigMethod": @"Manual" },
		keys[1]: @{ @"ServerAddresses": dns, @"InterfaceName": @DATA_IF },
		keys[2]: @{ @"PrimaryRank": @"Last", @"UserDefinedName": @"Cellular", @"InterfaceName": @DATA_IF },
	};
	Boolean done = data_store && SCDynamicStoreSetMultiple(data_store, (__bridge CFDictionaryRef)set, NULL, NULL);

	say(@"mobile data: up on %s (%s, MTU %u, %lu DNS servers); configd told (%s)", DATA_IF, configured ? "address set" :
	    "address NOT set", mtu, (unsigned long)dns.count, done ? "done" : "FAILED");
	data_selftest(((NSString *)dns[0]).UTF8String);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		NSDictionary *global = data_store ? CFBridgingRelease(SCDynamicStoreCopyValue(data_store,
		    CFSTR("State:/Network/Global/IPv4"))) : nil;

		say(@"mobile data: configd's primary interface now: %@", global[@"PrimaryInterface"] ?: @"(none)");
	});
}

static void
data_start(void)
{
	FILE *f = fopen(DATA_STATE_FILE, "r");
	int on = 1;

	if (f != NULL) {
		if (fscanf(f, "%d", &on) != 1) {
			on = 1;
		}
		fclose(f);
	}
	data_on = on != 0;
	kset_int("kern.hakios.cellular_data_enable", data_on);
	say(@"mobile data: the switch %s (as kept)", data_on ? "on" : "off");
}

/* kPacketGetProperty / kPacketSetProperty(WithReply): the keys asked, answered */
static void
data_packet_property(xpc_object_t message, xpc_object_t reply, bool set)
{
	xpc_dictionary_apply(message, ^bool (const char *key, xpc_object_t value) {
		if (strcmp(key, "kEnableCellularData") == 0 || strcmp(key, "kCellularDataEnabled") == 0) {
			/* (Control Center's _CTServerConnectionSetCellularDataIsEnabled sends an int64, b1v187; others a bool) */
			if (set && xpc_get_type(value) == XPC_TYPE_BOOL) {
				data_switch(xpc_bool_get_value(value), key);
			} else if (set && xpc_get_type(value) == XPC_TYPE_INT64) {
				data_switch(xpc_int64_get_value(value) != 0, key);
			}
			xpc_dictionary_set_bool(reply, key, data_on);
		} else if (strcmp(key, "kCellularDataCapable") == 0) {
			xpc_dictionary_set_bool(reply, key, kint("kern.hakios.cellular_up") != 0);
		} else if (strcmp(key, "kAirplaneMode") == 0 || strcmp(key, "kCellularDataHideIndicator") == 0) {
			xpc_dictionary_set_bool(reply, key, false);
		} else if (strcmp(key, "kRequest") != 0) {
			static NSMutableSet *said;

			if (said == nil) {
				said = [NSMutableSet set];
			}
			if (said.count < 40 && ![said containsObject:@(key)]) {
				[said addObject:@(key)];
				say(@"mobile data: kPacket%sProperty asks %s (not answered)", set ? "Set" : "Get", key);
			}
		}
		return true;
	});
}

static void
legacy_answer(const char *request, xpc_object_t message, xpc_object_t reply)
{
	long slot = legacy_slot(message);

	if (request == NULL) {
		return;
	}
	if (strcmp(request, "kPacketGetProperty") == 0) {
		data_packet_property(message, reply, false);
	} else if (strcmp(request, "kPacketSetProperty") == 0 || strcmp(request, "kPacketSetPropertyWithReply") == 0) {
		data_packet_property(message, reply, true);
	} else if (strcmp(request, "kRadioModuleGetProperty") == 0) {
		/* Settings asks whether the baseband is dead (an empty answer may read as "yes") */
		xpc_dictionary_set_bool(reply, "kRadioModuleIsDead", false);
	} else if (strcmp(request, "kCarrierSettingsIsUimRequired") == 0) {
		xpc_dictionary_set_bool(reply, "kCarrierSettingsIsUimRequired", false);
	} else if (strcmp(request, "kSubscriberGetSimState") == 0) {
		xpc_dictionary_set_string(reply, "kSubscriberSimState", sim_status(slot).UTF8String);
	} else if (strcmp(request, "kSubscriberGetDualSimCapability") == 0) {
		xpc_dictionary_set_string(reply, "kSubscriberDualSimCapabilityKey", kint("kern.hakios.cellular_sims") >= 2 ?
		    "kCTServerConnectionDualSimCapabilityEnabled" : "kCTServerConnectionDualSimCapabilityNotSupported");
	} else if (strcmp(request, "kSubscriberGetMobileEquipmentInfo") == 0) {
		xpc_object_t info = xpc_dictionary_create(NULL, NULL, 0);
		NSString *number = imei_of(slot);

		xpc_dictionary_set_int64(info, "kCTMobileEquipmentInfoSlotId", slot);
		if (number) {
			xpc_dictionary_set_string(info, "kCTMobileEquipmentInfoIMEI", number.UTF8String);
			xpc_dictionary_set_string(info, "kCTMobileEquipmentInfoCurrentMobileId", number.UTF8String);
		}
		if (cell_string(slot, "operator")) {
			xpc_dictionary_set_string(info, "kCTMobileEquipmentInfoCarrierName", cell_string(slot, "operator").UTF8String);
		}
		xpc_dictionary_set_value(reply, "kSubscriberInfoDictionary", info);
		xpc_release(info);
	} else if (strcmp(request, "kRegistrationProviderName") == 0 || strcmp(request, "kRegistrationAbbrevOperatorName") == 0) {
		NSString *name = cell_string(slot, "operator");

		if (name) {
			xpc_dictionary_set_string(reply, "kRegistrationProviderName", name.UTF8String);
			xpc_dictionary_set_string(reply, "kRegistrationAbbrevOperatorName", name.UTF8String);
		}
	} else if (strcmp(request, "kCallModelGetAllCallInfo") == 0) {
		xpc_object_t calls = xpc_array_create(NULL, 0);

		xpc_dictionary_set_value(reply, "kCallArray", calls);
		xpc_release(calls);
	} else if (strcmp(request, "kCallModelDial") == 0 || strcmp(request, "kCallModelDialService") == 0) {
		NSString *number = legacy_number(message);

		if (number) {
			kset_string("kern.hakios.cellular_dial", [NSString stringWithFormat:@"%ld:%@", slot, number].UTF8String);
			say(@"%s: dialing on SIM %ld (%lu digits)", request, slot, (unsigned long)number.length);
		} else {
			say(@"%s: no number found in it", request);
		}
	} else if (strcmp(request, "kSmsSendMessage") == 0) {
		sms_from_request(message, reply);
	} else if (strcmp(request, "kSmsRetrieveMessage") == 0) {
		NSDictionary *m;

		@synchronized (registered) {
			m = inbox[@(xpc_dictionary_get_int64(message, "kSmsMessageID"))];
		}
		if (m) {
			NSData *body = m[@"body"];

			xpc_dictionary_set_data(reply, "kSmsMessageBody", body.bytes, body.length);
			xpc_dictionary_set_int64(reply, "kSmsMessageType", 1);
			xpc_dictionary_set_bool(reply, "kSmsReplyEnabled", true);
			xpc_dictionary_set_string(reply, "kSmsMobileCountryCode", "452");
			xpc_dictionary_set_int64(reply, "kSmsSubInstance", [m[@"slot"] longLongValue]);
		}
		say(@"SMS in: retrieved (%s)", m ? "found" : "not found");
	} else if (strcmp(request, "kSmsGetRecievedMessageIds") == 0) {
		xpc_object_t ids = xpc_array_create(NULL, 0), none_ids = xpc_array_create(NULL, 0);

		@synchronized (registered) {
			for (NSNumber *k in inbox) {
				xpc_object_t v = xpc_int64_create(k.longLongValue);

				xpc_array_append_value(ids, v);
				xpc_release(v);
			}
		}
		xpc_dictionary_set_value(reply, "kSmsRecievedSmsMessageIds", ids);
		xpc_dictionary_set_value(reply, "kSmsRecievedMmsMessageIds", none_ids);
		xpc_release(ids);
		xpc_release(none_ids);
	} else if (strcmp(request, "kSmsGetIncomingMessageCount") == 0) {
		@synchronized (registered) {
			xpc_dictionary_set_int64(reply, "kSmsIncomingMessageCount", (int64_t)inbox.count);
		}
	} else if (strcmp(request, "kSmsAcknowledgeMessage") == 0) {
		@synchronized (registered) {
			[inbox removeObjectForKey:@(xpc_dictionary_get_int64(message, "kSmsMessageID"))];
		}
	} else if (strcmp(request, "kSmsIsMmsConfigured") == 0) {
		xpc_dictionary_set_bool(reply, "kSmsMmsIsConfigured", false);
	} else if (strcmp(request, "kCallModelEnd") == 0) {
		kset_int("kern.hakios.cellular_hangup", (int)slot);
	} else if (strcmp(request, "kCallModelAnswer") == 0) {
		kset_int("kern.hakios.cellular_answer", (int)slot);
	}
}

static void
legacy_service(void)
{
	xpc_connection_t listener = xpc_connection_create_mach_service("com.apple.commcenter.xpc", dispatch_get_main_queue(),
	    XPC_CONNECTION_MACH_SERVICE_LISTENER);
	static NSMutableSet *seen;

	seen = [NSMutableSet set];
	registered = [NSMutableArray array];
	xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) {
			return;
		}
		pid_t pid = xpc_connection_get_pid(peer);

		xpc_retain(peer);       /* (kept for the connection's life: a plain pointer here, not ARC's) */

		xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
			if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) {
				return;
			}
			char *text = xpc_copy_description(message);
			NSString *line = text ? [NSString stringWithUTF8String:text] : @"?";
			NSString *request = nil;
			NSRange at = [line rangeOfString:@"\"kRequest\""];

			free(text);
			if (at.location != NSNotFound) {
				NSRange quote = [line rangeOfString:@"contents = \"" options:0
				    range:NSMakeRange(at.location, line.length - at.location)];

				if (quote.location != NSNotFound) {
					NSUInteger from = quote.location + quote.length;
					NSRange end = [line rangeOfString:@"\"" options:0 range:NSMakeRange(from, line.length - from)];

					if (end.location != NSNotFound) {
						request = [line substringWithRange:NSMakeRange(from, end.location - from)];
					}
				}
			}
			NSString *kind = [NSString stringWithFormat:@"%d %@", pid, request ?: @"?"];

			if (seen.count < 300 && ![seen containsObject:kind]) {
				[seen addObject:kind];
				line = [[line componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]] componentsJoinedByString:@" "];
				if ([request hasPrefix:@"kCallModel"] || [request hasPrefix:@"kSms"]) {
					line = @"(its contents not said: a number, a message)";
				}
				say(@"com.apple.commcenter.xpc from pid %d: %@ %@", pid, request ?: @"?",
				    line.length > 900 ? [line substringToIndex:900] : line);
			}
			if (request && [request isEqualToString:@"kRegisterNotification"]) {
				register_event(peer, xpc_dictionary_get_int64(message, "kEvent"));
			}
			xpc_object_t reply = xpc_dictionary_create_reply(message);
			if (reply) {
				legacy_answer(request.UTF8String, message, reply);
				xpc_connection_send_message(peer, reply);
				xpc_release(reply);
			}
		});
		xpc_connection_resume(peer);
	});
	xpc_connection_resume(listener);
	say(@"serving com.apple.commcenter.xpc (said, answered empty)");
}

/*
 * The calls: callservicesd (TelephonyUtilities) sends a dial, end or answer to its "telephony call source", the CallKit
 * provider named com.apple.coretelephony, which is CommCenter's. Without one it asserts on the first dial (CXTransactionGroup
 * -addAction:forCallSource: with a nil source: "key cannot be nil", the Phone app's "Call Failed"). This is that provider
 * (signed with CommCenter's application-identifier: src/commcenter.entitlements). A start goes to the kernel's modem
 * (kern.hakios.cellular_dial "SLOT:NUMBER", the SIM from the action's sender identity: our subscriptions' UUIDs),
 * an end to _hangup, an answer to _answer; the call's progress comes back from kern.hakios.cellular_call (1 dialing,
 * 2 ringing, 3 active, 4 ended), read every half second. *#06# is not a call: the IMEIs are shown in an alert.
 * Numbers are never written to the log.
 */
/* (CFUserNotificationDisplayNotice: in CoreFoundation, but marked unavailable on iOS by the SDK; taken by its address) */
typedef int32_t (*notice_fn)(double timeout, unsigned long flags, CFURLRef icon, CFURLRef sound, CFURLRef localization,
    CFStringRef header, CFStringRef message, CFStringRef button);

@interface HKCallProvider : NSObject <CXProviderDelegate>
@property (strong) CXProvider *provider;
@property (strong) NSUUID *call;
@property BOOL outgoing, connected;
@property long slot;
@end

@implementation HKCallProvider
- (void)providerDidReset:(CXProvider *)provider
{
	(void)provider;
	if (self.call) {
		kset_int("kern.hakios.cellular_hangup", (int)self.slot);
	}
	self.call = nil;
	say(@"calls: the provider reset");
}

- (void)providerDidBegin:(CXProvider *)provider
{
	(void)provider;
	say(@"calls: the provider is callservicesd's telephony call source");
}

static long
action_slot(CXAction *action)
{
	for (NSString *key in @[ @"localSenderIdentityUUID", @"localSenderIdentityAccountUUID" ]) {
		if ([action respondsToSelector:NSSelectorFromString(key)]) {
			id uuid = [action valueForKey:key];

			if ([uuid isKindOfClass:[NSUUID class]] && [uuid isEqual:slot_uuid(2)]) {
				return 2;
			}
		}
	}
	return cell_int(1, "registered") > 0 || cell_int(2, "registered") <= 0 ? 1 : 2;
}

- (void)provider:(CXProvider *)provider performStartCallAction:(CXStartCallAction *)action
{
	NSString *value = action.handle.value ?: @"";
	NSMutableString *number = [NSMutableString string];

	for (NSUInteger k = 0; k < value.length; k++) {
		unichar ch = [value characterAtIndex:k];

		if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '*' || ch == '#') {
			[number appendFormat:@"%C", ch];
		}
	}
	if ([number isEqualToString:@"*#06#"]) {
		NSMutableString *text = [NSMutableString string];

		for (long s = 1; s <= 2; s++) {
			NSString *imei = imei_of(s);

			if (imei) {
				[text appendFormat:@"%@IMEI%@: %@", text.length ? @"\n" : @"", s == 2 ? @"2" : @"", imei];
			}
		}
		[action fail];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			notice_fn notice = (notice_fn)dlsym(RTLD_DEFAULT, "CFUserNotificationDisplayNotice");

			/* CFUserNotificationCreate (SpringBoard's user notification server), its result said */
			typedef void *(*create_fn)(CFAllocatorRef, double, unsigned long, int32_t *, CFDictionaryRef);
			create_fn create = (create_fn)dlsym(RTLD_DEFAULT, "CFUserNotificationCreate");
			NSDictionary *alert = @{ @"AlertHeader": @"IMEI", @"AlertMessage": text.length ? text : @"Not available",
				@"DefaultButtonTitle": @"OK", @"SBUserNotificationAlertTopMost": @YES,
				@"SBUserNotificationDismissOnLock": @NO, @"SBUserNotificationDontDismissOnUnlock": @YES };
			int32_t error = -1;
			void *made = create ? create(kCFAllocatorDefault, 0, 3, &error, (__bridge CFDictionaryRef)alert) : NULL;

			say(@"calls: *#06#: the alert %s (error %d)", made ? "made" : "not made", error);
			if (made == NULL && notice) {
				say(@"calls: *#06#: DisplayNotice says %d", notice(0, 3, NULL, NULL, NULL, CFSTR("IMEI"),
				    (__bridge CFStringRef)(text.length ? text : @"Not available"), CFSTR("OK")));
			}
		});
		say(@"calls: *#06#: the IMEIs shown");
		return;
	}
	if (number.length == 0 || self.call) {
		say(@"calls: a start refused (%s)", self.call ? "a call already" : "no number");
		[action fail];
		return;
	}
	self.slot = action_slot(action);
	self.call = action.callUUID;
	self.outgoing = YES;
	self.connected = NO;
	kset_string("kern.hakios.cellular_dial", [NSString stringWithFormat:@"%ld:%@", self.slot, number].UTF8String);
	say(@"calls: dialing on SIM %ld (%lu digits)", self.slot, (unsigned long)number.length);
	[action fulfill];
	[provider reportOutgoingCallWithUUID:action.callUUID startedConnectingAtDate:nil];
}

- (void)provider:(CXProvider *)provider performEndCallAction:(CXEndCallAction *)action
{
	(void)provider;
	kset_int("kern.hakios.cellular_hangup", (int)(self.slot ?: 1));
	say(@"calls: ended by the phone");
	self.call = nil;
	[action fulfill];
}

- (void)provider:(CXProvider *)provider performAnswerCallAction:(CXAnswerCallAction *)action
{
	(void)provider;
	kset_int("kern.hakios.cellular_answer", (int)(self.slot ?: 1));
	say(@"calls: answered");
	[action fulfill];
}

- (void)provider:(CXProvider *)provider performSetHeldCallAction:(CXSetHeldCallAction *)action
{
	(void)provider;
	[action fail];
}

- (void)provider:(CXProvider *)provider performSetMutedCallAction:(CXSetMutedCallAction *)action
{
	(void)provider;
	[action fulfill];
}

/* b1v184: the keypad in a call: the keys to the kernel, which sends them as DTMF (RFC 4733 in a VoLTE call's RTP) */
- (void)provider:(CXProvider *)provider performPlayDTMFCallAction:(CXPlayDTMFCallAction *)action
{
	(void)provider;
	NSString *digits = action.digits;

	if (digits.length == 0 || sysctlbyname("kern.hakios.cellular_dtmf", NULL, NULL, (void *)digits.UTF8String,
	    strlen(digits.UTF8String) + 1) != 0) {
		say(@"calls: %lu key(s) pressed: not taken by the kernel (%s)", (unsigned long)digits.length, strerror(errno));
		[action fail];
		return;
	}
	say(@"calls: %lu key(s) pressed: sent", (unsigned long)digits.length);
	[action fulfill];
}

/* the modem's side of the call, every half second */
- (void)poll
{
	int state = kint("kern.hakios.cellular_call");
	static int last;

	if (state == last) {
		return;
	}
	last = state;
	if (state == 2 && self.call == nil) {
		CXCallUpdate *update = [CXCallUpdate new];

		self.call = [NSUUID UUID];
		self.outgoing = NO;
		self.connected = NO;
		self.slot = kint("kern.hakios.cellular_call_slot") == 2 ? 2 : 1;
		update.remoteHandle = [[CXHandle alloc] initWithType:CXHandleTypePhoneNumber value:@"Unknown"];
		update.hasVideo = NO;
		update.supportsHolding = NO;
		update.supportsGrouping = NO;
		update.supportsUngrouping = NO;
		update.supportsDTMF = YES;
		say(@"calls: ringing on SIM %ld", self.slot);
		[self.provider reportNewIncomingCallWithUUID:self.call update:update completion:^(NSError *error) {
			if (error) {
				say(@"calls: the incoming call not taken: %@", error.localizedDescription);
			}
		}];
	} else if (state == 3 && self.call && !self.connected) {
		self.connected = YES;
		if (self.outgoing) {
			[self.provider reportOutgoingCallWithUUID:self.call connectedAtDate:nil];
		}
		say(@"calls: connected");
	} else if ((state == 4 || state == 0) && self.call) {
		[self.provider reportCallWithUUID:self.call endedAtDate:nil reason:self.connected || self.outgoing ?
		    CXCallEndedReasonRemoteEnded : CXCallEndedReasonUnanswered];
		say(@"calls: ended by the network");
		self.call = nil;
	}
}
@end

static HKCallProvider *calls;

static void
call_provider(void)
{
	CXProviderConfiguration *configuration = [[CXProviderConfiguration alloc] init];

	configuration.supportsVideo = NO;
	configuration.maximumCallGroups = 1;
	configuration.maximumCallsPerCallGroup = 1;
	configuration.includesCallsInRecents = YES;
	configuration.supportedHandleTypes = [NSSet setWithObject:@(CXHandleTypePhoneNumber)];
	calls = [HKCallProvider new];
	calls.provider = [[CXProvider alloc] initWithConfiguration:configuration];
	[calls.provider setDelegate:calls queue:nil];
	/* (static: a local source is released, and so cancelled, when this function returns: b1v106 never saw an end) */
	static dispatch_source_t timer;
	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC / 2, NSEC_PER_SEC / 10);
	dispatch_source_set_event_handler(timer, ^{
		[calls poll];
	});
	dispatch_resume(timer);
	say(@"calls: the CallKit provider made");

	/* boot-arg ccd_selftest=1: 25 s in, *#06# through CallKit (callservicesd to this provider; no call placed) */
	char args[1024] = "";
	size_t len = sizeof(args) - 1;

	if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "ccd_selftest=1")) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			static CXCallController *controller;
			CXHandle *handle = [[CXHandle alloc] initWithType:CXHandleTypePhoneNumber value:@"*#06#"];
			CXStartCallAction *start = [[CXStartCallAction alloc] initWithCallUUID:[NSUUID UUID] handle:handle];

			controller = [CXCallController new];
			sms_selftest();
			say(@"selftest: *#06# through CallKit");
			[controller requestTransaction:[[CXTransaction alloc] initWithAction:start] completion:^(NSError *error) {
				say(@"selftest: the transaction: %@", error ? error.localizedDescription : @"done");
			}];
		});
	}
}

int
main(void)
{
	@autoreleasepool {
		Protocol *service;

		[[NSBundle bundleWithPath:@"/System/Library/Frameworks/CoreTelephony.framework"] load];
		{
			/* what MobileGestalt says: Settings' Cellular row needs "cellular-data" (PreferencesUI Settings.plist) */
			typedef CFTypeRef (*mg_fn)(CFStringRef);
			void *mg = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
			mg_fn copy = mg ? (mg_fn)dlsym(mg, "MGCopyAnswer") : NULL;

			for (NSString *key in @[ @"HasBaseband", @"telephony", @"cellular-data", @"CellularTelephonyCapability",
				     @"any-telephony", @"DeviceSupportsSimplisticRoadMesh" ]) {
				CFTypeRef v = copy ? copy((__bridge CFStringRef)key) : NULL;

				say(@"MobileGestalt %@: %@", key, v ? (__bridge id)v : @"(none)");
				if (v) {
					CFRelease(v);
				}
			}
		}
		service = objc_getProtocol("CTXPCServiceInterface");
		if (service == NULL) {
			say(@"no protocol CTXPCServiceInterface (CoreTelephony not loaded): nothing served");
			return 1;
		}
		methods = [NSMutableDictionary dictionary];
		collect(service);
		say(@"%lu methods of CTXPCServiceInterface; the modem: %d SIM slots, SIM 1 registered %d, SIM 2 registered %d",
		    (unsigned long)methods.count, kint("kern.hakios.cellular_sims"), kint("kern.hakios.cellular_registered"),
		    kint("kern.hakios.cellular2_registered"));

		HKTelephony *server = [HKTelephony new];
		/* (-initWithMachServiceName: is marked unavailable on iOS in the SDK, but it is there: launchd's daemons use it) */
		typedef id (*init_name)(__attribute__((ns_consumed)) id, SEL, NSString *) __attribute__((ns_returns_retained));
		NSXPCListener *listener = ((init_name)objc_msgSend)([NSXPCListener alloc], sel_registerName("initWithMachServiceName:"),
		    @SERVICE);

		clients = [NSMutableArray array];
		listener.delegate = server;
		[listener resume];
		say(@"serving %s", SERVICE);
		data_start();
		legacy_service();
		call_provider();
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			sms_selftest_in();
		});

		/* every 3 s: a slot's state changed, the clients told (the first change: the subscriptions too) */
		dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
		dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), 3 * NSEC_PER_SEC, NSEC_PER_SEC / 2);
		dispatch_source_set_event_handler(timer, ^{
			static NSString *last[3];

			sms_in_poll();
			data_watch();

			for (long slot = 1; slot <= (kint("kern.hakios.cellular_sims") >= 2 ? 2 : 1); slot++) {
				NSString *now = state_of(slot);

				if (![now isEqualToString:last[slot] ?: @""]) {
					BOOL sims = last[slot] == nil || ![[now componentsSeparatedByString:@" "].firstObject
					    isEqualToString:[last[slot] componentsSeparatedByString:@" "].firstObject];

					say(@"SIM %ld: %@ (clients told)", slot, [now stringByReplacingOccurrencesOfString:@"kCTSIMSupportSIMStatus" withString:@""]);
					last[slot] = now;
					tell_clients(sims, slot);
				}
			}
		});
		dispatch_resume(timer);
		[[NSRunLoop mainRunLoop] run];
	}
	return 0;
}
