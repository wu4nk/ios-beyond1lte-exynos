/*
 * HakiosMali: the Galaxy S9's Mali-G72 for programs to draw with.
 *
 * Where it comes from: HakiOS's RedwoodMali, the same service for the Infinix Hot 20's Mali-G52,
 * kernel/iokit/Kernel/RedwoodMali.cpp of github.com/oosexgang/hakios-mt6768 at commit 93ea250 (Apple Public Source
 * License 2.0, as every file of that repository's kernel/ is), renamed: RedwoodMali to HakiosMali, its user client
 * HakiosMaliUserClient, redwood_mali_* to hakios_mali_*, its own requests' names kRedwood* to kHakiosMali* (their numbers
 * and structures are the same: a program built for RedwoodMali needs only the service's new name). Nothing in it is
 * the X6826B's: it changes with the GPU only in what drivers/gpu/hakios.mali.c answers it.
 *
 * drivers/gpu/hakios.mali.c brings the GPU up (boot-arg mali=N) and, at its last step, once a job has run through the
 * GPU's page tables, starts this service. A program that opens it speaks the interface of Linux's panfrost DRM driver,
 * the one Mesa's panfrost knows: every request is a call of the user client with the request's number as the selector
 * and its structure passed in and back -- as HakiosGPU (hakios.gpu.cpp) does it for the POCO's Adreno and freedreno.
 * What Linux does with mmap() on the device is the client memory of the type that is the buffer's handle.
 *
 * What there is: parameters, buffers (made, entered into the GPU's address space, told their address, mapped, given
 * back), and job chains, queued and run one at a time by a thread of hakios.mali.c's, with a number to wait for. A
 * buffer is wired kernel memory, zero when made and write-combined, so what the program writes goes to memory where the
 * GPU, which does not look into the processors' caches here, reads it. Requests 0x7c to 0x7f are ours: an IOSurface's
 * memory as a buffer, the job a surface is drawn by, a wait for a job by its number, and a test's pixels shown. Not here
 * yet: an address space for each program, interrupts, buffers shared between programs as file descriptors.
 *
 * Who may open it: whoever asks, as HakiosGPU. The window server's process, backboardd, does not run as root (PixOS
 * found that out on another phone), so nothing here asks for root.
 *
 * The display waits for a surface's pixels before it shows them (MiniIOSurfaceDrawn(), the display's driver): for one
 * the Mali draws into that is HakiosMaliDrawn() here, which waits for the surface's job (`maliSeq`, MiniIOSurface.h).
 * The original's common tree had that wait in MiniIOSurfaceDrawn() itself; this tree's is the Adreno's
 * (hakios.gpu.cpp), or drivers/core/hakios.stubs.cpp's without it, and both ask this one.
 *
 * Status: written and built into the S9's kernel (CONFIG_HAKIOS_MALI); not yet run on the phone.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <sys/systm.h>

#include "MiniIOSurface.h"
#include "hakios.mali_cpu_cache.h"
#include <pexpert/pexpert.h>

extern "C" void hakios_keep(const char * format, ...) __printflike(1, 2);

extern "C" {
/* drivers/gpu/hakios.mali.c (declared in bsd/sys/hakios.input.h, which is not seen from here) */
bool hakios_mali_ready(void);
bool hakios_mali_parameter(uint32_t which, uint64_t * value);
uint64_t hakios_mali_address(uint64_t size, bool executable);
bool hakios_mali_map(uint64_t gpu, uint64_t phys);
bool hakios_mali_map_pages(uint64_t gpu, const uint64_t * phys, uint64_t count);
void hakios_mali_mapped(void);
void hakios_mali_unmap(uint64_t gpu, uint64_t size);
void hakios_mali_tag(uint64_t address, uint32_t kind, uint32_t width, uint32_t height, uint32_t row_bytes,
    uint32_t format, uint32_t offset);
uint32_t hakios_mali_submit(uint64_t chain, bool fragment);
uint64_t hakios_mali_enqueue(uint64_t chain, bool fragment);
bool hakios_mali_wait(uint64_t seq, uint64_t timeout_ns);

void HakiosMaliStart(void);
void MiniIOMobileFramebufferShow(const uint8_t * pixels, uint32_t width, uint32_t height, uint32_t rowBytes);
void FlushPoC_DcacheRegion(vm_offset_t va, size_t length);      /* osfmk/arm64/caches_asm.s */
void loader_log_line(const char *line);

/* what programs have done with the GPU so far, for drivers/gpu/hakios.mali.c to repeat in the log */
uint32_t gMaliClients, gMaliBuffers, gMaliSubmits, gMaliFailed, gMaliShown;
/* the first buffers ever made, for matching a GPU fault's address to one of them */
struct mali_made { uint64_t address, size; uint32_t asked, flags; };
struct mali_made gMaliMade[32];
}

/* Linux's include/uapi/drm/panfrost_drm.h and drm.h: the requests' numbers and structures. */
enum {
	kDrmGemClose            = 0x09,
	kPanfrostSubmit         = 0x40,
	kPanfrostWaitBO         = 0x41,
	kPanfrostCreateBO       = 0x42,
	kPanfrostMmapBO         = 0x43,
	kPanfrostGetParam       = 0x44,
	kPanfrostGetBOOffset    = 0x45,
	kPanfrostMadvise        = 0x48,
	kHakiosMaliSurfaceSeq   = 0x7c,         /* ours: a surface's last job, or "drawing, not yet sent" (struct mali_surface_seq) */
	kHakiosMaliWait         = 0x7d,         /* ours: wait for a job by its number (struct mali_wait) */
	kHakiosMaliSurface      = 0x7e,         /* ours, as HakiosGPU's: an IOSurface's memory as a buffer */
	kHakiosMaliShow         = 0x7f,         /* ours, as HakiosGPU's: a test's pixels onto the panel */
};

struct mali_surface {
	uint32_t surface;                       /* the IOSurface's ID */
	uint32_t handle;                        /* kMaliDescribe: no buffer is wanted; else, back: the buffer, */
	uint64_t size;                          /* how big it is, */
	uint32_t offset, rowBytes;              /* where the pixels start in it and how long a row of them is, */
	uint32_t width, height, pixelFormat, planes;    /* and what they are */
};
#define kMaliDescribe           0xffffffffu

