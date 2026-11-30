#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_TILE_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_TILE_H_

#include "Kyty/Core/Common.h"

#include "Emulator/Common.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

enum class TileMode
{
	VideoOutLinear,
	VideoOutTiled,
	TextureLinear,
	TextureTiled,
	// RenderTextureLinear,
	// RenderTextureTiled,
};

struct TileSizeAlign
{
	uint32_t size  = 0;
	uint32_t align = 0;
};

struct TileSizeOffset
{
	uint32_t size   = 0;
	uint32_t offset = 0;
};

struct TilePaddedSize
{
	uint32_t width  = 0;
	uint32_t height = 0;
};

void TileInit();
void TileConvertTiledToLinear(void* dst, const void* src, TileMode mode, uint32_t width, uint32_t height, bool neo);
void TileConvertTiledToLinear(void* dst, const void* src, TileMode mode, uint32_t dfmt, uint32_t nfmt, uint32_t width, uint32_t height,
                              uint32_t pitch, uint32_t levels, bool neo);
// Display_2dThin (tile mode 10) BGRA8: 128x128 macro tiles; padded pitch/height from
// TileGetTextureSize's dynamic Display Thin rule. Dest rows are tightly packed (width).
void TileConvertDisplayThinBgraToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch, bool neo);

bool TileGetDepthSize(uint32_t width, uint32_t height, uint32_t pitch, uint32_t z_format, uint32_t stencil_format, bool htile, bool neo,
                      bool next_gen, TileSizeAlign* stencil_size, TileSizeAlign* htile_size, TileSizeAlign* depth_size);
void TileGetVideoOutSize(uint32_t width, uint32_t height, uint32_t pitch, bool tile, bool neo, TileSizeAlign* size);
// Computes the allocation for a Gen5 color target. Mode 0x1b is the 64 KiB
// rotated-X swizzle used by render targets; the result is padded to complete
// swizzle blocks rather than treated as a linear byte span. Mode 0 is linear:
// pitch-sized rows.
void TileGetRenderTargetSize(uint32_t width, uint32_t height, uint32_t pitch, uint32_t tile_mode, uint32_t bytes_per_texel,
                             TileSizeAlign* size);
// Width in elements of a 64 KiB swizzle block for an exact power-of-two BPE.
// Returns zero for unsupported element sizes.
[[nodiscard]] uint32_t TileGet64KBBlockWidth(uint32_t bytes_per_element);
[[nodiscard]] uint32_t TileAlign64KBPitch(uint32_t width, uint32_t bytes_per_element);
// Element pitch of a linear Gen5 surface: rows aligned to 256 bytes.
// Returns zero for unsupported element sizes.
[[nodiscard]] uint32_t TileAlignLinearPitch(uint32_t width, uint32_t bytes_per_element);
// Byte offset of texel (x,y) inside a Gen5 kRenderTarget (tile mode 27) surface.
// pitch_elems is the element pitch used for the block grid (0 → width).
// Supported: 1-, 2-, 4-, and 8-byte elements. slice is the array layer or
// volume depth index; it permutes the within-block pipe bits.
uint64_t TileGetSw64kRxOffset(uint32_t x, uint32_t y, uint32_t pitch_elems, uint32_t bytes_per_element, uint32_t slice = 0u);
// Detile kRenderTarget into tightly packed linear rows of width*bytes_per_element.
void TileConvertSw64kRxToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems,
                                uint32_t bytes_per_element, uint32_t slice = 0u);
// Gen5 kStandard64KB (tile mode 9) sample atlas layout. The element size
// determines the 64 KiB block geometry and the within-block swizzle.
uint64_t TileGetStandard64KBOffset(uint32_t x, uint32_t y, uint32_t pitch_elems, uint32_t bytes_per_element);
void     TileConvertStandard64KBToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems,
                                         uint32_t bytes_per_element);
// Gen5 depth tile mode 24 stores 16- or 32-bit depth samples in 64 KiB
// Z-order blocks. This is distinct from render-target tile mode 27 despite
// identical block size.
// layer permutes the within-block Z_X address bits for 2D array slices.
uint64_t TileGetDepth64KBOffset(uint32_t x, uint32_t y, uint32_t pitch_elems, uint32_t bytes_per_element,
                                uint32_t layer = 0u);
