#include "Emulator/Graphics/Tile.h"

#include "Kyty/Core/DbgAssert.h"
#include "Kyty/Core/String.h"
#include "Kyty/Core/Threads.h"

#include "Emulator/Graphics/AsyncJob.h"
#include "Emulator/Graphics/DebugStats.h"
#include "Emulator/Graphics/Gen5TextureMipLayout.h"
#include "Emulator/Graphics/Shader.h"
#include "Emulator/Profiler.h"

#if KYTY_COMPILER != KYTY_COMPILER_CLANG && KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <intrin.h>
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Libs::Graphics {

static uint32_t IntLog2(uint32_t i)
{
#if KYTY_COMPILER == KYTY_COMPILER_CLANG || KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
	return 31 - __builtin_clz(i | 1u);
#else
	unsigned long temp;
	_BitScanReverse(&temp, i | 1u);
	return temp;
#endif
}

static bool IsPowerOfTwo(uint32_t x)
{
	return (x != 0) && ((x & (x - 1)) == 0);
}

struct Uint128
{
	uint64_t n[2];
};

struct Uint256
{
	Uint128 n[2];
};

class Tiler
{
public:
	Tiler(): m_job1(nullptr), m_job2(nullptr) /*, m_job3(nullptr), m_job4(nullptr)*/
	{
		if (!Core::Thread::IsMainThread()) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: !Core::Thread::IsMainThread() condition ignored (continuing)\n"); }
	}
	virtual ~Tiler() { KYTY_NOT_IMPLEMENTED; }

	KYTY_CLASS_NO_COPY(Tiler);

	Core::Mutex m_mutex;

	AsyncJob m_job1;
	AsyncJob m_job2;
	// AsyncJob m_job3;
	// AsyncJob m_job4;
};

class Tiler32
{
public:
	uint32_t m_macro_tile_height = 0;
	uint32_t m_bank_height       = 0;
	uint32_t m_num_banks         = 0;
	uint32_t m_num_pipes         = 0;
	uint32_t m_padded_width      = 0;
	uint32_t m_padded_height     = 0;
	uint32_t m_pipe_bits         = 0;
	uint32_t m_bank_bits         = 0;

	void Init(uint32_t width, uint32_t height, bool neo)
	{
		m_macro_tile_height = (neo ? 128 : 64);
		m_bank_height       = neo ? 2 : 1;
		m_num_banks         = neo ? 8 : 16;
		m_num_pipes         = neo ? 16 : 8;
		m_padded_width      = width;
		if (height == 1080)
		{
			m_padded_height = neo ? 1152 : 1088;
		}
		if (height == 720)
		{
			m_padded_height = 768;
		}
		m_pipe_bits = neo ? 4 : 3;
		m_bank_bits = neo ? 3 : 4;
	}

	// Display_2dThin / dynamic tile-10: pad pitch and height to 128-texel macro tiles.
	void InitDisplayThin(uint32_t /*width*/, uint32_t height, uint32_t pitch, bool neo)
	{
		const auto align_up = [](uint32_t value, uint32_t alignment) -> uint32_t
		{ return ((value + alignment - 1u) / alignment) * alignment; };
		m_macro_tile_height = 128;
		m_bank_height       = neo ? 2 : 1;
		m_num_banks         = neo ? 8 : 16;
		m_num_pipes         = neo ? 16 : 8;
		m_padded_width      = align_up(pitch, 128u);
		m_padded_height     = align_up(height, 128u);
		m_pipe_bits         = neo ? 4 : 3;
		m_bank_bits         = neo ? 3 : 4;
	}

	static uint32_t GetElementIndex(uint32_t x, uint32_t y)
	{
		uint32_t elem = 0;
		elem |= ((x >> 0u) & 0x1u) << 0u;
		elem |= ((x >> 1u) & 0x1u) << 1u;
		elem |= ((y >> 0u) & 0x1u) << 2u;
		elem |= ((x >> 2u) & 0x1u) << 3u;
		elem |= ((y >> 1u) & 0x1u) << 4u;
		elem |= ((y >> 2u) & 0x1u) << 5u;

		return elem;
	}

	static uint32_t GetPipeIndex(uint32_t x, uint32_t y, bool neo)
	{
		uint32_t pipe = 0;

		if (!neo)
		{
			pipe |= (((x >> 3u) ^ (y >> 3u) ^ (x >> 4u)) & 0x1u) << 0u;
			pipe |= (((x >> 4u) ^ (y >> 4u)) & 0x1u) << 1u;
			pipe |= (((x >> 5u) ^ (y >> 5u)) & 0x1u) << 2u;
		} else
		{
			pipe |= (((x >> 3u) ^ (y >> 3u) ^ (x >> 4u)) & 0x1u) << 0u;
			pipe |= (((x >> 4u) ^ (y >> 4u)) & 0x1u) << 1u;
			pipe |= (((x >> 5u) ^ (y >> 5u)) & 0x1u) << 2u;
			pipe |= (((x >> 6u) ^ (y >> 5u)) & 0x1u) << 3u;
		}

		return pipe;
	}

	static uint32_t GetBankIndex(uint32_t x, uint32_t y, uint32_t bank_width, uint32_t bank_height, uint32_t num_banks, uint32_t num_pipes)
	{
		const uint32_t x_shift_offset = IntLog2(bank_width * num_pipes);
		const uint32_t y_shift_offset = IntLog2(bank_height);
		const uint32_t xs             = x >> x_shift_offset;
		const uint32_t ys             = y >> y_shift_offset;
		uint32_t       bank           = 0;
		switch (num_banks)
		{
			case 8:
				bank |= (((xs >> 3u) ^ (ys >> 5u)) & 0x1u) << 0u;
				bank |= (((xs >> 4u) ^ (ys >> 4u) ^ (ys >> 5u)) & 0x1u) << 1u;
				bank |= (((xs >> 5u) ^ (ys >> 3u)) & 0x1u) << 2u;
				break;
			case 16:
				bank |= (((xs >> 3u) ^ (ys >> 6u)) & 0x1u) << 0u;
				bank |= (((xs >> 4u) ^ (ys >> 5u) ^ (ys >> 6u)) & 0x1u) << 1u;
				bank |= (((xs >> 5u) ^ (ys >> 4u)) & 0x1u) << 2u;
				bank |= (((xs >> 6u) ^ (ys >> 3u)) & 0x1u) << 3u;
				break;
			default:;
		}

		return bank;
	}

	[[nodiscard]] uint64_t GetTiledOffset(uint32_t x, uint32_t y, bool neo) const
	{
		uint64_t element_index = GetElementIndex(x, y);

		uint32_t xh               = x;
		uint32_t yh               = y;
		uint64_t pipe             = GetPipeIndex(xh, yh, neo);
		uint64_t bank             = GetBankIndex(xh, yh, 1, m_bank_height, m_num_banks, m_num_pipes);
		uint32_t tile_bytes       = (8 * 8 * 32 + 7) / 8;
		uint64_t element_offset   = (element_index * 32);
		uint64_t tile_split_slice = 0;

		if (tile_bytes > 512)
		{
			tile_split_slice = element_offset / (static_cast<uint64_t>(512) * 8);
			element_offset %= (static_cast<uint64_t>(512) * 8);
			tile_bytes = 512;
		}

		uint64_t macro_tile_bytes        = (128 / 8) * (m_macro_tile_height / 8) * tile_bytes / (m_num_pipes * m_num_banks);
		uint64_t macro_tiles_per_row     = m_padded_width / 128;
		uint64_t macro_tile_row_index    = y / m_macro_tile_height;
		uint64_t macro_tile_column_index = x / 128;
		uint64_t macro_tile_index        = (macro_tile_row_index * macro_tiles_per_row) + macro_tile_column_index;
		uint64_t macro_tile_offset       = macro_tile_index * macro_tile_bytes;
		uint64_t macro_tiles_per_slice   = macro_tiles_per_row * (m_padded_height / m_macro_tile_height);
		uint64_t slice_bytes             = macro_tiles_per_slice * macro_tile_bytes;
		uint64_t slice_offset            = tile_split_slice * slice_bytes;
		uint64_t tile_row_index          = (y / 8) % m_bank_height;
		uint64_t tile_index              = tile_row_index;
		uint64_t tile_offset             = tile_index * tile_bytes;

		uint64_t tile_split_slice_rotation = ((m_num_banks / 2) + 1) * tile_split_slice;
		bank ^= tile_split_slice_rotation;
		bank &= (m_num_banks - 1);

		uint64_t total_offset = (slice_offset + macro_tile_offset + tile_offset) * 8 + element_offset;
		uint64_t bit_offset   = total_offset & 0x7u;
		total_offset /= 8;

		uint64_t pipe_interleave_offset = total_offset & 0xffu;
		uint64_t offset                 = total_offset >> 8u;
		uint64_t byte_offset =
		    pipe_interleave_offset | (pipe << (8u)) | (bank << (8u + m_pipe_bits)) | (offset << (8u + m_pipe_bits + m_bank_bits));

		return ((byte_offset << 3u) | bit_offset) / 8;
	}
};

class Tiler1d
{
public:
	uint32_t m_width            = 0;
	uint32_t m_height           = 0;
	uint32_t m_pitch            = 0;
	uint32_t m_bits_per_element = 0;
	uint32_t m_tile_bytes       = 0;
	uint32_t m_tiles_per_row    = 0;

	void Init(uint32_t dfmt, uint32_t nfmt, uint32_t width, uint32_t height, uint32_t pitch, uint32_t padded_width,
	          uint32_t /*padded_height*/, bool /*neo*/)
	{
		m_width  = width;
		m_height = height;
		m_pitch  = pitch;

		if (nfmt == 0 && dfmt == 1)
		{
			// R8
			m_bits_per_element = 8;
		} else if (nfmt == 0 && dfmt == 3)
		{
			// R8G8
			m_bits_per_element = 16;
		} else if ((nfmt == 9 && dfmt == 10) || (nfmt == 0 && dfmt == 10))
		{
			// R8G8B8A8
			m_bits_per_element = 32;
		} else if ((nfmt == 9 && dfmt == 37) || (nfmt == 0 && dfmt == 37) || (nfmt == 0 && dfmt == 36))
		{
			// BC2 or BC3
			m_bits_per_element = 128;
			m_width            = std::max((m_width + 3) / 4, 1U);
			m_height           = std::max((m_height + 3) / 4, 1U);
			m_pitch            = std::max((m_pitch + 3) / 4, 1U);
		} else if ((nfmt == 0 && dfmt == 35))
		{
			// BC1
			m_bits_per_element = 64;
			m_width            = std::max((m_width + 3) / 4, 1U);
			m_height           = std::max((m_height + 3) / 4, 1U);
			m_pitch            = std::max((m_pitch + 3) / 4, 1U);
		} else
		{
			EXIT("unknown format: nfmt = %u, dfmt = %u\n", nfmt, dfmt);
		}

		m_tile_bytes    = (8 * 8 * 1 * m_bits_per_element + 7) / 8;
		m_tiles_per_row = padded_width / 8;
	}

	static uint32_t GetElementIndex(uint32_t x, uint32_t y)
	{
		uint32_t elem = 0;
		elem |= ((x >> 0u) & 0x1u) << 0u;
		elem |= ((y >> 0u) & 0x1u) << 1u;
		elem |= ((x >> 1u) & 0x1u) << 2u;
		elem |= ((y >> 1u) & 0x1u) << 3u;
		elem |= ((x >> 2u) & 0x1u) << 4u;
		elem |= ((y >> 2u) & 0x1u) << 5u;
		return elem;
	}

	[[nodiscard]] uint64_t GetTiledOffset(uint32_t x, uint32_t y, bool /*neo*/) const
	{
		uint64_t element_index = GetElementIndex(x, y);

		uint64_t tile_row_index    = y / 8;
		uint64_t tile_column_index = x / 8;
		uint64_t tile_offset       = ((tile_row_index * m_tiles_per_row) + tile_column_index) * m_tile_bytes;
		uint64_t element_offset    = element_index * m_bits_per_element;
		uint64_t offset            = tile_offset * 8 + element_offset;
		return offset / 8;
	}
};

static Tiler* g_tiler = nullptr;

static void init_maps();

void TileInit()
{
	if (g_tiler != nullptr)
	{
		return;
	}

	g_tiler = new Tiler;

	init_maps();
}

// NOLINTNEXTLINE(readability-non-const-parameter)
static void Detile32(const Tiler32* t, uint32_t width, uint32_t height, uint32_t dst_pitch, uint8_t* dst, const uint8_t* src, bool neo)
{
	EXIT_IF(g_tiler == nullptr);

	Core::LockGuard lock(g_tiler->m_mutex);

	struct DetileParams
	{
		const Tiler32* t;
		uint32_t       start_y;
		uint32_t       width;
		uint32_t       height;
		uint32_t       dst_pitch;
		uint8_t*       dst;
		const uint8_t* src;
		bool           neo;
	};

	auto func = [](void* args)
	{
		auto* p = static_cast<DetileParams*>(args);

		auto*          dst       = p->dst;
		const auto*    src       = p->src;
		const Tiler32* t         = p->t;
		uint32_t       start_y   = p->start_y;
		uint32_t       width     = p->width;
		uint32_t       height    = p->height;
		uint64_t       dst_pitch = p->dst_pitch;
		bool           neo       = p->neo;

		for (uint32_t y = start_y; y < height; y++)
		{
			uint32_t x             = 0;
			uint64_t linear_offset = y * dst_pitch * 4;

			for (; x + 1 < width; x += 2)
			{
				auto tiled_offset = t->GetTiledOffset(x, y, neo);

				*reinterpret_cast<uint64_t*>(dst + linear_offset) = *reinterpret_cast<const uint64_t*>(src + tiled_offset);
				linear_offset += 8;
			}
			if (x < width)
			{
				auto tiled_offset = t->GetTiledOffset(x, y, neo);

				*reinterpret_cast<uint32_t*>(dst + linear_offset) = *reinterpret_cast<const uint32_t*>(src + tiled_offset);
			}
		}
	};

	DetileParams p1 {t, 0, width, height / 4, dst_pitch, dst, src, neo};
	DetileParams p2 {t, p1.height, width, /*(height * 2) / 4*/ height, dst_pitch, dst, src, neo};
	// DetileParams p3 {t, p2.height, width, (height * 3) / 4, dst_pitch, dst, src, neo};
	// DetileParams p4 {t, p3.height, width, height, dst_pitch, dst, src, neo};

	g_tiler->m_job1.Execute(func, &p1);
	g_tiler->m_job2.Execute(func, &p2);
	// g_tiler->m_job3.Execute(func, &p3);
	// g_tiler->m_job4.Execute(func, &p4);

	g_tiler->m_job1.Wait();
	g_tiler->m_job2.Wait();
	// g_tiler->m_job3.Wait();
	// g_tiler->m_job4.Wait();

	//	Core::Thread t1(func, &p1);
	//	Core::Thread t2(func, &p2);
	//	Core::Thread t3(func, &p3);
	//	Core::Thread t4(func, &p4);
	//
	//	t1.Join();
	//	t2.Join();
	//	t3.Join();
	//	t4.Join();
}

static void Detile32(const Tiler1d* t, uint32_t width, uint32_t height, uint32_t dst_pitch, uint8_t* dst, const uint8_t* src, bool neo)
{
	for (uint32_t y = 0; y < height; y++)
	{
		uint32_t x             = 0;
		uint64_t linear_offset = y * static_cast<uint64_t>(dst_pitch) * 4;

		for (; x + 1 < width; x += 2)
		{
			auto tiled_offset = t->GetTiledOffset(x, y, neo);

			*reinterpret_cast<uint64_t*>(dst + linear_offset) = *reinterpret_cast<const uint64_t*>(src + tiled_offset);
			linear_offset += 8;
		}
		if (x < width)
		{
			auto tiled_offset = t->GetTiledOffset(x, y, neo);

			*reinterpret_cast<uint32_t*>(dst + linear_offset) = *reinterpret_cast<const uint32_t*>(src + tiled_offset);
		}
	}
}

static void Detile64(const Tiler1d* t, uint32_t width, uint32_t height, uint32_t dst_pitch, uint8_t* dst, const uint8_t* src, bool neo)
{
	for (uint32_t y = 0; y < height; y++)
	{
		uint32_t x             = 0;
		uint64_t linear_offset = y * static_cast<uint64_t>(dst_pitch) * 8;

		for (; x + 1 < width; x += 2)
		{
			auto tiled_offset = t->GetTiledOffset(x, y, neo);

			*reinterpret_cast<Uint128*>(dst + linear_offset) = *reinterpret_cast<const Uint128*>(src + tiled_offset);
			linear_offset += 16;
		}
		if (x < width)
		{
			auto tiled_offset = t->GetTiledOffset(x, y, neo);

			*reinterpret_cast<uint64_t*>(dst + linear_offset) = *reinterpret_cast<const uint64_t*>(src + tiled_offset);
		}
	}
}

static void Detile128(const Tiler1d* t, uint32_t width, uint32_t height, uint32_t dst_pitch, uint8_t* dst, const uint8_t* src, bool neo)
{
	for (uint32_t y = 0; y < height; y++)
	{
		uint32_t x             = 0;
		uint64_t linear_offset = y * static_cast<uint64_t>(dst_pitch) * 16;

		for (; x + 1 < width; x += 2)
		{
			auto tiled_offset = t->GetTiledOffset(x, y, neo);

			*reinterpret_cast<Uint256*>(dst + linear_offset) = *reinterpret_cast<const Uint256*>(src + tiled_offset);
			linear_offset += 32;
		}
		if (x < width)
		{
			auto tiled_offset = t->GetTiledOffset(x, y, neo);

			*reinterpret_cast<Uint128*>(dst + linear_offset) = *reinterpret_cast<const Uint128*>(src + tiled_offset);
		}
	}
}

static void DetileSmallElements(const Tiler1d* t, uint32_t bytes_per_element, uint8_t* dst, const uint8_t* src, bool neo)
{
	for (uint32_t y = 0; y < t->m_height; ++y)
	{
		for (uint32_t x = 0; x < t->m_width; ++x)
		{
			const uint64_t linear_offset = (static_cast<uint64_t>(y) * t->m_pitch + x) * bytes_per_element;
			const uint64_t tiled_offset  = t->GetTiledOffset(x, y, neo);
			std::memcpy(dst + linear_offset, src + tiled_offset, bytes_per_element);
		}
	}
}

static void Detile1d(const Tiler1d* t, uint8_t* dst, const uint8_t* src, bool neo)
{
	if (t->m_bits_per_element == 8)
	{
		DetileSmallElements(t, 1, dst, src, neo);
	} else if (t->m_bits_per_element == 16)
	{
		DetileSmallElements(t, 2, dst, src, neo);
	} else if (t->m_bits_per_element == 32)
	{
		Detile32(t, t->m_width, t->m_height, t->m_pitch, dst, src, neo);
	} else if (t->m_bits_per_element == 64)
	{
		Detile64(t, t->m_width, t->m_height, t->m_pitch, dst, src, neo);
	} else if (t->m_bits_per_element == 128)
	{
		Detile128(t, t->m_width, t->m_height, t->m_pitch, dst, src, neo);
	} else
	{
		EXIT("Unknown size");
	}
}

void TileConvertTiledToLinear(void* dst, const void* src, TileMode mode, uint32_t width, uint32_t height, bool neo)
{
	KYTY_PROFILER_FUNCTION();

	if (mode != TileMode::VideoOutTiled) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: mode != TileMode::VideoOutTiled condition ignored (continuing)\n"); }

	Tiler32 t;
	t.Init(width, height, neo);

	const DebugStatsScopedWork detile_work(DebugStatsRecordDetile, static_cast<uint64_t>(width) * height * 4u);
	Detile32(&t, width, height, width, static_cast<uint8_t*>(dst), static_cast<const uint8_t*>(src), neo);
}

void TileConvertDisplayThinBgraToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch, bool neo)
{
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(dst == nullptr);
	EXIT_IF(src == nullptr);
	EXIT_IF(width == 0 || height == 0 || pitch == 0);
	if (pitch < width) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: pitch < width condition ignored (continuing)\n"); }

	Tiler32 t;
	t.InitDisplayThin(width, height, pitch, neo);
	if (t.m_padded_width == 0 || t.m_padded_height == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: t.m_padded_width == 0 || t.m_padded_height == 0 condition ignored (continuing)\n"); }

	const DebugStatsScopedWork detile_work(DebugStatsRecordDetile, static_cast<uint64_t>(width) * height * 4u);
	Detile32(&t, width, height, width, static_cast<uint8_t*>(dst), static_cast<const uint8_t*>(src), neo);
}

void TileConvertTiledToLinear(void* dst, const void* src, TileMode mode, uint32_t dfmt, uint32_t nfmt, uint32_t width, uint32_t height,
                              uint32_t pitch, uint32_t levels, bool neo)
{
	if (mode != TileMode::TextureTiled) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: mode != TileMode::TextureTiled condition ignored (continuing)\n"); }

	TilePaddedSize padded_sizes[16];
	TileSizeOffset level_sizes[16];

	TileGetTextureSize(dfmt, nfmt, width, height, pitch, levels, 13, neo, nullptr, level_sizes, padded_sizes);

	uint32_t mip_width  = width;
	uint32_t mip_height = height;
	uint32_t mip_pitch  = pitch;

	auto*       dstptr       = static_cast<uint8_t*>(dst);
	const auto* srcptr       = static_cast<const uint8_t*>(src);
	uint64_t    detile_bytes = 0;
	for (uint32_t l = 0; l < levels; ++l)
	{
		detile_bytes += level_sizes[l].size;
	}
	const DebugStatsScopedWork detile_work(DebugStatsRecordDetile, detile_bytes);

	for (uint32_t l = 0; l < levels; l++)
	{
		Tiler1d t;
		t.Init(dfmt, nfmt, mip_width, mip_height, mip_pitch, padded_sizes[l].width, padded_sizes[l].height, neo);

		Detile1d(&t, dstptr + level_sizes[l].offset, srcptr + level_sizes[l].offset, neo);

		if (mip_width > 1)
		{
			mip_width /= 2;
		}
		if (mip_height > 1)
		{
			mip_height /= 2;
		}
		if (mip_pitch > 1)
		{
			mip_pitch /= 2;
		}
	}
}

bool TileGetDepthSize(uint32_t width, uint32_t height, uint32_t pitch, uint32_t z_format, uint32_t stencil_format, bool htile, bool neo,
                      bool next_gen, TileSizeAlign* stencil_size, TileSizeAlign* htile_size, TileSizeAlign* depth_size)
{
	struct DepthInfo
	{
		uint32_t      width          = 0;
		uint32_t      height         = 0;
		uint32_t      z_format       = 0;
		uint32_t      stencil_format = 0;
		bool          tile           = false;
		bool          neo            = false;
		uint32_t      pitch          = 0;
		TileSizeAlign stencil        = {};
		TileSizeAlign htile          = {};
		TileSizeAlign depth          = {};
	};

	static const DepthInfo infos_base[] = {
	    {3840, 2160, 3, 0, true, false, 3840, {0, 0}, {655360, 2048}, {33423360, 32768}},
	    {3840, 2160, 3, 0, false, false, 3840, {0, 0}, {0, 0}, {33423360, 32768}},
	    {1920, 1080, 3, 0, true, false, 2048, {0, 0}, {196608, 2048}, {9437184, 32768}},
	    {1920, 1080, 3, 0, false, false, 2048, {0, 0}, {0, 0}, {9437184, 32768}},
	    {1280, 720, 3, 0, true, false, 1280, {0, 0}, {98304, 2048}, {3932160, 32768}},
	    {1280, 720, 3, 0, false, false, 1280, {0, 0}, {0, 0}, {3932160, 32768}},
	    {3840, 2160, 1, 0, true, false, 3840, {0, 0}, {655360, 2048}, {16711680, 32768}},
	    {3840, 2160, 1, 0, false, false, 3840, {0, 0}, {0, 0}, {16711680, 32768}},
	    {1920, 1080, 1, 0, true, false, 2048, {0, 0}, {196608, 2048}, {4718592, 32768}},
	    {1920, 1080, 1, 0, false, false, 2048, {0, 0}, {0, 0}, {4718592, 32768}},
	    {1280, 720, 1, 0, true, false, 1280, {0, 0}, {98304, 2048}, {1966080, 32768}},
	    {1280, 720, 1, 0, false, false, 1280, {0, 0}, {0, 0}, {1966080, 32768}},
	    {3840, 2160, 0, 1, true, false, 3840, {8355840, 32768}, {655360, 2048}, {0, 0}},
	    {3840, 2160, 0, 1, false, false, 3840, {8355840, 32768}, {0, 0}, {0, 0}},
	    {1920, 1080, 0, 1, true, false, 2048, {2359296, 32768}, {196608, 2048}, {0, 0}},
	    {1920, 1080, 0, 1, false, false, 2048, {2359296, 32768}, {0, 0}, {0, 0}},
	    {1280, 720, 0, 1, true, false, 1280, {983040, 32768}, {98304, 2048}, {0, 0}},
	    {1280, 720, 0, 1, false, false, 1280, {983040, 32768}, {0, 0}, {0, 0}},
	    {3840, 2160, 3, 1, true, false, 3840, {8355840, 32768}, {655360, 2048}, {33423360, 32768}},
	    {3840, 2160, 3, 1, false, false, 3840, {8355840, 32768}, {0, 0}, {33423360, 32768}},
	    {1920, 1080, 3, 1, true, false, 2048, {2359296, 32768}, {196608, 2048}, {9437184, 32768}},
	    {1920, 1080, 3, 1, false, false, 2048, {2359296, 32768}, {0, 0}, {9437184, 32768}},
	    {1280, 720, 3, 1, true, false, 1280, {983040, 32768}, {98304, 2048}, {3932160, 32768}},
	    {1280, 720, 3, 1, false, false, 1280, {983040, 32768}, {0, 0}, {3932160, 32768}},
	    {3840, 2160, 1, 1, true, false, 3840, {8355840, 32768}, {655360, 2048}, {16711680, 32768}},
	    {3840, 2160, 1, 1, false, false, 3840, {8355840, 32768}, {0, 0}, {16711680, 32768}},
	    {1920, 1080, 1, 1, true, false, 2048, {2359296, 32768}, {196608, 2048}, {4718592, 32768}},
	    {1920, 1080, 1, 1, false, false, 2048, {2359296, 32768}, {0, 0}, {4718592, 32768}},
	    {1280, 720, 1, 1, true, false, 1280, {983040, 32768}, {98304, 2048}, {1966080, 32768}},
	    {1280, 720, 1, 1, false, false, 1280, {983040, 32768}, {0, 0}, {1966080, 32768}},
	};

	static const DepthInfo infos_neo[] = {
	    {3840, 2160, 3, 0, true, true, 3840, {0, 0}, {655360, 4096}, {33423360, 65536}},
	    {3840, 2160, 3, 0, false, true, 3840, {0, 0}, {0, 0}, {33423360, 65536}},
	    {1920, 1080, 3, 0, true, true, 1920, {0, 0}, {196608, 4096}, {8847360, 65536}},
	    {1920, 1080, 3, 0, false, true, 1920, {0, 0}, {0, 0}, {8847360, 65536}},
	    {1920, 1080, 3, 0, true, true, 2048, {0, 0}, {196608, 4096}, {9437184, 65536}},
	    {1920, 1080, 3, 0, false, true, 2048, {0, 0}, {0, 0}, {9437184, 65536}},
	    {1280, 720, 3, 0, true, true, 1280, {0, 0}, {131072, 4096}, {3932160, 65536}},
	    {1280, 720, 3, 0, false, true, 1280, {0, 0}, {0, 0}, {3932160, 65536}},
	    {3840, 2160, 1, 0, true, true, 3840, {0, 0}, {655360, 4096}, {16711680, 65536}},
	    {3840, 2160, 1, 0, false, true, 3840, {0, 0}, {0, 0}, {16711680, 65536}},
	    {1920, 1080, 1, 0, true, true, 2048, {0, 0}, {196608, 4096}, {4718592, 65536}},
	    {1920, 1080, 1, 0, false, true, 2048, {0, 0}, {0, 0}, {4718592, 65536}},
	    {1280, 720, 1, 0, true, true, 1280, {0, 0}, {131072, 4096}, {1966080, 65536}},
	    {1280, 720, 1, 0, false, true, 1280, {0, 0}, {0, 0}, {1966080, 65536}},
	    {3840, 2160, 0, 1, true, true, 3840, {8355840, 32768}, {655360, 4096}, {0, 0}},
	    {3840, 2160, 0, 1, false, true, 3840, {8355840, 32768}, {0, 0}, {0, 0}},
	    {1920, 1080, 0, 1, true, true, 2048, {2359296, 32768}, {196608, 4096}, {0, 0}},
	    {1920, 1080, 0, 1, false, true, 2048, {2359296, 32768}, {0, 0}, {0, 0}},
	    {1280, 720, 0, 1, true, true, 1280, {983040, 32768}, {131072, 4096}, {0, 0}},
	    {1280, 720, 0, 1, false, true, 1280, {983040, 32768}, {0, 0}, {0, 0}},
	    {3840, 2160, 3, 1, true, true, 3840, {8355840, 32768}, {655360, 4096}, {33423360, 65536}},
	    {3840, 2160, 3, 1, false, true, 3840, {8355840, 32768}, {0, 0}, {33423360, 65536}},
	    {1920, 1080, 3, 1, true, true, 2048, {2359296, 32768}, {196608, 4096}, {9437184, 65536}},
	    {1920, 1080, 3, 1, false, true, 2048, {2359296, 32768}, {0, 0}, {9437184, 65536}},
	    {1280, 720, 3, 1, true, true, 1280, {983040, 32768}, {131072, 4096}, {3932160, 65536}},
	    {1280, 720, 3, 1, false, true, 1280, {983040, 32768}, {0, 0}, {3932160, 65536}},
	    {3840, 2160, 1, 1, true, true, 3840, {8355840, 32768}, {655360, 4096}, {16711680, 65536}},
	    {3840, 2160, 1, 1, false, true, 3840, {8355840, 32768}, {0, 0}, {16711680, 65536}},
	    {1920, 1080, 1, 1, true, true, 2048, {2359296, 32768}, {196608, 4096}, {4718592, 65536}},
	    {1920, 1080, 1, 1, false, true, 2048, {2359296, 32768}, {0, 0}, {4718592, 65536}},
	    {1280, 720, 1, 1, true, true, 1280, {983040, 32768}, {131072, 4096}, {1966080, 65536}},
	    {1280, 720, 1, 1, false, true, 1280, {983040, 32768}, {0, 0}, {1966080, 65536}},
	};

	static const DepthInfo infos_next_gen[] = {
	    {3840, 2160, 3, 0, true, true, 3840, {0, 0}, {655360, 32768}, {33423360, 65536}},
	    {3840, 2160, 3, 0, false, true, 3840, {0, 0}, {0, 0}, {33423360, 65536}},
	    {1920, 1080, 3, 0, true, true, 1920, {0, 0}, {196608, 32768}, {8847360, 65536}},
	    {1920, 1080, 3, 0, false, true, 1920, {0, 0}, {0, 0}, {8847360, 65536}},
	    {1280, 720, 3, 0, true, true, 1280, {0, 0}, {131072, 32768}, {3932160, 65536}},
	    {1280, 720, 3, 0, false, true, 1280, {0, 0}, {0, 0}, {3932160, 65536}},
	    {3840, 2160, 1, 0, true, true, 3840, {0, 0}, {655360, 32768}, {16711680, 65536}},
	    {3840, 2160, 1, 0, false, true, 3840, {0, 0}, {0, 0}, {16711680, 65536}},
	    {1920, 1080, 1, 0, true, true, 2048, {0, 0}, {196608, 32768}, {4718592, 65536}},
	    {1920, 1080, 1, 0, false, true, 2048, {0, 0}, {0, 0}, {4718592, 65536}},
	    {1280, 720, 1, 0, true, true, 1280, {0, 0}, {131072, 32768}, {1966080, 65536}},
	    {1280, 720, 1, 0, false, true, 1280, {0, 0}, {0, 0}, {1966080, 65536}},
	    {3840, 2160, 3, 1, true, true, 3840, {8847360, 65536}, {655360, 32768}, {33423360, 65536}},
	    {3840, 2160, 3, 1, false, true, 3840, {8847360, 65536}, {0, 0}, {33423360, 65536}},
	    {1920, 1080, 3, 1, true, true, 1920, {2621440, 65536}, {196608, 32768}, {8847360, 65536}},
	    {1920, 1080, 3, 1, false, true, 1920, {2621440, 65536}, {0, 0}, {8847360, 65536}},
	    {1280, 720, 3, 1, true, true, 1280, {983040, 65536}, {131072, 32768}, {3932160, 65536}},
	    {1280, 720, 3, 1, false, true, 1280, {983040, 65536}, {0, 0}, {3932160, 65536}},
	    {3840, 2160, 1, 1, true, true, 3840, {8847360, 65536}, {655360, 32768}, {16711680, 65536}},
	    {3840, 2160, 1, 1, false, true, 3840, {8847360, 65536}, {0, 0}, {16711680, 65536}},
	    {1920, 1080, 1, 1, true, true, 2048, {2621440, 65536}, {196608, 32768}, {4718592, 65536}},
	    {1920, 1080, 1, 1, false, true, 2048, {2621440, 65536}, {0, 0}, {4718592, 65536}},
	    {1280, 720, 1, 1, true, true, 1280, {983040, 65536}, {131072, 32768}, {1966080, 65536}},
	    {1280, 720, 1, 1, false, true, 1280, {983040, 65536}, {0, 0}, {1966080, 65536}},
	};

	EXIT_IF(depth_size == nullptr);
	EXIT_IF(htile_size == nullptr);
	EXIT_IF(stencil_size == nullptr);

	if (next_gen)
	{
		EXIT_IF(pitch != 0);
		EXIT_IF(!neo);
		for (const auto& i: infos_next_gen)
		{
			if (i.width == width && i.height == height /*&& i.pitch == pitch*/ && i.tile == htile && i.z_format == z_format &&
			    i.stencil_format == stencil_format)
			{
				*depth_size   = i.depth;
				*htile_size   = i.htile;
				*stencil_size = i.stencil;
				return true;
			}
		}

		// Fallback formula for non-table Gen5 dimensions; it reproduces every
		// table entry. Planes use 64 KiB swizzles: a 32-bit depth row pads to
		// the 128-pixel block width (16-bit: 256) and the height to 128 rows;
		// the 8-bit stencil plane pads both to 256. HTILE holds one 4-byte word
		// per 8x8 tile over whole 1024x512-pixel metadata blocks (32 KiB each):
		// guests clear exactly that range (2500x1400: 0x48000), and a larger
		// estimate leaves the clear unmatched to its depth target.
		const auto align_up = [](uint32_t v, uint32_t a) -> uint32_t { return (v + a - 1u) / a * a; };
		uint32_t   bpp      = 0;
		if (z_format == 3)
		{
			bpp = 4;
		} else if (z_format == 1)
		{
			bpp = 2;
		} else if (z_format != 0)
		{
			*depth_size   = TileSizeAlign();
			*htile_size   = TileSizeAlign();
			*stencil_size = TileSizeAlign();
			return false;
		}
		const uint32_t h_pad       = align_up(height, 128);
		const uint32_t depth_pitch = (z_format == 1) ? align_up(width, 256) : align_up(width, 128);
		depth_size->size           = (bpp == 0) ? 0 : depth_pitch * h_pad * bpp;
		depth_size->align          = 65536;
		if (stencil_format != 0)
		{
			stencil_size->size  = align_up(width, 256) * align_up(height, 256);
			stencil_size->align = 65536;
		} else
		{
			*stencil_size = TileSizeAlign();
		}
		if (htile)
		{
			const uint32_t tiles_x = align_up(width, 1024) / 8;
			const uint32_t tiles_y = align_up(height, 512) / 8;
			htile_size->size       = tiles_x * tiles_y * 4u;
			htile_size->align      = 32768;
		} else
		{
			*htile_size = TileSizeAlign();
		}
		return depth_size->size != 0 || stencil_size->size != 0;
	} else if (neo)
	{
		for (const auto& i: infos_neo)
		{
			if (i.width == width && i.height == height && i.pitch == pitch && i.tile == htile && i.z_format == z_format &&
			    i.stencil_format == stencil_format)
			{
				*depth_size   = i.depth;
				*htile_size   = i.htile;
				*stencil_size = i.stencil;
				return true;
			}
		}
	} else
	{
		for (const auto& i: infos_base)
		{
			if (i.width == width && i.height == height && i.pitch == pitch && i.tile == htile && i.z_format == z_format &&
			    i.stencil_format == stencil_format)
			{
				*depth_size   = i.depth;
				*htile_size   = i.htile;
				*stencil_size = i.stencil;
				return true;
			}
		}
	}
	*depth_size   = TileSizeAlign();
	*htile_size   = TileSizeAlign();
	*stencil_size = TileSizeAlign();
	return false;
}

void TileGetVideoOutSize(uint32_t width, uint32_t height, uint32_t pitch, bool tile, bool neo, TileSizeAlign* size)
{
	EXIT_IF(size == nullptr);

	uint32_t ret_size  = 0;
	uint32_t ret_align = 0;

	if (pitch == 3840)
	{
		if (width == 3840 && height == 2160 && tile && !neo)
		{
			ret_size  = 33423360;
			ret_align = 32768;
		}
		if (width == 3840 && height == 2160 && tile && neo)
		{
			ret_size  = 33423360;
			ret_align = 65536;
		}
		if (width == 3840 && height == 2160 && !tile && !neo)
		{
			ret_size  = 33177600;
			ret_align = 256;
		}
		if (width == 3840 && height == 2160 && !tile && neo)
		{
			ret_size  = 33177600;
			ret_align = 256;
		}
	}

	if (pitch == 1920)
	{
		if (width == 1920 && height == 1080 && tile && !neo)
		{
			ret_size  = 8355840;
			ret_align = 32768;
		}
		if (width == 1920 && height == 1080 && tile && neo)
		{
			ret_size  = 8847360;
			ret_align = 65536;
		}
		if (width == 1920 && height == 1080 && !tile && !neo)
		{
			ret_size  = 8294400;
			ret_align = 256;
		}
		if (width == 1920 && height == 1080 && !tile && neo)
		{
			ret_size  = 8294400;
			ret_align = 256;
		}
	}

	if (pitch == 1280)
	{
		if (width == 1280 && height == 720 && tile && !neo)
		{
			ret_size  = 3932160;
			ret_align = 32768;
		}
		if (width == 1280 && height == 720 && tile && neo)
		{
			ret_size  = 3932160;
			ret_align = 65536;
		}
		if (width == 1280 && height == 720 && !tile && !neo)
		{
			ret_size  = 3686400;
			ret_align = 256;
		}
		if (width == 1280 && height == 720 && !tile && neo)
		{
			ret_size  = 3686400;
			ret_align = 256;
		}
	}

	size->size  = ret_size;
	size->align = ret_align;
}

void TileGetRenderTargetSize(uint32_t width, uint32_t height, uint32_t pitch, uint32_t tile_mode, uint32_t bytes_per_texel,
                             TileSizeAlign* size)
{
	EXIT_IF(size == nullptr);

	size->size  = 0;
	size->align = 0;

	if ((tile_mode != 0x1bu && tile_mode != 0u) ||
	    (bytes_per_texel != 1u && bytes_per_texel != 2u && bytes_per_texel != 4u && bytes_per_texel != 8u && bytes_per_texel != 16u))
	{
		return;
	}
	if (tile_mode == 0u)
	{
		const uint64_t total = static_cast<uint64_t>(pitch != 0 ? pitch : width) * height * bytes_per_texel;
		if (total <= UINT32_MAX)
		{
			size->size  = static_cast<uint32_t>(total);
			size->align = 256u;
		}
		return;
	}

	// A 64 KiB swizzle block holds these element grids for 1/2/4/8/16-byte
	// texels. The block geometry is independent of the host GPU.
	static constexpr uint32_t block_width[]  = {256, 256, 128, 128, 64};
	static constexpr uint32_t block_height[] = {256, 128, 128, 64, 64};
	uint32_t                  element_log2   = 0;
	uint32_t                  element_size   = bytes_per_texel;
	while (element_size > 1u)
	{
		element_size >>= 1u;
		element_log2++;
	}

	const uint32_t effective_pitch = (pitch != 0 ? pitch : width);
	const uint64_t blocks_x        = (static_cast<uint64_t>(effective_pitch) + block_width[element_log2] - 1u) / block_width[element_log2];
	const uint64_t blocks_y        = (static_cast<uint64_t>(height) + block_height[element_log2] - 1u) / block_height[element_log2];
	const uint64_t total           = blocks_x * blocks_y * 65536u;
	if (total <= UINT32_MAX)
	{
		size->size  = static_cast<uint32_t>(total);
		size->align = 65536u;
	}
}

// Gen5 tile mode 0x1b (AGC kRenderTarget / SW_64KB_R_X) within-block byte
// offset. Bit equations match the guest render-target layout used by titles
// that sample intermediate color targets; the previous Mesa 16-pipe ADDRLIB
// pattern produced horizontal banding and false-color atlas tiles on those
// surfaces. Block geometry: 4 BPE → 128×128, 8 BPE → 128×64, 16 BPE → 64×64
// elements per 64 KiB block (see TileGetRenderTargetSize). x and y are surface
// coordinates: the 8 and 16 BPE patterns XOR in x6/y6, which lie above their
// block, and every other term masks its own bits.
static uint32_t Sw64kRxWithinBlockOffset(uint32_t x, uint32_t y, uint32_t bytes_per_element)
{
	uint32_t offset = 0;
	if (bytes_per_element == 1u)
	{
		// The 256x256 block of the published 16-pipe SW_64K_R_X pattern:
		// x0 x1 x2 y1 y0 y2 x3 y4 | x3^y3 x4^y4 x6^y5 x5^y6 | y6 x6 y7 x7.
		offset |= x & 0x7u;
		offset |= (y & 0x2u) << 2u;
		offset |= (y & 0x1u) << 4u;
		offset |= (y & 0x4u) << 3u;
		offset |= (x & 0x8u) << 3u;
		offset |= (y & 0x10u) << 3u;
		offset |= ((x ^ y) & 0x8u) << 5u;
		offset |= ((x ^ y) & 0x10u) << 5u;
		offset |= (((x >> 6u) ^ (y >> 5u)) & 1u) << 10u;
		offset |= (((x >> 5u) ^ (y >> 6u)) & 1u) << 11u;
		offset |= (y & 0x40u) << 6u;
		offset |= (x & 0x40u) << 7u;
		offset |= (y & 0x80u) << 7u;
		offset |= (x & 0x80u) << 8u;
		return offset;
	}
	if (bytes_per_element == 2u)
	{
		// The 256x128 block needs all 15 element-address bits. Reusing the
		// eight-byte equation folds four distinct texels onto each offset.
		offset |= (x & 0x7u) << 1u;
		offset |= (y & 0x7u) << 4u;
		offset |= (x & 0x8u) << 4u;
		offset |= ((x ^ y) & 0x8u) << 5u;
		offset |= ((x ^ y) & 0x10u) << 5u;
		offset |= (((x >> 6u) ^ (y >> 5u)) & 1u) << 10u;
		offset |= (((x >> 5u) ^ (y >> 6u)) & 1u) << 11u;
		offset |= (y & 0x10u) << 8u;
		offset |= (x & 0x40u) << 7u;
		offset |= (y & 0x40u) << 8u;
		offset |= (x & 0x80u) << 8u;
		return offset;
	}
	if (bytes_per_element == 4u)
	{
		// The 8x8 micro tile orders x0 x1 y0 y1 y2 x2; the pipe and bank
		// bits above it match the depth equation.
		offset ^= (y << 4u) & 0x0070u;
		offset ^= (y << 5u) & 0x0f00u;
		offset ^= (y << 9u) & 0x1000u;
		offset ^= (y << 8u) & 0x4000u;

		offset ^= (x << 2u) & 0x000cu;
		offset ^= (x << 5u) & 0x0080u;
		offset ^= (x << 4u) & 0x0400u;
		offset ^= (x << 5u) & 0x0300u;
		offset ^= (x << 6u) & 0x0800u;
		offset ^= (x << 9u) & 0xa000u;
		return offset;
	}

	if (bytes_per_element == 16u)
	{
		// x0 y0 x1 y1 | x3^y3 x4^y4 y5^x6 x5^y6 | y2 x2 y3 x4.
		offset |= (x & 0x1u) << 4u;
		offset |= (y & 0x1u) << 5u;
		offset |= (x & 0x2u) << 5u;
		offset |= (y & 0x2u) << 6u;
		offset |= ((x ^ y) & 0x8u) << 5u;
		offset |= ((x ^ y) & 0x10u) << 5u;
		offset |= (((y >> 5u) ^ (x >> 6u)) & 1u) << 10u;
		offset |= (((x >> 5u) ^ (y >> 6u)) & 1u) << 11u;
		offset |= (y & 0x4u) << 10u;
		offset |= (x & 0x4u) << 11u;
		offset |= (y & 0x8u) << 11u;
		offset |= (x & 0x10u) << 11u;
		return offset;
	}

	// 8 BPE (RGBA16F lighting / GBuffer companions).
	offset ^= (y << 4u) & 0x0010u;
	offset ^= (y << 6u) & 0x0080u;
	offset ^= (y << 5u) & 0x0f00u;
	offset ^= (y << 10u) & 0x5000u;

	offset ^= (x << 3u) & 0x0008u;
	offset ^= (x << 4u) & 0x0460u;
	offset ^= (x << 5u) & 0x0300u;
	offset ^= (x << 6u) & 0x0800u;
	offset ^= (x << 10u) & 0x2000u;
	offset ^= (x << 9u) & 0x8000u;
	return offset;
}

// Gen5 tile mode 0x09 (AGC kStandard64KB) within-block byte offset.
// Static sample atlases use a distinct swizzle from kRenderTarget (0x1b).
static uint32_t Standard64KBWithinBlockOffset(uint32_t x, uint32_t y, uint32_t bytes_per_element)
{
	uint32_t offset = 0;
	switch (bytes_per_element)
	{
		case 1u:
			offset ^= x & 0x000fu;
			offset ^= (x << 5u) & 0x0200u;
			offset ^= (x << 6u) & 0x0800u;
			offset ^= (x << 7u) & 0x2000u;
			offset ^= (x << 8u) & 0x8000u;
			offset ^= (y << 4u) & 0x01f0u;
			offset ^= (y << 5u) & 0x0400u;
			offset ^= (y << 6u) & 0x1000u;
			offset ^= (y << 7u) & 0x4000u;
			break;
		case 2u:
			offset ^= (x << 1u) & 0x000eu;
			offset ^= (x << 4u) & 0x0080u;
			offset ^= (x << 5u) & 0x0200u;
			offset ^= (x << 6u) & 0x0800u;
			offset ^= (x << 7u) & 0x2000u;
			offset ^= (x << 8u) & 0x8000u;
			offset ^= (y << 4u) & 0x0070u;
			offset ^= (y << 5u) & 0x0100u;
			offset ^= (y << 6u) & 0x0400u;
			offset ^= (y << 7u) & 0x1000u;
			offset ^= (y << 8u) & 0x4000u;
			break;
		case 4u:
			offset ^= (x << 2u) & 0x000cu;
			offset ^= (x << 5u) & 0x0080u;
			offset ^= (x << 6u) & 0x0200u;
			offset ^= (x << 7u) & 0x0800u;
			offset ^= (x << 8u) & 0x2000u;
			offset ^= (x << 9u) & 0x8000u;
			offset ^= (y << 4u) & 0x0070u;
			offset ^= (y << 5u) & 0x0100u;
			offset ^= (y << 6u) & 0x0400u;
			offset ^= (y << 7u) & 0x1000u;
			offset ^= (y << 8u) & 0x4000u;
			break;
		case 8u:
			offset ^= (x << 3u) & 0x0008u;
			offset ^= (x << 5u) & 0x00c0u;
			offset ^= (x << 6u) & 0x0200u;
			offset ^= (x << 7u) & 0x0800u;
			offset ^= (x << 8u) & 0x2000u;
			offset ^= (x << 9u) & 0x8000u;
			offset ^= (y << 4u) & 0x0030u;
			offset ^= (y << 6u) & 0x0100u;
			offset ^= (y << 7u) & 0x0400u;
			offset ^= (y << 8u) & 0x1000u;
			offset ^= (y << 9u) & 0x4000u;
			break;
		case 16u:
			offset ^= (x << 6u) & 0x00c0u;
			offset ^= (x << 7u) & 0x0200u;
			offset ^= (x << 8u) & 0x0800u;
			offset ^= (x << 9u) & 0x2000u;
			offset ^= (x << 10u) & 0x8000u;
			offset ^= (y << 4u) & 0x0030u;
			offset ^= (y << 6u) & 0x0100u;
			offset ^= (y << 7u) & 0x0400u;
			offset ^= (y << 8u) & 0x1000u;
			offset ^= (y << 9u) & 0x4000u;
			break;
		default: EXIT("unsupported kStandard64KB element size: %u\\n", bytes_per_element);
	}
	return offset;
}

// The 16-pipe 64 KiB render-target and depth patterns XOR slice bits Z3..Z0
// into offset bits 8..11. Each slice starts on a whole-block boundary, so only
// these within-block bits change with the slice index.
static uint32_t Sw64kPipeSliceXor(uint32_t slice)
{
	return ((slice & 1u) << 11u) ^ ((slice & 2u) << 9u) ^ ((slice & 4u) << 7u) ^ ((slice & 8u) << 5u);
}

uint64_t TileGetSw64kRxOffset(uint32_t x, uint32_t y, uint32_t pitch_elems, uint32_t bytes_per_element, uint32_t slice)
{
	if (bytes_per_element != 1u && bytes_per_element != 2u && bytes_per_element != 4u && bytes_per_element != 8u &&
	    bytes_per_element != 16u)
	{
		KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unsupported SW_64KB_R_X element size (continuing)\n");
	}
	if (pitch_elems == 0u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: pitch_elems == 0u condition ignored (continuing)\n"); }

	static constexpr uint32_t k_block_bytes = 65536u;
	const uint32_t            block_w       = TileGet64KBBlockWidth(bytes_per_element);
	const uint32_t            block_h       = k_block_bytes / (block_w * bytes_per_element);

	const uint32_t blocks_x = (pitch_elems + block_w - 1u) / block_w;
	const uint32_t xb       = x / block_w;
	const uint32_t yb       = y / block_h;
	const uint64_t blk_idx  = static_cast<uint64_t>(yb) * blocks_x + xb;
	return (blk_idx * k_block_bytes) + (Sw64kRxWithinBlockOffset(x, y, bytes_per_element) ^ Sw64kPipeSliceXor(slice));
}

uint32_t TileGet64KBBlockWidth(uint32_t bytes_per_element)
{
	switch (bytes_per_element)
	{
		case 1:
		case 2: return 256u;
		case 4:
		case 8: return 128u;
		case 16: return 64u;
		default: return 0u;
	}
}

uint32_t TileAlign64KBPitch(uint32_t width, uint32_t bytes_per_element)
{
	const uint32_t block_width = TileGet64KBBlockWidth(bytes_per_element);
	if (width == 0u || block_width == 0u)
	{
		return 0u;
	}
	return (width + block_width - 1u) & ~(block_width - 1u);
}

uint32_t TileAlignLinearPitch(uint32_t width, uint32_t bytes_per_element)
{
	if (width == 0u || bytes_per_element == 0u || bytes_per_element > 256u || (bytes_per_element & (bytes_per_element - 1u)) != 0u)
	{
		return 0u;
	}
	const uint32_t align = 256u / bytes_per_element;
	return (width + align - 1u) & ~(align - 1u);
}

void TileConvertSw64kRxToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems,
                                uint32_t bytes_per_element, uint32_t slice)
{
	EXIT_IF(dst == nullptr);
	EXIT_IF(src == nullptr);
	TileDetileRequest request {};
	request.dst               = dst;
	request.src               = src;
	request.width             = width;
	request.height            = height;
	request.pitch_elems       = pitch_elems;
	request.dst_pitch_elems   = width;
	request.bytes_per_element = bytes_per_element;
	request.layout            = TileDetileLayout::Sw64kRx;
	request.slice             = slice;
	if (!TileDetile(request))
	{
		EXIT("TileConvertSw64kRxToLinear unsupported request\n");
	}
}

uint64_t TileGetStandard64KBOffset(uint32_t x, uint32_t y, uint32_t pitch_elems, uint32_t bytes_per_element)
{
	if (pitch_elems == 0u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: pitch_elems == 0u condition ignored (continuing)\n"); }
	const uint32_t block_w = TileGet64KBBlockWidth(bytes_per_element);
	if (block_w == 0u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: block_w == 0u condition ignored (continuing)\n"); }
	const uint32_t block_h = 65536u / (block_w * bytes_per_element);
	const uint32_t blocks_x = (pitch_elems + block_w - 1u) / block_w;
	const uint32_t xb       = x / block_w;
	const uint32_t yb       = y / block_h;
	const uint64_t            blk_idx       = static_cast<uint64_t>(yb) * blocks_x + xb;
	return (blk_idx * 65536u) + Standard64KBWithinBlockOffset(x % block_w, y % block_h, bytes_per_element);
}

static uint32_t Depth64KBWithinBlockOffset(uint32_t x, uint32_t y, uint32_t bytes_per_element)
{
	// The 8bpp equation (a stencil plane) shares the pipe terms of bits 8..11 with the
	// 16 and 32bpp ones; with x3 at bit 6 those terms leave y3 only to bit 8, so the
	// micro tile takes y4 at bit 7.
	if (bytes_per_element == 1u)
	{
		uint32_t offset = 0;
		offset ^= x & 0x0001u;
		offset ^= (x << 1u) & 0x0004u;
		offset ^= (x << 2u) & 0x0010u;
		offset ^= (x << 3u) & 0x0040u;
		offset ^= (x << 5u) & 0x0300u;
		offset ^= (x << 4u) & 0x0400u;
		offset ^= (x << 6u) & 0x0800u;
		offset ^= (x << 7u) & 0x2000u;
		offset ^= (x << 8u) & 0x8000u;
		offset ^= (y << 1u) & 0x0002u;
		offset ^= (y << 2u) & 0x0008u;
		offset ^= (y << 3u) & 0x00a0u;
		offset ^= (y << 5u) & 0x0f00u;
		offset ^= (y << 6u) & 0x1000u;
		offset ^= (y << 7u) & 0x4000u;
		return offset;
	}
	if (bytes_per_element == 2u)
	{
		uint32_t offset = 0;
		offset ^= (x << 1u) & 0x0002u;
		offset ^= (x << 2u) & 0x0008u;
		offset ^= (x << 3u) & 0x0020u;
		offset ^= (x << 4u) & 0x0480u;
		offset ^= (x << 5u) & 0x0300u;
		offset ^= (x << 6u) & 0x0800u;
		offset ^= (x << 7u) & 0x2000u;
		offset ^= (x << 8u) & 0x8000u;
		offset ^= (y << 2u) & 0x0004u;
		offset ^= (y << 3u) & 0x0010u;
		offset ^= (y << 4u) & 0x0040u;
		offset ^= (y << 5u) & 0x0f00u;
		offset ^= (y << 8u) & 0x5000u;
		return offset;
	}
	EXIT_IF(bytes_per_element != 4u);
	uint32_t x_offset = 0;
	x_offset ^= (x << 2u) & 0x0004u;
	x_offset ^= (x << 3u) & 0x0010u;
	x_offset ^= (x << 4u) & 0x0440u;
	x_offset ^= (x << 5u) & 0x0300u;
	x_offset ^= (x << 6u) & 0x0800u;
	x_offset ^= (x << 9u) & 0xa000u;

	uint32_t y_offset = 0;
	y_offset ^= (y << 3u) & 0x0008u;
	y_offset ^= (y << 4u) & 0x0020u;
	y_offset ^= (y << 5u) & 0x0f80u;
	y_offset ^= (y << 9u) & 0x1000u;
	y_offset ^= (y << 8u) & 0x4000u;
	return x_offset ^ y_offset;
}

uint64_t TileGetDepth64KBOffset(uint32_t x, uint32_t y, uint32_t pitch_elems, uint32_t bytes_per_element,
	                            uint32_t layer)
{
	EXIT_IF(bytes_per_element != 1u && bytes_per_element != 2u && bytes_per_element != 4u);
	const uint32_t block_width = bytes_per_element <= 2u ? 256u : 128u;
	if (pitch_elems == 0u || (pitch_elems % block_width) != 0u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: unsupported condition ignored (continuing)\n"); }

	static constexpr uint32_t k_block_bytes = 65536u;
	const uint32_t            block_height  = k_block_bytes / (block_width * bytes_per_element);
	const uint32_t            blocks_x      = pitch_elems / block_width;
	const uint32_t            xb            = x / block_width;
	const uint32_t            yb            = y / block_height;
	const uint64_t            block_index   = static_cast<uint64_t>(yb) * blocks_x + xb;
	return (block_index * k_block_bytes) +
	       (Depth64KBWithinBlockOffset(x % block_width, y % block_height, bytes_per_element) ^ Sw64kPipeSliceXor(layer));
}

void TileGetDepth64KBSliceShift(uint32_t bytes_per_element, uint32_t from_slice, uint32_t to_slice, uint32_t* dx, uint32_t* dy)
{
	EXIT_IF(dx == nullptr || dy == nullptr);
	EXIT_IF(bytes_per_element != 2u && bytes_per_element != 4u);
	// The within-block offset is linear over the bits of x and y, so the sample whose offset is the XOR of the
	// two slice patterns is the translation every sample of the block undergoes. Slice patterns only set bits
	// 8..11, so the 16 translations per sample size are found once.
	struct Shift
	{
		uint32_t x = UINT32_MAX;
		uint32_t y = UINT32_MAX;
	};
	static const auto shifts = []()
	{
		std::array<std::array<Shift, 16>, 2> table {};
		for (uint32_t size = 0; size < 2u; size++)
		{
			const uint32_t bytes       = size == 0u ? 2u : 4u;
			const uint32_t block_width = bytes == 2u ? 256u : 128u;
			for (uint32_t y = 0; y < 128u; y++)
			{
				for (uint32_t x = 0; x < block_width; x++)
				{
					const uint32_t offset = Depth64KBWithinBlockOffset(x, y, bytes);
					if ((offset & ~0x0f00u) == 0u && table[size][offset >> 8u].x == UINT32_MAX)
					{
						table[size][offset >> 8u] = {x, y};
					}
				}
			}
		}
		return table;
	}();
	const uint32_t xor_offset = Sw64kPipeSliceXor(from_slice) ^ Sw64kPipeSliceXor(to_slice);
	const auto&    shift      = shifts[bytes_per_element == 2u ? 0u : 1u][(xor_offset >> 8u) & 0xfu];
	if (shift.x == UINT32_MAX)
	{
		EXIT("depth 64 KiB slice pattern 0x%x has no sample\n", xor_offset);
	}
	*dx = shift.x;
	*dy = shift.y;
}

void TileConvertDepth64KBToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems,
	                              uint32_t bytes_per_element, uint32_t layer)
{
	EXIT_IF(dst == nullptr || src == nullptr);
	TileDetileRequest request {};
	request.dst               = dst;
	request.src               = src;
	request.width             = width;
	request.height            = height;
	request.pitch_elems       = pitch_elems;
	request.dst_pitch_elems   = width;
	request.bytes_per_element = bytes_per_element;
	request.layout            = TileDetileLayout::Depth64KB;
	request.slice       = layer;
	if (!TileDetile(request))
	{
		EXIT("TileConvertDepth64KBToLinear unsupported request\n");
	}
}

uint64_t TileGetDepth64KB32Offset(uint32_t x, uint32_t y, uint32_t pitch_elems)
{
	return TileGetDepth64KBOffset(x, y, pitch_elems, 4u);
}

static uint32_t Standard4KB32WithinBlockOffset(uint32_t x, uint32_t y)
{
	uint32_t offset = 0;
	offset ^= (y << 4u) & 0x070u;
	offset ^= (y << 5u) & 0x100u;
	offset ^= (y << 6u) & 0x400u;
	offset ^= (x << 2u) & 0x00cu;
	offset ^= (x << 5u) & 0x080u;
	offset ^= (x << 6u) & 0x200u;
	offset ^= (x << 7u) & 0x800u;
	return offset;
}

static uint32_t Standard4KB8WithinBlockOffset(uint32_t x, uint32_t y)
{
	// AMD AddrLib GFX10 SW_4K_S, 1-byte elements. Address bits 0..11 are
	// X0,X1,X2,X3,Y0,Y1,Y2,Y3,Y4,X4,Y5,X5.
	uint32_t offset = 0;
	offset ^= x & 0x00fu;
	offset ^= (y << 4u) & 0x1f0u;
	offset ^= (x << 5u) & 0x200u;
	offset ^= (y << 5u) & 0x400u;
	offset ^= (x << 6u) & 0x800u;
	return offset;
}

static uint32_t Standard4KB16WithinBlockOffset(uint32_t x, uint32_t y)
{
	// AMD AddrLib GFX10 SW_4K_S, 2-byte elements. Address bit 0 selects the
	// byte within the element; bits 1..11 are X0,X1,X2,Y0,Y1,Y2,X3,Y3,X4,Y4,X5.
	uint32_t offset = 0;
	offset ^= (x << 1u) & 0x00eu;
	offset ^= (y << 4u) & 0x070u;
	offset ^= (x << 4u) & 0x080u;
	offset ^= (y << 5u) & 0x100u;
	offset ^= (x << 5u) & 0x200u;
	offset ^= (y << 6u) & 0x400u;
	offset ^= (x << 6u) & 0x800u;
	return offset;
}

static uint32_t Standard4KB128WithinBlockOffset(uint32_t x, uint32_t y)
{
	// AMD AddrLib GFX10 SW_4K_S, 16-byte elements. Address bits 0..3 select
	// bytes within the element; bits 4..11 are Y0,Y1,X0,X1,Y2,X2,Y3,X3.
	uint32_t offset = 0;
	offset ^= (y << 4u) & 0x030u;
	offset ^= (y << 6u) & 0x100u;
	offset ^= (y << 7u) & 0x400u;
	offset ^= (x << 6u) & 0x0c0u;
	offset ^= (x << 7u) & 0x200u;
	offset ^= (x << 8u) & 0x800u;
	return offset;
}

static uint32_t Standard4KB64WithinBlockOffset(uint32_t x, uint32_t y)
{
	// AMD AddrLib GFX10 SW_4K_S, 8-byte elements. Address bits 0..2 select
	// bytes within the element; bits 3..11 are X0,Y0,Y1,X1,X2,Y2,X3,Y3,X4.
	uint32_t offset = 0;
	offset ^= (x << 3u) & 0x008u;
	offset ^= (x << 5u) & 0x0c0u;
	offset ^= (y << 4u) & 0x030u;
	offset ^= (y << 6u) & 0x100u;
	offset ^= (y << 7u) & 0x400u;
	offset ^= (x << 6u) & 0x200u;
	offset ^= (x << 7u) & 0x800u;
	return offset;
}

static uint32_t Standard4KBWithinBlockOffset(uint32_t x, uint32_t y, uint32_t bytes_per_element)
{
	switch (bytes_per_element)
	{
		case 1u: return Standard4KB8WithinBlockOffset(x, y);
		case 2u: return Standard4KB16WithinBlockOffset(x, y);
		case 4u: return Standard4KB32WithinBlockOffset(x, y);
		case 8u: return Standard4KB64WithinBlockOffset(x, y);
		default: return Standard4KB128WithinBlockOffset(x, y);
	}
}

bool TileGetStandard256BBlock(uint32_t bytes_per_element, uint32_t* width, uint32_t* height)
{
	EXIT_IF(width == nullptr || height == nullptr);
	switch (bytes_per_element)
	{
		case 1u: *width = 16u; *height = 16u; return true;
		case 2u: *width = 16u; *height = 8u; return true;
		case 4u: *width = 8u; *height = 8u; return true;
		case 8u: *width = 8u; *height = 4u; return true;
		case 16u: *width = 4u; *height = 4u; return true;
		default: return false;
	}
}

uint64_t TileGetStandard256BOffset(uint32_t x, uint32_t y, uint32_t pitch_elems, uint32_t bytes_per_element)
{
	uint32_t block_width  = 0;
	uint32_t block_height = 0;
	EXIT_IF(!TileGetStandard256BBlock(bytes_per_element, &block_width, &block_height));
	const uint64_t blocks_x    = (pitch_elems + block_width - 1u) / block_width;
	const uint64_t block_index = static_cast<uint64_t>(y / block_height) * blocks_x + x / block_width;
	return block_index * 256u + Standard4KBWithinBlockOffset(x % block_width, y % block_height, bytes_per_element);
}

uint64_t TileGetStandard4KBOffset(uint32_t x, uint32_t y, uint32_t pitch_elems, uint32_t bytes_per_element)
{
	if (pitch_elems == 0u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: pitch_elems == 0u condition ignored (continuing)\n"); }
	if (bytes_per_element == 0u || bytes_per_element > 16u || (bytes_per_element & (bytes_per_element - 1u)) != 0u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: bytes_per_element == 0u || bytes_per_element > 16u || (bytes_per_element & (bytes_per_element - 1u)) != 0u condition ignored (continuing)\n"); }

	static constexpr uint32_t k_block_bytes = 4096u;
	const uint32_t            block_width   = bytes_per_element <= 2u ? 64u : (bytes_per_element <= 8u ? 32u : 16u);
	const uint32_t            block_height  = bytes_per_element == 1u ? 64u : (bytes_per_element <= 4u ? 32u : 16u);
	const uint32_t            blocks_x      = (pitch_elems + block_width - 1u) / block_width;
	const uint32_t            xb            = x / block_width;
	const uint32_t            yb            = y / block_height;
	const uint64_t            block_index   = static_cast<uint64_t>(yb) * blocks_x + xb;
	const uint32_t            local_x       = x % block_width;
	const uint32_t            local_y       = y % block_height;
	return (block_index * k_block_bytes) + Standard4KBWithinBlockOffset(local_x, local_y, bytes_per_element);
}

uint64_t TileGetStandard4KB32Offset(uint32_t x, uint32_t y, uint32_t pitch_elems)
{
	return TileGetStandard4KBOffset(x, y, pitch_elems, 4u);
}

uint32_t TileGetStandard4KBContiguousElements(uint32_t x, uint32_t bytes_per_element)
{
	if (bytes_per_element == 0u || bytes_per_element > 16u || !IsPowerOfTwo(bytes_per_element))
	{
		return 1u;
	}

	const uint32_t elements_per_run = 16u / bytes_per_element;
	return elements_per_run - (x % elements_per_run);
}

bool TileGetBc1BufferCopyLayout(uint32_t width_texels, uint32_t height_texels, uint32_t pitch_texels,
                                TileBc1BufferCopyLayout* layout)
{
	if (layout == nullptr || width_texels == 0u || height_texels == 0u)
	{
		return false;
	}
	const uint32_t resolved_pitch = pitch_texels != 0u ? pitch_texels : width_texels;
	if (resolved_pitch < width_texels)
	{
		return false;
	}

	const uint32_t copy_width_blocks  = width_texels / 4u + (width_texels % 4u == 0u ? 0u : 1u);
	const uint32_t copy_height_blocks = height_texels / 4u + (height_texels % 4u == 0u ? 0u : 1u);
	const uint32_t row_pitch_blocks   = resolved_pitch / 4u + (resolved_pitch % 4u == 0u ? 0u : 1u);
	if (row_pitch_blocks > UINT32_MAX / 4u)
	{
		return false;
	}

	layout->copy_width_blocks        = copy_width_blocks;
	layout->copy_height_blocks       = copy_height_blocks;
	layout->row_pitch_blocks         = row_pitch_blocks;
	layout->buffer_row_length_texels = row_pitch_blocks * 4u;
	return true;
}

void TileConvertStandard4KBToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems,
                                    uint32_t bytes_per_element)
{
	EXIT_IF(dst == nullptr);
	EXIT_IF(src == nullptr);
	// Destination pitch follows the previous host contract: pitch_elems rows.
	TileDetileRequest request {};
	request.dst               = dst;
	request.src               = src;
	request.width             = width;
	request.height            = height;
	request.pitch_elems       = pitch_elems;
	request.dst_pitch_elems   = pitch_elems;
	request.bytes_per_element = bytes_per_element;
	request.layout            = TileDetileLayout::Standard4KB;
	if (!TileDetile(request))
	{
		EXIT("TileConvertStandard4KBToLinear unsupported request\n");
	}
}

void TileConvertStandard256BToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems,
                                     uint32_t bytes_per_element)
{
	EXIT_IF(dst == nullptr);
	EXIT_IF(src == nullptr);
	TileDetileRequest request {};
	request.dst               = dst;
	request.src               = src;
	request.width             = width;
	request.height            = height;
	request.pitch_elems       = pitch_elems;
	request.dst_pitch_elems   = pitch_elems;
	request.bytes_per_element = bytes_per_element;
	request.layout            = TileDetileLayout::Standard256B;
	if (!TileDetile(request))
	{
		EXIT("TileConvertStandard256BToLinear unsupported request\n");
	}
}

void TileConvertStandard4KB32ToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems)
{
	TileConvertStandard4KBToLinear(dst, src, width, height, pitch_elems, 4u);
}

namespace {

enum class VolumeAxis : uint8_t
{
	Byte, // byte within the element
	X,
	Y,
	Z,
};

struct VolumeAddressBit
{
	VolumeAxis axis;
	uint8_t    bit;
};

// Which coordinate bit drives each byte-address bit of a SW_4KB_S / SW_64KB_S volume block (GFX10 3D standard
// swizzle pattern tables). The 4 KiB pattern is the low 12 bits of the 64 KiB one; standard modes carry no pipe or
// bank XOR, so every pipe count shares them.
struct StandardVolumePattern
{
	uint32_t         bytes_per_element;
	VolumeAddressBit bits[16];
};

constexpr VolumeAxis kB = VolumeAxis::Byte;
constexpr VolumeAxis kX = VolumeAxis::X;
constexpr VolumeAxis kY = VolumeAxis::Y;
constexpr VolumeAxis kZ = VolumeAxis::Z;

constexpr StandardVolumePattern kStandardVolumePatterns[] = {
    {1u, {{kX, 0}, {kX, 1}, {kZ, 0}, {kY, 0}, {kZ, 1}, {kY, 1}, {kX, 2}, {kZ, 2}, {kY, 2}, {kX, 3}, {kZ, 3}, {kY, 3},
          {kX, 4}, {kZ, 4}, {kY, 4}, {kX, 5}}},
    {2u, {{kB, 0}, {kX, 0}, {kZ, 0}, {kY, 0}, {kZ, 1}, {kY, 1}, {kX, 1}, {kZ, 2}, {kY, 2}, {kX, 2}, {kZ, 3}, {kY, 3},
          {kX, 3}, {kZ, 4}, {kY, 4}, {kX, 4}}},
    {4u, {{kB, 0}, {kB, 1}, {kX, 0}, {kY, 0}, {kZ, 0}, {kY, 1}, {kX, 1}, {kZ, 1}, {kY, 2}, {kX, 2}, {kZ, 2}, {kY, 3},
          {kX, 3}, {kZ, 3}, {kY, 4}, {kX, 4}}},
    {8u, {{kB, 0}, {kB, 1}, {kB, 2}, {kX, 0}, {kZ, 0}, {kY, 0}, {kX, 1}, {kZ, 1}, {kY, 1}, {kX, 2}, {kZ, 2}, {kY, 2},
          {kX, 3}, {kZ, 3}, {kY, 3}, {kX, 4}}},
    {16u, {{kB, 0}, {kB, 1}, {kB, 2}, {kB, 3}, {kZ, 0}, {kY, 0}, {kX, 0}, {kZ, 1}, {kY, 1}, {kX, 1}, {kZ, 2}, {kY, 2},
           {kX, 2}, {kZ, 3}, {kY, 3}, {kX, 3}}},
};

const StandardVolumePattern* FindStandardVolumePattern(uint32_t bytes_per_element)
{
	for (const auto& pattern: kStandardVolumePatterns)
	{
		if (pattern.bytes_per_element == bytes_per_element) { return &pattern; }
	}
	return nullptr;
}

// Address bits inside one block: 8 for 256 bytes, 12 for 4 KiB, 16 for 64 KiB.
uint32_t StandardVolumeAddressBits(uint32_t block_bytes)
{
	return block_bytes == 256u ? 8u : block_bytes == 4096u ? 12u : (block_bytes == 65536u ? 16u : 0u);
}

uint32_t AxisBits(const StandardVolumePattern& pattern, uint32_t address_bits, VolumeAxis axis)
{
	uint32_t count = 0;
	for (uint32_t address = 0; address < address_bits; ++address) { count += pattern.bits[address].axis == axis ? 1u : 0u; }
	return count;
}

uint32_t StandardVolumeWithinBlockOffset(const StandardVolumePattern& pattern, uint32_t address_bits, uint32_t x, uint32_t y,
                                         uint32_t z)
{
	uint32_t offset = 0;
	for (uint32_t address = 0; address < address_bits; ++address)
	{
		const auto&    source = pattern.bits[address];
		const uint32_t value  = source.axis == kX ? x : (source.axis == kY ? y : (source.axis == kZ ? z : 0u));
		offset |= ((value >> source.bit) & 1u) << address;
	}
	return offset;
}

uint64_t StandardVolumeOffset(uint32_t x, uint32_t y, uint32_t z, uint32_t pitch_elems, uint32_t height, uint32_t bytes_per_element,
                              uint32_t block_bytes)
{
	const auto*    pattern      = FindStandardVolumePattern(bytes_per_element);
	const uint32_t address_bits = StandardVolumeAddressBits(block_bytes);
	EXIT_IF(pattern == nullptr || address_bits == 0u || pitch_elems == 0u || height == 0u);
	uint32_t block_width = 0, block_height = 0, block_depth = 0;
	EXIT_IF(!TileGetStandardVolumeBlock(bytes_per_element, block_bytes, &block_width, &block_height, &block_depth));
	const uint64_t blocks_x    = (static_cast<uint64_t>(pitch_elems) + block_width - 1u) / block_width;
	const uint64_t blocks_y    = (static_cast<uint64_t>(height) + block_height - 1u) / block_height;
	const uint64_t block_index = ((static_cast<uint64_t>(z / block_depth) * blocks_y) + (y / block_height)) * blocks_x + (x / block_width);
	return block_index * block_bytes +
	       StandardVolumeWithinBlockOffset(*pattern, address_bits, x % block_width, y % block_height, z % block_depth);
}

} // namespace

bool TileGetStandardVolumeBlock(uint32_t bytes_per_element, uint32_t block_bytes, uint32_t* width, uint32_t* height, uint32_t* depth)
{
	const auto*    pattern      = FindStandardVolumePattern(bytes_per_element);
	const uint32_t address_bits = StandardVolumeAddressBits(block_bytes);
	if (pattern == nullptr || address_bits == 0u || width == nullptr || height == nullptr || depth == nullptr) { return false; }
	*width  = 1u << AxisBits(*pattern, address_bits, kX);
	*height = 1u << AxisBits(*pattern, address_bits, kY);
	*depth  = 1u << AxisBits(*pattern, address_bits, kZ);
	return true;
}

bool TileGetStandard4KBVolumeBlock(uint32_t bytes_per_element, uint32_t* width, uint32_t* height, uint32_t* depth)
{
	return TileGetStandardVolumeBlock(bytes_per_element, 4096u, width, height, depth);
}

uint64_t TileGetStandard4KBVolumeOffset(uint32_t x, uint32_t y, uint32_t z, uint32_t pitch_elems, uint32_t height,
                                        uint32_t bytes_per_element)
{
	return StandardVolumeOffset(x, y, z, pitch_elems, height, bytes_per_element, 4096u);
}

uint64_t TileGetStandardVolumeOffset(uint32_t x, uint32_t y, uint32_t z, uint32_t pitch_elems, uint32_t height,
                                     uint32_t bytes_per_element, uint32_t block_bytes)
{
	return StandardVolumeOffset(x, y, z, pitch_elems, height, bytes_per_element, block_bytes);
}

void TileConvertStandardVolumeToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t depth,
                                       uint32_t pitch_elems, uint32_t bytes_per_element, uint32_t block_bytes)
{
	EXIT_IF(dst == nullptr || src == nullptr || FindStandardVolumePattern(bytes_per_element) == nullptr ||
	        StandardVolumeAddressBits(block_bytes) == 0u);
	EXIT_IF(width == 0u || height == 0u || depth == 0u || pitch_elems < width);
	auto*                      d = static_cast<uint8_t*>(dst);
	const auto*                s = static_cast<const uint8_t*>(src);
	const DebugStatsScopedWork detile_work(DebugStatsRecordDetile, static_cast<uint64_t>(width) * height * depth * bytes_per_element);
	for (uint32_t z = 0; z < depth; ++z)
	{
		for (uint32_t y = 0; y < height; ++y)
		{
			for (uint32_t x = 0; x < width; ++x)
			{
				const uint64_t tiled  = StandardVolumeOffset(x, y, z, pitch_elems, height, bytes_per_element, block_bytes);
				const uint64_t linear = ((static_cast<uint64_t>(z) * height * pitch_elems) + (static_cast<uint64_t>(y) * pitch_elems) + x) *
				                        bytes_per_element;
				std::memcpy(d + linear, s + tiled, bytes_per_element);
			}
		}
	}
}

void TileConvertStandard4KBVolumeToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t depth,
                                          uint32_t pitch_elems, uint32_t bytes_per_element)
{
	TileConvertStandardVolumeToLinear(dst, src, width, height, depth, pitch_elems, bytes_per_element, 4096u);
}

