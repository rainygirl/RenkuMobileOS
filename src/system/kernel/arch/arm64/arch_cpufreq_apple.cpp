/*
 * RenkuMobileOS: CPU clock (performance state) control for the A11 (T8015)
 * clusters, as a built-in cpufreq module the scheduler drives.
 * Distributed under the terms of the MIT License.
 *
 * Each cluster has a performance controller (the device tree's
 * "apple,t8015-cluster-cpufreq" nodes). A state change, as Linux's
 * apple-soc-cpufreq does it: wait until the command register (0x20) is not
 * busy (bit 31), then the state into bits 4:0 and 15:12 and apply (bit 25),
 * with 64-bit accesses. The states are the device tree's opp-level values:
 * 1 to 6 on the efficiency cluster (300 MHz to 1.572 GHz), 1 to 7 on the
 * performance cluster (300 MHz to 2.304 GHz).
 *
 * On the phone states 1 to 3 change cleanly (up to 672 MHz and 852 MHz);
 * going to 4 stopped the machine, as something the higher states need is
 * not set up yet. So the scheduler gets states 1 to "max_state" (driver
 * settings apple_dvfs, 3 unless set). "enabled false" there, or dvfsctl
 * off, leaves the clocks as the boot loader set them.
 */


#include <cpu.h>
#include <stdlib.h>
#include <cpufreq.h>
#include <driver_settings.h>
#include <generic_syscall.h>
#include <kernel.h>
#include <KernelExport.h>
#include <smp.h>
#include <team.h>
#include <util/AutoLock.h>
#include <vm/vm.h>

#include <arch/arm64/arm_registers.h>


bool apple_aic_active();


#define APPLE_DVFS_MODULE_NAME	CPUFREQ_MODULES_PREFIX "/apple_dvfs/v1"
#define APPLE_DVFS_SYSCALLS		"apple_dvfs"

// generic syscall functions
enum {
	APPLE_DVFS_GET_STATUS	= 1,
	APPLE_DVFS_SET_ENABLED	= 2,
	APPLE_DVFS_DUMP			= 3,	// uint64[2][6]: kDumpOffsets per cluster
	APPLE_DVFS_SET_ONCE		= 4,	// apple_dvfs_set_once
	APPLE_DVFS_DUMP_TABLES	= 5,	// uint64[2][8][2]: kTable + state * 0x20
};

// bring-up: one state change by hand, in one of two ways
enum {
	APPLE_DVFS_MODE_IOS		= 0,	// AppleT8015PMGR's sequence (above)
	APPLE_DVFS_MODE_LINUX	= 1,	// state in bits 4:0 and 15:12, apply
};

struct apple_dvfs_set_once {
	uint32	cluster;
	uint32	state;
	uint32	mode;
	uint32	done;
	uint64	before[6];
	uint64	after[6];
};

// control, command, last change time, status, PLL status, PLL factor
static const uint32 kDumpOffsets[6] = { 0x00, 0x20, 0x38, 0x50, 0xc0, 0xc8 };

struct apple_dvfs_status {
	uint32	enabled;
	uint32	current[2];		// state the hardware reports, per cluster
	uint32	requested[2];
	uint32	maximum[2];
	uint32	changes;
	uint32	timeouts;
	uint64	command[2];
	uint64	control[2];
};


static const uint32 kControl = 0x00;
static const uint32 kControlChanging = 1u << 29;
static const uint32 kCommand = 0x20;
static const uint64 kCommandBusy = 1ULL << 31;
static const uint64 kCommandApply = 1ULL << 25;
static const uint64 kCommandState = 0xf;
static const uint64 kCommandCleared = 0xf0000;
static const uint32 kStatus = 0x50;
// per state settings, as iOS reads them (AppleT8015PMGR)
static const phys_addr_t kTable = 0x50000;

static const bigtime_t kMinimalInterval = 5000;

struct Cluster {
	const char*		name;
	phys_addr_t		physical;
	uint32			maxState;
	uint32			limit;
	volatile uint8*	table;
	volatile uint8*	registers;
	spinlock		lock;
	uint32			current;
	bigtime_t		lastChange;
};

