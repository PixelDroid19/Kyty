#ifndef EMULATOR_INCLUDE_EMULATOR_KERNEL_TIME_PORT_H_
#define EMULATOR_INCLUDE_EMULATOR_KERNEL_TIME_PORT_H_

#include "Kyty/Core/Common.h"
#include "Kyty/Core/DateTime.h"

#include "Emulator/Common.h"

#include <cstdint>

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Kernel::TimePort {

using GetTimeMsFunction       = double (*)();
using GetCounterFunction      = uint64_t (*)();
using GetFrequencyFunction    = uint64_t (*)();

struct Provider
{
	GetTimeMsFunction    get_time_ms    = nullptr;
	GetCounterFunction   get_counter    = nullptr;
	GetFrequencyFunction get_frequency = nullptr;
};

// The Loader timer installs its provider during subsystem initialization. A
// monotonic Core::Timer fallback keeps kernel calls valid in focused tests and
// in early bring-up before the Loader subsystem is available.
void Install(const Provider& provider) noexcept;

[[nodiscard]] double     GetTimeMs() noexcept;
[[nodiscard]] uint64_t   GetProcessTimeUs() noexcept;
[[nodiscard]] Core::Time GetTime() noexcept;
[[nodiscard]] uint64_t   GetCounter() noexcept;
[[nodiscard]] uint64_t   GetFrequency() noexcept;

// The host performance counter less the time the guest clock was held. Every
// monotonic guest clock reads it, so a held interval never shows up as guest
// time and the guest clock never steps back.
[[nodiscard]] uint64_t GetGuestHostCounter() noexcept;
// Guest nanoseconds since `start`, a GetGuestHostCounter() reading. Guest sleeps and timed kernel waits
// measure their duration with it, so they do not run out while the guest clock is held.
[[nodiscard]] uint64_t GuestNanosSince(uint64_t start) noexcept;
// Host nanoseconds the guest clock has been held, an open hold included.
[[nodiscard]] uint64_t GetGuestClockHeldNs() noexcept;

// Holds the guest clock while a command thread waits on host-only work the
// console never does, such as shader translation and pipeline builds: guest
// watchdogs and frame pacing do not count it. Holds nest across threads.
class GuestClockHold
{
public:
	GuestClockHold() noexcept;
	~GuestClockHold();
	KYTY_CLASS_NO_COPY(GuestClockHold);
};

} // namespace Kyty::Kernel::TimePort

#endif // KYTY_EMU_ENABLED

#endif /* EMULATOR_INCLUDE_EMULATOR_KERNEL_TIME_PORT_H_ */