/* kHakiosMaliWait: job `seq` (what kPanfrostSubmit gave back in `jc`) done within timeout_ns, or kIOReturnTimeout */
struct mali_wait {
	uint64_t seq;
	int64_t timeout_ns;
};

/* kHakiosMaliSurfaceSeq: the job after which the surface is drawn (HakiosMaliDrawn), or MALI_SEQ_PENDING while the
 * Metal driver's thread has its frame still to send */
struct mali_surface_seq {
	uint32_t surface, pad;
	uint64_t seq;
};
#define MALI_SEQ_PENDING        (~0ull)

struct mali_show {
	uint64_t pixels;
	uint32_t width, height, rowBytes, pad;
};

struct drm_gem_close {
	uint32_t handle, pad;
};

struct drm_panfrost_submit {
	uint64_t jc;
	uint64_t in_syncs;
	uint32_t in_sync_count;
	uint32_t out_sync;
	uint64_t bo_handles;
	uint32_t bo_handle_count;
	uint32_t requirements;
};
#define PANFROST_JD_REQ_FS      (1u << 0)

struct drm_panfrost_wait_bo {
	uint32_t handle, pad;
	int64_t timeout_ns;
};

struct drm_panfrost_create_bo {
	uint32_t size, flags, handle, pad;
	uint64_t offset;
};
/* its flags: NOEXEC, no code is run from it (its addresses may then cross a 16 MB line); HEAP, the tiler's heap, which
 * Linux grows on a fault and which is made whole here (Mesa's is 128 MB). Both taken from Mesa as 1.1 of the interface
 * has them. */
#define PANFROST_BO_NOEXEC      (1u << 0)
#define PANFROST_BO_HEAP        (1u << 1)

struct drm_panfrost_mmap_bo {
	uint32_t handle, flags;
	uint64_t offset;
};

struct drm_panfrost_get_param {
	uint32_t param, pad;
	uint64_t value;
};

struct drm_panfrost_get_bo_offset {
	uint32_t handle, pad;
	uint64_t offset;
};

struct drm_panfrost_madvise {
	uint32_t handle, madv, retained;
};

#define MALI_BUFFERS            4096
#define MALI_BUFFER_MAX         (256ull << 20)

struct mali_buffer {
	IOMemoryDescriptor * memory;            /* made here, or the pixels of an IOSurface (`surface`) */
	MiniIOSurface * surface;
	uint64_t address, size;
	uint64_t last_seq;                      /* the last job given it (kPanfrostSubmit's bo_handles) */
	struct mali_cpu_cache_stamp cpuCache;
	bool closing;                           /* closed by the program while a job still had it: freed once that is done */
	uint64_t cleaned;                       /* a program's own memory (surface->client): when its lines were last cleaned */
};

static IOLock * gMaliLock;

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * Whether the Mali is done with a surface's pixels, waiting for at most so many milliseconds: what the display asks
 * before it shows a surface (MiniIOSurfaceDrawn()). The surface's `maliSeq` is the last job that names it (0: none, so
 * nothing to wait for), or MALI_SEQ_PENDING while the program drawing into it has not sent its frame yet: that is waited
 * out first, asking again every 200 us, and then the job.
 */
#define MALI_ASK_AGAIN_US       200

/*
 * The GPU here is not coherent with the processors (COHERENCY_ENABLE = 31, drivers/gpu/hakios.mali.c): it reads and
 * writes memory, never the processors' caches. The buffers this client makes are mapped write-combining and need
 * nothing; an IOSurface's pixels are ordinary cached memory, written by programs (CoreAnimation's layers drawn by the
 * processor, uploads) and read by the processor (the display, which copies them to the panel; a program reading back).
 * So their cache lines are written back and invalidated, to the point of coherency, around the GPU's use of them:
 *   - before a job that names one is queued (what a processor wrote, in memory for the GPU to read);
 *   - after a job that wrote one is waited for, by the display (HakiosMaliDrawn()) or by the program (WAIT_BO): what
 *     the GPU wrote is not hidden behind lines the processor fetched before.
 * Through the kernel's own mapping of the pixels (kpixels): the data caches are physically tagged, so that covers every
 * mapping of the same pages. An upstream port on a non-coherent Mali (the Infinix Hot 20's G52) saw some frames drawn
 * wrong and nothing here did this. Boot-arg mali_flush=0: not done (for measuring what it costs).
 */
static uint32_t gMaliFlush = 1;
static uint32_t gMaliCacheProfile;
static uint32_t gMaliCacheSeed;
enum { kCacheSubmit, kCacheClientRead, kCacheDisplayRead, kCacheStages };
struct mali_cache_counters { uint64_t calls, bytes, wall, cpu; };
static mali_cache_counters cacheCounters[kCacheStages], cachePrevious[kCacheStages];
static uint64_t cachePreviousTime;
static uint64_t cacheSkippedCalls, cacheSkippedBytes, cachePreviousSkippedCalls, cachePreviousSkippedBytes;

/* Called by the existing once-a-second GPU telemetry. All counters are sums
 * across clients; their CPU/wall times cover cache maintenance only, not GPU
 * waits. Samples may include one in-progress operation at a boundary. */