bool TileTryGetStandardVolumeSize(uint32_t width, uint32_t height, uint32_t depth, uint32_t pitch_elems, uint32_t bytes_per_element,
                                  uint32_t block_bytes, TileSizeAlign* size)
{
	if (size == nullptr) { return false; }
	*size = {};
	uint32_t block_width = 0, block_height = 0, block_depth = 0;
	if (width == 0u || height == 0u || depth == 0u || pitch_elems < width ||
	    !TileGetStandardVolumeBlock(bytes_per_element, block_bytes, &block_width, &block_height, &block_depth))
	{
		return false;
	}
	const uint64_t blocks_x = (static_cast<uint64_t>(pitch_elems) + block_width - 1u) / block_width;
	const uint64_t blocks_y = (static_cast<uint64_t>(height) + block_height - 1u) / block_height;
	const uint64_t blocks_z = (static_cast<uint64_t>(depth) + block_depth - 1u) / block_depth;
	// Check before multiplication: even uint64_t can overflow for three
	// guest-controlled dimensions. TileSizeAlign owns a 32-bit byte count.
	if (blocks_x > UINT32_MAX / block_bytes / blocks_y / blocks_z) { return false; }
	size->size  = static_cast<uint32_t>(blocks_x * blocks_y * blocks_z * block_bytes);
	size->align = block_bytes;
	return true;
}

