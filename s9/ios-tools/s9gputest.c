/*
 * s9gputest: userland test for SweetGPU IOKit driver + Adreno 630 SMMU CB1.
 *
 * Tests:
 *   1. Open IOServiceMatching("SweetGPU") user client.
 *   2. Query kMsmGetParam (CHIP_ID, GMEM_SIZE, MAX_FREQ, HIGHEST_BANK_BIT, TIMESTAMP).
 *   3. Allocate a 64 KiB buffer via kMsmGemNew, query GPU IOVA, map via IOConnectMapMemory.
 *   4. Submit an IB1 PM4 packet via kMsmGemSubmit (CP_MEM_WRITE marker + 2D fill blit),
 *      wait via kMsmWaitFence, verify marker and rendered pixels from CPU.
 *   5. Create a 64x64 IOSurface, import via kSweetSurfaceBuf (0x7e), render into it
 *      from the GPU via IB1, wait via kMsmWaitFence, and verify pixels via IOSurfaceLock.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOServiceClose(io_connect_t connect);
extern kern_return_t IOConnectCallStructMethod(mach_port_t connection, uint32_t selector,
    const void *inputStruct, size_t inputStructCnt, void *outputStruct, size_t *outputStructCnt);
extern kern_return_t IOConnectMapMemory(io_connect_t connect, uint32_t memoryType, task_port_t intoTask,
    mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, uint32_t options);
extern kern_return_t IOConnectUnmapMemory(io_connect_t connect, uint32_t memoryType, task_port_t fromTask,
    mach_vm_address_t atAddress);
extern kern_return_t IOObjectRelease(io_object_t object);

#define kIOMapAnywhere          0x00000001u

enum {
	kDrmGemClose        = 0x09,
	kMsmGetParam        = 0x40,
	kMsmGemNew          = 0x42,
	kMsmGemInfo         = 0x43,
	kMsmGemSubmit       = 0x46,
	kMsmWaitFence       = 0x47,
	kSweetSurfaceBuf    = 0x7e,
};

#define MSM_INFO_GET_IOVA       1u
#define MSM_SUBMIT_CMD_BUF      1u

struct msm_timespec { int64_t seconds, nanoseconds; };
struct msm_param { uint32_t pipe, param; uint64_t value; uint32_t len, pad; };
struct msm_gem_new { uint64_t size; uint32_t flags, handle; };
struct msm_gem_info { uint32_t handle, info; uint64_t value; uint32_t len, pad; };
struct msm_gem_submit_cmd { uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs; uint64_t relocs; };
struct msm_gem_submit_bo { uint32_t flags, handle; uint64_t presumed; };
struct msm_gem_submit {
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct msm_wait_fence { uint32_t fence, flags; struct msm_timespec timeout; uint32_t queueid; };
struct sweet_gpu_surface {
	uint32_t surface, handle;
	uint64_t size;
	uint32_t offset, rowBytes;
	uint32_t width, height, pixelFormat, planes;
};

static inline uint32_t
odd_parity(uint32_t v)
{
	v ^= v >> 16;
	v ^= v >> 8;
	v ^= v >> 4;
	v ^= v >> 2;
	v ^= v >> 1;
	return (v & 1u) ^ 1u;
}

static uint32_t
build_2d_ib(uint32_t *ib, uint64_t marker_va, uint32_t marker_val,
    uint64_t dst_va, uint32_t w, uint32_t h, uint32_t pitch64,
    uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
	uint32_t n = 0;
#define PUSH(v) do { ib[n++] = (v); } while (0)
#define P4(reg, val) do { \
	PUSH((4u << 28) | 1u | (odd_parity(1u) << 7) | ((uint32_t)(reg) << 8) | (odd_parity((uint32_t)(reg)) << 27)); \
	PUSH((val)); \
} while (0)
#define P4_2(reg, x, y) do { \
	PUSH((4u << 28) | 2u | (odd_parity(2u) << 7) | ((uint32_t)(reg) << 8) | (odd_parity((uint32_t)(reg)) << 27)); \
	PUSH((x)); PUSH((y)); \
} while (0)
#define P4_4(reg, x, y, z, wv) do { \
	PUSH((4u << 28) | 4u | (odd_parity(4u) << 7) | ((uint32_t)(reg) << 8) | (odd_parity((uint32_t)(reg)) << 27)); \
	PUSH((x)); PUSH((y)); PUSH((z)); PUSH((wv)); \
} while (0)
#define P7(cmd, cnt) do { \
	PUSH((7u << 28) | (cnt) | (odd_parity((cnt)) << 15) | ((uint32_t)(cmd) << 16) | (odd_parity((uint32_t)(cmd)) << 23)); \
} while (0)

	if (marker_va != 0) {
		P7(0x3du, 3u);
		PUSH((uint32_t)marker_va);
		PUSH((uint32_t)(marker_va >> 32));
		PUSH(marker_val);
	}
	P7(0x3du, 3u);
	PUSH((uint32_t)(dst_va + 0x100u));
	PUSH((uint32_t)((dst_va + 0x100u) >> 32));
	PUSH(0xCAFE4000u);
	P7(0x63u, 1u);
	PUSH(0u);
	P4(0x8e07u, 0x10000004u);
	P4(0x8405u, 0u);
	P4(0x8406u, ((w - 1u) & 0x3fffu) | (((h - 1u) & 0x3fffu) << 16));
	P4_4(0x8c2cu, r, g, b, a);
	P4(0x8c00u, (1u << 7) | (0x30u << 8) | (0xfu << 20) | (0x10u << 24));
	P4(0x8400u, (1u << 7) | (0x30u << 8) | (0xfu << 20) | (0x10u << 24));
	P4(0xacc0u, 1u | (0x30u << 3) | (0xfu << 12));
	P4(0x8c01u, 0u);
	P4(0x8c17u, 0x430u);
	P4_2(0x8c18u, (uint32_t)dst_va, (uint32_t)(dst_va >> 32));
	P4(0x8c1au, pitch64);
	P7(0x26u, 0u);
	P7(0x2cu, 1u);
	PUSH(3u);
	if (marker_va != 0) {
		P7(0x46u, 4u);
		PUSH(0x1du);
		PUSH((uint32_t)(marker_va + 4u));
		PUSH((uint32_t)((marker_va + 4u) >> 32));
		PUSH(0xCAFE1D1Du);
	}
	P7(0x26u, 0u);
#undef PUSH
#undef P4
#undef P4_2
#undef P4_4
#undef P7
	return n;
}

static kern_return_t
call_struct(io_connect_t conn, uint32_t sel, void *s, size_t sz)
{
	size_t out_sz = sz;
	return IOConnectCallStructMethod(conn, sel, s, sz, s, &out_sz);
}

static int
wait_fence(io_connect_t conn, uint32_t fence)
{
	mach_timebase_info_data_t tb = { 0, 0 };
	mach_timebase_info(&tb);
	uint64_t now_ns = (mach_continuous_time() * tb.numer) / tb.denom + 3000000000ULL;
	struct msm_wait_fence w = {
		.fence = fence,
		.timeout = { .seconds = (int64_t)(now_ns / 1000000000ULL), .nanoseconds = (int64_t)(now_ns % 1000000000ULL) },
	};
	kern_return_t kr = call_struct(conn, kMsmWaitFence, &w, sizeof(w));
	if (kr != KERN_SUCCESS) {
		printf("s9gputest: wait_fence(%u) failed kr=0x%x\n", fence, kr);
		return -1;
	}
	return 0;
}

int
main(void)
{
	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("SweetGPU"));
	if (svc == 0) {
		printf("s9gputest: SweetGPU service not found\n");
		return 1;
	}
	io_connect_t conn = 0;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || conn == 0) {
		printf("s9gputest: IOServiceOpen failed kr=0x%x\n", kr);
		return 1;
	}

	const uint32_t params[] = { 0x03, 0x02, 0x04, 0x10, 0x05 };
	const char *names[] = { "CHIP_ID", "GMEM_SIZE", "MAX_FREQ", "HIGHEST_BANK_BIT", "TIMESTAMP" };
	for (size_t i = 0; i < 5; i++) {
		struct msm_param p = { .param = params[i] };
		kr = call_struct(conn, kMsmGetParam, &p, sizeof(p));
		printf("s9gputest: param %-16s kr=0x%x val=0x%llx (%llu)\n",
		    names[i], kr, (unsigned long long)p.value, (unsigned long long)p.value);
		if (kr != KERN_SUCCESS) {
			IOServiceClose(conn);
			return 2;
		}
	}

	struct msm_gem_new gn = { .size = 65536 };
	kr = call_struct(conn, kMsmGemNew, &gn, sizeof(gn));
	if (kr != KERN_SUCCESS || gn.handle == 0) {
		printf("s9gputest: gemNew failed kr=0x%x\n", kr);
		IOServiceClose(conn);
		return 3;
	}
	struct msm_gem_info gi = { .handle = gn.handle, .info = MSM_INFO_GET_IOVA };
	kr = call_struct(conn, kMsmGemInfo, &gi, sizeof(gi));
	if (kr != KERN_SUCCESS || gi.value == 0) {
		printf("s9gputest: gemInfo IOVA failed kr=0x%x\n", kr);
		IOServiceClose(conn);
		return 4;
	}
	mach_vm_address_t map_addr = 0;
	mach_vm_size_t map_size = 0;
	kr = IOConnectMapMemory(conn, gn.handle, mach_task_self(), &map_addr, &map_size, kIOMapAnywhere);
	if (kr != KERN_SUCCESS || map_addr == 0) {
		printf("s9gputest: IOConnectMapMemory failed kr=0x%x\n", kr);
		IOServiceClose(conn);
		return 5;
	}
	printf("s9gputest: GEM handle=%u iova=0x%llx cpu=%p size=%llu\n",
	    gn.handle, (unsigned long long)gi.value, (void *)(uintptr_t)map_addr, (unsigned long long)map_size);

	volatile uint32_t *bo = (volatile uint32_t *)(uintptr_t)map_addr;
	bo[0x2000 / 4] = 0x11112222u;
	for (uint32_t i = 0; i < 64 * 64; i++) {
		bo[0x4000 / 4 + i] = 0xdeadbeefu;
	}

	uint32_t ib_words[64];
	uint32_t nw = build_2d_ib(ib_words, gi.value + 0x2000, 0xCAFE2026u,
	    gi.value + 0x4000, 64, 64, 4, 0x11u, 0xeeu, 0x22u, 0xffu);
	for (uint32_t i = 0; i < nw; i++) {
		bo[i] = ib_words[i];
	}
	__asm__ volatile("dsb sy" ::: "memory");

	struct msm_gem_submit_bo sbo = { .handle = gn.handle, .presumed = gi.value };
	struct msm_gem_submit_cmd scmd = {
		.type = MSM_SUBMIT_CMD_BUF,
		.submit_idx = 0,
		.submit_offset = 0,
		.size = nw * 4u,
	};
	struct msm_gem_submit sub = {
		.nr_bos = 1,
		.nr_cmds = 1,
		.bos = (uint64_t)(uintptr_t)&sbo,
		.cmds = (uint64_t)(uintptr_t)&scmd,
	};
	kr = call_struct(conn, kMsmGemSubmit, &sub, sizeof(sub));
	if (kr != KERN_SUCCESS || sub.fence == 0) {
		printf("s9gputest: GEM submit failed kr=0x%x\n", kr);
		return 6;
	}
	if (wait_fence(conn, sub.fence) != 0) {
		return 7;
	}
	__asm__ volatile("dsb ld" ::: "memory");
	uint32_t marker = bo[0x2000 / 4];
	uint32_t marker_ccu = bo[0x2004 / 4];
	uint32_t dst_mw = bo[(0x4000 + 0x100) / 4];
	uint32_t px0 = bo[0x4000 / 4];
	uint32_t px_last = bo[0x4000 / 4 + 4095];
	printf("s9gputest: GEM IB1 fence=%u marker=0x%08x ccu=0x%08x dst_mw=0x%08x px0=0x%08x px_last=0x%08x\n",
	    sub.fence, marker, marker_ccu, dst_mw, px0, px_last);

	int rc = (marker == 0xCAFE2026u && px0 == px_last && px0 != 0xdeadbeefu) ? 0 : 8;

	/* Test IOSurface import + GPU 2D fill directly into IOSurface. */
	CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	int w = 64, h = 64, bpe = 4, fmt = 'BGRA';
	CFNumberRef cw = CFNumberCreate(NULL, kCFNumberIntType, &w);
	CFNumberRef ch = CFNumberCreate(NULL, kCFNumberIntType, &h);
	CFNumberRef cbpe = CFNumberCreate(NULL, kCFNumberIntType, &bpe);
	CFNumberRef cfmt = CFNumberCreate(NULL, kCFNumberIntType, &fmt);
	CFDictionarySetValue(props, kIOSurfaceWidth, cw);
	CFDictionarySetValue(props, kIOSurfaceHeight, ch);
	CFDictionarySetValue(props, kIOSurfaceBytesPerElement, cbpe);
	CFDictionarySetValue(props, kIOSurfacePixelFormat, cfmt);
	CFRelease(cw); CFRelease(ch); CFRelease(cbpe); CFRelease(cfmt);
	IOSurfaceRef surf = IOSurfaceCreate(props);
	CFRelease(props);
	if (surf == NULL) {
		printf("s9gputest: IOSurfaceCreate failed\n");
		return 9;
	}

	uint32_t sid = IOSurfaceGetID(surf);
	size_t sbpr = IOSurfaceGetBytesPerRow(surf);
	struct sweet_gpu_surface gs = { .surface = sid };
	kr = call_struct(conn, kSweetSurfaceBuf, &gs, sizeof(gs));
	if (kr != KERN_SUCCESS || gs.handle == 0) {
		printf("s9gputest: surfaceBuffer(%u) failed kr=0x%x\n", sid, kr);
		CFRelease(surf);
		return 10;
	}
	struct msm_gem_info sgi = { .handle = gs.handle, .info = MSM_INFO_GET_IOVA };
	kr = call_struct(conn, kMsmGemInfo, &sgi, sizeof(sgi));
	if (kr != KERN_SUCCESS || sgi.value == 0) {
		printf("s9gputest: surface IOVA failed kr=0x%x\n", kr);
		CFRelease(surf);
		return 11;
	}

	nw = build_2d_ib(ib_words, gi.value + 0x2000, 0xCAFE5050u,
	    sgi.value, 64, 64, (uint32_t)(sbpr / 64u), 0x33u, 0x44u, 0x55u, 0xaau);
	for (uint32_t i = 0; i < nw; i++) {
		bo[i] = ib_words[i];
	}
	__asm__ volatile("dsb sy" ::: "memory");

	struct msm_gem_submit_bo sbos[2] = {
		{ .handle = gn.handle, .presumed = gi.value },
		{ .handle = gs.handle, .presumed = sgi.value },
	};
	scmd.size = nw * 4u;
	sub.nr_bos = 2;
	sub.nr_cmds = 1;
	sub.bos = (uint64_t)(uintptr_t)sbos;
	sub.cmds = (uint64_t)(uintptr_t)&scmd;
	kr = call_struct(conn, kMsmGemSubmit, &sub, sizeof(sub));
	if (kr != KERN_SUCCESS || sub.fence == 0 || wait_fence(conn, sub.fence) != 0) {
		printf("s9gputest: IOSurface submit/wait failed kr=0x%x\n", kr);
		CFRelease(surf);
		return 12;
	}

	IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
	const volatile uint32_t *spx = (const volatile uint32_t *)IOSurfaceGetBaseAddress(surf);
	uint32_t spx0 = spx[0];
	uint32_t spx_last = spx[(sbpr / 4u) * 63u + 63u];
	IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
	printf("s9gputest: IOSurface id=%u iova=0x%llx bpr=%zu fence=%u spx0=0x%08x spx_last=0x%08x\n",
	    sid, (unsigned long long)sgi.value, sbpr, sub.fence, spx0, spx_last);

	if (spx0 == 0 || spx0 != spx_last || (spx0 >> 24) != 0xaau) {
		rc = 13;
	}

	struct { uint32_t handle, pad; } cl = { .handle = gs.handle };
	call_struct(conn, kDrmGemClose, &cl, sizeof(cl));
	cl.handle = gn.handle;
	call_struct(conn, kDrmGemClose, &cl, sizeof(cl));
	IOConnectUnmapMemory(conn, gn.handle, mach_task_self(), map_addr);
	CFRelease(surf);
	IOServiceClose(conn);
	printf("s9gputest: %s (rc=%d)\n", rc == 0 ? "PASS" : "FAIL", rc);
	return rc;
}