extern "C" void
HakiosMaliCacheSecond(void)
{
	if (!gMaliCacheProfile) return;
	uint64_t sample = mach_absolute_time(), beginNs, endNs;
	absolutetime_to_nanoseconds(cachePreviousTime, &beginNs);
	absolutetime_to_nanoseconds(sample, &endNs);
	char line[200];
	snprintf(line, sizeof(line), "mali-cache-window: begin_us=%llu end_us=%llu\n", beginNs / 1000, endNs / 1000);
	loader_log_line(line);
	cachePreviousTime = sample;
	uint64_t skippedCalls = __atomic_load_n(&cacheSkippedCalls, __ATOMIC_RELAXED);
	uint64_t skippedBytes = __atomic_load_n(&cacheSkippedBytes, __ATOMIC_RELAXED);
	snprintf(line, sizeof(line), "mali-cache-skip: calls=%llu bytes=%llu\n",
	    skippedCalls - cachePreviousSkippedCalls, skippedBytes - cachePreviousSkippedBytes);
	loader_log_line(line);
	cachePreviousSkippedCalls = skippedCalls;
	cachePreviousSkippedBytes = skippedBytes;
	static const char * const stageNames[] = { "submit", "client-read", "display-read" };
	for (unsigned stage = 0; stage < kCacheStages; stage++) {
		mali_cache_counters current;
		current.calls = __atomic_load_n(&cacheCounters[stage].calls, __ATOMIC_RELAXED);
		current.bytes = __atomic_load_n(&cacheCounters[stage].bytes, __ATOMIC_RELAXED);
		current.wall = __atomic_load_n(&cacheCounters[stage].wall, __ATOMIC_RELAXED);
		current.cpu = __atomic_load_n(&cacheCounters[stage].cpu, __ATOMIC_RELAXED);
		uint64_t wallNs, cpuNs;
		absolutetime_to_nanoseconds(current.wall - cachePrevious[stage].wall, &wallNs);
		absolutetime_to_nanoseconds(current.cpu - cachePrevious[stage].cpu, &cpuNs);
		snprintf(line, sizeof(line), "mali-cache: %s calls=%llu bytes=%llu wall_us=%llu cpu_us=%llu\n",
		    stageNames[stage], current.calls - cachePrevious[stage].calls,
		    current.bytes - cachePrevious[stage].bytes, wallNs / 1000, cpuNs / 1000);
		loader_log_line(line);
		cachePrevious[stage] = current;
	}
}

static void
flushSurface(MiniIOSurface * s, unsigned stage)
{
	/* (a surface of fb_zc's scan-out pool is write-combined everywhere: no line of it is in a cache) */
	if (gMaliFlush && s != NULL && s->kpixels != NULL && s->info.allocSize != 0 && s->scanPhys == 0) {
		uint64_t wall = gMaliCacheProfile ? mach_absolute_time() : 0;
		uint64_t cpu = gMaliCacheProfile ? thread_get_runtime_self() : 0;
		FlushPoC_DcacheRegion((vm_offset_t) s->kpixels, s->info.allocSize);
		if (gMaliCacheProfile) {
			uint64_t cpuUsed = thread_get_runtime_self() - cpu;
			uint64_t wallUsed = mach_absolute_time() - wall;
			__atomic_fetch_add(&cacheCounters[stage].calls, 1, __ATOMIC_RELAXED);
			__atomic_fetch_add(&cacheCounters[stage].bytes, s->info.allocSize, __ATOMIC_RELAXED);
			__atomic_fetch_add(&cacheCounters[stage].wall, wallUsed, __ATOMIC_RELAXED);
			__atomic_fetch_add(&cacheCounters[stage].cpu, cpuUsed, __ATOMIC_RELAXED);
		}
	}
}

/* gMaliLock is held. IOSurface writers publish content changes through its
 * shared seed (the same generation the GLES texture cache uses). The first use
 * and every new generation are cleaned; merely reading CPU cache lines between
 * GPU jobs does not dirty them. Wrapped external memory retains full cleaning.
 * This remains opt-in until real CPU-update and cross-app tests pass.
 */
#define kExternalCleanNs        50000000ULL

static void
flushSubmit(struct mali_buffer * b)
{
	MiniIOSurface *surface = b->surface;
	if (!surface) return;
	if (!gMaliCacheSeed || !gMaliFlush || surface->scanPhys || !surface->kpixels || !surface->info.allocSize) {
		flushSurface(surface, kCacheSubmit);
		return;
	}
	uint32_t before = __atomic_load_n(&surface->shared()->seed, __ATOMIC_ACQUIRE);
	bool external = surface->client != NULL;
	/*
	 * A program's own memory has no seed to say it was written: its lines are cleaned at its first job and then at
	 * most every kExternalCleanNs (a picture CoreAnimation wraps is written once, before it is wrapped; the rare one
	 * drawn into again shows within 50 ms) -- not the whole of it before every job (the wallpaper is 11 MB).
	 */
	if (external && b->cleaned != 0) {
		uint64_t ns;

		absolutetime_to_nanoseconds(mach_absolute_time() - b->cleaned, &ns);
		if (ns < kExternalCleanNs) {
			__atomic_fetch_add(&cacheSkippedCalls, 1, __ATOMIC_RELAXED);
			__atomic_fetch_add(&cacheSkippedBytes, surface->info.allocSize, __ATOMIC_RELAXED);
			return;
		}
	}
	if (external) {
		b->cleaned = mach_absolute_time();
	}
	if (!mali_cpu_cache_needs_clean(&b->cpuCache, before, external)) {
		__atomic_fetch_add(&cacheSkippedCalls, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&cacheSkippedBytes, surface->info.allocSize, __ATOMIC_RELAXED);
		return;
	}
	flushSurface(surface, kCacheSubmit);
	uint32_t after = __atomic_load_n(&surface->shared()->seed, __ATOMIC_ACQUIRE);
	mali_cpu_cache_cleaned(&b->cpuCache, before, after, external);
}

bool
HakiosMaliDrawn(MiniIOSurface * surface, uint64_t milliseconds)
{
	uint64_t seq = surface->maliSeq, interval, deadline, now, left = 0;

	if (seq == 0 || !hakios_mali_ready()) {
		return true;
	}
	nanoseconds_to_absolutetime(milliseconds * NSEC_PER_MSEC, &interval);
	deadline = mach_absolute_time() + interval;
	while ((seq = surface->maliSeq) == MALI_SEQ_PENDING && mach_absolute_time() < deadline) {
		delay_for_interval(MALI_ASK_AGAIN_US, NSEC_PER_USEC);
	}
	if (seq == MALI_SEQ_PENDING) {
		return false;
	}
	if (seq == 0) {
		return true;
	}
	now = mach_absolute_time();
	if (now < deadline) {
		absolutetime_to_nanoseconds(deadline - now, &left);
	}
	if (!hakios_mali_wait(seq, left)) {
		return false;
	}
	flushSurface(surface, kCacheDisplayRead); /* what the GPU drew, not lines the processor read before it */
	return true;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class HakiosMali : public IOService
{
	OSDeclareDefaultStructors(HakiosMali);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosMali, IOService);

bool
HakiosMali::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "HakiosMaliUserClient");
	setName("HakiosMali");
	registerService();
	return true;
}

