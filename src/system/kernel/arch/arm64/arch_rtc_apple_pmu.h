/* RenkuMobileOS: Apple PMU real-time clock over SPMI */
#ifndef ARCH_RTC_APPLE_PMU_H
#define ARCH_RTC_APPLE_PMU_H

#include <SupportDefs.h>

bool apple_pmu_rtc_init();
uint64 apple_pmu_rtc_get();
void apple_pmu_rtc_set(uint64 seconds);

#endif
