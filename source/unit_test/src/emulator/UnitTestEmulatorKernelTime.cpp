#include "Kyty/UnitTest.h"

#include "Emulator/Kernel/HostTime.h"
#include "Emulator/Kernel/TimePort.h"

#include <chrono>
#include <ctime>
#include <thread>

UT_BEGIN(EmulatorKernelTime);

namespace {

double TestTimeMs()
{
	return 12.5;
}

uint64_t TestCounter()
{
	return 0x1234u;
}

uint64_t TestFrequency()
{
	return 1000000u;
}

} // namespace

TEST(EmulatorKernelTime, ConvertsCivilEpochAndLeapDayWithoutGuestState)
{
	std::tm epoch {};
	epoch.tm_year = 70;
	epoch.tm_mon  = 0;
	epoch.tm_mday = 1;
	EXPECT_EQ(Kyty::Kernel::HostTime::CivilToUnixSeconds(epoch), 0);

	std::tm leap_day {};
	leap_day.tm_year = 120;
	leap_day.tm_mon  = 1;
	leap_day.tm_mday = 29;
	EXPECT_EQ(Kyty::Kernel::HostTime::CivilToUnixSeconds(leap_day), 1582934400);
}

TEST(EmulatorKernelTime, RejectsNullCalendarOutputs)
{
	EXPECT_FALSE(Kyty::Kernel::HostTime::LocaltimeFromUtc(0, nullptr));
	EXPECT_FALSE(Kyty::Kernel::HostTime::GmtimeFromUnixSeconds(0, nullptr));
}

TEST(EmulatorKernelTime, TimePortUsesInstalledProviderAndRestoresFallback)
{
	Kyty::Kernel::TimePort::Install({TestTimeMs, TestCounter, TestFrequency});

	EXPECT_DOUBLE_EQ(Kyty::Kernel::TimePort::GetTimeMs(), 12.5);
	EXPECT_EQ(Kyty::Kernel::TimePort::GetProcessTimeUs(), 12500u);
	EXPECT_EQ(Kyty::Kernel::TimePort::GetCounter(), 0x1234u);
	EXPECT_EQ(Kyty::Kernel::TimePort::GetFrequency(), 1000000u);

	Kyty::Kernel::TimePort::Install({});
	EXPECT_GT(Kyty::Kernel::TimePort::GetFrequency(), 0u);
}

// A held guest clock stands still until the last nested hold ends, then
// resumes from where it stopped: the held span never becomes guest time.
TEST(EmulatorKernelTime, HeldGuestClockStandsStillAndResumesWhereItStopped)
{
	namespace TimePort = Kyty::Kernel::TimePort;
	TimePort::Install({});
	const uint64_t held_before = TimePort::GetGuestClockHeldNs();
	const uint64_t slept_ticks = TimePort::GetFrequency() / 50u;
	uint64_t       frozen      = 0;
	uint64_t       frozen_process = 0;
	{
		const TimePort::GuestClockHold outer;
		frozen         = TimePort::GetGuestHostCounter();
		frozen_process = TimePort::GetCounter();
		{
			const TimePort::GuestClockHold inner;
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		EXPECT_EQ(TimePort::GetGuestHostCounter(), frozen);
		EXPECT_EQ(TimePort::GetCounter(), frozen_process);
	}
	const uint64_t resumed = TimePort::GetGuestHostCounter();
	EXPECT_GE(resumed, frozen);
	EXPECT_LT(resumed - frozen, slept_ticks);
	EXPECT_GE(TimePort::GetGuestClockHeldNs() - held_before, 20000000u);
}

UT_END();
