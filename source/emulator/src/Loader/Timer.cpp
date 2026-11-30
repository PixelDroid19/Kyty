#include "Kyty/Core/Timer.h"

#include "Kyty/Core/DateTime.h"
#include "Kyty/Core/Subsystems.h"

#include "Emulator/Common.h"
#include "Emulator/Kernel/TimePort.h"
#include "Emulator/Loader/Timer.h"

#ifdef KYTY_EMU_ENABLED

namespace Kyty::Loader::Timer {

// Guest process time starts here and runs on the held guest clock.
static uint64_t g_start = 0;

void TimerSubsystem::Init([[maybe_unused]] Core::SubsystemsList* parent)
{
	Start();
	Kernel::TimePort::Install({&GetTimeMs, &GetCounter, &GetFrequency});
}

void TimerSubsystem::UnexpectedShutdown([[maybe_unused]] Core::SubsystemsList* parent) {}

void TimerSubsystem::Destroy([[maybe_unused]] Core::SubsystemsList* parent) {}

void Start()
{
	g_start = Kernel::TimePort::GetGuestHostCounter();
}

double GetTimeMs()
{
	return 1000.0 * static_cast<double>(GetCounter()) / static_cast<double>(GetFrequency());
}

Core::Time GetTime()
{
	return Core::Time(static_cast<int>(GetTimeMs()));
}

uint64_t GetCounter()
{
	return Kernel::TimePort::GetGuestHostCounter() - g_start;
}

uint64_t GetFrequency()
{
	return Core::Timer::QueryPerformanceFrequency();
}

} // namespace Kyty::Loader::Timer

#endif // KYTY_EMU_ENABLED