static Cluster sClusters[2] = {
	{ "efficiency", 0x208e20000, 6 },
	{ "performance", 0x208ea0000, 7 },
};
static const uint32 kMinState = 1;

static uint32 sRequest[SMP_MAX_CPUS];
static int32 sLevel[SMP_MAX_CPUS];
static uint8 sCPUCluster[SMP_MAX_CPUS];
static bool sEnabled;
static bool sPowerSaving;
static uint32 sMode = APPLE_DVFS_MODE_LINUX;
static int32 sChanges;
static int32 sTimeouts;


static inline uint64
read_register(Cluster& cluster, uint32 offset)
{
	return *(volatile uint64*)(cluster.registers + offset);
}


static inline void
write_register(Cluster& cluster, uint32 offset, uint64 value)
{
	*(volatile uint64*)(cluster.registers + offset) = value;
}


//! Notes and returns the cluster of the current CPU.
static inline Cluster&
current_cluster(int32 cpu)
{
	// Aff1: 0 for the efficiency cores, 1 for the performance cores
	uint8 index = ((READ_SPECIALREG(MPIDR_EL1) >> 8) & 0xff) != 0 ? 1 : 0;
	sCPUCluster[cpu] = index;
	return sClusters[index];
}


static bool
wait_not_busy(Cluster& cluster)
{
	// as iOS: not busy twice in a row
	bigtime_t timeout = system_time() + 1000;
	int clear = 0;
	while (clear < 2) {
		if ((read_register(cluster, kCommand) & kCommandBusy) == 0)
			clear++;
		else
			clear = 0;
		if (system_time() > timeout) {
			atomic_add(&sTimeouts, 1);
			return false;
		}
	}
	return true;
}


//! Called with the cluster's lock held and interrupts off.
static void
set_state(Cluster& cluster, uint32 state)
{
	if (sMode == APPLE_DVFS_MODE_LINUX) {
		if (wait_not_busy(cluster)) {
			uint64 command = read_register(cluster, kCommand);
			command &= ~(0x1fULL | (0xfULL << 12));
			command |= state | ((uint64)state << 12) | kCommandApply;
			write_register(cluster, kCommand, command);
			cluster.current = state;
			cluster.lastChange = system_time();
			atomic_add(&sChanges, 1);
		}
		return;
	}

	uint64 control = read_register(cluster, kControl);
	write_register(cluster, kControl, control | kControlChanging);

	if (wait_not_busy(cluster)) {
		uint64 command = read_register(cluster, kCommand);
		command &= ~(kCommandState | kCommandCleared);
		command |= state | kCommandApply;
		write_register(cluster, kCommand, command);
		cluster.current = state;
		cluster.lastChange = system_time();
		atomic_add(&sChanges, 1);
	}

	control = read_register(cluster, kControl);
	write_register(cluster, kControl, control & ~(uint64)kControlChanging);
}


static void
update_cluster(Cluster& cluster)
{
	if (!sEnabled)
		return;

	// the cluster runs as fast as its busiest core asks
	uint32 wanted = kMinState;
	uint8 index = &cluster == &sClusters[0] ? 0 : 1;
	int32 cpuCount = smp_get_num_cpus();
	for (int32 i = 0; i < cpuCount; i++) {
		if (sCPUCluster[i] == index)
			wanted = max_c(wanted, sRequest[i]);
	}
	wanted = min_c(wanted, cluster.limit);
	if (sPowerSaving)
		wanted = min_c(wanted, (cluster.limit + kMinState) / 2);

	if (wanted == cluster.current
		|| system_time() - cluster.lastChange < kMinimalInterval)
		return;
	// the scheduler calls us with interrupts off, but scheduler_update_policy
	// (boot, mode change) does not
	cpu_status interrupts = disable_interrupts();
	if (try_acquire_spinlock(&cluster.lock)) {
		set_state(cluster, wanted);
		release_spinlock(&cluster.lock);
	}
	restore_interrupts(interrupts);
}