bool TileTryGetStandard4KBVolumeSize(uint32_t width, uint32_t height, uint32_t depth, uint32_t pitch_elems, uint32_t bytes_per_element,
                                     TileSizeAlign* size)
{
	return TileTryGetStandardVolumeSize(width, height, depth, pitch_elems, bytes_per_element, 4096u, size);
}

void TileConvertStandard64KBToLinear(void* dst, const void* src, uint32_t width, uint32_t height, uint32_t pitch_elems,
                                     uint32_t bytes_per_element)
{
	EXIT_IF(dst == nullptr);
	EXIT_IF(src == nullptr);
	TileDetileRequest request {};
	request.dst               = dst;
	request.src               = src;
	request.width             = width;
	request.height            = height;
	request.pitch_elems       = pitch_elems;
	request.dst_pitch_elems   = width;
	request.bytes_per_element = bytes_per_element;
	request.layout            = TileDetileLayout::Standard64KB;
	if (!TileDetile(request))
	{
		EXIT("TileConvertStandard64KBToLinear unsupported request\n");
	}
}

struct TextureInfoPadded
{
	uint32_t width  = 0;
	uint32_t height = 0;
};

struct TextureInfoSize
{
	uint32_t total_size    = 0;
	uint32_t total_align   = 0;
	uint32_t mipmap_offset = 0;
	uint32_t mipmap_size   = 0;
};

