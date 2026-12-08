/*
 * RenkuMobileOS: Apple Interrupt Controller (AIC, version 1) driver.
 *
 * Register layout as documented by the Asahi Linux project
 * (drivers/irqchip/irq-apple-aic.c). Reading AIC_EVENT acknowledges the
 * event and masks the interrupt; it is unmasked again once handled.
 *
 * The A11 delivers the per CPU architected timers as FIQs, outside of the
 * AIC; HandleFIQ() dispatches them to the vectors below 32.
 *
 * Distributed under the terms of the MIT License.
 */


#include "arch_int_apple_aic.h"

#include <interrupts.h>
#include <smp.h>
#include <vm/vm.h>

#include <arch/arm64/arm_registers.h>


#define AIC_INFO			0x0004
#define AIC_INFO_NR_IRQ(x)	((x) & 0xffff)
#define AIC_WHOAMI			0x2000
#define AIC_EVENT			0x2004
#define AIC_IPI_SEND		0x2008
#define AIC_IPI_ACK			0x200c
#define AIC_IPI_MASK_SET	0x2024
#define AIC_IPI_MASK_CLR	0x2028
#define AIC_TARGET_CPU		0x3000
#define AIC_SW_CLR			0x4080
#define AIC_MASK_SET		0x4100
#define AIC_MASK_CLR		0x4180

#define AIC_EVENT_TYPE(x)	(((x) >> 16) & 0xff)
#define AIC_EVENT_NUM(x)	((x) & 0xffff)
#define AIC_EVENT_TYPE_IRQ	1
#define AIC_EVENT_TYPE_IPI	4
#define AIC_EVENT_IPI_OTHER	1
#define AIC_EVENT_IPI_SELF	2

// "fast IPIs" (A11 and later): sent and acknowledged through system
// registers, delivered as FIQ, as the AIC's own IPIs are not used there
#define IPI_RR_GLOBAL_EL1	"s3_5_c15_c0_1"	// target: Aff0 in 7:0, Aff1 in 23:16
#define IPI_SR_EL1			"s3_5_c15_c1_1"	// bit 0: one pending, write 1 to ack
#define IPI_SR_PENDING		1

#define AIC_IPI_OTHER		(1u << 0)

static const int32 kMaxFastIPICPUs = 8;
static const uint64 kNoMPIDR = ~0ULL;
static uint64 sCoreMPIDR[kMaxFastIPICPUs] = { kNoMPIDR, kNoMPIDR, kNoMPIDR,
	kNoMPIDR, kNoMPIDR, kNoMPIDR, kNoMPIDR, kNoMPIDR };
#define AIC_IPI_SELF		(1u << 31)

#define TIMER_ENABLE		(1 << 0)
#define TIMER_IMASK			(1 << 1)
#define TIMER_ISTATUS		(1 << 2)

// vectors of the per CPU sources (see arch_timer.cpp)
#define VIRTUAL_TIMER_VECTOR	27
#define PHYSICAL_TIMER_VECTOR	30


static AppleAICInterruptController* sAIC;


//! Whether this is an Apple SoC (for arch_cpufreq_apple.cpp).
bool
apple_aic_active()
{
	return sAIC != NULL;
}


AppleAICInterruptController::AppleAICInterruptController(
	phys_addr_t physicalBase, size_t size)
	:
	fBase(NULL),
	fIrqCount(0),
	fInitStatus(B_NO_INIT)
{
	if (size == 0)
		size = 0x8000;
	area_id area = vm_map_physical_memory(B_SYSTEM_TEAM, "intc-apple-aic",
		(void**)&fBase, B_ANY_KERNEL_ADDRESS, ROUNDUP(size, B_PAGE_SIZE),
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, physicalBase, false);
	if (area < 0) {
		panic("apple-aic: cannot map registers at %#" B_PRIxPHYSADDR,
			physicalBase);
		fInitStatus = area;
		return;
	}

	fIrqCount = AIC_INFO_NR_IRQ(_Reg(AIC_INFO));
	dprintf("apple-aic: %" B_PRIu32 " interrupts, registers at %#"
		B_PRIxPHYSADDR "\n", fIrqCount, physicalBase);

	// everything masked and routed to the boot CPU
	for (uint32 i = 0; i < fIrqCount; i += 32) {
		_Reg(AIC_SW_CLR + i / 8) = ~0u;
		_Reg(AIC_MASK_SET + i / 8) = ~0u;
	}
	for (uint32 i = 0; i < fIrqCount; i++)
		_Reg(AIC_TARGET_CPU + i * 4) = 1;

	reserve_io_interrupt_vectors(kAppleAICVectorBase + fIrqCount, 0,
		INTERRUPT_TYPE_IRQ);

	sAIC = this;
	fInitStatus = PerCpuInit();
}