//! Maps a CPU's level (0 to kCPUPerformanceScaleMax) to a state.
static void
request_level(int32 cpu, Cluster& cluster, int32 level)
{
	level = max_c(0, min_c(level, kCPUPerformanceScaleMax));
	sLevel[cpu] = level;
	sRequest[cpu] = kMinState + ((cluster.limit - kMinState) * level
		+ kCPUPerformanceScaleMax / 2) / kCPUPerformanceScaleMax;
	update_cluster(cluster);
}


// The scheduler asks for small steps (at most about a third of the scale),
// so they add up in a fine grained level; a step per state would only ever
// go up.
static status_t
apple_dvfs_increase_performance(int delta)
{
	int32 cpu = smp_get_current_cpu();
	request_level(cpu, current_cluster(cpu), sLevel[cpu] + delta);
	return B_OK;
}


static status_t
apple_dvfs_decrease_performance(int delta)
{
	int32 cpu = smp_get_current_cpu();
	request_level(cpu, current_cluster(cpu), sLevel[cpu] - delta);
	return B_OK;
}


static void
apple_dvfs_set_scheduler_mode(scheduler_mode mode)
{
	sPowerSaving = mode == SCHEDULER_MODE_POWER_SAVING;
}


static uint32
hardware_state(Cluster& cluster)
{
	// current state in bits 7:4 of the status register
	return (read_register(cluster, kStatus) >> 4) & 0xf;
}


static status_t
apple_dvfs_syscall(const char* subsystem, uint32 function, void* buffer,
	size_t bufferSize)
{
	switch (function) {
		case APPLE_DVFS_GET_STATUS:
		{
			apple_dvfs_status status = {};
			status.enabled = sEnabled;
			for (int i = 0; i < 2; i++) {
				status.current[i] = hardware_state(sClusters[i]);
				status.requested[i] = sClusters[i].current;
				status.maximum[i] = sClusters[i].limit;
				status.command[i] = read_register(sClusters[i], kCommand);
				status.control[i] = read_register(sClusters[i], kControl);
			}
			status.changes = sChanges;
			status.timeouts = sTimeouts;
			if (bufferSize < sizeof(status) || !IS_USER_ADDRESS(buffer))
				return B_BAD_VALUE;
			return user_memcpy(buffer, &status, sizeof(status));
		}

		case APPLE_DVFS_DUMP:
		{
			uint64 values[2][6];
			for (int i = 0; i < 2; i++) {
				for (int j = 0; j < 6; j++)
					values[i][j] = read_register(sClusters[i], kDumpOffsets[j]);
			}
			if (bufferSize < sizeof(values) || !IS_USER_ADDRESS(buffer))
				return B_BAD_VALUE;
			return user_memcpy(buffer, values, sizeof(values));
		}

		case APPLE_DVFS_DUMP_TABLES:
		{
			uint64 values[2][8][2];
			for (int i = 0; i < 2; i++) {
				for (int j = 0; j < 8; j++) {
					const volatile uint64* entry = (const volatile uint64*)
						(sClusters[i].table + j * 0x20);
					values[i][j][0] = entry[0];
					values[i][j][1] = entry[1];
				}
			}
			if (bufferSize < sizeof(values) || !IS_USER_ADDRESS(buffer))
				return B_BAD_VALUE;
			return user_memcpy(buffer, values, sizeof(values));
		}

		case APPLE_DVFS_SET_ONCE:
		{
			if (team_geteuid(team_get_current_team_id()) != 0)
				return B_NOT_ALLOWED;
			apple_dvfs_set_once request;
			if (bufferSize < sizeof(request) || !IS_USER_ADDRESS(buffer)
				|| user_memcpy(&request, buffer, sizeof(request)) != B_OK)
				return B_BAD_VALUE;
			if (request.cluster > 1 || request.mode > 1)
				return B_BAD_VALUE;
			Cluster& cluster = sClusters[request.cluster];
			if (request.state < kMinState || request.state > cluster.maxState)
				return B_BAD_VALUE;
			sEnabled = false;
			sMode = request.mode;
			for (int j = 0; j < 6; j++)
				request.before[j] = read_register(cluster, kDumpOffsets[j]);
			cpu_status state = disable_interrupts();
			acquire_spinlock(&cluster.lock);
			int32 changes = sChanges;
			set_state(cluster, request.state);
			request.done = sChanges != changes;
			release_spinlock(&cluster.lock);
			restore_interrupts(state);
			snooze(10000);
			for (int j = 0; j < 6; j++)
				request.after[j] = read_register(cluster, kDumpOffsets[j]);
			return user_memcpy(buffer, &request, sizeof(request));
		}

		case APPLE_DVFS_SET_ENABLED:
		{
			if (team_geteuid(team_get_current_team_id()) != 0)
				return B_NOT_ALLOWED;
			uint32 enabled;
			if (bufferSize < sizeof(enabled) || !IS_USER_ADDRESS(buffer)
				|| user_memcpy(&enabled, buffer, sizeof(enabled)) != B_OK)
				return B_BAD_VALUE;
			sEnabled = enabled != 0;
			dprintf("apple-dvfs: state changes %s\n",
				sEnabled ? "on" : "off");
			return B_OK;
		}
	}
	return B_BAD_HANDLER;
}