void
HakiosMaliStart(void)
{
	IOService * provider = IOService::getPlatform();
	HakiosMali * gpu;

	gMaliLock = IOLockAlloc();
	(void)PE_parse_boot_argn("mali_flush", &gMaliFlush, sizeof(gMaliFlush));
	if (!PE_parse_boot_argn("mali_cache_profile", &gMaliCacheProfile, sizeof(gMaliCacheProfile)))
		(void)PE_parse_boot_argn("mcp", &gMaliCacheProfile, sizeof(gMaliCacheProfile));
	(void)PE_parse_boot_argn("mcs", &gMaliCacheSeed, sizeof(gMaliCacheSeed));
	gpu = OSTypeAlloc(HakiosMali);
	if (gpu == NULL || provider == NULL || !gpu->init() || !gpu->attach(provider)) {
		OSSafeReleaseNULL(gpu);
		IOLog("HakiosMali: cannot create the service\n");
		return;
	}
	if (!gpu->start(provider)) {
		gpu->detach(provider);
		IOLog("HakiosMali: the service did not start\n");
	}
	gpu->release();
	IOLog("HakiosMali: the GPU is there for programs to draw with\n");
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class HakiosMaliUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(HakiosMaliUserClient);

	struct mali_buffer *    fBuffers;               /* handle n is fBuffers[n - 1] */
	uint32_t                fNextBuffer;
	uint32_t                fClosing[256], fClosingCount;   /* handles closed, not yet freed (closeBuffer) */
	void closeBuffer(struct mali_buffer * b);
	void sweepClosing(void);
	uint32_t                fSubmits, fFailed, fRequests;

	struct mali_buffer * buffer(uint32_t handle);
	void freeBuffer(struct mali_buffer * b);
	IOReturn createBO(struct drm_panfrost_create_bo * request);
	struct mali_buffer * newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t * handle,
	    uint32_t flags, uint64_t lead = 0);
	IOReturn surfaceBuffer(struct mali_surface * request);
	IOReturn clientBuffer(MiniIOSurface * s, struct mali_surface * request);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual void free(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
	IOReturn method(uint32_t selector, IOExternalMethodArguments * args);
	virtual IOExternalTrap * getTargetAndTrapForIndex(IOService ** targetP, UInt32 index) APPLE_KEXT_OVERRIDE;
	IOReturn trapCaps(void *, void *, void *, void *, void *, void *);
	IOReturn trapCall(void * selector, void * data, void * size, void *, void *, void *);
};

OSDefineMetaClassAndStructors(HakiosMaliUserClient, IOUserClient);

bool
HakiosMaliUserClient::start(IOService * provider)
{
	if (!hakios_mali_ready() || !IOUserClient::start(provider)) {
		IOLog("HakiosMali: a client could not be started\n");
		return false;
	}
	IOLog("HakiosMali: a client opened the GPU\n");
	OSIncrementAtomic((SInt32 *) &gMaliClients);
	fBuffers = IONewZero(struct mali_buffer, MALI_BUFFERS);
	return fBuffers != NULL;
}

struct mali_buffer *
HakiosMaliUserClient::buffer(uint32_t handle)
{
	if (handle == 0 || handle > MALI_BUFFERS || fBuffers[handle - 1].memory == NULL || fBuffers[handle - 1].closing) {
		return NULL;
	}
	return &fBuffers[handle - 1];
}

/*
 * A buffer the program closes (DRM_IOCTL_GEM_CLOSE). Freeing it waits for the last job that has it; the program closed it
 * after handing that job on and does not want to wait (run 2026-11-27zc: 937 us a close on average, 692 ms of the drawing
 * thread's time in a run). So one a job still has is only marked closing -- no handle finds it, its memory and GPU
 * addresses stay until the job is done -- and freed by sweepClosing() at the next request once it is; with no room left
 * in the list it is freed here, waiting, as before. With the lock held.
 */
void
HakiosMaliUserClient::closeBuffer(struct mali_buffer * b)
{
	if (b->last_seq != 0 && !hakios_mali_wait(b->last_seq, 0) && fClosingCount < sizeof(fClosing) / sizeof(fClosing[0])) {
		b->closing = true;
		fClosing[fClosingCount++] = (uint32_t) (b - fBuffers);
		return;
	}
	freeBuffer(b);
}

/* The closed buffers whose jobs are done, freed (with the lock held). */
void
HakiosMaliUserClient::sweepClosing(void)
{
	for (uint32_t i = 0; i < fClosingCount;) {
		struct mali_buffer * b = &fBuffers[fClosing[i]];

		if (b->memory == NULL || !b->closing) {
			fClosing[i] = fClosing[--fClosingCount];        /* (freed meanwhile: clientClose) */
		} else if (hakios_mali_wait(b->last_seq, 0)) {
			freeBuffer(b);
			fClosing[i] = fClosing[--fClosingCount];
		} else {
			i++;
		}
	}
}

/* With the lock held. */
void
HakiosMaliUserClient::freeBuffer(struct mali_buffer * b)
{
	/* not while a job queued or running may still use it (jobs are run in a queue) */
	if (b->last_seq != 0) {
		(void)hakios_mali_wait(b->last_seq, 2ull * NSEC_PER_SEC);
	}
	hakios_mali_unmap(b->address, b->size);
	b->memory->release();
	if (b->surface != NULL) {
		MiniIOSurfaceDrop(b->surface);
	}
	bzero(b, sizeof(*b));
}

/*
 * A handle and GPU addresses for `size` bytes of `memory` from byte `from` on, every page entered into the GPU's tables.
 * `flags` are Linux's PANFROST_BO_*: without NOEXEC the GPU may run code from it, and its addresses do not cross a 16 MB
 * line (hakios_mali_address()).
 * With the lock held; NULL: no handle, no addresses, or a page that would not go in. The caller sets `memory` (and
 * `surface`) of what comes back.
 */