void     TileConvertDepth64KBToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems,
	                                      uint32_t bytes_per_element, uint32_t layer = 0u);
// The bytes a depth 64 KiB block holds for slice from_slice, read as slice to_slice, are the block's samples
// translated by XOR: sample (x, y) of the read is sample (x ^ dx, y ^ dy) of the write.
void     TileGetDepth64KBSliceShift(uint32_t bytes_per_element, uint32_t from_slice, uint32_t to_slice, uint32_t* dx, uint32_t* dy);
uint64_t TileGetDepth64KB32Offset(uint32_t x, uint32_t y, uint32_t pitch_elems);
// Gen5 kStandard4KB (tile mode 5) 32bpp surfaces. The layout is used by
// integer image load/store resources as well as sampled textures.
uint64_t TileGetStandard4KB32Offset(uint32_t x, uint32_t y, uint32_t pitch_elems);
void     TileConvertStandard4KB32ToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems);
uint64_t TileGetStandard4KBOffset(uint32_t x, uint32_t y, uint32_t pitch_elems, uint32_t bytes_per_element);
[[nodiscard]] uint32_t TileGetStandard4KBContiguousElements(uint32_t x, uint32_t bytes_per_element);
void     TileConvertStandard4KBToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems,
                                        uint32_t bytes_per_element);
// Gen5 SW_256B_S (tile mode 1): 256-byte blocks of 16x16 (1 byte), 16x8 (2), 8x8 (4), 8x4 (8) or 4x4 (16)
// elements in row-major order; inside a block the elements follow the low eight address bits of SW_4KB_S.
[[nodiscard]] bool TileGetStandard256BBlock(uint32_t bytes_per_element, uint32_t* width, uint32_t* height);
uint64_t TileGetStandard256BOffset(uint32_t x, uint32_t y, uint32_t pitch_elems, uint32_t bytes_per_element);
void     TileConvertStandard256BToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems,
                                         uint32_t bytes_per_element);
// Gen5 SW_4KB_S volumes (RDNA2 3D standard swizzle) interleave Z inside each 4 KiB block, so a 3D descriptor
// cannot be represented as independently tiled 2D slices. The element size selects the block shape: 16x16x16
// elements for 1 byte, 8x16x16 for 2, 8x16x8 for 4, 8x8x8 for 8 and 4x8x8 for 16. Blocks follow each other
// along X, then Y, then Z; pitch_elems is the block-aligned row length in elements.
[[nodiscard]] bool TileGetStandard4KBVolumeBlock(uint32_t bytes_per_element, uint32_t* width, uint32_t* height, uint32_t* depth);
uint64_t TileGetStandard4KBVolumeOffset(uint32_t x, uint32_t y, uint32_t z, uint32_t pitch_elems, uint32_t height,
                                        uint32_t bytes_per_element);
void     TileConvertStandard4KBVolumeToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t depth,
                                              uint32_t pitch_elems, uint32_t bytes_per_element);
[[nodiscard]] bool TileTryGetStandard4KBVolumeSize(uint32_t width, uint32_t height, uint32_t depth, uint32_t pitch_elems,
                                                   uint32_t bytes_per_element, TileSizeAlign* size);
// The same volumes in SW_64KB_S: the 64 KiB pattern keeps the 4 KiB pattern in its low 12 address bits and adds four
// coordinate bits (32x32x16 elements for 4 bytes). block_bytes is 4096 or 65536.
[[nodiscard]] bool TileGetStandardVolumeBlock(uint32_t bytes_per_element, uint32_t block_bytes, uint32_t* width, uint32_t* height,
                                              uint32_t* depth);
void               TileConvertStandardVolumeToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t depth,
                                                     uint32_t pitch_elems, uint32_t bytes_per_element, uint32_t block_bytes);
uint64_t           TileGetStandardVolumeOffset(uint32_t x, uint32_t y, uint32_t z, uint32_t pitch_elems, uint32_t height,
                                               uint32_t bytes_per_element, uint32_t block_bytes);
[[nodiscard]] bool TileTryGetStandardVolumeSize(uint32_t width, uint32_t height, uint32_t depth, uint32_t pitch_elems,
                                                uint32_t bytes_per_element, uint32_t block_bytes, TileSizeAlign* size);
