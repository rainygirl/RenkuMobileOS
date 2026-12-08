/*
 * RenkuMobileOS: Apple Interrupt Controller (AIC, version 1), as found in
 * the A11 (T8015, iPhone X) and later Apple SoCs up to the M1.
 * Distributed under the terms of the MIT License.
 */
#ifndef ARCH_ARM64_APPLE_AIC_H
#define ARCH_ARM64_APPLE_AIC_H


#include <SupportDefs.h>

#include "soc.h"


// AIC hardware interrupt n is Haiku vector kAppleAICVectorBase + n, like GIC
// SPIs. The vectors below are per CPU sources that the A11 delivers as FIQs
// rather than through the AIC (the architected timers, 27 being the virtual
// timer, which arch_timer.cpp uses).
static const int32 kAppleAICVectorBase = 32;


class AppleAICInterruptController : public InterruptController {
public:
								AppleAICInterruptController(
									phys_addr_t physicalBase, size_t size);

			status_t			InitCheck() const { return fInitStatus; }

			void				EnableInterrupt(int32 irq) override;
			void				DisableInterrupt(int32 irq) override;
			void				HandleInterrupt() override;
			void				SendMulticastIci(CPUSet& cpuSet) override;
			void				SendBroadcastIci() override;
			status_t			PerCpuInit() override;

	// called from the FIQ vector
	static	void				HandleFIQ();

private:
			volatile uint32&	_Reg(uint32 offset) const
									{ return *(volatile uint32*)
										(fBase + offset); }

			uint8*				fBase;
			uint32				fIrqCount;
			status_t			fInitStatus;
};


#endif	// ARCH_ARM64_APPLE_AIC_H
