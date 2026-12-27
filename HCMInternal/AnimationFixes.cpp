#include "pch.h"
#include "AnimationFixes.h"
#include "ModuleHook.h"
#include "MultilevelPointer.h"
#include "PointerDataStore.h"
#include "SettingsStateAndEvents.h"
#include "RuntimeExceptionHandler.h"
#include "IMessagesGUI.h"
#include "ScopedThreadSuspender.h"
#include <array>
#include <vector>
#include <atomic>
#include <thread>
#include <mutex>
#include <chrono>
#include <cstring>
#include <cmath>

namespace
{
	// ============================================================================================
	// Fix 3: Rocket launcher animation pop — heap tag-data patcher (the "grenade throw pop" content fix).
	// Scans decompressed tag data (writable, non-executable, private heap) for the animation-tag header
	// signature and patches a table of offsets. Re-applied on a background timer (tag data is re-created
	// on map/BSP loads). Idempotent: re-writing identical bytes is harmless if the tag is already fixed.
	// ============================================================================================
	constexpr std::array<uint8_t, 40> kSignature{
		0x03,0x15,0x04,0x00,0x28,0x96,0xCF,0x38,0x33,0x36,0x10,0x3F,0x00,0x1D,0x00,0x00,
		0x40,0x25,0x00,0x00,0x60,0x01,0x00,0x00,0x10,0x02,0x00,0x00,0xB0,0x00,0x00,0x00,
		0x73,0xBD,0x5E,0xFD,0xAC,0x03,0xC3,0x92 };

	// SEH-guarded region scanner (defined below); forward-declared so both the primary tag-table lookup and the
	// fallback heap sweep can use it to survive a mid-scan free during teardown.
	static int scanRegionSEH(const uint8_t* rbase, size_t limit, uintptr_t* out, int outMax);

	struct PatchEntry
	{
		uint32_t rel;                 // offset from the matched header
		std::array<uint8_t, 8> fix;   // bytes when enabled
		std::array<uint8_t, 8> orig;  // bytes when disabled (restore)
	};

	const std::array<PatchEntry, 51> kPatches{ {
		{ 0x180, {0x15,0xA3,0xA9,0xF5,0x4E,0xBA,0x3B,0xCB}, {0x25,0x17,0xE2,0xE5,0xA5,0x12,0x46,0x86} },
		{ 0x440, {0x00,0x00,0xF9,0x5D,0x00,0x00,0x18,0xA9}, {0x00,0x00,0xF8,0x5D,0x00,0x00,0x19,0xA9} },
		{ 0x700, {0xEF,0x73,0x09,0xDD,0xFB,0xEF,0xBF,0xD9}, {0x39,0xE4,0x32,0xB3,0x76,0xFF,0x74,0x9D} },
		{ 0x188, {0xE3,0xA3,0xEF,0xF4,0x71,0xBA,0xCE,0xC9}, {0x95,0x18,0xAA,0xE5,0x7D,0x13,0xBD,0x86} },
		{ 0x448, {0x00,0x00,0x67,0x5E,0x00,0x00,0x91,0xA9}, {0x00,0x00,0x67,0x5E,0x00,0x00,0x91,0xA9} },
		{ 0x708, {0x42,0x73,0x0C,0xDC,0xDA,0xF0,0x4B,0xD8}, {0x6A,0xE2,0x74,0xB2,0x36,0x00,0x91,0x9E} },
		{ 0x190, {0x9A,0xA6,0xBB,0xF2,0x2C,0xBB,0x07,0xC5}, {0x4A,0x1D,0x37,0xE5,0x77,0x16,0x68,0x88} },
		{ 0x450, {0x00,0x00,0x91,0x5F,0x00,0x00,0xDB,0xAA}, {0x00,0x00,0x91,0x5F,0x00,0x00,0xDB,0xAA} },
		{ 0x710, {0xBC,0x70,0xA1,0xD8,0x25,0xF3,0xBF,0xD3}, {0x75,0xDC,0xE3,0xB0,0x3F,0x02,0xE6,0xA1} },
		{ 0x198, {0x89,0xAD,0x59,0xEE,0x6B,0xBE,0x80,0xB9}, {0x46,0x28,0x5D,0xE5,0x45,0x1E,0x65,0x8D} },
		{ 0x458, {0x00,0x00,0x43,0x61,0x00,0x00,0xCC,0xAC}, {0x00,0x00,0x43,0x61,0x00,0x00,0xCC,0xAC} },
		{ 0x718, {0x45,0x69,0x0E,0xD0,0xAE,0xF6,0x00,0xCA}, {0x6E,0xCE,0xA7,0xB0,0x63,0x05,0xD3,0xA8} },
		{ 0x1A0, {0x09,0xC7,0x3F,0xE5,0x8C,0xCF,0xA1,0x9B}, {0xEB,0x44,0xBE,0xEA,0x24,0x35,0x96,0xA4} },
		{ 0x460, {0x00,0x00,0x49,0x63,0x00,0x00,0x39,0xAF}, {0x00,0x00,0x49,0x63,0x00,0x00,0x39,0xAF} },
		{ 0x720, {0x7C,0x4A,0x03,0xB9,0xF7,0xFC,0xEF,0xB3}, {0x47,0xA9,0xFE,0xBC,0xA0,0x09,0x97,0xBE} },
		{ 0x1A8, {0xDD,0xFA,0xA8,0xDE,0xA8,0xF6,0xE2,0x84}, {0x7B,0x5F,0x98,0xFA,0xA5,0x4D,0x3E,0xDD} },
		{ 0x468, {0x00,0x00,0x72,0x65,0x00,0x00,0xF3,0xB1}, {0x00,0x00,0x71,0x65,0x00,0x00,0xF3,0xB1} },
		{ 0x728, {0x4E,0x09,0x83,0xA4,0xA6,0x05,0x26,0xA7}, {0x33,0x85,0x56,0xE3,0xA8,0x0A,0xD4,0xEC} },
		{ 0x1B0, {0xB9,0x10,0xCE,0xDC,0x2A,0x08,0x5A,0x86}, {0xA4,0x5D,0x14,0x03,0xC0,0x56,0x24,0xF7} },
		{ 0x470, {0x00,0x00,0x26,0x6B,0x00,0x00,0xFC,0xB9}, {0x00,0x00,0x26,0x6B,0x00,0x00,0xFC,0xB9} },
		{ 0x730, {0xA2,0xED,0xE8,0x9E,0x22,0x0A,0x48,0xAF}, {0xE6,0x80,0x95,0xF5,0x95,0x0A,0x9A,0x02} },
		{ 0x1B8, {0x47,0x17,0xBC,0xDB,0xAE,0x0F,0x80,0x88}, {0x00,0x54,0x98,0x07,0x45,0x60,0x8C,0xFF} },
		{ 0x478, {0x00,0x00,0x24,0x72,0x00,0x00,0x15,0xC6}, {0x00,0x00,0x24,0x72,0x00,0x00,0x15,0xC6} },
		{ 0x738, {0xC9,0xE4,0xA8,0x98,0x29,0x0D,0xCC,0xBA}, {0xEF,0x80,0x15,0xFC,0x29,0x0A,0xE2,0x0A} },
		{ 0x1C0, {0xD9,0x19,0x3E,0xDC,0x23,0x13,0x62,0x89}, {0xDE,0x4C,0x92,0x0A,0xC3,0x65,0xA3,0x02} },
		{ 0x480, {0x00,0x00,0x7E,0x75,0x00,0x00,0x39,0xCD}, {0x00,0x00,0x7E,0x75,0x00,0x00,0x39,0xCD} },
		{ 0x740, {0x67,0xE1,0x36,0x95,0x45,0x0F,0x47,0xC2}, {0x2E,0x81,0xA4,0xFE,0xC4,0x08,0xD6,0x0E} },
		{ 0x1C8, {0x59,0x18,0xE6,0xE0,0x76,0x15,0x28,0x88}, {0xD3,0x3D,0x27,0x0C,0x63,0x6F,0x4A,0x02} },
		{ 0x488, {0x00,0x00,0x5C,0x79,0x00,0x00,0x52,0xD7}, {0x00,0x00,0x5B,0x79,0x00,0x00,0x52,0xD7} },
		{ 0x748, {0xC4,0xE1,0x6C,0x8E,0x82,0x0F,0xBE,0xCF}, {0x10,0x81,0x96,0xFE,0xDB,0x01,0x3D,0x10} },
		{ 0x1D0, {0xEB,0x18,0xDF,0xDF,0x58,0x15,0x86,0x88}, {0x46,0x40,0x2A,0x0C,0xFC,0x6D,0xA2,0x02} },
		{ 0x490, {0x00,0x00,0xEC,0x78,0x00,0x00,0x0A,0xD6}, {0x00,0x00,0xEB,0x78,0x00,0x00,0x0A,0xD6} },
		{ 0x750, {0x98,0xE1,0xA3,0x8F,0xD4,0x0F,0x30,0xCD}, {0x1B,0x81,0xA8,0xFE,0xC6,0x03,0x3F,0x10} },
		{ 0x1D8, {0xE8,0x19,0x01,0xDE,0xBF,0x14,0x26,0x89}, {0x48,0x45,0x12,0x0C,0xE6,0x6A,0x05,0x03} },
		{ 0x498, {0x00,0x00,0xDC,0x77,0x00,0x00,0x18,0xD3}, {0x00,0x00,0xDC,0x77,0x00,0x00,0x18,0xD3} },
		{ 0x758, {0x65,0xE1,0x23,0x92,0x47,0x10,0x37,0xC8}, {0x3B,0x81,0xA9,0xFE,0x1E,0x07,0x1F,0x10} },
		{ 0x1E0, {0x99,0x1A,0x99,0xDC,0xD7,0x13,0x8F,0x89}, {0xD1,0x49,0xDD,0x0B,0xD8,0x67,0x0A,0x03} },
		{ 0x4A0, {0x00,0x00,0xAA,0x76,0x00,0x00,0x06,0xD0}, {0x00,0x00,0xA9,0x76,0x00,0x00,0x06,0xD0} },
		{ 0x760, {0x94,0xE1,0x9C,0x94,0x92,0x10,0x95,0xC3}, {0x62,0x81,0x51,0xFE,0xE9,0x09,0xC8,0x0F} },
		{ 0x1E8, {0x88,0x1A,0x01,0xDC,0xE8,0x12,0x91,0x89}, {0xC3,0x4B,0x99,0x0B,0x7B,0x66,0x6B,0x02} },
		{ 0x4A8, {0x00,0x00,0x17,0x76,0x00,0x00,0xA1,0xCE}, {0x00,0x00,0x17,0x76,0x00,0x00,0xA1,0xCE} },
		{ 0x768, {0x62,0xE2,0xBB,0x95,0xA5,0x10,0x45,0xC1}, {0x71,0x81,0x8A,0xFD,0x50,0x0B,0x38,0x0F} },
		{ 0x1F0, {0x40,0x1A,0x31,0xDB,0x53,0x11,0x84,0x89}, {0x50,0x4F,0xF5,0x0A,0xD9,0x63,0x64,0x01} },
		{ 0x4B0, {0x00,0x00,0xD9,0x74,0x00,0x00,0xC1,0xCB}, {0x00,0x00,0xD8,0x74,0x00,0x00,0xC1,0xCB} },
		{ 0x770, {0x8E,0xE3,0xA7,0x97,0x89,0x10,0x93,0xBD}, {0x83,0x81,0x67,0xFC,0xF9,0x0C,0x38,0x0E} },
		{ 0x1F8, {0x72,0x19,0x77,0xDA,0x5E,0x0E,0x2C,0x89}, {0x4B,0x56,0x8F,0x09,0x0B,0x5E,0x89,0xFF} },
		{ 0x4B8, {0x00,0x00,0x98,0x71,0x00,0x00,0x03,0xC5}, {0x00,0x00,0x97,0x71,0x00,0x00,0x03,0xC5} },
		{ 0x778, {0x8D,0xE5,0xCC,0x9B,0xEA,0x0F,0x96,0xB6}, {0x92,0x81,0x7B,0xFA,0xD8,0x0E,0x1E,0x0C} },
		{ 0x200, {0xF4,0x16,0xC2,0xDA,0x6A,0x0A,0x2A,0x88}, {0x74,0x5C,0x94,0x07,0x18,0x58,0xF1,0xFB} },
		{ 0x4C0, {0x00,0x00,0x86,0x6D,0x00,0x00,0xC2,0xBD}, {0x00,0x00,0x85,0x6D,0x00,0x00,0xC3,0xBD} },
		{ 0x780, {0x48,0xE9,0xEF,0x9F,0xB5,0x0E,0xDD,0xAF}, {0x85,0x81,0x64,0xF7,0x6D,0x0F,0x88,0x08} },
	} };

