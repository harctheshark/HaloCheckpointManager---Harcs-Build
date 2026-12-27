#pragma once
#include "pch.h"
#include "ModuleHook.h"
#include "MultilevelPointer.h"
#include "GameState.h"
#include <array>
#include <atomic>
#include <mutex>
#include <thread>

// ONE mid hook per game on setCameraDataFunction, shared by Free Camera and the Replay player (2026-11-29).
//
// They used to put two separate safetyhook mid hooks on the very same instruction. Stacked hooks only come off safely in
// the reverse order they went on - and the user did: replay playback (replay hook on), Free Camera on (its hook ON TOP),
// replay finished (the replay hook removed UNDERNEATH: the original bytes went back and its stub was freed), Free Camera
// off (it "restored" what it had saved: a jump into the replay's freed stub), Free Camera on again -> its new stub reused
// that memory and MCC crashed 2 ms later executing just below halo2.dll (2026-11-29 22:24, halo2 base 0x7FF8E1F80000,
// fault 0x7FF8E1F71A3F). Now the hub owns the only hook on that address and calls each feature's handler, in Slot order
// (the replay first, Free Camera last - it wins; the replay also steps back by itself while Free Camera is on).
namespace setcamhub
{
	enum Slot : int { Replay = 0, FreeCamera = 1, SlotCount = 2 };

	struct Hub
	{
		std::recursive_mutex m;
		std::unique_ptr<ModuleMidHook> hook;
		std::atomic<safetyhook::MidHookFn> fn[SlotCount]{};
		std::atomic<bool> on[SlotCount]{};
		std::atomic<int> running{ 0 };
	};
	inline std::array<Hub, 16> gHubs;
	inline int indexOf(GameState game) { return (int)(uint8_t)game.operator GameState::Value() % 16; }

	template <int G>
	void detour(SafetyHookContext& ctx)
	{
		Hub& h = gHubs[G];
		++h.running;
		for (int s = 0; s < SlotCount; ++s)
			if (h.on[s].load(std::memory_order_acquire))
				if (safetyhook::MidHookFn f = h.fn[s].load(std::memory_order_acquire)) f(ctx);
		--h.running;
	}

	inline safetyhook::MidHookFn detourFor(int g)
	{
		static constexpr safetyhook::MidHookFn k[16] = { &detour<0>, &detour<1>, &detour<2>, &detour<3>, &detour<4>, &detour<5>, &detour<6>, &detour<7>,
			&detour<8>, &detour<9>, &detour<10>, &detour<11>, &detour<12>, &detour<13>, &detour<14>, &detour<15> };
		return k[g & 15];
	}

	// a feature's handler; the hub's hook is made by the first feature (detached until a slot is enabled)
	inline void init(GameState game, const std::shared_ptr<MultilevelPointer>& setCameraDataFunction, Slot slot, safetyhook::MidHookFn handler)
	{
		const int g = indexOf(game);
		Hub& h = gHubs[g];
		std::scoped_lock lk(h.m);
		h.fn[slot] = handler;
		if (!h.hook) h.hook = ModuleMidHook::make(game.toModuleName(), setCameraDataFunction, detourFor(g));
	}

	// the hook is attached while any slot is on
	inline void enable(GameState game, Slot slot, bool on)
	{
		Hub& h = gHubs[indexOf(game)];
		std::scoped_lock lk(h.m);
		h.on[slot] = on;
		bool any = false;
		for (int s = 0; s < SlotCount; ++s) any = any || h.on[s].load();
		if (h.hook) h.hook->setWantsToBeAttached(any);
	}

	inline bool hasHook(GameState game)
	{
		Hub& h = gHubs[indexOf(game)];
		std::scoped_lock lk(h.m);
		return h.hook != nullptr;
	}

	// a feature goes away: its slot off and cleared; the hook itself goes once no feature is left
	inline void release(GameState game, Slot slot)
	{
		Hub& h = gHubs[indexOf(game)];
		std::scoped_lock lk(h.m);
		enable(game, slot, false);
		h.fn[slot] = nullptr;
		for (int i = 0; i < 500 && h.running.load() > 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
		bool anyFn = false;
		for (int s = 0; s < SlotCount; ++s) anyFn = anyFn || h.fn[s].load() != nullptr;
		if (!anyFn) h.hook.reset();
	}
}