struct mali_buffer *
HakiosMaliUserClient::newBuffer(IOMemoryDescriptor * memory, uint64_t from, uint64_t size, uint32_t * handle,
    uint32_t flags, uint64_t lead)
{
	struct mali_buffer * b = NULL;
	bool mapped = true;

	for (uint32_t n = 0; n < MALI_BUFFERS; n++) {
		uint32_t i = (fNextBuffer + n) % MALI_BUFFERS;

		if (fBuffers[i].memory == NULL) {
			b = &fBuffers[i];
			*handle = i + 1;
			fNextBuffer = i + 1;
			break;
		}
	}
	if (b == NULL) {
		IOLog("HakiosMali: no handles left\n");
		return NULL;
	}
	b->address = hakios_mali_address(size, !(flags & PANFROST_BO_NOEXEC));
	/*
	 * every 4 KB of it: the GPU's pages, a quarter of the kernel's 16 KB ones. Their physical addresses first, a
	 * physically contiguous segment at a time (getPhysicalSegment's length), then all entered under one hold of the
	 * lock (hakios_mali_map_pages); one page at a time if there is no room for the list.
	 */
	uint64_t pages = (size + 4095) / 4096;
	uint64_t * phys_list = b->address != 0 ? (uint64_t *) IOMallocData((vm_size_t) (pages * sizeof(uint64_t))) : NULL;

	if (phys_list != NULL && lead != 0) {
		/*
		 * memory that begins `lead` bytes into a 4 KB page (a program's own, surface->client): the GPU's page n is the
		 * one holding the descriptor's byte n * 4096 - lead (byte 0 for the first), each page looked up on its own
		 */
		for (uint64_t n = 0; n < pages && mapped; n++) {
			IOByteCount length = 0;
			addr64_t phys = memory->getPhysicalSegment(n == 0 ? 0 : n * 4096 - lead, &length, kIOMemoryMapperNone);

			mapped = phys != 0 && length != 0;
			phys_list[n] = phys & ~4095ULL;
		}
		mapped = mapped && hakios_mali_map_pages(b->address, phys_list, pages);
		IOFreeData(phys_list, (vm_size_t) (pages * sizeof(uint64_t)));
	} else if (phys_list != NULL) {
		uint64_t n = 0;

		while (n < pages && mapped) {
			IOByteCount length = 0;
			addr64_t phys = memory->getPhysicalSegment(from + n * 4096, &length, kIOMemoryMapperNone);

			if (phys == 0 || length == 0) {
				mapped = false;
				break;
			}
			for (IOByteCount at = 0; at < length && n < pages; at += 4096) {
				phys_list[n++] = phys + at;
			}
		}
		/* (hakios_mali_map_pages() takes only memory the kernel manages: pmap_valid_address()) */
		mapped = mapped && hakios_mali_map_pages(b->address, phys_list, pages);
		IOFreeData(phys_list, (vm_size_t) (pages * sizeof(uint64_t)));
	} else {
		for (uint64_t offset = 0; offset < size && mapped && b->address != 0; offset += 4096) {
			IOByteCount length = 0;
			addr64_t phys = memory->getPhysicalSegment(from + offset, &length, kIOMemoryMapperNone);

			/* (hakios_mali_map() takes only memory the kernel manages: pmap_valid_address()) */
			mapped = phys != 0 && hakios_mali_map(b->address + offset, phys);
		}
	}
	if (b->address == 0 || !mapped) {
		if (b->address != 0) {
			hakios_mali_unmap(b->address, size);
		}
		bzero(b, sizeof(*b));
		IOLog("HakiosMali: a buffer of %llu bytes cannot be entered into the GPU's address space\n", size);
		return NULL;
	}
	hakios_mali_mapped();
	if (gMaliBuffers < 32) {
		gMaliMade[gMaliBuffers] = (struct mali_made) { b->address, size, (uint32_t) size, flags };
	}
	OSIncrementAtomic((SInt32 *) &gMaliBuffers);
	b->size = size;
	return b;
}

/* With the lock held. */
IOReturn
HakiosMaliUserClient::createBO(struct drm_panfrost_create_bo * request)
{
	uint64_t size = round_page_64(request->size);
	IOBufferMemoryDescriptor * memory;
	struct mali_buffer * b;

	if (size == 0 || size > MALI_BUFFER_MAX) {
		return kIOReturnBadArgument;
	}
	memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared |
	    kIOMapWriteCombineCache, (vm_size_t) size, PAGE_SIZE);
	if (memory == NULL) {
		IOLog("HakiosMali: no memory for a buffer of %llu bytes\n", size);
		return kIOReturnNoMemory;
	}
	b = newBuffer(memory, 0, size, &request->handle, request->flags);
	if (b == NULL) {
		memory->release();
		return kIOReturnNoMemory;
	}
	b->memory = memory;
	request->offset = b->address;
	hakios_mali_tag(b->address, 1, 0, 0, 0, 0, 0);
	return kIOReturnSuccess;
}

/*
 * The pixels of an IOSurface as a buffer, from the page after the surface's shared state on (MiniIOSurface.h): what the
 * window server draws into, and what is shown. The surface is held for as long as the buffer is there; a surface that is
 * a buffer of this client's already is that buffer again. Asked only to describe (kMaliDescribe), no buffer is made. As
 * HakiosGPU's.
 */
/*
 * A program's own memory with a surface around it (MiniIOSurface's methodWrapClientImage: CoreAnimation's pictures, a
 * CGImage's pixels), held by MiniIOSurface (s->client, prepared) for as long as the surface is: made a buffer of in
 * place, its first and last 4 KB pages whole (the pixels begin `lead` bytes into the first; the offset the library is
 * told counts them). These were copied into a texture of the library's own and that copy added up every few frames
 * to see whether the program had drawn into it (eagl.c surface_changed(): 7% of the drawing thread). With the lock
 * held; `s` is the caller's hold, kept by the buffer.
 */