struct TextureInfoSize2
{
	uint32_t mipmap_offset = 0;
	uint32_t mipmap_size   = 0;
};

struct TextureInfo
{
	uint32_t          dfmt   = 0;
	uint32_t          nfmt   = 0;
	uint32_t          width  = 0;
	uint32_t          height = 0;
	uint32_t          pitch  = 0;
	uint32_t          levels = 0;
	uint32_t          tile   = 0;
	bool              neo    = false;
	TextureInfoSize   size[16];
	TextureInfoPadded padded[16];
};

struct TextureInfo2
{
	uint32_t          fmt         = 0;
	uint32_t          width       = 0;
	uint32_t          height      = 0;
	uint32_t          pitch       = 0;
	uint32_t          levels      = 0;
	uint32_t          tile        = 0;
	uint32_t          total_size  = 0;
	uint32_t          total_align = 0;
	TextureInfoSize2  size[16];
	TextureInfoPadded padded[16];
};

#include "Tables/TileTextureInfo_0_56.inc"
#include "Tables/TileTextureInfo_10_10_0.inc"
#include "Tables/TileTextureInfo_13_10_0.inc"
#include "Tables/TileTextureInfo_13_10_9.inc"
#include "Tables/TileTextureInfo_13_35_0.inc"
#include "Tables/TileTextureInfo_13_36_0.inc"
#include "Tables/TileTextureInfo_13_37_0.inc"
#include "Tables/TileTextureInfo_13_37_9.inc"
#include "Tables/TileTextureInfo_14_10_0.inc"
#include "Tables/TileTextureInfo_2_4_7.inc"
#include "Tables/TileTextureInfo_8_10_0.inc"
#include "Tables/TileTextureInfo_8_10_9.inc"
#include "Tables/TileTextureInfo_8_1_0.inc"

