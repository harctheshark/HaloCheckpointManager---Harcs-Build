#include "pch.h"
#include "UncapPortalTraversal.h"
#include "IMCCStateHook.h"
#include "IMessagesGUI.h"
#include "SettingsStateAndEvents.h"
#include "RuntimeExceptionHandler.h"
#include "H2QuietWindow.h"
#include "H2SafeWrite.h"
#include <Windows.h>
#include <atomic>
#include <mutex>
#include <vector>
#include <cstring>

// ================================================================================================================================
//  Halo 2 (MCC halo2.dll 1.3528) - portal traversal: the near-plane portal facing fix, and the working stack 1024 -> 4096.
//
//  WHAT THE GAME DOES (read in the disassembly; the RVAs are 1.3528's, the code here finds them by signature):
//    region builder  +0x7993A0  per projection: an empty working stack, a transformed-portal cache, a per-cluster list and
//                               an index queue - all LOCALS, frame 0x75D40. Seeds the stack with the camera's cluster,
//                               then calls:
//      traverse      +0x7982D0  breadth-first walk through the portals; one working portal (0x78 bytes) per path step
//      transform     +0x798BD0  projects a portal once; its points go on the cache's point stack
//      merge         +0x798070  per cluster, drops working portals whose screen rectangle another one covers
//      add           +0x797E00  one view volume per surviving working portal (512 per region, 128 clusters)
//    The stacks are sized 1024 portals and 1024*20 = 20480 points. When a portal does not fit, that branch of the walk is
//    simply not followed, and everything seen through it is not drawn.
//
//  WHY IT OVERFLOWS
//    a portal whose PLANE is within 1/64 wu of the camera is marked "degenerate" - crossable both ways, its outline
//    replaced by a screen rectangle - even when the camera is nowhere near the portal itself. A sheet of coplanar portals
//    (03b New Mombasa, earthcity_4: 67 floor portals in one plane) then lets paths zig-zag through it: about 20,000 paths
//    for 35 clusters, against ~100 just outside that 1/64. No capacity fixes that.
//
//  WHAT THIS DOES
//    * portal facing: within 1/64 of the plane, a portal the camera is NOT over (and that still has 3+ points after the
//      near clip) is given a side (by the sign of the distance), so it is crossed one way only; its grown screen box is
//      kept. The portal the camera is standing in stays degenerate, as before - that is what the threshold is for
//      (walking through portals).
//    * the region builder's first instruction becomes a jump to regionFromProjections() below, which does the same steps
//      with static buffers sized for kPortals. A detour (rather than growing the frame) because 4096 portals need about
//      1.8 MB - more than a thread stack - and the function's ~40 frame-relative accesses would all have to be rewritten.
//    * the capacity constants inside traverse / transform are raised to match (immediates and one displacement);
//    * the four places that walk a cluster's list to find an entry they already hold (leftovers of an assert) are
//      short-circuited - with thousands of portals that walk made the merge step cubic.
//  All of it is written, and taken back, in ONE quiet window (H2QuietWindow.h): the builder and the functions it calls
//  must change together, and no thread may be inside them.
//
//  It composes with Uncap Cluster Limit, which moves the region's index / volume arrays by patching displacements in the
//  builder: those two displacements are read from the builder's code on every call.
// ================================================================================================================================

namespace
{
	constexpr int32_t kPortals = 4096;              // power of two (the queue wraps with a mask), below 32767 (16-bit indices)
	constexpr int32_t kPoints = kPortals * 20;      // the game's own ratio; a push needs 64 free

	constexpr size_t kPortalStride = 0x78;          // working portal
	constexpr size_t kPointCountAt = 8 + kPortals * kPortalStride;                  // in the working stack
	constexpr size_t kStackBytes = kPointCountAt + 4 + (size_t)kPoints * 8;
	constexpr size_t kCacheBytes = 0x606C + (size_t)kPoints * 8;                    // 512 transformed portals + points
	constexpr size_t kClusterListBytes = 0x440 + (size_t)kPortals * 2;              // flags[512 bits], first[512], next[kPortals]
	constexpr size_t kQueueBytes = 8 + (size_t)kPortals * 2;                        // read, write, indices
	constexpr size_t kProjectionStride = 0x1BC;