	bool headerValid(uintptr_t h)
	{
		if (IsBadReadPtr((void*)h, kSignature.size())) return false;
		return memcmp((void*)h, kSignature.data(), kSignature.size()) == 0;
	}

	// ---- tag-table resolution (Halo2 1.3528): find the rocket jmad tag directly, no heap sweep ----
	constexpr uintptr_t kRvaMetaHeader    = 0x15E4B58; // *(...) = tag meta header (magic "sgat" @ +0x1C)
	constexpr uintptr_t kRvaStringTable   = 0x15E4B78; // *(...) = tag-name string table
	constexpr uintptr_t kRvaStringMetaTbl = 0x15E4B68; // *(...) = per-tag name-offset table (u32[tagIndex])
	constexpr uintptr_t kRvaTagPoolA      = 0xE80AB0;  // *(...) = tag data pool A (offset >= 0)
	constexpr uintptr_t kRvaTagPoolB      = 0xE80AC0;  // *(...) = tag data pool B (offset sign bit set)

	// Resolve the rocket-launcher jmad tag(s) straight from the tag table and find the anim-data signature
	// inside that tag's small (~94 KB) data region — instead of sweeping gigabytes of heap. Fires the instant
	// the tag is loaded. Returns the absolute address(es) of the signature, same as the old heap scan did.
	// Tag element (stride 0x10): +0 group "damj", +4 datum, +8 data offset (dual-pool), +0xC data size.
	std::vector<uintptr_t> findRocketAnimHeaders()
	{
		std::vector<uintptr_t> found;
		uintptr_t base = (uintptr_t)GetModuleHandleW(L"halo2.dll");
		if (!base) return found;

		uintptr_t metaHeader = *(uintptr_t*)(base + kRvaMetaHeader);
		if (!metaHeader || IsBadReadPtr((void*)metaHeader, 0x20)) return found;
		if (memcmp((void*)(metaHeader + 0x1C), "sgat", 4) != 0) return found; // tag-table magic safety check
		uint32_t numGroups = *(uint32_t*)(metaHeader + 0x04);
		uint32_t numTags   = *(uint32_t*)(metaHeader + 0x18);
		if (numTags == 0 || numTags > 0x40000) return found;
		uintptr_t elemTable = metaHeader + 0x20 + (uintptr_t)numGroups * 0x0C;
		if (IsBadReadPtr((void*)elemTable, (size_t)numTags * 0x10)) return found;

		uintptr_t stringTable = *(uintptr_t*)(base + kRvaStringTable);
		uintptr_t stringMeta  = *(uintptr_t*)(base + kRvaStringMetaTbl);
		uintptr_t poolA = *(uintptr_t*)(base + kRvaTagPoolA);
		uintptr_t poolB = *(uintptr_t*)(base + kRvaTagPoolB);
		if (!stringTable || !stringMeta || !poolA) return found;

		for (uint32_t idx = 0; idx < numTags; ++idx)
		{
			uintptr_t el = elemTable + (uintptr_t)idx * 0x10;
			if (memcmp((void*)el, "damj", 4) != 0) continue; // jmad group only

			// name must contain "rocket_launcher" (bounded, SEH-safe copy)
			uint32_t nameOff = *(uint32_t*)(stringMeta + 4ull * idx);
			const char* name = (const char*)(stringTable + nameOff);
			char nbuf[256]; size_t k = 0; bool terminated = false;
			for (; k < sizeof(nbuf) - 1; ++k)
			{
				if (IsBadReadPtr((void*)(name + k), 1)) break;
				nbuf[k] = name[k];
				if (nbuf[k] == 0) { terminated = true; break; }
			}
			if (!terminated) continue;
			if (!strstr(nbuf, "rocket_launcher")) continue;

			// resolve this tag's data region via the dual pool, scan only it for the signature
			uint32_t off = *(uint32_t*)(el + 0x08);
			uint32_t size = *(uint32_t*)(el + 0x0C);
			if (size < kSignature.size() || size > 0x400000) continue;
			uintptr_t dataStart = (off & 0x80000000u) ? (poolB + (off & 0x7FFFFFFFu)) : (poolA + off);
			if (IsBadReadPtr((void*)dataStart, size)) continue;
			// SEH-guarded: IsBadReadPtr above is TOCTOU-racy - the tag data can be freed between the check and the
			// scan during teardown, so guard the actual read too.
			uintptr_t matches[128];
			int nm = scanRegionSEH((const uint8_t*)dataStart, (size_t)(size - kSignature.size()), matches, 128);
			for (int k = 0; k < nm; ++k) found.push_back(matches[k]);
		}
		return found;
	}