void     TileGetTextureSize(uint32_t dfmt, uint32_t nfmt, uint32_t width, uint32_t height, uint32_t pitch, uint32_t levels, uint32_t tile,
                            bool neo, TileSizeAlign* total_size, TileSizeOffset* level_sizes, TilePaddedSize* padded_size);
// TileGetTextureSize2 for a descriptor that may name no layout (probed words):
// false where TileGetTextureSize2 exits, with the outputs then unspecified.
[[nodiscard]] bool TileTryGetTextureSize2(uint32_t format, uint32_t width, uint32_t height, uint32_t pitch, uint32_t levels,
                                          uint32_t tile, TileSizeAlign* total_size, TileSizeOffset* level_sizes,
                                          TilePaddedSize* padded_size);
void     TileGetTextureSize2(uint32_t format, uint32_t width, uint32_t height, uint32_t pitch, uint32_t levels, uint32_t tile,
                             TileSizeAlign* total_size, TileSizeOffset* level_sizes, TilePaddedSize* padded_size);

// Unified Gen5 detile request. Offsets come only from the existing layout
// helpers (TileGet*Offset); no alternate address math is allowed.
enum class TileDetileLayout : uint32_t
{
	Sw64kRx,      // tile mode 27 / kRenderTarget (1, 4 or 8 BPE)
	Standard64KB, // tile mode 9  (1/2/4/8/16 BPE)
	Standard4KB,  // tile mode 5  (power-of-two BPE <= 16)
	Standard256B, // tile mode 1  (power-of-two BPE <= 16)
	Depth64KB,    // tile mode 24 (2 or 4 BPE)
};

struct TileDetileRequest
{
	void*            dst               = nullptr;
	const void*      src               = nullptr;
	uint32_t         width             = 0; // elements (or BC blocks)
	uint32_t         height            = 0;
	uint32_t         pitch_elems       = 0; // guest tiled pitch in elements
	uint32_t         dst_pitch_elems   = 0; // linear row pitch in elements
	uint32_t         bytes_per_element = 0;
	TileDetileLayout layout            = TileDetileLayout::Sw64kRx;
	uint32_t         slice             = 0; // Array layer or volume depth index; valid for Depth64KB and Sw64kRx.
	// Guest tiled allocation size. A nonzero value is a hard source-read limit
	// for every detile path; GPU paths require it. Zero is retained only for
	// legacy host wrappers whose containing allocation was validated by the caller.
	uint64_t         src_bytes         = 0;
};

// Exact buffer-to-image row contract for BC1's 4x4, 8-byte blocks. Vulkan
// expresses bufferRowLength in texels even though the detiler operates on
// blocks, so callers use buffer_row_length_texels for VkBufferImageCopy.
struct TileBc1BufferCopyLayout
{
	uint32_t copy_width_blocks        = 0;
	uint32_t copy_height_blocks       = 0;
	uint32_t row_pitch_blocks         = 0;
	uint32_t buffer_row_length_texels = 0;
};

// pitch_texels of zero selects the image width. Rejects a pitch smaller than
// width and any value whose four-texel block rounding cannot fit Vulkan's
// uint32 bufferRowLength field.
[[nodiscard]] bool TileGetBc1BufferCopyLayout(uint32_t width_texels, uint32_t height_texels, uint32_t pitch_texels,
                                               TileBc1BufferCopyLayout* layout);

// True when layout, dimensions, arithmetic, and any supplied source range are valid.
[[nodiscard]] bool TileDetileIsSupported(const TileDetileRequest& request);
// Scalar golden path: one element at a time via TileGet*Offset. Tests only.
[[nodiscard]] bool TileDetileReference(const TileDetileRequest& request);
// Production host path. Must match TileDetileReference byte-for-byte.
[[nodiscard]] bool TileDetile(const TileDetileRequest& request);
// Workgroup-structured host path (same math as the GPU compute kernel).
// Used for golden equality against reference without requiring a Vulkan device.
[[nodiscard]] bool TileDetileComputeStyle(const TileDetileRequest& request);

// Regression-only selector for the production CPU dispatcher. This lets the
// standard-swizzle tests prove the contiguous-copy branch is selected without
// adding counters or synchronization to the texture hot path.
enum class TileDetileProductionPath : uint32_t
{
	Unsupported,
	ComputeStyle,
	StandardContiguous,
	Sw64kRxBlocks,
};

[[nodiscard]] TileDetileProductionPath TileDetileGetProductionPathForTesting(const TileDetileRequest& request);