IOReturn
HakiosMaliUserClient::clientBuffer(MiniIOSurface * s, struct mali_surface * request)
{
	struct mali_buffer * b = NULL;
	uint64_t lead = s->clientAddress & 4095, length = s->client->getLength(), size = (lead + length + 4095) & ~4095ULL;

	if (length == 0 || size > MALI_BUFFER_MAX || s->info.planeCount != 0) {
		MiniIOSurfaceDrop(s);
		return kIOReturnUnsupported;
	}
	request->size = size;
	request->offset = s->info.offset + lead;
	request->rowBytes = s->info.bytesPerRow;
	request->width = s->info.width;
	request->height = s->info.height;
	request->pixelFormat = s->info.pixelFormat;
	request->planes = s->info.planeCount;
	if (request->handle == kMaliDescribe) {
		request->handle = 0;
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}
	for (uint32_t i = 0; i < MALI_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			request->handle = i + 1;
			MiniIOSurfaceDrop(s);
			return kIOReturnSuccess;
		}
	}
	b = newBuffer(s->client, 0, size, &request->handle, PANFROST_BO_NOEXEC, lead);
	if (b == NULL) {
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	s->client->retain();
	b->memory = s->client;
	b->surface = s;
	hakios_mali_tag(b->address, 2, s->info.width, s->info.height, s->info.bytesPerRow, s->info.pixelFormat,
	    (uint32_t) request->offset);
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::surfaceBuffer(struct mali_surface * request)
{
	MiniIOSurface * s = MiniIOSurfaceCopy(request->surface);
	struct mali_buffer * b = NULL;
	IOMemoryDescriptor * memory;
	uint64_t size;

	if (s == NULL) {
		return kIOReturnNotFound;
	}
	if (s->client != NULL) {
		return clientBuffer(s, request);
	}
	size = round_page_64(s->info.allocSize);
	/* (fb_zc: the pixels are the scan-out pool's, not the pages after the shared state) */
	memory = s->scan != NULL ? IOSubMemoryDescriptor::withSubRange(s->scan, 0, size, kIODirectionInOut) :
	    IOSubMemoryDescriptor::withSubRange(s->memory, PAGE_SIZE, size, kIODirectionInOut);
	if (memory == NULL || size == 0 || size > MALI_BUFFER_MAX) {
		OSSafeReleaseNULL(memory);
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	request->size = size;
	request->offset = s->info.offset;
	request->rowBytes = s->info.bytesPerRow;
	request->width = s->info.width;
	request->height = s->info.height;
	request->pixelFormat = s->info.pixelFormat;
	request->planes = s->info.planeCount;
	if (request->handle == kMaliDescribe) {
		request->handle = 0;
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}
	for (uint32_t i = 0; i < MALI_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL && fBuffers[i].surface == s) {
			b = &fBuffers[i];
			request->handle = i + 1;
			break;
		}
	}
	if (b != NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnSuccess;
	}
	b = s->scan != NULL ? newBuffer(s->scan, 0, size, &request->handle, PANFROST_BO_NOEXEC) :
	    newBuffer(s->memory, PAGE_SIZE, size, &request->handle, PANFROST_BO_NOEXEC);
	if (b == NULL) {
		memory->release();
		MiniIOSurfaceDrop(s);
		return kIOReturnNoMemory;
	}
	b->memory = memory;
	b->surface = s;
	hakios_mali_tag(b->address, 2, s->info.width, s->info.height, s->info.bytesPerRow, s->info.pixelFormat,
	    (uint32_t) s->info.offset);
	return kIOReturnSuccess;
}

IOReturn
HakiosMaliUserClient::clientClose(void)
{
	IOLockLock(gMaliLock);
	for (uint32_t i = 0; fBuffers != NULL && i < MALI_BUFFERS; i++) {
		if (fBuffers[i].memory != NULL) {
			freeBuffer(&fBuffers[i]);
		}
	}
	fClosingCount = 0;
	IOLockUnlock(gMaliLock);
	if (fSubmits != 0) {
		IOLog("HakiosMali: a client goes after %u job chains, %u of them unfinished\n", fSubmits, fFailed);
	}
	terminate();
	return kIOReturnSuccess;
}

void
HakiosMaliUserClient::free(void)
{
	if (fBuffers != NULL) {
		IODelete(fBuffers, struct mali_buffer, MALI_BUFFERS);
		fBuffers = NULL;
	}
	IOUserClient::free();
}

IOReturn
HakiosMaliUserClient::clientMemoryForType(UInt32 type, IOOptionBits * options, IOMemoryDescriptor ** memory)
{
	struct mali_buffer * b;
	IOReturn ret = kIOReturnBadArgument;

	IOLockLock(gMaliLock);
	b = buffer(type);
	if (b != NULL) {
		b->memory->retain();
		*memory = b->memory;
		/* (fb_zc: the scan-out pool is no memory of the kernel's, and would be mapped as a device's: write-combined) */
		*options = b->surface != NULL && b->surface->scan != NULL ? kIOMapWriteCombineCache : 0;
		ret = kIOReturnSuccess;
	}
	IOLockUnlock(gMaliLock);
	return ret;
}

/*
 * What the programs ask of the GPU's driver, a second at a time: how many of each request and how long the driver took
 * over them (from the call's arrival here to its answer, the waits included), for the framebuffer's report once a second
 * (MiniIOMobileFramebuffer.cpp fps_log: "gpu calls:"). Which of them a frame's processor time goes into.
 */
static volatile uint32_t gCallCount[128];
static volatile uint64_t gCallNs[128];

extern "C" int hakios_mali_calls_second(char * line, unsigned long size);
extern "C" int
hakios_mali_calls_second(char * line, unsigned long size)
{
	static const struct { uint32_t selector; const char * name; } names[] = {
		{ kPanfrostSubmit, "submit" }, { kPanfrostWaitBO, "wait_bo" }, { kPanfrostCreateBO, "create_bo" },
		{ kPanfrostMmapBO, "mmap_bo" }, { kPanfrostGetParam, "get_param" }, { kPanfrostGetBOOffset, "bo_offset" },
		{ kPanfrostMadvise, "madvise" }, { kDrmGemClose, "gem_close" }, { kHakiosMaliSurfaceSeq, "surface_seq" },
		{ kHakiosMaliWait, "wait_seq" }, { kHakiosMaliSurface, "surface" }, { kHakiosMaliShow, "show" },
	};
	int at = snprintf(line, size, "gpu calls:");
	bool any = false;

	for (uint32_t s = 0; s < 128; s++) {
		uint32_t n = __atomic_exchange_n(&gCallCount[s], 0, __ATOMIC_RELAXED);
		uint64_t ns = __atomic_exchange_n(&gCallNs[s], 0, __ATOMIC_RELAXED);
		const char * name = NULL;

		if (n == 0) {
			continue;
		}
		any = true;
		for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			if (names[i].selector == s) {
				name = names[i].name;
			}
		}
		if (at < (int) size - 1) {
			at += name != NULL ? snprintf(line + at, size - (size_t) at, " %s %u (%llu us, %llu each)", name, n, ns / 1000,
			    ns / 1000 / n) : snprintf(line + at, size - (size_t) at, " %#x %u (%llu us, %llu each)", s, n, ns / 1000,
			    ns / 1000 / n);
		}
	}
	if (at < (int) size - 1) {
		snprintf(line + at, size - (size_t) at, "\n");
	}
	return any;
}