static const TextureInfo* g_info_map_10_10_0[16][16][16][2] = {};
static const TextureInfo* g_info_map_13_10_0[16][16][16][2] = {};
static const TextureInfo* g_info_map_13_10_9[16][16][16][2] = {};
static const TextureInfo* g_info_map_13_35_0[16][16][16][2] = {};
static const TextureInfo* g_info_map_13_36_0[16][16][16][2] = {};
static const TextureInfo* g_info_map_13_37_0[16][16][16][2] = {};
static const TextureInfo* g_info_map_13_37_9[16][16][16][2] = {};
static const TextureInfo* g_info_map_14_10_0[16][16][16][2] = {};
static const TextureInfo* g_info_map_2_4_7[16][16][16][2]   = {};
static const TextureInfo* g_info_map_8_1_0[16][16][16][2]   = {};
static const TextureInfo* g_info_map_8_10_0[16][16][16][2]  = {};
static const TextureInfo* g_info_map_8_10_9[16][16][16][2]  = {};

static const TextureInfo2* g_info_map_0_56[16][16][16][16] = {};

template <class Map>
static void init_map(Map& map, const TextureInfo* info, int num)
{
	for (int w = 0; w < 16; w++)
	{
		for (int h = 0; h < 16; h++)
		{
			for (int p = 0; p < 16; p++)
			{
				for (int n = 0; n < 2; n++)
				{
					map[w][h][p][n] = nullptr;
				}
			}
		}
	}

	for (int index = 0; index < num; index++)
	{
		const auto& i = info[index];
		if (!(i.width == 0 && i.height == 0 && i.pitch == 0))
		{
			EXIT_IF(!(IsPowerOfTwo(i.width) && IsPowerOfTwo(i.height) && IsPowerOfTwo(i.pitch)));
			auto w = IntLog2(i.width);
			auto h = IntLog2(i.height);
			auto p = IntLog2(i.pitch);
			auto n = i.neo ? 1 : 0;
			EXIT_IF(w >= 16 || h >= 16 || p >= 16 || n >= 2);
			EXIT_IF(map[w][h][p][n] != nullptr);
			map[w][h][p][n] = &i;
		}
	}
}