	// ---------------------------------------------------------------- the game's functions and globals (set before the jump is)
	typedef bool(__fastcall* TraverseFn)(int32_t projection, int32_t cluster, void* stack, void* clusterList, void* queue, void* cache, void* projections);
	typedef void(__fastcall* MergeFn)(void* clusterList, void* stack);
	typedef bool(__fastcall* AddFn)(void* clusterList, void* stack, int32_t* clustersToRegion, void* projections, int32_t projection, void* region, int32_t portal, int32_t cluster);
	typedef void(__fastcall* SortFn)(void* indices, int32_t count, void* compare, void* region);

	struct Game
	{
		uintptr_t builder = 0;
		TraverseFn traverse = nullptr;
		MergeFn merge = nullptr;
		AddFn add = nullptr;
		SortFn sort = nullptr;
		void* compare = nullptr;
		uint8_t** structureBsp = nullptr;            // the current structure_bsp
		uintptr_t* tagBase = nullptr;                // tag block address resolution (two bases)
		uintptr_t* mapBase = nullptr;
	};

	struct Buffers
	{
		uint8_t* stack = nullptr;
		uint8_t* cache = nullptr;
		uint8_t* clusterList = nullptr;
		uint8_t* queue = nullptr;
	};

	Game gGame;
	Buffers gBuffers;
	SRWLOCK gRunLock = SRWLOCK_INIT;                 // the buffers are shared: one region build at a time
	std::atomic<uint32_t> gPeakPortals{ 0 }, gOverflows{ 0 }, gRegionFull{ 0 };
	ULONGLONG gNextReport = 0;                       // under gRunLock

	uint8_t* tagAddress(int32_t a)
	{
		if (a == -1) return nullptr;
		if (a < 0) return (uint8_t*)(*gGame.tagBase + (uint32_t)(a & 0x7FFFFFFF));
		return (uint8_t*)(*gGame.mapBase + (intptr_t)a);
	}