IOReturn
HakiosMaliUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    __unused IOExternalMethodDispatch * dispatch, __unused OSObject * target, __unused void * reference)
{
	uint64_t began = mach_absolute_time(), ns;
	IOReturn ret = method(selector, args);

	absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
	if (selector < 128) {
		__atomic_add_fetch(&gCallCount[selector], 1, __ATOMIC_RELAXED);
		__atomic_add_fetch(&gCallNs[selector], ns, __ATOMIC_RELAXED);
	}
	return ret;
}

/*
 * The fast way in (tools/mesa/hakios-drm/hakios.drm.c call()): IOConnectTrap6 instead of IOConnectCallStructMethod.
 * A request through the message path is a Mach message both ways, MIG's packing and IOKit's lookup of the method on
 * top of the driver's own work: on the Galaxy S10 the drawing thread spent about a quarter of its processor time in
 * mach_msg2_trap for ~2700 requests a second (submit 14 us, wait_bo 0 us of the driver's own). A trap is one system
 * call: the request's structure (the same one, at most kTrapBytes) is copied in, handed to the same externalMethod()
 * -- the counting and every check the same -- and copied back out, as the message path does.
 *   trap 0  HFT2 if this kernel has it (nothing else done)
 *   trap 2  (selector, user address of the structure, its size): the request, its IOReturn
 */
#define kHakiosMaliTrapABI      0x48465432u     /* "HFT2" */
#define kHakiosMaliTrapCaps     0
#define kHakiosMaliTrapCall     2
#define kTrapBytes              512

IOExternalTrap *
HakiosMaliUserClient::getTargetAndTrapForIndex(IOService ** targetP, UInt32 index)
{
	static IOExternalTrap traps[] = {
		{ NULL, (IOTrap) &HakiosMaliUserClient::trapCaps },
		{ NULL, NULL },
		{ NULL, (IOTrap) &HakiosMaliUserClient::trapCall },
	};

	if (index >= sizeof(traps) / sizeof(traps[0]) || traps[index].func == NULL) {
		return NULL;
	}
	*targetP = this;
	return &traps[index];
}

IOReturn
HakiosMaliUserClient::trapCaps(void *, void *, void *, void *, void *, void *)
{
	return (IOReturn) kHakiosMaliTrapABI;
}

IOReturn
HakiosMaliUserClient::trapCall(void * selector, void * data, void * size, void *, void *, void *)
{
	uint64_t buf[kTrapBytes / sizeof(uint64_t)];
	size_t bytes = (size_t) (uintptr_t) size;
	IOExternalMethodArguments args;
	IOReturn ret;

	if (bytes == 0 || bytes > sizeof(buf) || (uintptr_t) selector >= 128) {
		return kIOReturnBadArgument;
	}
	if (copyin((user_addr_t) (uintptr_t) data, buf, bytes) != 0) {
		return kIOReturnBadArgument;
	}
	bzero(&args, sizeof(args));
	args.version = kIOExternalMethodArgumentsCurrentVersion;
	args.selector = (uint32_t) (uintptr_t) selector;
	args.structureInput = buf;
	args.structureInputSize = (uint32_t) bytes;
	args.structureOutput = buf;
	args.structureOutputSize = (uint32_t) bytes;
	ret = externalMethod((uint32_t) (uintptr_t) selector, &args, NULL, NULL, NULL);
	if (args.structureOutputSize != 0 &&
	    copyout(buf, (user_addr_t) (uintptr_t) data, args.structureOutputSize < bytes ? args.structureOutputSize : bytes) != 0 &&
	    ret == kIOReturnSuccess) {
		ret = kIOReturnBadArgument;
	}
	return ret;
}