static status_t
init_apple_dvfs()
{
	if (!apple_aic_active())
		return B_ERROR;

	for (int i = 0; i < 2; i++) {
		Cluster& cluster = sClusters[i];
		area_id area = vm_map_physical_memory(B_SYSTEM_TEAM, "apple-dvfs",
			(void**)&cluster.registers, B_ANY_KERNEL_ADDRESS, B_PAGE_SIZE,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, cluster.physical, false);
		if (area < 0)
			return area;
		area = vm_map_physical_memory(B_SYSTEM_TEAM, "apple-dvfs table",
			(void**)&cluster.table, B_ANY_KERNEL_ADDRESS, B_PAGE_SIZE,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
			cluster.physical + kTable, false);
		if (area < 0)
			return area;
		cluster.limit = min_c(3, cluster.maxState);
		B_INITIALIZE_SPINLOCK(&cluster.lock);
		cluster.current = hardware_state(cluster);
		cluster.lastChange = 0;
		dprintf("apple-dvfs: %s cluster at state %" B_PRIu32 " of %" B_PRIu32
			" (command %#" B_PRIx64 ", control %#" B_PRIx64 ")\n", cluster.name,
			cluster.current, cluster.maxState, read_register(cluster, kCommand),
			read_register(cluster, kControl));
	}

	for (int32 i = 0; i < SMP_MAX_CPUS; i++) {
		sRequest[i] = kMinState;
		sCPUCluster[i] = 0xff;
	}

	void* settings = load_driver_settings("apple_dvfs");
	if (settings != NULL) {
		sEnabled = get_driver_boolean_parameter(settings, "enabled", false,
			true);
		const char* limit = get_driver_parameter(settings, "max_state", NULL,
			NULL);
		if (limit != NULL) {
			for (int i = 0; i < 2; i++) {
				sClusters[i].limit = max_c(kMinState, min_c(
					(uint32)strtoul(limit, NULL, 0), sClusters[i].maxState));
			}
		}
		unload_driver_settings(settings);
	}
	dprintf("apple-dvfs: state changes %s, up to state %" B_PRIu32 "\n",
		sEnabled ? "on" : "off", sClusters[0].limit);

	register_generic_syscall(APPLE_DVFS_SYSCALLS, apple_dvfs_syscall, 1, 0);
	return B_OK;
}


static status_t
std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
			return init_apple_dvfs();
		case B_MODULE_UNINIT:
			unregister_generic_syscall(APPLE_DVFS_SYSCALLS, 1);
			return B_OK;
	}
	return B_ERROR;
}


cpufreq_module_info gAppleDVFSModule = {
	{
		APPLE_DVFS_MODULE_NAME,
		B_KEEP_LOADED,
		std_ops,
	},

	1.0f,

	apple_dvfs_set_scheduler_mode,
	apple_dvfs_increase_performance,
	apple_dvfs_decrease_performance,
};