struct GraphicContext;
class CommandBuffer;
struct VulkanBuffer;
struct VulkanImage;

// Describes how a detiled element grid is copied into a Vulkan image. The
// element grid is expressed in blocks for compressed formats, while Vulkan
// buffer-copy dimensions remain texels.
struct TileGpuDetileImageCopy
{
	// Zero selects Vulkan's tightly packed image extent; compressed extents are
	// rounded to complete elements internally.
	uint32_t buffer_row_length_texels = 0;
	uint32_t copy_width_texels        = 0;
	uint32_t copy_height_texels       = 0;
	uint32_t texels_per_element_x     = 1;
	uint32_t texels_per_element_y     = 1;
};

// GPU detile is diagnostic-only. Production texture upload remains on the
// validated CPU detile path until an asynchronous GPU integration has its own
// performance and lifetime evidence.
enum class TileGpuDetileStatus : uint32_t
{
	Success,
	InvalidRequest,
	ContextUnavailable,
	ContextBusy,
	ContextMismatch,
	DeviceUnsupported,
	DiagnosticCapacityExceeded,
	ResourceUnavailable,
	UploadFailed,
	ReadbackFailed,
	SubmitFailed,
	FenceTimeout,
	FenceFailed,
	ImagePathUnsupported,
};

// Deterministic unit-test seam for diagnostic-session failure paths. Runtime
// code must leave this at None.
enum class TileGpuDetileTestFault : uint32_t
{
	None,
	CreateFence,
	AllocateMemory,
	ResetFence,
	WaitTimeout,
	ReleaseTimeout,
};

void TileGpuDetileSetTestFaultForTesting(TileGpuDetileTestFault fault);

// Validates element-grid to texel-grid conversion before a diagnostic GPU
// submission. This has no Vulkan-device side effects.
[[nodiscard]] bool TileGpuDetileImageCopyIsSupported(const TileDetileRequest& request, const TileGpuDetileImageCopy& copy,
                                                     uint32_t image_width_texels, uint32_t image_height_texels);

// GPU compute detile into host memory for diagnostic/golden comparison only.
// request.src and request.dst must be set. A timeout leaves the context-owned
// session in flight; it is not freed or reused until its fence completes. The
// prospective sum of retained tiled and linear capacities is capped at 16 MiB
// and returns DiagnosticCapacityExceeded before any capacity expansion.
[[nodiscard]] TileGpuDetileStatus TileGpuDetile(GraphicContext* ctx, const TileDetileRequest& request);

// GPU-to-image integration is deliberately unsupported at present. The
// function validates its block/texel contract then returns
// ImagePathUnsupported without creating Vulkan resources; callers must not
// substitute it for CPU detile/upload.
[[nodiscard]] TileGpuDetileStatus TileGpuDetileToImage(GraphicContext* ctx, const TileDetileRequest& request, VulkanImage* dst_image,
                                                       const TileGpuDetileImageCopy& copy, uint64_t dst_layout);

// Side-effect-free validation for the production D16 inline path. source_range
// is the complete VkBuffer range; source_offset selects the tiled surface.
[[nodiscard]] bool TileGpuDetileDepthD16InlineIsSupported(uint64_t source_offset, uint64_t source_range, uint32_t width,
	                                                       uint32_t height, uint32_t pitch_elems,
	                                                       uint64_t* required_source_bytes = nullptr,
	                                                       uint64_t* linear_bytes = nullptr);

// Records D16 Depth64KB detile and depth-image upload in the caller's active
// graphics command buffer. It never submits, waits, or reads guest memory.
[[nodiscard]] TileGpuDetileStatus TileGpuDetileDepthD16Inline(GraphicContext* ctx, CommandBuffer* command_buffer,
	                                                          const VulkanBuffer* source_buffer, uint64_t source_offset,
	                                                          uint64_t source_range, VulkanImage* dst_image, uint32_t width,
	                                                          uint32_t height, uint32_t pitch_elems);

// Lifecycle owners call this before replacing a live GraphicContext. It waits
// for a bounded interval for a submitted diagnostic session, then returns
// false and retains its Vulkan objects rather than freeing them while live.
[[nodiscard]] bool TileGpuDetileReleaseContext(GraphicContext* ctx);

} // namespace Kyty::Libs::Graphics

#endif

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_TILE_H_ */