status_t
AppleAICInterruptController::PerCpuInit()
{
	// the AIC's own IPIs stay masked: the cores signal each other with fast
	// IPIs (SendMulticastIci(), HandleFIQ()), as on the A11 Linux does too
	_Reg(AIC_IPI_MASK_SET) = AIC_IPI_OTHER | AIC_IPI_SELF;
	_Reg(AIC_IPI_ACK) = AIC_IPI_OTHER | AIC_IPI_SELF;
	asm volatile("msr " IPI_SR_EL1 ", %0; isb" : : "r" ((uint64)IPI_SR_PENDING));

	// the other per core FIQ sources off, as a core coming out of reset may
	// have them in any state: the physical timer (unused), the core's and
	// the cluster's performance counters (PMCR0 IMODE 10:8 and IACT 11,
	// UPMCR0 IMODE 18:16)
	WRITE_SPECIALREG(CNTP_CTL_EL0, TIMER_IMASK);
	uint64 pmcr0;
	asm volatile("mrs %0, s3_1_c15_c0_0" : "=r" (pmcr0));
	pmcr0 &= ~((7ULL << 8) | (1ULL << 11));
	asm volatile("msr s3_1_c15_c0_0, %0" : : "r" (pmcr0));
	uint64 upmcr0;
	asm volatile("mrs %0, s3_7_c15_c0_4" : "=r" (upmcr0));
	upmcr0 &= ~(7ULL << 16);
	asm volatile("msr s3_7_c15_c0_4, %0; isb" : : "r" (upmcr0));

	// WFI only stops the clock, as iOS's idle has it on the A11
	// (arm64_force_wfi_clock_gate: CYC_OVRD ok2pwrdn, bits 25:24, = 2
	// "force up"). Out of reset a core may power down in WFI and lose its
	// state; iBoot set this up for the boot core only. iOS's core start also
	// sets bit 31 (don't fetch the timebase from the P-block) on core
	// revisions 0x10 and later.
	uint64 midr = READ_SPECIALREG(MIDR_EL1);
	uint64 revision = ((midr >> 16) & 0xf0) | (midr & 0xf);
	uint64 cycOverride;
	asm volatile("mrs %0, s3_5_c15_c5_0" : "=r" (cycOverride));
	cycOverride = (cycOverride & ~(3ULL << 24)) | (2ULL << 24);
	if (revision >= 0x10)
		cycOverride = (cycOverride & ~(3ULL << 30)) | (1ULL << 31);
	asm volatile("msr s3_5_c15_c5_0, %0; isb" : : "r" (cycOverride));

	// where the others reach this core
	int32 cpu = smp_get_current_cpu();
	if (cpu >= 0 && cpu < kMaxFastIPICPUs)
		sCoreMPIDR[cpu] = READ_SPECIALREG(MPIDR_EL1) & 0xffffff;
	return B_OK;
}


void
AppleAICInterruptController::EnableInterrupt(int32 irq)
{
	if (irq < kAppleAICVectorBase)
		return;		// a per CPU FIQ source, always routed
	uint32 hw = irq - kAppleAICVectorBase;
	if (hw >= fIrqCount)
		return;
	_Reg(AIC_MASK_CLR + (hw / 32) * 4) = 1u << (hw % 32);
}


void
AppleAICInterruptController::DisableInterrupt(int32 irq)
{
	if (irq < kAppleAICVectorBase)
		return;
	uint32 hw = irq - kAppleAICVectorBase;
	if (hw >= fIrqCount)
		return;
	_Reg(AIC_MASK_SET + (hw / 32) * 4) = 1u << (hw % 32);
}


