#pragma once
#include "pch.h"
#include "IOptionalCheat.h"
#include "GameState.h"
#include "DIContainer.h"

class IUncapPortalTraversalImpl { public: virtual ~IUncapPortalTraversalImpl() = default; };

// Halo 2 only (halo2.dll 1.3528). Stops portal-heavy views from losing parts of the level ("overflowed working portal
// stack during visibility traversal"), two ways:
//   * portals in a plane the camera is within 1/64 wu of, but is not standing in, get a side instead of being
//     crossable both ways (the cause of the overflow);
//   * the working portal stack goes from 1024 to 4096 entries. The stock stacks are locals of the region-building
//     function, so that function is detoured to a replacement with static buffers which calls the game's own traversal,
//     merge and region code.
// Every other limit of the region (128 clusters - see Uncap Cluster Limit - and 512 volumes) is unchanged.
// Reverted in full on toggle-off.
class UncapPortalTraversal : public IOptionalCheat
{
private:
	std::unique_ptr<IUncapPortalTraversalImpl> pimpl;

public:
	UncapPortalTraversal(GameState gameImpl, IDIContainer& dicon);
	~UncapPortalTraversal();

	std::string_view getName() override { return nameof(UncapPortalTraversal); }
};