template <class Map>
static void init_map2(Map& map, const TextureInfo2* info, int num)
{
	for (int w = 0; w < 16; w++)
	{
		for (int h = 0; h < 16; h++)
		{
			for (int p = 0; p < 16; p++)
			{
				for (int n = 0; n < 16; n++)
				{
					map[w][h][p][n] = nullptr;
				}
			}
		}
	}

	for (int index = 0; index < num; index++)
	{
		const auto& i = info[index];
		if (!(i.width == 0 && i.height == 0 && i.pitch == 0))
		{
			EXIT_IF(!(IsPowerOfTwo(i.width) && IsPowerOfTwo(i.height) && IsPowerOfTwo(i.pitch)));
			auto w = IntLog2(i.width);
			auto h = IntLog2(i.height);
			auto p = IntLog2(i.pitch);
			auto n = i.levels;
			EXIT_IF(w >= 16 || h >= 16 || p >= 16 || n >= 16);
			EXIT_IF(map[w][h][p][n] != nullptr);
			map[w][h][p][n] = &i;
		}
	}
}

template <class Map>
static const TextureInfo* check_map(Map& map, uint32_t width, uint32_t height, uint32_t pitch, bool neo)
{
	auto w = IntLog2(width);
	auto h = IntLog2(height);
	auto p = IntLog2(pitch);
	auto n = neo ? 1 : 0;
	return map[w][h][p][n];
}

template <class Map>
static const TextureInfo2* check_map2(Map& map, uint32_t width, uint32_t height, uint32_t pitch, uint32_t levels)
{
	auto w = IntLog2(width);
	auto h = IntLog2(height);
	auto p = IntLog2(pitch);
	return map[w][h][p][levels];
}