	// True when we're in a loaded Halo 2 game (the tag table is present + valid). Used to gate the heap-scan
	// fallback so it never runs at menus / before a game loads.
	bool tagTableIsLoaded()
	{
		uintptr_t base = (uintptr_t)GetModuleHandleW(L"halo2.dll");
		if (!base) return false;
		uintptr_t mh = *(uintptr_t*)(base + kRvaMetaHeader);
		if (!mh || IsBadReadPtr((void*)(mh + 0x1C), 4)) return false;
		return memcmp((void*)(mh + 0x1C), "sgat", 4) == 0;
	}

	// SEH-guarded scan of ONE memory region for kSignature. POD-only locals so __try is allowed. A region that
	// VirtualQuery reported as committed can be freed/decommitted MID-SCAN - the game frees large heap blocks during
	// quit-to-menu teardown, and rbase[i] then reads unmapped memory -> access violation (the confirmed quit-to-menu
	// crash: scanForHeaders reading freed memory during teardown). Catch that AV and just stop scanning this region,
	// returning whatever matched before the fault. Writes matches to `out` (up to outMax); returns the count.
	static int scanRegionSEH(const uint8_t* rbase, size_t limit, uintptr_t* out, int outMax)
	{
		int n = 0;
		__try
		{
			const uint8_t first = kSignature[0];
			for (size_t i = 0; i <= limit; ++i)
			{
				if (rbase[i] == first && memcmp(rbase + i, kSignature.data(), kSignature.size()) == 0)
				{
					if (n < outMax) out[n] = (uintptr_t)(rbase + i);
					++n;
					if (n >= outMax) break;
				}
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			// region was freed/decommitted mid-scan (teardown race) -> abandon this region safely
		}
		return n;
	}

	// FALLBACK ONLY: brute-force scan committed, writable, non-executable, PRIVATE heap for the signature.
	// The tag-table lookup (findRocketAnimHeaders) is the fast primary path; this only runs if that ever
	// fails to find it (e.g. an MCC update shifts the tag-table offsets), and is heavily rate-limited.
	std::vector<uintptr_t> scanForHeaders()
	{
		std::vector<uintptr_t> found;
		SYSTEM_INFO si;
		GetSystemInfo(&si);
		uint8_t* addr = (uint8_t*)si.lpMinimumApplicationAddress;
		uint8_t* maxAddr = (uint8_t*)si.lpMaximumApplicationAddress;
		MEMORY_BASIC_INFORMATION mbi;

		while (addr < maxAddr)
		{
			if (VirtualQuery(addr, &mbi, sizeof(mbi)) != sizeof(mbi)) break;
			uint8_t* next = (uint8_t*)mbi.BaseAddress + mbi.RegionSize;

			if (mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE)
			{
				DWORD prot = mbi.Protect & 0xFF;
				bool writable = (prot == PAGE_READWRITE || prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY);
				bool executable = (prot == PAGE_EXECUTE || prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY);
				bool inaccessible = (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0;

				if (writable && !executable && !inaccessible && mbi.RegionSize >= kSignature.size())
				{
					// SEH-guarded (see scanRegionSEH): a mid-scan free during teardown would AV here otherwise.
					uintptr_t matches[128];
					int nm = scanRegionSEH((uint8_t*)mbi.BaseAddress, mbi.RegionSize - kSignature.size(), matches, 128);
					for (int k = 0; k < nm; ++k) found.push_back(matches[k]);
				}
			}

			if (next <= addr) break;
			addr = next;
		}
		return found;
	}

	void writeHeader(uintptr_t header, bool applyFix)
	{
		for (const auto& e : kPatches)
		{
			uintptr_t dst = header + e.rel;
			if (IsBadReadPtr((void*)dst, 8)) continue;
			memcpy((void*)dst, applyFix ? e.fix.data() : e.orig.data(), 8);
		}
	}


	// ============================================================================================
	// Halo2 1.3528 hook sites + clean original bytes (for the "already statically patched?" guard).
	// ============================================================================================
	std::atomic_uintptr_t gHalo2Base = 0;
	// halo2.dll's base NOW (2026-11-29): the hooks used to keep the first base they saw in gHalo2Base forever - after MCC
	// reloaded halo2.dll at another address (a game switch / back to the menu) the re-attached hooks read through the old
	// one: MCC crashed in crouchSightMidHook (HCMInternal+0x547378, AnimationFixes.cpp:651, 2026-11-29 04:20). The hooks
	// only run while the dll is loaded, so asking each time is always right (a fraction of a microsecond).
	inline uintptr_t halo2BaseNow()
	{
		const uintptr_t b = (uintptr_t)GetModuleHandleW(L"halo2.dll");
		gHalo2Base.store(b, std::memory_order_relaxed);
		return b;
	}

	// Fix 1 (.snap) codec dispatcher
	constexpr uintptr_t kRvaSnap = 0x7DA419;
	constexpr uint8_t   kCleanSnap[] = { 0x49,0x03,0xD0,0x8B,0x02 };
	// Fix 1b (.rckt) FP-weapon render-interp guard
	constexpr uintptr_t kRvaRckt = 0x7228EF;
	constexpr uint8_t   kCleanRckt[] = { 0x48,0x8B,0x0D,0x02,0x8A,0xF2,0x00 };
	constexpr uintptr_t kRvaRcktSnapPath = 0x722963; // bail/snap target
	constexpr uintptr_t kRenderRegionAdd = 0x1A0600C; // region base -> node array
	constexpr ptrdiff_t kRenderNodeStride = 0x34;     // 52 bytes (13 floats) per node
	constexpr float     kRcktRotThreshold = 1.5f;     // 1+2cos(theta); below => rotated > ~75 deg
	constexpr float     kRcktPosThreshold = 0.04f;    // position delta-squared cutoff
	// Fix 2 cyclotron: HCM hooks the gate, but the static ".elev" cave hooks the populate fn — detect there.
	constexpr uintptr_t kRvaCycloPopulate = 0x723380;
	constexpr uint8_t   kCleanCycloPopulate[] = { 0x48,0x89,0x7C,0x24,0x20 };
	// cyclotron detour data
	constexpr uintptr_t kRvaObjHeaderTableGlobal = 0x18B7398;
	constexpr uintptr_t kRvaCurrentLevelCode     = 0xE70E68;
	constexpr uintptr_t kRvaObjDatumResolver     = 0x8D7000;
	constexpr ptrdiff_t kObjDatumPhaseOffset     = 0x144;
	constexpr float     kCyclotronSeamThreshold  = 0.05f;   // fallback only (the tick before was not seen): the old window
	constexpr uintptr_t kRvaGameTimeGlobals      = 0x15FE008;  // *(...) = game time globals; +8 u32 game tick (as H2CV_Halo2.h GAME_TIME)
	using ObjDatumResolverFn = uintptr_t(__fastcall*)(uintptr_t);

	// ---- Fix 1b gate: act ONLY while the FP rocket launcher's barrel-spin animation is playing ----
	// The seam guard used to run for EVERY interpolated model (every first-person weapon), so a fast melee/swap
	// delta tripped it and the weapon rendered the raw tick pose (laggy, un-interpolated). It now runs only when
	// the (render state idx, slot) being interpolated is playing the rocket launcher's "first_person:fire_1:var1"
	// (the 31-frame spin, jmad animation index 0 of both fp_rocket_launcher graphs), found like this:
	//   render state array  *(base+0x187C300) [idx * 0x20FC]  ->  slot * 0x1028  ->  anim manager at +0x14
	//   manager playing channels at +0x00 / +0x24 / +0x48 : { u32 graph tag datum, u32 animation id (hi16 = index) }
	//   sub_1807A0730(channel) -> jmad animation entry (name sid +0, frame_count i16 +0x14)
	// The release engine carries no string-id table, so the NAME is matched by what it uniquely is: graph tag NAME
	// contains "rocket_launcher" (the same name test Fix 3 uses) AND frame_count == 31 (the only 31-frame animation
	// in either FP rocket graph; the same identity Fix 1 uses).
	constexpr uintptr_t kRvaRenderStateArray    = 0x187C300; // qword_18187C300 : per-object FP render/animation states
	constexpr uintptr_t kRenderStateStride      = 0x20FC;
	constexpr uintptr_t kRenderSlotStride       = 0x1028;
	constexpr uintptr_t kAnimMgrOffset          = 0x14;
	constexpr uintptr_t kAnimChannelStride      = 0x24;
	constexpr int       kAnimChannelCount       = 3;
	constexpr uintptr_t kRenderEntryStride      = 0x33D4;    // one interp cache entry: (slot + idx*4) * 0x33D4
	constexpr uintptr_t kRvaAnimChannelEntry    = 0x7A0730;  // sub_1807A0730(channel*) -> jmad animation entry*
	constexpr int16_t   kRcktSpinFrameCount     = 31;
	using AnimChannelEntryFn = uintptr_t(__fastcall*)(uintptr_t);

	// true when the jmad tag at tagIdx has "rocket_launcher" in its name (tag-table name lookup, as Fix 3 does)
	static bool rcktTagNameIsRocket(uintptr_t base, uint32_t tagIdx)
	{
		uintptr_t meta = *(uintptr_t*)(base + kRvaMetaHeader);
		if (!meta || memcmp((void*)(meta + 0x1C), "sgat", 4) != 0) return false;
		if (tagIdx >= *(uint32_t*)(meta + 0x18)) return false;
		uintptr_t nameOfs = *(uintptr_t*)(base + kRvaStringMetaTbl);
		uintptr_t strTab  = *(uintptr_t*)(base + kRvaStringTable);
		if (!nameOfs || !strTab) return false;
		const char* name = (const char*)(strTab + *(uint32_t*)(nameOfs + 4ull * tagIdx));
		for (int i = 0; i < 255 && name[i]; ++i)
			if (name[i] == 'r' && strncmp(name + i, "rocket_launcher", 15) == 0) return true;
		return false;
	}

	// idx = render-state index (rbx at the hook), entryOff = (slot + idx*4) * 0x33D4 (rdi at the hook).
	// r8 (the slot argument) does not survive the call to sub_1806F4A20, so the slot is recovered from rdi.
	// POD-only locals so __try is allowed; any fault (stale tables during teardown) just means "not playing".
	static bool rcktSpinAnimPlaying(uintptr_t base, int64_t idx, uintptr_t entryOff)
	{
		__try
		{
			if (idx < 0 || idx > 0xFFFF) return false;
			uintptr_t arr = *(uintptr_t*)(base + kRvaRenderStateArray);
			if (!arr) return false;
			uintptr_t delta = entryOff - (uintptr_t)idx * 4 * kRenderEntryStride; // = slot * 0x33D4
			uintptr_t slotOff;
			if (delta == 0) slotOff = 0;
			else if (delta == kRenderEntryStride) slotOff = kRenderSlotStride;
			else return false;
			uintptr_t mgr = arr + (uintptr_t)idx * kRenderStateStride + slotOff + kAnimMgrOffset;
			auto getEntry = (AnimChannelEntryFn)(base + kRvaAnimChannelEntry);
			for (int k = 0; k < kAnimChannelCount; ++k)
			{
				uintptr_t ch = mgr + (uintptr_t)k * kAnimChannelStride;
				if (*(uint16_t*)(ch + 6) == 0xFFFF) continue;          // channel idle (animation index == -1)
				uintptr_t entry = getEntry(ch);
				if (!entry) continue;
				if (*(int16_t*)(entry + 0x14) != kRcktSpinFrameCount) continue;
				if (rcktTagNameIsRocket(base, *(uint32_t*)ch & 0xFFFF)) return true;
			}
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
		}
		return false;
	}

	// ============================================================================================
	// Fix 4: FP legs/body always-interpolate (first-person leg jitter at high / uncapped FPS).
	// The FP render path gates the body's interpolation on r15b, which is 0 for the render pass, so the
	// body renders the RAW current-tick pose while the world/camera/weapon use the sub-tick interp alpha.
	// The FP legs therefore jump in whole-tick steps -> visible jitter when turning, worst near/under the
	// FPS cap (e.g. 240). NOP the gate `jz` so the body ALWAYS calls the interp getter (sub_180722CB0);
	// it self-validates and falls back to the raw pose when interp is unavailable, so it's safe in every
	// state. Verified against stock halo2.dll 1.3528. See memory halo2dll-static-fp-legs (v3).
	// A direct 2-byte patch (not a hook): 74 14 -> 90 90. Gated on the full test+jz context so a build
	// mismatch (or an already-baked dll) is detected instead of nop-ing a stray branch.
	constexpr uintptr_t kRvaFpLegsJz     = 0x8183D5;                            // the jz to neutralise
	constexpr uint8_t   kFpLegsStock5[5] = { 0x45, 0x84, 0xFF, 0x74, 0x14 };    // test r15b,r15b ; jz +0x14  @ jz-3
	constexpr uint8_t   kFpLegsFixed5[5] = { 0x45, 0x84, 0xFF, 0x90, 0x90 };    // test r15b,r15b ; nop nop    (patched)
	constexpr uint8_t   kFpLegsJzOrig[2] = { 0x74, 0x14 };                      // restore bytes
	constexpr uint8_t   kFpLegsJzNop[2]  = { 0x90, 0x90 };                      // fix bytes

	// Thread-safe write into executable .text: freeze the other threads, flip protection, patch, restore,
	// flush the icache. Mirrors MasterTickrate::TickrateScalarPatcher::writeText.
	void writeTextBytes(uintptr_t addr, const void* data, size_t len)
	{
		ScopedThreadSuspender suspend;
		DWORD o; VirtualProtect((void*)addr, len, PAGE_EXECUTE_READWRITE, &o);
		memcpy((void*)addr, data, len);
		VirtualProtect((void*)addr, len, o, &o);
		FlushInstructionCache(GetCurrentProcess(), (void*)addr, len);
	}

	// true if the bytes at base+rva differ from the clean originals (i.e. a static dll cave is already there)
	bool siteIsStaticallyPatched(uintptr_t base, uintptr_t rva, const uint8_t* clean, size_t n)
	{
		if (!base) return false;
		void* p = (void*)(base + rva);
		if (IsBadReadPtr(p, n)) return false;
		return memcmp(p, clean, n) != 0;
	}

	// true if the currently-loaded Halo 2 level is cyclotron (the only map the elevator interp fix affects).
	// Same level-code read the gate detour uses; lets onToggle report whether the fix is actually active now.
	bool cyclotronMapLoaded()
	{
		uintptr_t base = (uintptr_t)GetModuleHandleW(L"halo2.dll");
		if (!base) return false;
		const char* lvl = (const char*)(base + kRvaCurrentLevelCode);
		if (IsBadReadPtr((void*)lvl, 1)) return false;
		for (int i = 0; i < 28 && lvl[i]; ++i)
			if (lvl[i] == 'c' && !IsBadReadPtr((void*)(lvl + i), 10) && memcmp(lvl + i, "cyclotron", 9) == 0)
				return true;
		return false;
	}


	// ============================================================================================
	// Fix 5: first-person crouch interpolation. Crouching makes the WORLD jitter/step at tick rate because the eye
	// height in biped_get_sight_position (sub_180927170) uses the RAW unit.crouching scalar, never interpolated
	// (walking is smooth - only the crouch height add is raw; the effect is look-angle dependent). Port of the
	// offline .crouch cave (Option A, shipped + verified in-game): snapshot crouch per-tick (prev/curr per user) and
	// lerp it by the interp delta at sight-build time. Three mid-hooks. safetyhook saves/restores the full register
	// context around each detour, which auto-handles the cave's rcx-preservation crash. See memory halo2dll-crouch-interp.
	constexpr uintptr_t kRvaCrouchSight       = 0x92725B; // movss xmm0,[r15+0x30C]  (the raw eye-height crouch read)
	constexpr uintptr_t kRvaCrouchSightCont   = 0x927264; // resume here after skipping the 9-byte movss
	constexpr uintptr_t kRvaCrouchUpdateBegin = 0x72354A; // interp update_begin: roll prev <- curr
	constexpr uintptr_t kRvaCrouchPopulate    = 0x72340F; // interp populate: store curr crouch per player biped
	constexpr uint8_t   kCleanCrouchSight[9]  = { 0xF3,0x41,0x0F,0x10,0x87,0x0C,0x03,0x00,0x00 };
	constexpr uintptr_t kRvaInterpEnabled     = 0xDFCBF8;  // byte: master interpolation enabled
	constexpr uintptr_t kRvaInterpInProgress  = 0x164B304; // byte: interp update in progress
	constexpr uintptr_t kRvaInterpDelta       = 0x164B300; // float: interp delta (lerp t)
	constexpr uintptr_t kRvaPlayerPool        = 0xE80A28;  // qword_180E80A28 (player pool header)
	constexpr uintptr_t kRvaPlayerFromObject  = 0x69D010;  // sub_18069D010(objectIndex) -> playerIndex (0xFFFFFFFF = none)
	constexpr uint16_t  kUnitCrouchOff        = 0x30C;     // unit + 0x30C = float crouching scalar (0=stand,1=crouch)
	constexpr int       kPlayerStride         = 0x224;
	constexpr int       kUserIdxOff           = 0x28;      // player + 0x28 = int16 local user index
	using PlayerFromObjectFn = uint32_t(__fastcall*)(uint32_t);

	// per-user crouch snapshots (prev/curr tick) + validity, shared by the three crouch hooks. Single AnimationFixes
	// instance (Halo2), so namespace-static is fine (like gHalo2Base).
	static inline float   sCrouchCurr[8]{};
	static inline float   sCrouchPrev[8]{};
	static inline uint8_t sCrouchCurrValid[8]{};
	static inline uint8_t sCrouchPrevValid[8]{};

	// Resolve a player biped's object index -> local user index (0..7), or -1. Mirrors the cave's
	// sub_18069D010 + player-pool walk (the same pool H2ArmorColour uses). Only called while the hooks are attached,
	// which only happens after the sight-site build check confirms v1.3528 (so sub_18069D010 is at the expected RVA).
	int crouchResolveUserIndex(uintptr_t base, uint32_t objectIndex)
	{
		if (!base) return -1;
		auto playerFromObject = (PlayerFromObjectFn)(base + kRvaPlayerFromObject);
		uint32_t player = playerFromObject(objectIndex);
		if (player == 0xFFFFFFFFu) return -1;
		uintptr_t poolHdr = *(uintptr_t*)(base + kRvaPlayerPool);
		if (!poolHdr || IsBadReadPtr((void*)(poolHdr + 0x48), 8)) return -1;
		uintptr_t off = *(uintptr_t*)(poolHdr + 0x48);
		if (!off) return -1;
		uintptr_t entry = poolHdr + off + (uintptr_t)(uint16_t)player * kPlayerStride + kUserIdxOff;
		if (IsBadReadPtr((void*)entry, 2)) return -1;
		int user = *(int16_t*)entry;
		return (user >= 0 && user < 8) ? user : -1;
	}
}


template <GameState::Value gameT>
class AnimationFixesImpl : public IAnimationFixesImpl
{
private:
	GameState mGame;

	ScopedCallback<ToggleEvent> mToggleCallback;
	std::weak_ptr<IMessagesGUI> messagesGUIWeak;
	std::shared_ptr<RuntimeExceptionHandler> runtimeExceptions;

	// Fix 1 + 1b + 2: runtime hooks
	std::shared_ptr<ModuleMidHook> mBarrelSnapHook;       // .snap  codec frame snap
	std::shared_ptr<ModuleMidHook> mRcktHook;             // .rckt  render-interp seam guard
	static inline std::shared_ptr<ModuleInlineHook> sCyclotronGateHook; // cyclotron elevator interp

	// Fix 4: FP legs interp is a direct .text byte-patch (not a hook). Track whether WE applied it so toggle-off
	// restores only our patch and never clobbers the same fix baked into a user's modded dll.
	bool mFpLegsPatchApplied = false;

	// Fix 5: crouch interpolation - three mid-hooks (attached/detached together as one unit)
	std::shared_ptr<ModuleMidHook> mCrouchSightHook;       // biped_get_sight_position raw crouch read
	std::shared_ptr<ModuleMidHook> mCrouchUpdateBeginHook; // interp update_begin (roll prev <- curr)
	std::shared_ptr<ModuleMidHook> mCrouchPopulateHook;    // interp populate (store curr crouch)

	// Fix 3: rocket-anim heap patcher worker
	std::atomic_bool mRunning = false;
	std::thread mWorker;
	std::mutex mHeadersMutex;
	std::vector<uintptr_t> mCachedHeaders;
	uint64_t mLastScanTick = 0;
	uint64_t mLastFallbackScan = 0; // rate-limits the heap-scan fallback


	// ---- Fix 1: rocket firing interp (barrel 60-tick codec pop) ----
	static void barrelSnapMidHook(safetyhook::Context& ctx)
	{
		uintptr_t r = ctx.rdx + ctx.r8;                  // TLS + 0xD0
		if (*(uint32_t*)(r + 0x0C) != 43) return;        // nodeCount == 43 (fire_1:var1)
		uintptr_t anim = *(uintptr_t*)(r + 0x28);        // anim ptr
		if (!anim) return;
		if (*(uint16_t*)(anim + 0x14) != 31) return;     // frame_count == 31
		if (*(int32_t*)(r + 0x14) < 25) return;          // frame0 >= 25 (only the spin's tail)
		*(uint32_t*)(r + 0x18) = *(uint32_t*)(r + 0x14); // frame1 = frame0  } SNAP
		*(float*)(r + 0x1C) = 0.0f;                      // frac = 0.0f      }
	}


	// ---- Fix 1b: rocket barrel render-interp seam guard (port of the static .rckt cave) ----
	// GATED to the rocket launcher's barrel-spin animation (rcktSpinAnimPlaying); any other model returns at once.
	// At the hook the engine is about to interpolate the FP weapon's render pose. Re-check each node's
	// rotation/position delta between the two render regions (rdx / r10); if any moved too much, redirect
	// to the engine's SNAP path (0x722963) so it renders the tick pose instead of an interpolation that
	// would cross the barrel's 180-degree antipode. Else fall through (the trampoline runs the stolen
	// 'mov rcx,[out region]' and continues to the interpolate path).
	static void rcktMidHook(safetyhook::Context& ctx)
	{
		uintptr_t base = halo2BaseNow();
		if (!base) return;

		// GATE: only the rocket launcher's barrel-spin animation needs this; every other model (melee, weapon
		// swap, every other weapon) keeps the engine's normal interpolation.
		if (!rcktSpinAnimPlaying(base, (int64_t)ctx.rbx, ctx.rdi)) return;

		const float* a = (const float*)(ctx.rdx + kRenderRegionAdd + ctx.rdi); // region A node
		const float* c = (const float*)(ctx.r10 + kRenderRegionAdd + ctx.rdi); // region B node
		int count = (int)(int32_t)ctx.rsi;

		for (int i = 0; i < count; ++i)
		{
			if (IsBadReadPtr((void*)a, kRenderNodeStride) || IsBadReadPtr((void*)c, kRenderNodeStride)) return;
			// 3x3 rotation matrix dot (floats [1..9]) = 1 + 2cos(theta)
			float dot = a[1]*c[1] + a[2]*c[2] + a[3]*c[3] + a[4]*c[4] + a[5]*c[5]
				+ a[6]*c[6] + a[7]*c[7] + a[8]*c[8] + a[9]*c[9];
			if (dot < kRcktRotThreshold) { ctx.rip = base + kRvaRcktSnapPath; return; }
			// position delta squared (floats [10..12])
			float dx = c[10]-a[10], dy = c[11]-a[11], dz = c[12]-a[12];
			if ((dx*dx + dy*dy + dz*dz) > kRcktPosThreshold) { ctx.rip = base + kRvaRcktSnapPath; return; }
			a += 13; // 0x34 bytes
			c += 13;
		}
		// all nodes similar -> let the original interpolate path run (do not touch ctx.rip)
	}


	// ---- Fix 2: cyclotron elevator interp (inline-hook the interp gate) ----
	// The elevator's phase (object +0x144) ramps 0 -> 1 and wraps (...0.965 -> 0.007). The wrap is a real jump in its pose, and
	// the engine's blend (last tick's pose -> this tick's) would run it backward through the whole travel for one tick. ONLY that
	// interval is skipped (2026-11-05; before, every tick with phase < 0.05 was: the wrap tick plus, depending on where the
	// wrap landed, the next one - a visible 30 Hz step near the end of the loop). The phase is remembered once per game tick;
	// a tick whose phase moved by more than half a cycle since the tick before is the wrap.
	// Why the phase read here belongs to the newest recorded pose (RE of the tick, sub_1806A7790): swap prev <- curr
	// (sub_180723520), the game tick (sub_1806A72A0 -> sub_1808DD920: object_update, which advances the machine, THEN node
	// matrices + populate sub_180723380 via sub_1808D7630 / sub_1808DC1B0), end (sub_1807235A0: objects not populated keep
	// last tick's pose; clears "in progress"). So at render time curr = the pose of the phase the object holds now.
	// When the tick before was not seen (several ticks in one frame, a revert, the first frame), the old window decides:
	// phase < 0.05 always contains the wrap tick (a tick advances the phase ~0.042).
	inline static uint32_t sCycloTick = 0, sCycloPrevTick = 0;
	inline static float sCycloPhase = -1.f, sCycloPrevPhase = -1.f;   // < 0: not seen
	inline static ULONGLONG sCycloSeenMs = 0;   // the last call for the elevator: a gap > 1 s (other map, reload, off screen) = start over
	static __int64 __fastcall cyclotronGateDetour(uint32_t a1, uint32_t* a2)
	{
		__int64 result = sCyclotronGateHook->getInlineHook().call<__int64, uint32_t, uint32_t*>(a1, a2);
		if (result == 0 || (uint16_t)a1 != 0) return result; // only the elevator (object index 0)

		uintptr_t base = halo2BaseNow();
		if (!base) return result;

		const char* lvl = (const char*)(base + kRvaCurrentLevelCode);
		if (IsBadReadPtr((void*)lvl, 1)) return result;
		bool isCyclotron = false;
		for (int i = 0; i < 28 && lvl[i]; ++i)
		{
			if (lvl[i] == 'c' && !IsBadReadPtr((void*)(lvl + i), 10) && memcmp(lvl + i, "cyclotron", 9) == 0) { isCyclotron = true; break; }
		}
		if (!isCyclotron) return result;

		uintptr_t g = *(uintptr_t*)(base + kRvaObjHeaderTableGlobal);
		if (!g) return result;
		uintptr_t v2 = *(uintptr_t*)(g + 72);
		if (!v2) return result;
		uintptr_t entry = v2 + g;
		if (IsBadReadPtr((void*)(entry + 8), 4)) return result;
		auto resolver = (ObjDatumResolverFn)(base + kRvaObjDatumResolver);
		uintptr_t datum = resolver(entry);
		if (!datum || IsBadReadPtr((void*)(datum + kObjDatumPhaseOffset), 4)) return result;

		const float phase = *(float*)(datum + kObjDatumPhaseOffset);
		uint32_t tick = 0; bool tickOk = false;
		if (!IsBadReadPtr((void*)(base + kRvaGameTimeGlobals), 8))
		{
			const uintptr_t gt = *(uintptr_t*)(base + kRvaGameTimeGlobals);
			if (gt && !IsBadReadPtr((void*)(gt + 8), 4)) { tick = *(uint32_t*)(gt + 8); tickOk = true; }
		}
		// one sample per game tick, taken outside the interpolator's tick update (render time). After a gap (not called for over
		// a second) the samples belong to another session, even when the tick number happens to match: start over.
		const ULONGLONG nowMs = GetTickCount64();
		const bool fresh = nowMs - sCycloSeenMs < 1000;
		sCycloSeenMs = nowMs;
		if (tickOk && *(uint8_t*)(base + kRvaInterpInProgress) == 0 && (tick != sCycloTick || !fresh))
		{
			if (fresh) { sCycloPrevTick = sCycloTick; sCycloPrevPhase = sCycloPhase; }
			else { sCycloPrevTick = 0; sCycloPrevPhase = -1.f; }
			sCycloTick = tick; sCycloPhase = (phase >= 0.f && phase <= 1.f) ? phase : -1.f;
		}
		bool seam;
		if (tickOk && tick == sCycloTick && sCycloTick - sCycloPrevTick == 1 && sCycloPhase >= 0.f && sCycloPrevPhase >= 0.f)
			seam = std::fabs(sCycloPhase - sCycloPrevPhase) > 0.5f;    // the wrap (either direction): this tick's blend only
		else
			seam = phase < kCyclotronSeamThreshold;                     // the tick before is not known: the old window
		if (seam)
		{
			if (a2) *a2 = 0xFFFFFFFF;
			return 0;
		}
		return result;
	}


	// ---- Fix 5: crouch interpolation (3 mid-hooks) ----
	// Hook S @ interp update_begin: roll curr -> prev, invalidate curr. safetyhook preserves the host's live rcx
	// across the detour (the cave had to hand-save it), so nothing else is needed here.
	static void crouchUpdateBeginMidHook(safetyhook::Context&)
	{
		for (int i = 0; i < 8; ++i)
		{
			sCrouchPrev[i] = sCrouchCurr[i];
			sCrouchPrevValid[i] = sCrouchCurrValid[i];
			sCrouchCurrValid[i] = 0;
		}
	}

	// Hook P @ interp populate: snapshot this player biped's current crouch. rax = unit ptr, edi = object index.
	static void crouchPopulateMidHook(safetyhook::Context& ctx)
	{
		uintptr_t base = halo2BaseNow();
		if (!base) return;
		uintptr_t unit = ctx.rax;
		if (!unit || IsBadReadPtr((void*)(unit + kUnitCrouchOff), 4)) return;
		int user = crouchResolveUserIndex(base, (uint32_t)ctx.rdi);
		if (user < 0) return;
		sCrouchCurr[user] = *(float*)(unit + kUnitCrouchOff);
		sCrouchCurrValid[user] = 1;
	}

	// Hook A @ sight build: swap the raw crouch read for lerp(prev,curr,delta) when available; else let the original
	// movss run. edi = object index. On the interp path we set xmm0 and skip the 9-byte movss (via ctx.rip); on any
	// fallback we touch nothing so the trampoline runs the original movss (raw crouch).
	static void crouchSightMidHook(safetyhook::Context& ctx)
	{
		uintptr_t base = halo2BaseNow();
		if (!base) return;                                          // can't resolve -> raw movss
		if (*(uint8_t*)(base + kRvaInterpEnabled) == 0) return;     // interpolation disabled -> raw
		if (*(uint8_t*)(base + kRvaInterpInProgress) != 0) return;  // mid tick-update -> raw
		int user = crouchResolveUserIndex(base, (uint32_t)ctx.rdi);
		if (user < 0) return;
		if (!sCrouchCurrValid[user] || !sCrouchPrevValid[user]) return; // need both ticks -> raw
		float delta = *(float*)(base + kRvaInterpDelta);
		float prev = sCrouchPrev[user];
		float curr = sCrouchCurr[user];
		ctx.xmm0.f32[0] = prev + (curr - prev) * delta; // interpolated eye-height crouch
		ctx.rip = base + kRvaCrouchSightCont;           // skip the raw movss so our xmm0 survives
	}


	// ---- Fix 3: rocket-anim heap patcher worker (fast cadence) ----
	void applyAll(bool applyFix)
	{
		std::vector<uintptr_t> headers;
		{
			std::lock_guard<std::mutex> lock(mHeadersMutex);

			bool cacheOk = !mCachedHeaders.empty();
			for (uintptr_t h : mCachedHeaders) { if (!headerValid(h)) { cacheOk = false; break; } }

			if (!cacheOk)
			{
				// poll quickly until the tag is loaded (fires within ~400ms of a map/weapon load)
				uint64_t now = GetTickCount64();
				if (mCachedHeaders.empty() || (now - mLastScanTick) >= 400)
				{
					mLastScanTick = now;
					mCachedHeaders = findRocketAnimHeaders(); // PRIMARY: tag-table direct lookup (no heap sweep)

					// FALLBACK (rare): if the tag-table lookup found nothing but we ARE in a loaded game
					// (so it should have), the offsets may have shifted - brute-force the heap, rate-limited
					// to once every 5s so a genuine "rocket not loaded" state doesn't keep scanning.
					if (mCachedHeaders.empty() && tagTableIsLoaded() && (now - mLastFallbackScan) >= 5000)
					{
						mLastFallbackScan = now;
						mCachedHeaders = scanForHeaders();
					}
				}
			}
			headers = mCachedHeaders;
		}

		for (uintptr_t h : headers) writeHeader(h, applyFix);
	}

	void workerLoop()
	{
		while (mRunning)
		{
			try { applyAll(true); }
			catch (...) { /* keep the worker alive across transient failures */ }
			// poll ~400ms (was 2000ms) so the heap fix fires fast after the tag loads
			for (int i = 0; i < 4 && mRunning; ++i)
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
	}

	void startWorker()
	{
		if (mRunning) return;
		mRunning = true;
		applyAll(true);
		mWorker = std::thread([this]() { workerLoop(); });
	}

	void stopWorker()
	{
		mRunning = false;
		if (mWorker.joinable()) mWorker.join();
	}


	void onToggle(bool& newValue)
	{
		PLOG_DEBUG << "AnimationFixes onToggle, newValue: " << newValue;
		try
		{
			lockOrThrow(messagesGUIWeak, messagesGUI);

			if (newValue)
			{
				uintptr_t base = halo2BaseNow();

				messagesGUI->addMessage("Animation Fixes ON:");

				// Each hook is skipped if your loaded dll already carries that fix as a baked-in cave
				// (so HCM never double-hooks the same site).
				if (siteIsStaticallyPatched(base, kRvaSnap, kCleanSnap, sizeof(kCleanSnap)))
					messagesGUI->addMessage("  rocket barrel codec snap: SKIPPED (already patched in your dll)");
				else
				{
					mBarrelSnapHook->setWantsToBeAttached(true);
					messagesGUI->addMessage("  rocket barrel codec snap: APPLIED");
				}

				if (siteIsStaticallyPatched(base, kRvaRckt, kCleanRckt, sizeof(kCleanRckt)))
					messagesGUI->addMessage("  rocket barrel render guard (.rckt): SKIPPED (already patched in your dll)");
				else
				{
					mRcktHook->setWantsToBeAttached(true);
					messagesGUI->addMessage("  rocket barrel render guard (.rckt): APPLIED");
				}

				if (siteIsStaticallyPatched(base, kRvaCycloPopulate, kCleanCycloPopulate, sizeof(kCleanCycloPopulate)))
					messagesGUI->addMessage("  cyclotron elevator: SKIPPED (already patched in your dll)");
				else
				{
					// The gate hook self-gates on the level (see cyclotronGateDetour), so we arm it regardless
					// of the current map - it activates once you're on cyclotron. Report whether that map is
					// actually loaded right now so it's clear the fix isn't doing anything on other maps.
					sCyclotronGateHook->setWantsToBeAttached(true);
					if (cyclotronMapLoaded())
						messagesGUI->addMessage("  cyclotron elevator: APPLIED");
					else
					{
						PLOG_INFO << "AnimationFixes: cyclotron elevator fix skipped for now - cyclotron map is not loaded (hook armed; it takes effect when you load cyclotron).";
						messagesGUI->addMessage("  cyclotron elevator: SKIPPED (cyclotron map not loaded - applies when you load cyclotron)");
					}
				}

				// Fix 4: FP legs/body always-interpolate (high-FPS leg jitter). Direct 2-byte NOP; verify the full
				// test r15b,r15b + jz context so a build mismatch or already-baked dll is detected, not mis-patched.
				{
					uintptr_t ctx = base + kRvaFpLegsJz - 3;
					if (!base || IsBadReadPtr((void*)ctx, 5))
						messagesGUI->addMessage("  FP legs interpolation: SKIPPED (halo2.dll not ready)");
					else if (memcmp((void*)ctx, kFpLegsStock5, sizeof(kFpLegsStock5)) == 0)
					{
						writeTextBytes(base + kRvaFpLegsJz, kFpLegsJzNop, sizeof(kFpLegsJzNop)); // 74 14 -> 90 90
						mFpLegsPatchApplied = true;
						messagesGUI->addMessage("  FP legs interpolation: APPLIED");
					}
					else if (memcmp((void*)ctx, kFpLegsFixed5, sizeof(kFpLegsFixed5)) == 0)
						messagesGUI->addMessage("  FP legs interpolation: SKIPPED (already patched in your dll)");
					else
						messagesGUI->addMessage("  FP legs interpolation: SKIPPED (site doesn't match build 1.3528)");
				}

				// Fix 5: crouch interpolation (3 hooks as one unit; detect a baked-in static .crouch cave via the sight site)
				if (siteIsStaticallyPatched(base, kRvaCrouchSight, kCleanCrouchSight, sizeof(kCleanCrouchSight)))
					messagesGUI->addMessage("  crouch interpolation: SKIPPED (already patched in your dll)");
				else
				{
					// clear stale snapshots so the first frames after enabling fall back to raw until both ticks captured
					for (int i = 0; i < 8; ++i) { sCrouchCurrValid[i] = 0; sCrouchPrevValid[i] = 0; }
					mCrouchUpdateBeginHook->setWantsToBeAttached(true);
					mCrouchPopulateHook->setWantsToBeAttached(true);
					mCrouchSightHook->setWantsToBeAttached(true);
					messagesGUI->addMessage("  crouch interpolation: APPLIED");
				}

				startWorker();
				messagesGUI->addMessage("  rocket launcher animation: APPLIED");
			}
			else
			{
				// detach is harmless for hooks we never attached
				mBarrelSnapHook->setWantsToBeAttached(false);
				mRcktHook->setWantsToBeAttached(false);
				sCyclotronGateHook->setWantsToBeAttached(false);
				mCrouchUpdateBeginHook->setWantsToBeAttached(false);
				mCrouchPopulateHook->setWantsToBeAttached(false);
				mCrouchSightHook->setWantsToBeAttached(false);

				// Fix 4: restore the FP legs jz only if WE patched it (leave a baked-in dll fix untouched)
				if (mFpLegsPatchApplied)
				{
					uintptr_t base = halo2BaseNow();
					if (base && !IsBadReadPtr((void*)(base + kRvaFpLegsJz), 2))
						writeTextBytes(base + kRvaFpLegsJz, kFpLegsJzOrig, sizeof(kFpLegsJzOrig)); // 90 90 -> 74 14
					mFpLegsPatchApplied = false;
				}

				stopWorker();
				applyAll(false); // restore the rocket-anim tag bytes
				{
					std::lock_guard<std::mutex> lock(mHeadersMutex);
					mCachedHeaders.clear();
				}
				messagesGUI->addMessage("Animation Fixes disabled.");
			}
		}
		catch (HCMRuntimeException ex)
		{
			runtimeExceptions->handleMessage(ex);
		}
	}


public:
	AnimationFixesImpl(GameState gameImpl, IDIContainer& dicon)
		: mGame(gameImpl),
		mToggleCallback(dicon.Resolve<SettingsStateAndEvents>().lock()->animationFixesToggle->valueChangedEvent, [this](bool& n) { onToggle(n); }),
		messagesGUIWeak(dicon.Resolve<IMessagesGUI>()),
		runtimeExceptions(dicon.Resolve<RuntimeExceptionHandler>())
	{
		gHalo2Base.store((uintptr_t)GetModuleHandleW(L"halo2.dll"));

		auto ptr = dicon.Resolve<PointerDataStore>().lock();

		auto barrelSnapFunction = ptr->getData<std::shared_ptr<MultilevelPointer>>(nameof(animFixBarrelSnapFunction), gameImpl);
		mBarrelSnapHook = ModuleMidHook::make(gameImpl.toModuleName(), barrelSnapFunction, &barrelSnapMidHook);

		auto rcktFunction = ptr->getData<std::shared_ptr<MultilevelPointer>>(nameof(animFixRcktFunction), gameImpl);
		mRcktHook = ModuleMidHook::make(gameImpl.toModuleName(), rcktFunction, &rcktMidHook);

		auto cyclotronGateFunction = ptr->getData<std::shared_ptr<MultilevelPointer>>(nameof(animFixCyclotronGateFunction), gameImpl);
		sCyclotronGateHook = ModuleInlineHook::make(gameImpl.toModuleName(), cyclotronGateFunction, &cyclotronGateDetour);

		// Fix 5: crouch interpolation - three mid-hooks built inline from module + RVA (no InternalPointerData entry
		// needed; the sight-site build check gates them). Mirrors H2ArmorColour's inline ModuleOffset construction.
		auto crouchSightFn = std::make_shared<MultilevelPointerSpecialisation::ModuleOffset>(gameImpl.toModuleName(), std::vector<int64_t>{ (int64_t)kRvaCrouchSight });
		mCrouchSightHook = ModuleMidHook::make(gameImpl.toModuleName(), crouchSightFn, &crouchSightMidHook);
		auto crouchUpdateFn = std::make_shared<MultilevelPointerSpecialisation::ModuleOffset>(gameImpl.toModuleName(), std::vector<int64_t>{ (int64_t)kRvaCrouchUpdateBegin });
		mCrouchUpdateBeginHook = ModuleMidHook::make(gameImpl.toModuleName(), crouchUpdateFn, &crouchUpdateBeginMidHook);
		auto crouchPopulateFn = std::make_shared<MultilevelPointerSpecialisation::ModuleOffset>(gameImpl.toModuleName(), std::vector<int64_t>{ (int64_t)kRvaCrouchPopulate });
		mCrouchPopulateHook = ModuleMidHook::make(gameImpl.toModuleName(), crouchPopulateFn, &crouchPopulateMidHook);
	}

	~AnimationFixesImpl()
	{
		stopWorker();
	}
};


AnimationFixes::AnimationFixes(GameState gameImpl, IDIContainer& dicon)
{
	switch (gameImpl)
	{
	case GameState::Value::Halo2:
		pimpl = std::make_unique<AnimationFixesImpl<GameState::Value::Halo2>>(gameImpl, dicon);
		break;

	default:
		throw HCMInitException("AnimationFixes not impl for this game");
	}
}

AnimationFixes::~AnimationFixes()
{
	PLOG_DEBUG << "~" << getName();
}