	// ---------------------------------------------------------------- the replacement for the region builder
	// Arguments as the game passes them (ignorePortalVolumes and renderedCamera are unused in the release build).
	void __fastcall regionFromProjections(int32_t projectionCount, uint8_t* projections, int32_t initialCluster,
		uint8_t /*ignorePortalVolumes*/, uint8_t /*renderedCamera*/, uint8_t* region)
	{
		const uint32_t indicesAt = *(const uint32_t*)(gGame.builder + 0x458);       // 0x1770, or Uncap Cluster Limit's
		const uint32_t volumeCountAt = *(const uint32_t*)(gGame.builder + 0x66);    // 0x1970, or Uncap Cluster Limit's

		*(uint16_t*)region = (uint16_t)projectionCount;
		if (projections != region + 4) memcpy(region + 4, projections, (size_t)projectionCount * kProjectionStride);
		*(uint16_t*)(region + 0xA6C) = 0;               // cluster count
		*(uint16_t*)(region + volumeCountAt) = 0;

		if (initialCluster != -1)
		{
			AcquireSRWLockExclusive(&gRunLock);
			uint8_t* const structure = *gGame.structureBsp;
			uint8_t* const stack = gBuffers.stack;
			uint8_t* const cache = gBuffers.cache;
			uint8_t* const list = gBuffers.clusterList;
			uint8_t* const queue = gBuffers.queue;

			int32_t clustersToRegion[512];
			memset(clustersToRegion, 0xFF, sizeof(clustersToRegion));

			uint8_t* projection = projections;
			for (int32_t p = 0; p < projectionCount; ++p, projection += kProjectionStride)
			{
				// empty working stack, transformed-portal cache and per-cluster list
				*(int32_t*)stack = 0;
				int32_t& pointCount = *(int32_t*)(stack + kPointCountAt);
				pointCount = 0;

				*(uint8_t**)(cache + 0x00) = structure;
				*(uint8_t**)(cache + 0x08) = tagAddress(*(const int32_t*)(structure + 0x18));   // collision bsp
				*(uint8_t**)(cache + 0x10) = projection;
				*(uint64_t*)(cache + 0x18) = 0;                                                  // clip plane n.x, n.y
				*(float*)(cache + 0x20) = -1.0f;                                                 // n.z
				*(float*)(cache + 0x24) = 0.0f;                                                  // d
				memset(cache + 0x28, 0, (size_t)((*(const int32_t*)(structure + 0x5C) + 31) >> 5) * 4);
				memset(cache + 0x68, 0, 0x6000);
				*(int32_t*)(cache + 0x6068) = 0;

				memset(list, 0, (size_t)((*(const int32_t*)(structure + 0x9C) + 31) >> 5) * 4);

				// the seed: the whole frustum, in the camera's cluster
				const int32_t seed = (*(int32_t*)stack)++;
				uint8_t* const portal = stack + 8 + seed * kPortalStride;
				*(int32_t*)(portal + 0x00) = p;
				*(int32_t*)(portal + 0x04) = -1;                        // parent, portal
				*(uint16_t*)(portal + 0x08) = (uint16_t)initialCluster;
				*(int16_t*)(portal + 0x0A) = -1;                        // created volume
				*(int32_t*)(portal + 0x34) = -1;                        // killed by
				memcpy(portal + 0x10, projection + 0xA0, 16);           // bounds
				uint8_t* const points = stack + kPointCountAt + 4 + (size_t)pointCount * 8;
				const int32_t n = *(const int32_t*)(projection + 0x198);
				*(uint8_t**)(portal + 0x28) = points;
				pointCount += n;
				memcpy(points, projection + 0x19C, (size_t)n * 8);
				*(uint16_t*)(portal + 0x20) = (uint16_t)n;
				*(float*)(portal + 0x30) = 0.0f;                        // nearest z
				memset(portal + 0x38, 0, 64);                           // portals passed through

				const int32_t c = (int16_t)initialCluster;
				uint32_t& word = ((uint32_t*)list)[c >> 5];
				const uint32_t bit = 1u << (c & 31);
				uint16_t* const first = (uint16_t*)(list + 0x40);
				uint16_t* const next = (uint16_t*)(list + 0x440);
				next[seed] = (word & bit) ? first[c] : (uint16_t)0xFFFF;
				first[c] = (uint16_t)seed;
				word |= bit;

				((int32_t*)queue)[0] = 0;
				((int32_t*)queue)[1] = 1;
				*(uint16_t*)(queue + 8) = (uint16_t)seed;

				if (!gGame.traverse(p, initialCluster, stack, list, queue, cache, projections)) gOverflows.fetch_add(1, std::memory_order_relaxed);
				const int32_t count = *(const int32_t*)stack;
				if ((uint32_t)count > gPeakPortals.load(std::memory_order_relaxed)) gPeakPortals.store((uint32_t)count, std::memory_order_relaxed);

				gGame.merge(list, stack);

				// one region entry per cluster, at its list head's turn
				for (int32_t i = 0; i < count; ++i)
				{
					const int32_t cluster = *(const int16_t*)(stack + 8 + i * kPortalStride + 0x08);
					const bool listed = (((const uint32_t*)list)[cluster >> 5] >> (cluster & 31)) & 1;
					const int32_t head = listed ? (int32_t)(int16_t)first[cluster] : -1;
					if (i == head && !gGame.add(list, stack, clustersToRegion, projections, p, region, i, cluster))
					{
						gRegionFull.fetch_add(1, std::memory_order_relaxed);
						break;
					}
				}
			}

			const ULONGLONG now = GetTickCount64();
			if (now >= gNextReport)
			{
				gNextReport = now + 10000;
				PLOG_DEBUG << "[UncapPortalTraversal] peak working portals " << gPeakPortals.load() << " of " << kPortals
					<< " (stock 1024), stack overflows " << gOverflows.load() << ", region full (clusters / volumes) " << gRegionFull.load();
			}
			ReleaseSRWLockExclusive(&gRunLock);
		}

		gGame.sort(region + indicesAt, (int16_t)*(const uint16_t*)(region + 0xA6C), gGame.compare, region);
	}