static void init_maps()
{
	init_map(g_info_map_10_10_0, infos_10_10_0_pow2, std::size(infos_10_10_0_pow2));
	init_map(g_info_map_13_10_0, infos_13_10_0_pow2, std::size(infos_13_10_0_pow2));
	init_map(g_info_map_13_10_9, infos_13_10_9_pow2, std::size(infos_13_10_9_pow2));
	init_map(g_info_map_13_35_0, infos_13_35_0_pow2, std::size(infos_13_35_0_pow2));
	init_map(g_info_map_13_36_0, infos_13_36_0_pow2, std::size(infos_13_36_0_pow2));
	init_map(g_info_map_13_37_0, infos_13_37_0_pow2, std::size(infos_13_37_0_pow2));
	init_map(g_info_map_13_37_9, infos_13_37_9_pow2, std::size(infos_13_37_9_pow2));
	init_map(g_info_map_14_10_0, infos_14_10_0_pow2, std::size(infos_14_10_0_pow2));
	init_map(g_info_map_2_4_7, infos_2_4_7_pow2, std::size(infos_2_4_7_pow2));
	init_map(g_info_map_8_1_0, infos_8_1_0_pow2, std::size(infos_8_1_0_pow2));
	init_map(g_info_map_8_10_0, infos_8_10_0_pow2, std::size(infos_8_10_0_pow2));
	init_map(g_info_map_8_10_9, infos_8_10_9_pow2, std::size(infos_8_10_9_pow2));

	init_map2(g_info_map_0_56, infos_0_56_pow2, std::size(infos_0_56_pow2));
}

