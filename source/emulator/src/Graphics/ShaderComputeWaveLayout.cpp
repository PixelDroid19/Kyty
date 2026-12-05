#include "Emulator/Graphics/ShaderComputeWaveLayout.h"

#include <limits>

namespace Kyty::Libs::Graphics {

namespace {

constexpr uint32_t kComputeShaderEnable = 0x0001u;
constexpr uint32_t kPartialThreadgroup  = 0x0002u;
constexpr uint32_t kForceStartAtZero    = 0x0004u;
constexpr uint32_t kOrderedAppendEnable = 0x0008u;
constexpr uint32_t kOrderedAppendMode   = 0x0010u;
constexpr uint32_t kUseThreadDimensions = 0x0020u;
constexpr uint32_t kOrderMode           = 0x0040u;
constexpr uint32_t kWave32Enable        = 0x8000u;
constexpr uint32_t kKnownDispatchBits   = kComputeShaderEnable | kPartialThreadgroup | kForceStartAtZero | kOrderedAppendEnable |
                                          kOrderedAppendMode | kUseThreadDimensions | kOrderMode | kWave32Enable;
constexpr uint32_t kDeferredDispatchControl =
    kPartialThreadgroup | kForceStartAtZero | kOrderedAppendEnable | kOrderedAppendMode | kUseThreadDimensions;
constexpr uint32_t kGuestWaveSize       = 64u;
constexpr uint32_t kNativeSubgroupSize  = 32u;
constexpr uint32_t kSplitNarrowLanes    = 16u;
constexpr uint32_t kSplitNarrowestLanes = 8u;
// Hosts whose subgroups go down to 8 lanes give a 16-lane hardware thread 64
// dwords of registers per lane; a guest allocating more spills there, and its
// cost outweighs the extra rendezvous of twice as many 8-lane parts.
constexpr uint32_t kSplitNarrowVgprs = 64u;
// A 32-lane hardware thread on such a host holds half of that per lane.
constexpr uint32_t kNativeWave32Vgprs = kSplitNarrowVgprs / 2u;
constexpr uint32_t kLdsDwordBytes    = 4u;

[[nodiscard]] bool MultiplyU32(uint32_t a, uint32_t b, uint32_t* product) noexcept
{
	if (product == nullptr || (a != 0 && b > std::numeric_limits<uint32_t>::max() / a))
	{
		return false;
	}
	*product = a * b;
	return true;
}

} // namespace

bool ShaderNativeWave32PhysicalLocal(const uint32_t (&guest_local)[3], uint32_t (&physical_local)[3]) noexcept
{
	uint32_t local_xy    = 0;
	uint32_t invocations = 0;
	if (guest_local[0] == 0u || guest_local[1] == 0u || guest_local[2] == 0u || !MultiplyU32(guest_local[0], guest_local[1], &local_xy) ||
	    !MultiplyU32(local_xy, guest_local[2], &invocations) || invocations > std::numeric_limits<uint32_t>::max() - (kNativeSubgroupSize - 1u))
	{
		return false;
	}
	physical_local[0] = (invocations + kNativeSubgroupSize - 1u) / kNativeSubgroupSize * kNativeSubgroupSize;
	physical_local[1] = 1u;
	physical_local[2] = 1u;
	return true;
}

uint32_t ShaderSplitWavePartLanes(const ShaderComputeWaveCapabilities& capabilities, uint32_t lane_registers) noexcept
{
	if (capabilities.min_subgroup_size > kSplitNarrowLanes || capabilities.max_subgroup_size < kSplitNarrowLanes)
	{
		return kNativeSubgroupSize;
	}
	return capabilities.min_subgroup_size <= kSplitNarrowestLanes && lane_registers > kSplitNarrowVgprs ? kSplitNarrowestLanes
	                                                                                                    : kSplitNarrowLanes;
}

ShaderComputeWaveLayoutStatus ShaderBuildSplitComputeWaveLayout(const ShaderComputeWaveRequest&      request,
                                                                const ShaderComputeWaveCapabilities& capabilities,
                                                                ShaderComputeWaveLayout*             layout)
{
	if (layout == nullptr)
	{
		return ShaderComputeWaveLayoutStatus::InvalidArgument;
	}

	// An empty grid is a no-op even when it carries controls this layout cannot lower.
	if (request.groups[0] == 0 || request.groups[1] == 0 || request.groups[2] == 0)
	{
		return ShaderComputeWaveLayoutStatus::NoWork;
	}

	const uint32_t mode = request.dispatch_mode;
	if ((mode & ~kKnownDispatchBits) != 0 || (mode & kDeferredDispatchControl) != 0 || (mode & kComputeShaderEnable) == 0)
	{
		return ShaderComputeWaveLayoutStatus::UnsupportedDispatchMode;
	}
	// Wave32 fits one host subgroup; it splits only for the allocation that
	// spills at that width, on a host with exact width 8 or 16.
	const bool     wave32        = (mode & kWave32Enable) != 0;
	const uint32_t wave32_budget = capabilities.min_subgroup_size <= kSplitNarrowestLanes ? kNativeWave32Vgprs : kSplitNarrowVgprs;
	if (wave32 && request.vgprs <= wave32_budget)
	{
		return ShaderComputeWaveLayoutStatus::UnsupportedWidth;
	}

	// GFX10.3's ORDER_MODE selects ordered versus out-of-order wave launch. Both
	// values preserve the dispatch grid and do not alter this layout decision.

	const uint32_t guest_wave_size = wave32 ? kNativeSubgroupSize : kGuestWaveSize;
	// A 16-lane part holds 64 dwords per lane on a host that goes down to 8 lanes, and the guest's registers
	// plus the split's own state outgrow that: a measured wave32 program spilled 1,171 times there and 50 at 8.
	const uint32_t wave32_lanes    = capabilities.min_subgroup_size <= kSplitNarrowestLanes ? kSplitNarrowestLanes : kSplitNarrowLanes;
	// Each lane of a wave64 part also holds the guest SGPRs: a 64-VGPR, 104-SGPR program spent 831 s in the
	// Intel compiler at 16 lanes with 20,057 spills.
	const uint32_t part_lanes = wave32 ? wave32_lanes : ShaderSplitWavePartLanes(capabilities, request.vgprs + request.sgprs);
	if (!capabilities.size_control_enabled || !capabilities.full_subgroups_enabled || !capabilities.compute_required_size_supported ||
	    !capabilities.compute_ballot_shuffle_supported || capabilities.min_subgroup_size > part_lanes ||
	    capabilities.max_subgroup_size < part_lanes)
	{
		return ShaderComputeWaveLayoutStatus::MissingHostCapability;
	}

	if (request.lane_order != ShaderGuestLaneOrder::LinearXFirst)
	{
		return ShaderComputeWaveLayoutStatus::UnverifiedLaneOrder;
	}

	for (uint32_t axis = 0; axis < 3; ++axis)
	{
		if (request.groups[axis] > capabilities.max_group_count[axis])
		{
			return ShaderComputeWaveLayoutStatus::HostLimitExceeded;
		}
	}

	uint32_t guest_invocations = 1;
	for (uint32_t axis = 0; axis < 3; ++axis)
	{
		if (request.local[axis] == 0)
		{
			return ShaderComputeWaveLayoutStatus::InvalidLocalSize;
		}
		if (!MultiplyU32(guest_invocations, request.local[axis], &guest_invocations))
		{
			return ShaderComputeWaveLayoutStatus::InvalidLocalSize;
		}
	}
	// The padding lanes of a trailing partial wave start with EXEC clear.
	// Quotient/remainder avoids overflowing the rounding addition for a valid
	// uint32_t local product near UINT32_MAX.
	const uint32_t waves            = guest_invocations / guest_wave_size + (guest_invocations % guest_wave_size != 0u ? 1u : 0u);
	uint32_t       physical_local_x = 0;
	if (!MultiplyU32(waves, guest_wave_size, &physical_local_x))
	{
		return ShaderComputeWaveLayoutStatus::HostLimitExceeded;
	}

	uint32_t host_subgroups = 0;
	if (!MultiplyU32(waves, guest_wave_size / part_lanes, &host_subgroups))
	{
		return ShaderComputeWaveLayoutStatus::HostLimitExceeded;
	}

	uint32_t exchange_dwords = 0;
	if (!MultiplyU32(waves, ShaderSplitWaveExchangeDwords(part_lanes), &exchange_dwords) ||
	    request.lds_dwords > std::numeric_limits<uint32_t>::max() - exchange_dwords)
	{
		return ShaderComputeWaveLayoutStatus::HostLimitExceeded;
	}
	const uint32_t shared_dwords = request.lds_dwords + exchange_dwords;
	uint32_t       lds_bytes     = 0;
	if (!MultiplyU32(shared_dwords, kLdsDwordBytes, &lds_bytes))
	{
		return ShaderComputeWaveLayoutStatus::HostLimitExceeded;
	}

	if (physical_local_x > capabilities.max_local_size[0] || 1u > capabilities.max_local_size[1] || 1u > capabilities.max_local_size[2] ||
	    physical_local_x > capabilities.max_invocations || host_subgroups > capabilities.max_subgroups ||
	    lds_bytes > capabilities.max_shared_bytes)
	{
		return ShaderComputeWaveLayoutStatus::HostLimitExceeded;
	}

	ShaderComputeWaveLayout candidate {};
	candidate.strategy             = ShaderComputeWaveStrategy::Split64On32;
	candidate.guest_local[0]       = request.local[0];
	candidate.guest_local[1]       = request.local[1];
	candidate.guest_local[2]       = request.local[2];
	candidate.physical_local[0]    = physical_local_x;
	candidate.physical_local[1]    = 1;
	candidate.physical_local[2]    = 1;
	candidate.guest_wave_size      = guest_wave_size;
	candidate.native_subgroup_size = part_lanes;
	candidate.banks                = 1;
	candidate.waves                = waves;
	candidate.lds_dwords           = request.lds_dwords;
	*layout                        = candidate;

	return ShaderComputeWaveLayoutStatus::Supported;
}

} // namespace Kyty::Libs::Graphics
