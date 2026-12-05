#include "Emulator/Kernel/TimePort.h"

#include "Kyty/Core/Timer.h"

#include <atomic>
#include <mutex>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Kernel::TimePort {
namespace {

// Writers serialize on g_hold_mutex. A reader retries until the sequence is
// even and unchanged around its reads, so one reading never spans a hold edge.
std::mutex            g_hold_mutex;
uint32_t              g_hold_depth = 0;
std::atomic<uint32_t> g_hold_sequence {0};
std::atomic<uint64_t> g_held_ticks {0};
std::atomic<uint64_t> g_hold_since {0};
std::atomic<bool>     g_hold_open {false};

struct HoldReading
{
	uint64_t host = 0;
	uint64_t held = 0;
};

HoldReading ReadHold() noexcept
{
	for (;;)
	{
		const uint32_t before = g_hold_sequence.load(std::memory_order_acquire);
		const uint64_t held   = g_held_ticks.load(std::memory_order_relaxed);
		const uint64_t since  = g_hold_since.load(std::memory_order_relaxed);
		const bool     open   = g_hold_open.load(std::memory_order_relaxed);
		const uint64_t host   = Core::Timer::QueryPerformanceCounter();
		std::atomic_thread_fence(std::memory_order_acquire);
		if ((before & 1u) == 0u && g_hold_sequence.load(std::memory_order_relaxed) == before)
		{
			return {host, held + (open ? host - since : 0u)};
		}
	}
}

void WriteHoldEdge(bool open) noexcept
{
	const uint32_t sequence = g_hold_sequence.load(std::memory_order_relaxed);
	g_hold_sequence.store(sequence + 1u, std::memory_order_relaxed);
	std::atomic_thread_fence(std::memory_order_release);
	const uint64_t now = Core::Timer::QueryPerformanceCounter();
	if (open)
	{
		g_hold_since.store(now, std::memory_order_relaxed);
	} else
	{
		g_held_ticks.store(g_held_ticks.load(std::memory_order_relaxed) + (now - g_hold_since.load(std::memory_order_relaxed)),
		                   std::memory_order_relaxed);
	}
	g_hold_open.store(open, std::memory_order_relaxed);
	g_hold_sequence.store(sequence + 2u, std::memory_order_release);
}

uint64_t g_fallback_start = GetGuestHostCounter();

double FallbackGetTimeMs()
{
	return 1000.0 * static_cast<double>(GetGuestHostCounter() - g_fallback_start) /
	       static_cast<double>(Core::Timer::QueryPerformanceFrequency());
}

uint64_t FallbackGetCounter()
{
	return GetGuestHostCounter() - g_fallback_start;
}

uint64_t FallbackGetFrequency()
{
	return Core::Timer::QueryPerformanceFrequency();
}

std::atomic<GetTimeMsFunction>    g_get_time_ms {FallbackGetTimeMs};
std::atomic<GetCounterFunction>   g_get_counter {FallbackGetCounter};
std::atomic<GetFrequencyFunction> g_get_frequency {FallbackGetFrequency};

} // namespace

void Install(const Provider& provider) noexcept
{
	g_get_time_ms.store(provider.get_time_ms != nullptr ? provider.get_time_ms : FallbackGetTimeMs, std::memory_order_release);
	g_get_counter.store(provider.get_counter != nullptr ? provider.get_counter : FallbackGetCounter, std::memory_order_release);
	g_get_frequency.store(provider.get_frequency != nullptr ? provider.get_frequency : FallbackGetFrequency,
	                      std::memory_order_release);
}

double GetTimeMs() noexcept
{
	return g_get_time_ms.load(std::memory_order_acquire)();
}

uint64_t GetProcessTimeUs() noexcept
{
	return static_cast<uint64_t>(GetTimeMs() * 1000.0);
}

Core::Time GetTime() noexcept
{
	return Core::Time(static_cast<int>(GetTimeMs()));
}

uint64_t GetCounter() noexcept
{
	return g_get_counter.load(std::memory_order_acquire)();
}

uint64_t GetFrequency() noexcept
{
	return g_get_frequency.load(std::memory_order_acquire)();
}

uint64_t GetGuestHostCounter() noexcept
{
	const auto reading = ReadHold();
	return reading.host - reading.held;
}

uint64_t GuestNanosSince(uint64_t start) noexcept
{
	const uint64_t ticks     = GetGuestHostCounter() - start;
	const uint64_t frequency = Core::Timer::QueryPerformanceFrequency();
	return ticks / frequency * 1000000000u + ticks % frequency * 1000000000u / frequency;
}

uint64_t GetGuestClockHeldNs() noexcept
{
	const uint64_t held      = ReadHold().held;
	const uint64_t frequency = Core::Timer::QueryPerformanceFrequency();
	return held / frequency * 1000000000u + held % frequency * 1000000000u / frequency;
}

GuestClockHold::GuestClockHold() noexcept
{
	std::lock_guard lock(g_hold_mutex);
	if (g_hold_depth++ == 0u)
	{
		WriteHoldEdge(true);
	}
}

GuestClockHold::~GuestClockHold()
{
	std::lock_guard lock(g_hold_mutex);
	if (--g_hold_depth == 0u)
	{
		WriteHoldEdge(false);
	}
}

} // namespace Kyty::Kernel::TimePort

#endif // KYTY_EMU_ENABLED