IOReturn
HakiosMaliUserClient::method(uint32_t selector, IOExternalMethodArguments * args)
{
	union {
		struct drm_gem_close close;
		struct drm_panfrost_submit submit;
		struct drm_panfrost_wait_bo wait;
		struct drm_panfrost_create_bo create;
		struct drm_panfrost_mmap_bo mmap;
		struct drm_panfrost_get_param param;
		struct drm_panfrost_get_bo_offset offset;
		struct drm_panfrost_madvise madvise;
		struct mali_show show;
		struct mali_surface surface;
		struct mali_wait waitseq;
		struct mali_surface_seq sseq;
	} r;
	size_t size = args->structureInputSize;
	struct mali_buffer * b;
	IOReturn ret = kIOReturnSuccess;

	if (args->structureInput == NULL || size > sizeof(r) || fBuffers == NULL) {
		return kIOReturnBadArgument;
	}
	if (!hakios_mali_ready()) {
		return kIOReturnNotReady;
	}
	bzero(&r, sizeof(r));
	memcpy(&r, args->structureInput, size);

	/* the two waits, without holding everybody else up */
	if (selector == kHakiosMaliWait || selector == kPanfrostWaitBO) {
		uint64_t seq = r.waitseq.seq;
		int64_t timeout = r.waitseq.timeout_ns;

		if (selector == kPanfrostWaitBO) {
			IOLockLock(gMaliLock);
			b = buffer(r.wait.handle);
			seq = b != NULL ? b->last_seq : 0;
			IOLockUnlock(gMaliLock);
			timeout = r.wait.timeout_ns;
			if (b == NULL) {
				return kIOReturnNotFound;
			}
		}
		ret = seq == 0 || hakios_mali_wait(seq, timeout > 0 ? (uint64_t) timeout : 0) ? kIOReturnSuccess : kIOReturnTimeout;
		if (selector == kPanfrostWaitBO && ret == kIOReturnSuccess && seq != 0) {
			/* the program is about to read what the GPU wrote: a surface's lines invalidated (flushSurface) */
			IOLockLock(gMaliLock);
			b = buffer(r.wait.handle);
			if (b != NULL && b->surface != NULL) {
				flushSurface(b->surface, kCacheClientRead);
			}
			IOLockUnlock(gMaliLock);
		}
		if (args->structureOutput != NULL && args->structureOutputSize >= size) {
			memcpy(args->structureOutput, &r, size);
			args->structureOutputSize = (uint32_t) size;
		}
		return ret;
	}
	IOLockLock(gMaliLock);
	if (fClosingCount != 0) {
		sweepClosing();
	}
	if (fRequests++ < 32) {                 /* the first ones a client makes, for following it from the log */
		IOLog("HakiosMali: request %#x, %zu bytes\n", selector, size);
	}
	switch (selector) {
	case kPanfrostGetParam:
		if (!hakios_mali_parameter(r.param.param, &r.param.value)) {
			ret = kIOReturnBadArgument;
		}
		break;
	case kPanfrostCreateBO:
		ret = createBO(&r.create);
		break;
	case kPanfrostMmapBO:                   /* the offset is the handle: the program maps client memory of that type */
		ret = buffer(r.mmap.handle) != NULL ? kIOReturnSuccess : kIOReturnNotFound;
		r.mmap.offset = (uint64_t) r.mmap.handle << 12;
		break;
	case kPanfrostGetBOOffset:
		b = buffer(r.offset.handle);
		ret = b != NULL ? kIOReturnSuccess : kIOReturnNotFound;
		r.offset.offset = b != NULL ? b->address : 0;
		break;
	case kPanfrostSubmit: {
		/* queued, not run here: the job's number goes back in `jc`, and every buffer it names
		 * remembers it (kPanfrostWaitBO, and no buffer is freed under a job that uses it) */
		uint64_t seq = 0;

		fSubmits++;
		gMaliSubmits++;
		/* first what the processors wrote into the surfaces it names, out to memory (flushSurface) */
		for (uint32_t i = 0; gMaliFlush && r.submit.jc != 0 && i < r.submit.bo_handle_count && i < 4096; i += 64) {
			uint32_t handles[64];
			uint32_t n = r.submit.bo_handle_count - i < 64 ? r.submit.bo_handle_count - i : 64;

			if (copyin((user_addr_t) (r.submit.bo_handles + i * sizeof(uint32_t)), handles, n * sizeof(uint32_t)) != 0) {
				break;
			}
			for (uint32_t k = 0; k < n; k++) {
				b = buffer(handles[k]);
				if (b != NULL && b->surface != NULL) {
					flushSubmit(b);
				}
			}
		}
		if (r.submit.jc != 0) {
			seq = hakios_mali_enqueue(r.submit.jc, r.submit.requirements & PANFROST_JD_REQ_FS);
		}
		for (uint32_t i = 0; seq != 0 && i < r.submit.bo_handle_count && i < 4096; i += 64) {
			uint32_t handles[64];
			uint32_t n = r.submit.bo_handle_count - i < 64 ? r.submit.bo_handle_count - i : 64;

			if (copyin((user_addr_t) (r.submit.bo_handles + i * sizeof(uint32_t)), handles, n * sizeof(uint32_t)) != 0) {
				break;
			}
			for (uint32_t k = 0; k < n; k++) {
				b = buffer(handles[k]);
				if (b != NULL) {
					b->last_seq = seq;
					if (b->surface != NULL) {
						b->surface->maliSeq = seq;      /* (HakiosMaliDrawn) */
					}
				}
			}
		}
		r.submit.jc = seq;
		break;
	}
	case kHakiosMaliSurface:
		ret = surfaceBuffer(&r.surface);
		break;
	case kHakiosMaliSurfaceSeq: {
		MiniIOSurface * surface = MiniIOSurfaceCopy(r.sseq.surface);

		if (surface != NULL) {
			/* drawing begins into a surface the display still holds (queued or being copied): what it
			 * shows would be part this frame, part the next -- counted, the first few by name */
			static uint32_t overDisplayed;

			if (r.sseq.seq == ~0ull && surface->useCount[0] != 0 && ++overDisplayed <= 8) {
				hakios_keep("HakiosMali: surface %u drawn into while the display holds it (%u so far)",
				    r.sseq.surface, overDisplayed);
			} else if (r.sseq.seq == ~0ull && surface->useCount[0] != 0 && (overDisplayed & 255) == 0) {
				hakios_keep("HakiosMali: surfaces drawn into while the display holds them: %u", overDisplayed);
			}
			surface->maliSeq = r.sseq.seq;
			MiniIOSurfaceDrop(surface);
			wakeup((caddr_t) &surface->maliSeq);
		} else {
			ret = kIOReturnNotFound;
		}
		break;
	}
	case kHakiosMaliShow: {
		struct mali_show * show = (struct mali_show *) &r;
		uint64_t bytes = (uint64_t) show->rowBytes * show->height;
		uint8_t * pixels;

		if (show->width == 0 || show->width > 4096 || show->height == 0 || show->height > 4096 ||
		    show->rowBytes < 4 * show->width || (pixels = (uint8_t *) IOMallocData(bytes)) == NULL) {
			ret = kIOReturnBadArgument;
			break;
		}
		if (copyin((user_addr_t) show->pixels, pixels, bytes) != 0) {
			ret = kIOReturnVMError;
		} else {
			MiniIOMobileFramebufferShow(pixels, show->width, show->height, show->rowBytes);
			gMaliShown++;
		}
		IOFreeData(pixels, bytes);
		break;
	}
	case kPanfrostWaitBO:                   /* (answered above, without the lock) */
		ret = buffer(r.wait.handle) != NULL ? kIOReturnSuccess : kIOReturnNotFound;
		break;
	case kPanfrostMadvise:
		r.madvise.retained = 1;
		break;
	case kDrmGemClose:
		b = buffer(r.close.handle);
		if (b != NULL) {
			closeBuffer(b);
		} else {
			ret = kIOReturnNotFound;
		}
		break;
	default:
		IOLog("HakiosMali: request %#x (%zu bytes) is not known here\n", selector, size);
		ret = kIOReturnUnsupported;
		break;
	}
	IOLockUnlock(gMaliLock);

	if (args->structureOutput != NULL && args->structureOutputSize >= size) {
		memcpy(args->structureOutput, &r, size);
		args->structureOutputSize = (uint32_t) size;
	}
	return ret;
}