	// ================================================================================================ finding the code
	// The one match of `pattern` ("48 8B ?? ..") in the module's .text, or 0 when there is none or more than one.
	uintptr_t findUnique(uintptr_t base, const char* pattern)
	{
		std::vector<int> want;
		for (const char* s = pattern; *s; )
		{
			if (*s == ' ') { ++s; continue; }
			if (*s == '?') { want.push_back(-1); s += 2; continue; }
			want.push_back((int)strtoul(s, nullptr, 16)); s += 2;
		}
		const auto* dos = (const IMAGE_DOS_HEADER*)base;
		const auto* nt = (const IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
		const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
		for (int s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++section)
		{
			if (memcmp(section->Name, ".text", 6) != 0) continue;
			const uint8_t* const lo = (const uint8_t*)(base + section->VirtualAddress);
			const size_t size = section->Misc.VirtualSize;
			uintptr_t found = 0;
			for (size_t i = 0; i + want.size() <= size; ++i)
			{
				if (lo[i] != (uint8_t)want[0]) continue;
				size_t k = 1;
				while (k < want.size() && (want[k] < 0 || lo[i + k] == (uint8_t)want[k])) ++k;
				if (k != want.size()) continue;
				if (found) return 0;
				found = (uintptr_t)(lo + i);
			}
			return found;
		}
		return 0;
	}

	uintptr_t relativeTarget(uintptr_t field) { int32_t rel; memcpy(&rel, (const void*)field, 4); return field + 4 + rel; }

	// ================================================================================================ the patch
	struct Write { uintptr_t addr; uint8_t len; uint8_t orig[16]; uint8_t patch[16]; };

	// INSIDE a quiet window: memory only. 0 = done; 1 = the image is gone or a site changed (nothing written);
	// 2 = a write failed and everything was put back; 3 = ...and putting it back failed too.
	int swapWindow(uintptr_t base, const Write* w, size_t n, bool apply)
	{
		if (n == 0 || !h2safe::moduleMappedAt(base)) return 1;
		for (size_t i = 0; i < n; ++i) if (!h2safe::equals(w[i].addr, apply ? w[i].orig : w[i].patch, w[i].len)) return 1;
		size_t i = 0;
		while (i < n && h2safe::patch(w[i].addr, apply ? w[i].patch : w[i].orig, w[i].len)) ++i;
		if (i == n) return 0;
		bool back = true;
		for (size_t k = i + 1; k-- > 0;) back = h2safe::patch(w[k].addr, apply ? w[k].orig : w[k].patch, w[k].len) && back;
		return back ? 2 : 3;
	}

	// Process-lifetime state: the jump in halo2.dll must be remembered even if a feature object could not remove it.
	class Patcher
	{
		uintptr_t base = 0;
		bool applied = false;
		uint8_t* cave = nullptr;          // jmp [rip] -> regionFromProjections, within 2 GB of halo2.dll; kept for the process
		uintptr_t caveFor = 0;            // the halo2.dll base it was placed near
		std::vector<Write> writes;        // the jump is the LAST one

		static constexpr size_t kCaveSize = 0x1000;
		static constexpr size_t kSlot = 0x20, kStubSave = 0x40, kStubFacing = 0x80;   // offsets in the cave

		[[noreturn]] void notStock(const char* what)
		{
			throw HCMRuntimeException(std::format("Uncap Portal Traversal: halo2.dll is not build 1.3528, or something else changed it ({}) - nothing was changed", what));
		}

		uint8_t* allocNear(uintptr_t target)
		{
			SYSTEM_INFO si; GetSystemInfo(&si);
			const uintptr_t step = si.dwAllocationGranularity, start = target & ~(step - 1);
			for (uintptr_t p = start - step; p > start - 0x70000000ULL && p > 0x10000; p -= step)
				if (void* m = VirtualAlloc((void*)p, kCaveSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return (uint8_t*)m;
			for (uintptr_t p = start + 0x4000000; p < start + 0x70000000ULL; p += step)
				if (void* m = VirtualAlloc((void*)p, kCaveSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return (uint8_t*)m;
			return nullptr;
		}

		// `expect` = the bytes the site must hold now
		void plan(uintptr_t addr, const void* expect, const void* ours, size_t len, const char* what)
		{
			Write w{}; w.addr = addr; w.len = (uint8_t)len;
			if (!h2safe::copy(w.orig, (const void*)addr, len) || memcmp(w.orig, expect, len) != 0) notStock(what);
			memcpy(w.patch, ours, len);
			writes.push_back(w);
		}
		void plan32(uintptr_t addr, uint32_t stock, uint32_t ours, const char* what) { plan(addr, &stock, &ours, 4, what); }

		// a tiny assembler for the two facing stubs
		struct Code
		{
			uint8_t* at;
			void put(std::initializer_list<uint8_t> b) { for (uint8_t c : b) *at++ = c; }
			// opcode bytes, then a rel32 that reaches `target`
			void rel(std::initializer_list<uint8_t> opcode, uintptr_t target)
			{
				put(opcode);
				const int32_t r = (int32_t)(target - ((uintptr_t)at + 4));
				memcpy(at, &r, 4); at += 4;
			}
		};

		// The portal transform: xmm2 = signed distance camera-to-plane at +0x1CB, where |xmm2| <= 1/64.
		//   stock:  camera over the portal -> degenerate, outline = the whole view; else (points > 0) degenerate, outline =
		//           its screen box grown by 1/256
		//   ours:   the same outlines, but in the second case with 3+ points the portal gets a SIDE (below / above by the
		//           sign of the distance, as farther from the plane), so it can only be crossed away from the camera. That
		//           is what stops the zig-zag; keeping the grown box keeps everything stock could see through an edge-on portal.
		void planFacing(uintptr_t transform)
		{
			const uintptr_t slot = (uintptr_t)cave + kSlot, saveStub = (uintptr_t)cave + kStubSave, sideStub = (uintptr_t)cave + kStubFacing;
			const uintptr_t atBoxDone = transform + 0x72A, after = transform + 0x732;

			const uint8_t afterCall[] = { 0x88, 0x84, 0x24, 0x98, 0x06, 0x00, 0x00, 0x84, 0xC0 };
			const uint8_t boxTail[] = { 0xF3, 0x41, 0x0F, 0x11, 0x81, 0x84, 0x00, 0x00, 0x00 };   // the last grown bound
			float threshold = 0;
			if (!h2safe::equals(transform + 0x1D6, afterCall, sizeof(afterCall)) || !h2safe::equals(transform + 0x19C, "\x0F\x2F\x0D", 3)
				|| !h2safe::equals(transform + 0x714, boxTail, sizeof(boxTail))
				|| !h2safe::copy(&threshold, (const void*)relativeTarget(transform + 0x19F), 4) || threshold != 0.015625f)
				notStock("portal facing");

			Code save{ cave + kStubSave };
			save.rel({ 0xF3, 0x0F, 0x11, 0x15 }, slot);                 // movss [slot], xmm2   (the call below destroys it)
			save.put({ 0x48, 0x8B, 0xD6, 0x48, 0x8B, 0xCB });           // mov rdx, rsi / mov rcx, rbx   (replaced)
			save.rel({ 0xE9 }, transform + 0x1D1);                      // back to the call

			// ax = the box's point count, about to overwrite the clipped point count. Farther than 1/64 a portal is only
			// degenerate with 1-2 points, so 3+ here means the near-plane path, and the slot holds this portal's distance.
			Code side{ cave + kStubFacing };
			side.put({ 0x66, 0x83, 0xBC, 0x1F, 0x88, 0x00, 0x00, 0x00, 0x03 });   // cmp word [rdi+rbx+88h], 3
			side.put({ 0x7C, 0x13 });                                             // jl store   (skips the 19 bytes below)
			side.put({ 0x0F, 0x57, 0xC0 });                                       // xorps xmm0, xmm0
			side.rel({ 0x0F, 0x2F, 0x05 }, slot);                                 // comiss xmm0, [slot]
			side.put({ 0x0F, 0x96, 0xC1, 0xFE, 0xC1 });                           // setbe cl / inc cl    (1 below, 2 above)
			side.put({ 0x88, 0x4C, 0x1F, 0x6C });                                 // mov [rdi+rbx+6Ch], cl
			side.put({ 0x66, 0x89, 0x84, 0x1F, 0x88, 0x00, 0x00, 0x00 });         // store: mov [rdi+rbx+88h], ax   (replaced)
			side.rel({ 0xE9 }, after);

			const uint8_t stockA[6] = { 0x48, 0x8B, 0xD6, 0x48, 0x8B, 0xCB };
			uint8_t jumpA[6] = { 0xE9, 0, 0, 0, 0, 0x90 };
			int32_t r = (int32_t)(saveStub - (transform + 0x1CB + 5));
			memcpy(jumpA + 1, &r, 4);
			plan(transform + 0x1CB, stockA, jumpA, 6, "portal facing (distance)");

			const uint8_t stockB[8] = { 0x66, 0x89, 0x84, 0x1F, 0x88, 0x00, 0x00, 0x00 };
			uint8_t jumpB[8] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90 };
			r = (int32_t)(sideStub - (atBoxDone + 5));
			memcpy(jumpB + 1, &r, 4);
			plan(atBoxDone, stockB, jumpB, 8, "portal facing (side)");
		}

		void planAll()
		{
			writes.clear();
			// relative operands are wildcarded; everything else is the 1.3528 code
			const uintptr_t builder = findUnique(base, "44 89 44 24 18 89 4C 24 08 55 53 57 41 54 41 55 48 8D AC 24 C0 A3 F8 FF B8 40 5D 07 00 E8 ?? ?? ?? ??");
			const uintptr_t traverse = findUnique(base, "48 8B C4 4C 89 48 20 89 48 08 53 56 57 41 54 41 55 48 81 EC 90 00 00 00 4C 8B A4 24 E0 00 00 00 40 32 FF");
			const uintptr_t transform = findUnique(base, "4C 8B DC 53 57 41 54 41 57 48 81 EC 68 06 00 00 4C 63 C2 4C 8D 79 68 83 E2 1F");
			const uintptr_t merge = findUnique(base, "4C 8B DC 57 41 54 48 81 EC 98 00 00 00 33 C0 48 8B F9 48 8B 0D ?? ?? ?? ?? 4C 8B E2");
			const uintptr_t add = findUnique(base, "4C 89 4C 24 20 53 55 56 41 55 41 57 48 83 EC 40 48 63 9C 24 A8 00 00 00 4C 8B EA");
			if (!builder) notStock("region builder");
			if (!traverse) notStock("traversal");
			if (!transform) notStock("portal transform");
			if (!merge) notStock("merge");
			if (!add) notStock("region add");

			// globals and helpers, from the builder's own instructions
			const auto is = [](uintptr_t at, std::initializer_list<uint8_t> b) { return h2safe::equals(at, b.begin(), b.size()); };
			if (!is(builder + 0x73, { 0x48, 0x8B, 0x05 }) || !is(builder + 0x13D, { 0x48, 0x03, 0x05 }) || !is(builder + 0x149, { 0x48, 0x03, 0x05 })
				|| !is(builder + 0x45F, { 0x4C, 0x8D, 0x05 }) || !is(builder + 0x474, { 0xE9 }) || !is(builder + 0x3EC, { 0xE8 }))
				notStock("region builder body");
			if (relativeTarget(builder + 0x353 + 1) != traverse || relativeTarget(builder + 0x364 + 1) != merge || relativeTarget(builder + 0x3EC + 1) != add)
				notStock("region builder calls");

			Game g;
			g.builder = builder;
			g.traverse = (TraverseFn)traverse;
			g.merge = (MergeFn)merge;
			g.add = (AddFn)add;
			g.structureBsp = (uint8_t**)relativeTarget(builder + 0x73 + 3);
			g.tagBase = (uintptr_t*)relativeTarget(builder + 0x13D + 3);
			g.mapBase = (uintptr_t*)relativeTarget(builder + 0x149 + 3);
			g.compare = (void*)relativeTarget(builder + 0x45F + 3);
			g.sort = (SortFn)relativeTarget(builder + 0x474 + 1);
			gGame = g;    // nothing calls regionFromProjections yet

			// traversal: queue wrap (x4), portal stack full, point stack offset and size
			plan32(traverse + 0x77, 1024, kPortals, "queue read wrap");
			plan32(traverse + 0x41B, 0x800003FF, 0x80000000u | (kPortals - 1), "queue full mask");
			plan32(traverse + 0x424, 0xFFFFFC00, (uint32_t)-kPortals, "queue full sign");
			plan32(traverse + 0x43D, 1024, kPortals, "queue write wrap");
			plan32(traverse + 0x289, 1024, kPortals, "portal stack size");
			plan32(traverse + 0x296, 0x1E008, (uint32_t)kPointCountAt, "point stack offset");
			plan32(traverse + 0x29B, 20480, kPoints, "point stack size");
			// transformed-portal cache points (512 portals of up to 64 points can exceed the stock 20480)
			plan32(transform + 0x58, 20480, kPoints, "cache point stack size");

			// "walk the list to the entry, then read its next": skip the walk (je -> jmp, same target)
			const uint8_t je17[2] = { 0x74, 0x17 }, jmp17[2] = { 0xEB, 0x17 }, je1B[2] = { 0x74, 0x1B }, jmp1B[2] = { 0xEB, 0x1B };
			plan(add + 0x201, je17, jmp17, 2, "list walk 1");
			plan(merge + 0xC6, je17, jmp17, 2, "list walk 2");
			plan(merge + 0x15E, je17, jmp17, 2, "list walk 3");
			plan(merge + 0x1CA, je1B, jmp1B, 2, "list walk 4");

			// the jump, last
			if (!cave || caveFor != base)
			{
				cave = allocNear(base);   // an old cave is left behind: it is a page, and only its own halo2.dll pointed at it
				caveFor = base;
				if (!cave) throw HCMRuntimeException("Uncap Portal Traversal: no memory near halo2.dll");
			}
			const uint8_t stub[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
			void* const target = (void*)&regionFromProjections;
			memcpy(cave, stub, 6);
			memcpy(cave + 6, &target, 8);
			planFacing(transform);
			FlushInstructionCache(GetCurrentProcess(), cave, kCaveSize);
			const uint8_t stock[5] = { 0x44, 0x89, 0x44, 0x24, 0x18 };
			uint8_t jump[5] = { 0xE9 };
			const int32_t rel = (int32_t)((uintptr_t)cave - (builder + 5));
			memcpy(jump + 1, &rel, 4);
			plan(builder, stock, jump, 5, "region builder entry");
		}

		static void freeBuffers()
		{
			for (uint8_t** b : { &gBuffers.stack, &gBuffers.cache, &gBuffers.clusterList, &gBuffers.queue })
			{
				if (*b) VirtualFree(*b, 0, MEM_RELEASE);
				*b = nullptr;
			}
		}

		static bool allocBuffers()
		{
			gBuffers.stack = (uint8_t*)VirtualAlloc(0, kStackBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
			gBuffers.cache = (uint8_t*)VirtualAlloc(0, kCacheBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
			gBuffers.clusterList = (uint8_t*)VirtualAlloc(0, kClusterListBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
			gBuffers.queue = (uint8_t*)VirtualAlloc(0, kQueueBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
			return gBuffers.stack && gBuffers.cache && gBuffers.clusterList && gBuffers.queue;
		}

		int runWindow(bool apply, int maxTries, int& tries)
		{
			const Write* const w = writes.data();
			const size_t n = writes.size();
			const uintptr_t caveLo = (uintptr_t)cave;
			int rc = -1;
			std::unique_ptr<ScopedThreadSuspender> window = H2Quiet::open(base, maxTries, tries, caveLo, caveLo + kCaveSize);
			if (window) rc = swapWindow(base, w, n, apply);
			return rc;
		}

	public:
		std::mutex mutex;

		bool isApplied() const { return applied; }

		// MCC unloads halo2.dll when a game ends and loads it again, often elsewhere
		void syncModule()
		{
			if (!applied) return;
			const uintptr_t now = (uintptr_t)GetModuleHandleA("halo2.dll");
			if (now == base)
			{
				bool ours = h2safe::moduleMappedAt(base);
				for (const Write& w : writes) ours = ours && h2safe::equals(w.addr, w.patch, w.len);
				if (ours) return;
			}
			PLOG_DEBUG << "[UncapPortalTraversal] the patched halo2.dll is gone - state dropped";
			applied = false;
			writes.clear();
			freeBuffers();    // only that image's code pointed at them
		}

		// false = halo2.dll is not loaded (nothing to do yet). Throws with nothing changed.
		bool apply()
		{
			syncModule();
			if (applied) return true;
			base = (uintptr_t)GetModuleHandleA("halo2.dll");
			if (!base) return false;
			planAll();
			if (!allocBuffers()) { freeBuffers(); throw HCMRuntimeException("Uncap Portal Traversal: out of memory"); }
			gPeakPortals = 0; gOverflows = 0; gRegionFull = 0;

			int tries = 0;
			const int rc = runWindow(true, 600, tries);
			if (rc == 0)
			{
				applied = true;
				PLOG_INFO << "[UncapPortalTraversal] on (" << writes.size() << " sites, capacity " << kPortals << ", quiet window after " << tries << " tries)";
				return true;
			}
			if (rc == 3) throw HCMRuntimeException("Uncap Portal Traversal: a write to halo2.dll failed and could not be undone - restart the game.");
			freeBuffers();
			if (rc < 0) throw HCMRuntimeException("Uncap Portal Traversal: could not find a safe moment to patch (the game never left its renderer). Nothing was changed - toggle it off and on again.");
			throw HCMRuntimeException(rc == 1 ? "Uncap Portal Traversal: halo2.dll changed or was unloaded while waiting - nothing was changed."
				: "Uncap Portal Traversal: a write to halo2.dll failed and was undone - nothing was changed.");
		}

		// Throws with the patch still ON when no safe moment came up.
		void revert(int maxTries = 600)
		{
			syncModule();
			if (!applied) return;
			int tries = 0;
			const int rc = runWindow(false, maxTries, tries);
			if (rc < 0 || rc == 2) throw HCMRuntimeException("Uncap Portal Traversal: could not restore the stock code at a safe moment. It is still ON - toggle it off again.");
			if (rc == 3) throw HCMRuntimeException("Uncap Portal Traversal: a write to halo2.dll failed and could not be undone - restart the game.");
			PLOG_INFO << "[UncapPortalTraversal] off (quiet window after " << tries << " tries); peak working portals " << gPeakPortals.load()
				<< ", stack overflows " << gOverflows.load() << ", region full " << gRegionFull.load();
			applied = false;
			writes.clear();
			if (rc == 0) freeBuffers();    // restored with no thread in the renderer: nothing is using them
		}
	};

	Patcher& patcher() { static Patcher p; return p; }
} // namespace


template <GameState::Value gameT>
class UncapPortalTraversalImpl : public IUncapPortalTraversalImpl
{
private:
	GameState mGame;
	ScopedCallback<ToggleEvent> mToggleCallback;
	ScopedCallback<eventpp::CallbackList<void(const MCCState&)>> mMCCStateChangedCallback;
	std::weak_ptr<SettingsStateAndEvents> settingsWeak;
	std::weak_ptr<IMessagesGUI> messagesGUIWeak;

	void say(const std::string& text)
	{
		try { lockOrThrow(messagesGUIWeak, messagesGUI); messagesGUI->addMessage(text); }
		catch (HCMRuntimeException&) {}
	}

	void onToggle(bool& newValue)
	{
		std::scoped_lock lock(patcher().mutex);
		try
		{
			if (newValue)
			{
				if (!patcher().apply()) { say("Uncap Portal Traversal: turns on when a Halo 2 level is loaded"); return; }
				say("Portal traversal: near-plane portal fix on, 4096 working portals");
			}
			else
			{
				patcher().revert();
				say("Portal traversal back to stock");
			}
		}
		catch (HCMRuntimeException& ex)
		{
			PLOG_ERROR << ex.what();
			say(ex.what());
			// make the checkbox say what is true (set without firing the event again)
			try
			{
				lockOrThrow(settingsWeak, settings);
				settings->uncapPortalTraversalToggle->GetValueDisplay() = patcher().isApplied();
				settings->uncapPortalTraversalToggle->GetValue() = patcher().isApplied();
			}
			catch (HCMRuntimeException&) {}
		}
	}

	// a freshly loaded halo2.dll is stock again: patch it once a level is playing (also when the toggle was set at the menu)
	void onMCCStateChanged(const MCCState& s)
	{
		std::scoped_lock lock(patcher().mutex);
		try
		{
			patcher().syncModule();
			if (s.currentGameState != mGame || s.currentPlayState != PlayState::Ingame) return;
			lockOrThrow(settingsWeak, settings);
			if (settings->uncapPortalTraversalToggle->GetValue()) patcher().apply();
		}
		catch (HCMRuntimeException& ex) { PLOG_ERROR << ex.what(); }
	}

public:
	UncapPortalTraversalImpl(GameState gameImpl, IDIContainer& dicon)
		: mGame(gameImpl),
		mToggleCallback(dicon.Resolve<SettingsStateAndEvents>().lock()->uncapPortalTraversalToggle->valueChangedEvent, [this](bool& n) { onToggle(n); }),
		mMCCStateChangedCallback(dicon.Resolve<IMCCStateHook>().lock()->getMCCStateChangedEvent(), [this](const MCCState& s) { onMCCStateChanged(s); }),
		settingsWeak(dicon.Resolve<SettingsStateAndEvents>()),
		messagesGUIWeak(dicon.Resolve<IMessagesGUI>())
	{
	}

	// HCM is going away: the game must not be left jumping into it
	~UncapPortalTraversalImpl()
	{
		std::scoped_lock lock(patcher().mutex);
		try { patcher().revert(3000); }
		catch (HCMRuntimeException& ex)
		{
			PLOG_ERROR << ex.what();
			HMODULE self = nullptr;    // keep HCMInternal mapped for the rest of the process
			GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCSTR)&regionFromProjections, &self);
		}
	}
};


UncapPortalTraversal::UncapPortalTraversal(GameState gameImpl, IDIContainer& dicon)
{
	switch (gameImpl)
	{
	case GameState::Value::Halo2:
		pimpl = std::make_unique<UncapPortalTraversalImpl<GameState::Value::Halo2>>(gameImpl, dicon);
		break;
	default:
		throw HCMInitException("UncapPortalTraversal not impl for this game");
	}
}
UncapPortalTraversal::~UncapPortalTraversal() { PLOG_DEBUG << "~" << getName(); }