#define KYTY_TEXTURE_CHECK(n)                                                                                                              \
	if (pow2)                                                                                                                              \
	{                                                                                                                                      \
		if (const auto* i = check_map(g_info_map_##n, width, height, pitch, neo); i != nullptr)                                            \
		{                                                                                                                                  \
			*info = i;                                                                                                                     \
			*num  = 1;                                                                                                                     \
		} else                                                                                                                             \
		{                                                                                                                                  \
			*info = nullptr;                                                                                                               \
			*num  = 0;                                                                                                                     \
		}                                                                                                                                  \
	} else                                                                                                                                 \
	{                                                                                                                                      \
		*info = infos_##n;                                                                                                                 \
		*num  = std::size(infos_##n);                                                                                                      \
	}

#define KYTY_TEXTURE_CHECK2(n)                                                                                                             \
	if (pow2)                                                                                                                              \
	{                                                                                                                                      \
		if (const auto* i = check_map2(g_info_map_##n, width, height, pitch, levels); i != nullptr)                                        \
		{                                                                                                                                  \
			*info = i;                                                                                                                     \
			*num  = 1;                                                                                                                     \
		} else                                                                                                                             \
		{                                                                                                                                  \
			*info = nullptr;                                                                                                               \
			*num  = 0;                                                                                                                     \
		}                                                                                                                                  \
	} else                                                                                                                                 \
	{                                                                                                                                      \
		*info = infos_##n;                                                                                                                 \
		*num  = std::size(infos_##n);                                                                                                      \
	}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
static void FindTextureInfo(uint32_t dfmt, uint32_t nfmt, uint32_t width, uint32_t height, uint32_t pitch, uint32_t tile, bool neo,
                            const TextureInfo** info, int* num, bool pow2)
{
	EXIT_IF(info == nullptr);
	EXIT_IF(num == nullptr);

	switch (tile)
	{
		case 8:
			if (dfmt == 1 && nfmt == 0)
			{
				KYTY_TEXTURE_CHECK(8_1_0);
			} else if (dfmt == 10 && nfmt == 0)
			{
				KYTY_TEXTURE_CHECK(8_10_0);
			} else if (dfmt == 10 && nfmt == 9)
			{
				KYTY_TEXTURE_CHECK(8_10_9);
			}
			break;
		case 13:
			if (dfmt == 10 && nfmt == 0)
			{
				KYTY_TEXTURE_CHECK(13_10_0);
			} else if (dfmt == 10 && nfmt == 9)
			{
				KYTY_TEXTURE_CHECK(13_10_9);
			} else if (dfmt == 35 && nfmt == 0)
			{
				KYTY_TEXTURE_CHECK(13_35_0);
			} else if (dfmt == 36 && nfmt == 0)
			{
				KYTY_TEXTURE_CHECK(13_36_0);
			} else if (dfmt == 37 && nfmt == 0)
			{
				KYTY_TEXTURE_CHECK(13_37_0);
			} else if (dfmt == 37 && nfmt == 9)
			{
				KYTY_TEXTURE_CHECK(13_37_9);
			}
			break;
		case 14:
			if (dfmt == 10 && nfmt == 0)
			{
				KYTY_TEXTURE_CHECK(14_10_0);
			}
			break;
		case 10:
			if (dfmt == 10 && nfmt == 0)
			{
				KYTY_TEXTURE_CHECK(10_10_0);
			}
			break;
		case 2:
			if (dfmt == 4 && nfmt == 7)
			{
				KYTY_TEXTURE_CHECK(2_4_7);
			}
			break;
		default: *info = nullptr; *num = 0;
	}
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
static void FindTextureInfo2(uint32_t fmt, uint32_t width, uint32_t height, uint32_t pitch, uint32_t tile, uint32_t levels,
                             const TextureInfo2** info, int* num, bool pow2)
{
	EXIT_IF(info == nullptr);
	EXIT_IF(num == nullptr);

	if (tile == 0 && fmt == 56)
	{
		KYTY_TEXTURE_CHECK2(0_56);
	} else
	{
		*info = nullptr;
		*num  = 0;
	}
}

struct MicroTiledFormatLayout
{
	uint32_t block_width       = 1;
	uint32_t block_height      = 1;
	uint32_t bytes_per_element = 0;
};

static bool GetMicroTiledFormatLayout(uint32_t dfmt, uint32_t nfmt, MicroTiledFormatLayout* layout)
{
	EXIT_IF(layout == nullptr);

	if (dfmt == 1 && nfmt == 0)
	{
		*layout = {1, 1, 1};
		return true;
	}
	if (dfmt == 3 && nfmt == 0)
	{
		*layout = {1, 1, 2};
		return true;
	}
	if (dfmt == 10 && (nfmt == 0 || nfmt == 9))
	{
		*layout = {1, 1, 4};
		return true;
	}
	if (dfmt == 35 && nfmt == 0)
	{
		*layout = {4, 4, 8};
		return true;
	}
	if ((dfmt == 36 && nfmt == 0) || (dfmt == 37 && (nfmt == 0 || nfmt == 9)))
	{
		*layout = {4, 4, 16};
		return true;
	}
	return false;
}

static bool GetDynamicMicroTiledTextureSize(uint32_t dfmt, uint32_t nfmt, uint32_t width, uint32_t height, uint32_t pitch, uint32_t levels,
                                            TileSizeAlign* total_size, TileSizeOffset* level_sizes, TilePaddedSize* padded_size)
{
	MicroTiledFormatLayout format {};
	if (!GetMicroTiledFormatLayout(dfmt, nfmt, &format))
	{
		return false;
	}

	const auto align_up = [](uint32_t value, uint32_t alignment) -> uint32_t { return ((value + alignment - 1u) / alignment) * alignment; };

	uint64_t offset     = 0;
	uint32_t mip_width  = width;
	uint32_t mip_height = height;
	uint32_t mip_pitch  = (pitch != 0 ? pitch : width);
	for (uint32_t level = 0; level < levels; level++)
	{
		const uint32_t element_width  = std::max((mip_width + format.block_width - 1u) / format.block_width, 1u);
		const uint32_t element_height = std::max((mip_height + format.block_height - 1u) / format.block_height, 1u);
		const uint32_t element_pitch  = std::max((mip_pitch + format.block_width - 1u) / format.block_width, element_width);
		const uint32_t padded_width   = align_up(element_pitch, 8u);
		const uint32_t padded_height  = align_up(element_height, 8u);
		const uint64_t level_size     = static_cast<uint64_t>(padded_width) * padded_height * format.bytes_per_element;

		if (level_size > 0xffffffffull || offset + level_size > 0xffffffffull) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: level_size > 0xffffffffull || offset + level_size > 0xffffffffull condition ignored (continuing)\n"); }
		if (level_sizes != nullptr)
		{
			level_sizes[level].offset = static_cast<uint32_t>(offset);
			level_sizes[level].size   = static_cast<uint32_t>(level_size);
		}
		if (padded_size != nullptr)
		{
			padded_size[level].width  = padded_width;
			padded_size[level].height = padded_height;
		}

		offset += level_size;
		mip_width  = std::max(mip_width / 2u, 1u);
		mip_height = std::max(mip_height / 2u, 1u);
		mip_pitch  = std::max(mip_pitch / 2u, 1u);
	}

	if (total_size != nullptr)
	{
		total_size->size  = static_cast<uint32_t>(offset);
		total_size->align = 256u;
	}
	return true;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void TileGetTextureSize(uint32_t dfmt, uint32_t nfmt, uint32_t width, uint32_t height, uint32_t pitch, uint32_t levels, uint32_t tile,
                        bool neo, TileSizeAlign* total_size, TileSizeOffset* level_sizes, TilePaddedSize* padded_size)
{
	KYTY_PROFILER_FUNCTION();

	const TextureInfo* infos = nullptr;
	int                num   = 0;

	bool pow2 = (IsPowerOfTwo(width) && IsPowerOfTwo(height) && IsPowerOfTwo(pitch));

	FindTextureInfo(dfmt, nfmt, width, height, pitch, tile, neo, &infos, &num, pow2);

	const bool             dynamic_display_thin = (tile == 10 && dfmt == 10 && nfmt == 0 && levels == 1);
	MicroTiledFormatLayout dynamic_micro_format {};
	const bool             dynamic_micro_tiled = tile == 13 && GetMicroTiledFormatLayout(dfmt, nfmt, &dynamic_micro_format);
	if (tile != 31 && tile != 8 && infos == nullptr && !dynamic_display_thin && !dynamic_micro_tiled)
	{
		KYTY_LOG_DEBUG("WARNING: TileGetTextureSize unknown tile=%u dfmt=%u nfmt=%u %ux%u; estimating\n", tile, dfmt, nfmt, width, height);
	}

	EXIT_IF(levels == 0 || levels > 16);

	for (int index = 0; index < num; index++)
	{
		const auto& i = infos[index];
		if (i.dfmt == dfmt && i.nfmt == nfmt && i.width == width && i.pitch == pitch && i.height == height && i.levels >= levels &&
		    i.tile == tile && i.neo == neo)
		{
			if (total_size != nullptr)
			{
				total_size->size  = i.size[levels - 1].total_size;
				total_size->align = i.size[levels - 1].total_align;
			}

			if (level_sizes != nullptr)
			{
				if (levels == 1)
				{
					level_sizes[0].size   = i.size[0].total_size;
					level_sizes[0].offset = 0;
				} else
				{
					for (uint32_t l = 0; l < levels; l++)
					{
						level_sizes[l].size   = i.size[l].mipmap_size;
						level_sizes[l].offset = i.size[l].mipmap_offset;
					}
				}
			}

			if (padded_size != nullptr)
			{
				for (uint32_t l = 0; l < levels; l++)
				{
					padded_size[l].width  = i.padded[l].width;
					padded_size[l].height = i.padded[l].height;
				}
			}
			return;
		}
	}

	if (tile == 13 && GetDynamicMicroTiledTextureSize(dfmt, nfmt, width, height, pitch, levels, total_size, level_sizes, padded_size))
	{
		return;
	}

	// Display_2dThin BGRA8 surfaces are arranged in 128x128 texel blocks on
	// Gen5. The table covers common resolutions; this preserves that same
	// layout for valid dynamic display dimensions.
	if (dynamic_display_thin)
	{
		const auto align_up = [](uint32_t value, uint32_t alignment) -> uint32_t
		{ return ((value + alignment - 1u) / alignment) * alignment; };
		const uint32_t padded_width  = align_up(pitch, 128u);
		const uint32_t padded_height = align_up(height, 128u);
		const uint64_t size          = static_cast<uint64_t>(padded_width) * padded_height * 4u;
		if (size > 0xffffffffull) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: size > 0xffffffffull condition ignored (continuing)\n"); }

		if (total_size != nullptr)
		{
			total_size->size  = static_cast<uint32_t>(size);
			total_size->align = (neo ? 65536u : 32768u);
		}
		if (level_sizes != nullptr)
		{
			level_sizes[0].size   = static_cast<uint32_t>(size);
			level_sizes[0].offset = 0;
		}
		if (padded_size != nullptr)
		{
			padded_size[0].width  = padded_width;
			padded_size[0].height = padded_height;
		}
		return;
	}

	if ((tile == 8 || tile == 31) && levels == 1)
	{
		uint32_t size = 0;

		if ((dfmt == 10 && nfmt == 9) || (dfmt == 10 && nfmt == 0))
		{
			size = pitch * height * 4;
		} else if ((dfmt == 3 && nfmt == 0))
		{
			size = pitch * height * 2;
		} else if ((dfmt == 1 && nfmt == 0))
		{
			size = pitch * height;
		}

		if (total_size != nullptr)
		{
			total_size->size  = size;
			total_size->align = 256;
		}
		if (level_sizes != nullptr)
		{
			level_sizes[0].size   = size;
			level_sizes[0].offset = 0;
		}
	}

	if (total_size != nullptr && total_size->size == 0)
	{
		// Unknown format: estimate a conservative size so the game continues.
		const uint32_t bpp       = (dfmt == 10 && nfmt == 9) ? 4u : ((dfmt == 3 && nfmt == 0) ? 2u : 1u);
		const uint64_t estimated = static_cast<uint64_t>(pitch) * height * bpp;
		KYTY_LOG_DEBUG("WARNING: TileGetTextureSize unknown dfmt=%u nfmt=%u tile=%u %ux%u; estimating %llu bytes\n", dfmt, nfmt, tile, width,
		       height, (unsigned long long)estimated);
		if (total_size != nullptr)
		{
			total_size->size  = static_cast<uint32_t>(estimated > 0xFFFFFFFFull ? 0xFFFFFFFFull : estimated);
			total_size->align = 256;
		}
		if (level_sizes != nullptr)
		{
			level_sizes[0].size   = total_size->size;
			level_sizes[0].offset = 0;
		}
	}
}

bool TileTryGetTextureSize2(uint32_t format, uint32_t width, uint32_t height, uint32_t pitch, uint32_t levels, uint32_t tile,
                            TileSizeAlign* total_size, TileSizeOffset* level_sizes, TilePaddedSize* padded_size)
{
	KYTY_PROFILER_FUNCTION();

	const TextureInfo2* infos = nullptr;
	int                 num   = 0;

	bool pow2 = (IsPowerOfTwo(width) && IsPowerOfTwo(height) && IsPowerOfTwo(pitch));

	if (levels == 0 || levels > 16)
	{
		return false;
	}
	// Render-target (27) chains share the 64 KiB block geometry and mip
	// placement of the standard mode; only the in-block swizzle differs.
	if ((tile == 9u && (ShaderGen5TextureIsBlockCompressed(format) || levels > 1u)) || (tile == 0x1bu && levels > 1u))
	{
		Gen5TextureMipLayout mip_layout {};
		if (!Gen5GetStandard64KBTextureMipLayout(format, width, height, pitch, levels, &mip_layout))
		{
			return false;
		}
		if (total_size != nullptr) { *total_size = mip_layout.tiled; }
		for (uint32_t level = 0u; level < levels; ++level)
		{
			const auto& mip = mip_layout.level[level];
			if (level_sizes != nullptr)
			{
				level_sizes[level].offset = mip.tiled_offset;
				level_sizes[level].size = mip.tiled_size;
			}
			if (padded_size != nullptr)
			{
				padded_size[level].width = mip.tiled_pitch * mip_layout.texels_per_element_x;
				padded_size[level].height = mip.tiled_size / mip.tiled_pitch / mip_layout.bytes_per_element *
				                            mip_layout.texels_per_element_y;
			}
		}
		return true;
	}
	if (tile == 0x18u && levels > 1u && (format == 7u || format == 20u || format == 22u))
	{
		Gen5TextureMipLayout mip_layout {};
		if (!Gen5GetDepth64KBTextureMipLayout(format, width, height, pitch, levels, &mip_layout))
		{
			return false;
		}
		if (total_size != nullptr)
		{
			*total_size = mip_layout.tiled;
		}
		for (uint32_t level = 0u; level < levels; level++)
		{
			const auto& mip = mip_layout.level[level];
			if (level_sizes != nullptr)
			{
				level_sizes[level].offset = mip.tiled_offset;
				level_sizes[level].size   = mip.tiled_size;
			}
			if (padded_size != nullptr)
			{
				padded_size[level].width  = mip.tiled_pitch;
				padded_size[level].height = mip.in_mip_tail ? 128u : ((mip.height + 127u) & ~127u);
			}
		}
		return true;
	}

	FindTextureInfo2(format, width, height, pitch, tile, levels, &infos, &num, pow2);

	for (int index = 0; index < num; index++)
	{
		const auto& i = infos[index];
		if (i.fmt == format && i.width == width && i.pitch == pitch && i.height == height && i.levels == levels && i.tile == tile)
		{
			if (total_size != nullptr)
			{
				total_size->size  = i.total_size;
				total_size->align = i.total_align;
			}

			if (level_sizes != nullptr)
			{
				if (levels == 1)
				{
					level_sizes[0].size   = i.total_size;
					level_sizes[0].offset = 0;
				} else
				{
					for (uint32_t l = 0; l < levels; l++)
					{
						level_sizes[l].size   = i.size[l].mipmap_size;
						level_sizes[l].offset = i.size[l].mipmap_offset;
					}
				}
			}

			if (padded_size != nullptr)
			{
				for (uint32_t l = 0; l < levels; l++)
				{
					padded_size[l].width  = i.padded[l].width;
					padded_size[l].height = i.padded[l].height;
				}
			}
			return true;
		}
	}

	{
		// Reaching here means the precomputed table has no entry for this texture.
		// Modes 27, 24, and 9 use 64 KiB blocks —
		// never fall through to linear byte arithmetic for those.
		if (tile == 0x1bu || tile == 0x18u || tile == 0x09u)
		{
			const uint32_t bpp = ShaderGen5TextureBytesPerElement(format);
			if (bpp == 0u || TileGet64KBBlockWidth(bpp) == 0u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: bpp == 0u || TileGet64KBBlockWidth(bpp) == 0u condition ignored (continuing)\n"); }
			// Tile 24 is depth-specific. It uses the depth converter rather than the
			// color-surface conversion path whenever guest contents are materialized.

			if (levels != 1) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: levels != 1 condition ignored (continuing)\n"); }
			if (tile == 0x09u && ShaderGen5TextureIsBlockCompressed(format)) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: tile == 0x09u && ShaderGen5TextureIsBlockCompressed(format) condition ignored (continuing)\n"); }
			// Tile 24 also carries the 8-bit stencil plane of a depth-stencil
			// surface (the guest samples it as an 8-bit unsigned format). Its
			// 64 KiB block grid uses the same sizing math as the depth formats.
			if (tile == 0x18u && format != 5u && format != 7u && format != 20u && format != 22u)
			{
				return false;
			}

			const bool     bc1          = (format == 169u || format == 170u);
			const uint32_t elem_width   = bc1 ? std::max((width + 3u) / 4u, 1u) : width;
			const uint32_t elem_height  = bc1 ? std::max((height + 3u) / 4u, 1u) : height;
			const uint32_t pitch_texels = (pitch != 0 ? pitch : width);
			const uint32_t elem_pitch   = bc1 ? std::max((pitch_texels + 3u) / 4u, 1u) : pitch_texels;

			// Size geometry uses the same 64 KiB block grid as render targets
			// (tile_mode field of TileGetRenderTargetSize only accepts 0x1b; pass
			// that for allocation math even when the sample descriptor says 0x09).
			TileSizeAlign rt {};
			TileGetRenderTargetSize(elem_width, elem_height, elem_pitch, 0x1bu, bpp, &rt);
			if (rt.size == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: rt.size == 0 condition ignored (continuing)\n"); }

			if (total_size != nullptr)
			{
				*total_size = rt;
			}
			if (level_sizes != nullptr)
			{
				level_sizes[0].offset = 0;
				level_sizes[0].size   = rt.size;
			}
			if (padded_size != nullptr)
			{
				const uint32_t block_w  = TileGet64KBBlockWidth(bpp);
				const uint32_t block_h  = 65536u / (block_w * bpp);
				const uint32_t padded_w = ((elem_width + block_w - 1u) / block_w) * block_w;
				const uint32_t padded_h = ((elem_height + block_h - 1u) / block_h) * block_h;
				padded_size[0].width    = bc1 ? padded_w * 4u : padded_w;
				padded_size[0].height   = bc1 ? padded_h * 4u : padded_h;
			}
			return true;
		}

		// kStandard4KB block dimensions depend on element size: 64x64 (8-bit),
		// 64x32 (16-bit), 32x32 (32-bit), 32x16 (64-bit), and 16x16 (128-bit).
		// This path is intentionally limited to a single mip until the tail layout is
		// independently exercised; it still covers any dimensions/pitches that
		// fit the documented one-level block geometry.
		// kStandard256B (tile 1) uses the same arithmetic with 256-byte blocks. Its
		// mip chains have no tail; Gen5GetStandard256BTextureMipLayout places them.
		if (tile == 0x01u && levels != 1u)
		{
			Gen5TextureMipLayout chain {};
			if (!Gen5GetStandard256BTextureMipLayout(format, width, height, pitch != 0u ? pitch : width, levels, &chain))
			{
				return false;
			}
			if (total_size != nullptr)
			{
				*total_size = chain.tiled;
			}
			for (uint32_t l = 0; l < levels; l++)
			{
				const auto& entry = chain.level[l];
				if (level_sizes != nullptr)
				{
					level_sizes[l].offset = entry.tiled_offset;
					level_sizes[l].size   = entry.tiled_size;
				}
				if (padded_size != nullptr)
				{
					padded_size[l].width  = entry.tiled_pitch * chain.texels_per_element_x;
					padded_size[l].height = entry.tiled_size / (entry.tiled_pitch * chain.bytes_per_element) * chain.texels_per_element_y;
				}
			}
			return true;
		}
		if (tile == 0x05u || tile == 0x01u)
		{
			const uint32_t bpp              = ShaderGen5TextureBytesPerElement(format);
			const bool     block_compressed = ShaderGen5TextureIsBlockCompressed(format);
			if (bpp == 0u || bpp > 16u || (bpp & (bpp - 1u)) != 0u || levels != 1u) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: bpp == 0u || bpp > 16u || (bpp & (bpp - 1u)) != 0u || levels != 1u condition ignored (continuing)\n"); }
			const uint64_t texels_per_element = block_compressed ? 4u : 1u;
			const uint64_t element_height = (static_cast<uint64_t>(height) + texels_per_element - 1u) / texels_per_element;
			const uint64_t pitch_texels   = (pitch != 0u ? pitch : width);
			const uint64_t element_pitch  = (pitch_texels + texels_per_element - 1u) / texels_per_element;
			uint32_t       small_width    = 0;
			uint32_t       small_height   = 0;
			const bool     small_block    = tile == 0x01u && TileGetStandard256BBlock(bpp, &small_width, &small_height);
			if (tile == 0x01u && !small_block)
			{
				return false;
			}
			const uint64_t block_width    = small_block ? small_width : (bpp <= 2u ? 64u : (bpp <= 8u ? 32u : 16u));
			const uint64_t block_height   = small_block ? small_height : (bpp == 1u ? 64u : (bpp <= 4u ? 32u : 16u));
			const uint64_t padded_width   = (element_pitch + block_width - 1u) & ~(block_width - 1u);
			const uint64_t padded_height  = (element_height + block_height - 1u) & ~(block_height - 1u);
			const uint64_t bytes          = static_cast<uint64_t>(padded_width) * padded_height * bpp;
			if (bytes == 0u || bytes > UINT32_MAX || padded_width > UINT32_MAX / texels_per_element || padded_height > UINT32_MAX / texels_per_element)
			{
				return false;
			}
			if (total_size != nullptr)
			{
				total_size->size  = static_cast<uint32_t>(bytes);
				total_size->align = small_block ? 256u : 4096u;
			}
			if (level_sizes != nullptr)
			{
				level_sizes[0].offset = 0;
				level_sizes[0].size   = static_cast<uint32_t>(bytes);
			}
			if (padded_size != nullptr)
			{
				padded_size[0].width  = static_cast<uint32_t>(padded_width * texels_per_element);
				padded_size[0].height = static_cast<uint32_t>(padded_height * texels_per_element);
			}
			return true;
		}

		// Linear fallback for tile 0 (and only tile 0).
		if (tile != 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: tile != 0 condition ignored (continuing)\n"); }

		const uint32_t bpp = ShaderGen5TextureBytesPerElement(format);
		if (bpp == 0) { KYTY_LOG_LIMIT(Log::Level::Warn, 8, "WARNING: bpp == 0 condition ignored (continuing)\n"); }

		auto align_up = [](uint64_t v, uint64_t a) -> uint64_t { return (v + a - 1u) & ~(a - 1u); };

		// Linear layout: pitch already carries the row stride from the caller. Keep
		// the estimate tight (no coarse dimension rounding) so it does not swallow
		// neighbouring buffers in the GPU-memory overlap tracker.
		// Block-compressed rows and columns count 4x4 blocks, not texels.
		const uint32_t texels_per_element = ShaderGen5TextureIsBlockCompressed(format) ? 4u : 1u;
		if (levels > 1u && bpp != 0u && 256u % bpp == 0u)
		{
			// GFX10 linear mip chains (addrlib HwlComputeSurfaceInfoLinear): each
			// level's element pitch is aligned to 256 bytes and levels are stored
			// from the smallest to level 0, so level 0 ends the allocation. Element
			// (4x4 block) sizes halve independently of texel sizes.
			const uint32_t pitch_align    = 256u / bpp;
			const uint32_t element_width  = (width + texels_per_element - 1u) / texels_per_element;
			const uint32_t element_height = (height + texels_per_element - 1u) / texels_per_element;
			uint64_t       offset         = 0;
			for (uint32_t l = levels; l-- > 0u;)
			{
				const uint64_t mip_width  = std::max(element_width >> l, 1u);
				const uint64_t mip_height = std::max(element_height >> l, 1u);
				const uint64_t mip_pitch  = align_up(mip_width, pitch_align);
				const uint64_t mip_size   = mip_pitch * mip_height * bpp;
				if (level_sizes != nullptr)
				{
					level_sizes[l].offset = static_cast<uint32_t>(offset);
					level_sizes[l].size   = static_cast<uint32_t>(mip_size);
				}
				if (padded_size != nullptr)
				{
					padded_size[l].width  = static_cast<uint32_t>(mip_pitch * texels_per_element);
					padded_size[l].height = static_cast<uint32_t>(mip_height * texels_per_element);
				}
				offset += mip_size;
			}
			if (total_size != nullptr)
			{
				total_size->size  = static_cast<uint32_t>(align_up(offset, 256));
				total_size->align = 256;
			}
			return true;
		}
		uint32_t       row                = (pitch != 0 ? pitch : width);
		uint64_t       total              = 0;
		for (uint32_t l = 0; l < levels; l++)
		{
			const uint64_t lw  = std::max(row >> l, 1u);
			const uint64_t lh  = std::max(height >> l, 1u);
			uint64_t       lsz = ((lw + texels_per_element - 1u) / texels_per_element) * ((lh + texels_per_element - 1u) / texels_per_element) * bpp;
			if (level_sizes != nullptr)
			{
				level_sizes[l].offset = total;
				level_sizes[l].size   = lsz;
			}
			total += lsz;
		}

		if (total_size != nullptr)
		{
			total_size->size  = align_up(total, 256);
			total_size->align = 256;
		}

		if (padded_size != nullptr)
		{
			for (uint32_t l = 0; l < levels; l++)
			{
				padded_size[l].width  = (width >> l) == 0 ? 1 : (width >> l);
				padded_size[l].height = (height >> l) == 0 ? 1 : (height >> l);
			}
		}
	}
	return true;
}

void TileGetTextureSize2(uint32_t format, uint32_t width, uint32_t height, uint32_t pitch, uint32_t levels, uint32_t tile,
                         TileSizeAlign* total_size, TileSizeOffset* level_sizes, TilePaddedSize* padded_size)
{
	if (!TileTryGetTextureSize2(format, width, height, pitch, levels, tile, total_size, level_sizes, padded_size))
	{
		EXIT("unsupported Gen5 texture layout: tile=%u format=%u %ux%u pitch=%u levels=%u\n", tile, format, width, height, pitch, levels);
	}
}

} // namespace Kyty::Libs::Graphics

#endif // KYTY_EMU_ENABLED