void
AppleAICInterruptController::HandleInterrupt()
{
	while (true) {
		uint32 event = _Reg(AIC_EVENT);
		if (event == 0)
			break;

		uint32 type = AIC_EVENT_TYPE(event);
		uint32 number = AIC_EVENT_NUM(event);

		if (type == AIC_EVENT_TYPE_IRQ && number < fIrqCount) {
			io_interrupt_handler(kAppleAICVectorBase + number,
				B_LEVEL_TRIGGERED);
			// reading the event masked it
			_Reg(AIC_MASK_CLR + (number / 32) * 4) = 1u << (number % 32);
		} else if (type == AIC_EVENT_TYPE_IPI) {
			uint32 bit = number == AIC_EVENT_IPI_SELF
				? AIC_IPI_SELF : AIC_IPI_OTHER;
			_Reg(AIC_IPI_ACK) = bit;
			smp_intercpu_interrupt_handler(smp_get_current_cpu());
			_Reg(AIC_IPI_MASK_CLR) = bit;
		} else {
			dprintf("apple-aic: unexpected event %#" B_PRIx32 "\n", event);
		}
	}
}


void
AppleAICInterruptController::SendMulticastIci(CPUSet& cpuSet)
{
	for (int32 cpu = 0; cpu < smp_get_num_cpus() && cpu < kMaxFastIPICPUs;
			cpu++) {
		if (!cpuSet.GetBit(cpu))
			continue;
		uint64 mpidr = sCoreMPIDR[cpu];
		if (mpidr == kNoMPIDR) {
			// not yet set up: the A11's layout (the device tree's order):
			// Aff0 is the core number 0 to 5, Aff1 0 (the P cores differ
			// in Aff2, which the IPI target does not take)
			mpidr = cpu;
		}
		uint64 target = (mpidr & 0xff) | (((mpidr >> 8) & 0xff) << 16);
		asm volatile("msr " IPI_RR_GLOBAL_EL1 ", %0; isb" : : "r" (target));
	}
}


void
AppleAICInterruptController::SendBroadcastIci()
{
	CPUSet cpuSet;
	cpuSet.SetAll();
	cpuSet.ClearBit(smp_get_current_cpu());
	SendMulticastIci(cpuSet);
}


/*static*/ void
AppleAICInterruptController::HandleFIQ()
{
	bool handled = false;

	uint64 ipiStatus;
	asm volatile("mrs %0, " IPI_SR_EL1 : "=r" (ipiStatus));
	if ((ipiStatus & IPI_SR_PENDING) != 0) {
		asm volatile("msr " IPI_SR_EL1 ", %0; isb"
			: : "r" ((uint64)IPI_SR_PENDING));
		smp_intercpu_interrupt_handler(smp_get_current_cpu());
		handled = true;
	}

	uint64 control = READ_SPECIALREG(CNTV_CTL_EL0);
	if ((control & (TIMER_ENABLE | TIMER_IMASK | TIMER_ISTATUS))
			== (TIMER_ENABLE | TIMER_ISTATUS)) {
		io_interrupt_handler(VIRTUAL_TIMER_VECTOR, B_LEVEL_TRIGGERED);
		handled = true;
	}

	control = READ_SPECIALREG(CNTP_CTL_EL0);
	if ((control & (TIMER_ENABLE | TIMER_IMASK | TIMER_ISTATUS))
			== (TIMER_ENABLE | TIMER_ISTATUS)) {
		// nobody uses it; keep it from firing again
		WRITE_SPECIALREG(CNTP_CTL_EL0, TIMER_IMASK);
		handled = true;
	}

	if (!handled) {
		static int32 sReported;
		if (atomic_add(&sReported, 1) < 5) {
			uint64 pmcr0;
			asm volatile("mrs %0, s3_1_c15_c0_0" : "=r" (pmcr0));
			dprintf("apple-aic: cpu %" B_PRId32 " FIQ from an unknown source"
				" (PMCR0 %#" B_PRIx64 ")\n", smp_get_current_cpu(), pmcr0);
		}
	}
}
