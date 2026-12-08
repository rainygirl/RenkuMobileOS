/*
 * dvfsctl: the A11 CPU clock control of RenkuMobileOS
 * (src/system/kernel/arch/arm64/arch_cpufreq_apple.cpp).
 *
 *   dvfsctl            status
 *   dvfsctl on | off   let the scheduler change the clocks, or stop it
 *   dvfsctl dump       the controllers' registers
 *   dvfsctl tables     the per state settings next to them
 *   dvfsctl set e|p STATE ios|linux
 *                      one change by hand (bring-up)
 *
 * Distributed under the terms of the MIT License.
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <syscalls.h>


struct apple_dvfs_status {
	uint32	enabled;
	uint32	current[2];
	uint32	requested[2];
	uint32	maximum[2];
	uint32	changes;
	uint32	timeouts;
	uint64	command[2];
	uint64	control[2];
};

struct apple_dvfs_set_once {
	uint32	cluster;
	uint32	state;
	uint32	mode;
	uint32	done;
	uint64	before[6];
	uint64	after[6];
};

static const char* kRegisterNames[6] = { "control", "command", "changed",
	"status", "pll", "factor" };


static void
print_registers(const char* label, const uint64* values)
{
	printf("%s", label);
	for (int j = 0; j < 6; j++) {
		printf(" %s=%#llx", kRegisterNames[j],
			(unsigned long long)values[j]);
	}
	printf("\n");
}

// MHz per state, from the device tree's operating points
static const int kMHz[2][8] = {
	{ 0, 300, 453, 672, 972, 1272, 1572, 0 },
	{ 0, 300, 453, 852, 1332, 1812, 2064, 2304 },
};


int
main(int argc, char** argv)
{
	if (argc == 2 && strcmp(argv[1], "dump") == 0) {
		uint64 values[2][6];
		status_t status = _kern_generic_syscall("apple_dvfs", 3, values,
			sizeof(values));
		if (status != B_OK) {
			fprintf(stderr, "dvfsctl: %s\n", strerror(status));
			return 1;
		}
		print_registers("efficiency: ", values[0]);
		print_registers("performance:", values[1]);
		return 0;
	}
	if (argc == 2 && strcmp(argv[1], "tables") == 0) {
		uint64 values[2][8][2];
		status_t status = _kern_generic_syscall("apple_dvfs", 5, values,
			sizeof(values));
		if (status != B_OK) {
			fprintf(stderr, "dvfsctl: %s\n", strerror(status));
			return 1;
		}
		for (int i = 0; i < 2; i++) {
			for (int j = 0; j < 8; j++) {
				printf("%c %d: %016llx %016llx\n", i == 0 ? 'e' : 'p', j,
					(unsigned long long)values[i][j][0],
					(unsigned long long)values[i][j][1]);
			}
		}
		return 0;
	}
	if (argc == 5 && strcmp(argv[1], "set") == 0) {
		apple_dvfs_set_once request = {};
		request.cluster = strcmp(argv[2], "p") == 0 ? 1 : 0;
		request.state = atoi(argv[3]);
		request.mode = strcmp(argv[4], "linux") == 0 ? 1 : 0;
		status_t status = _kern_generic_syscall("apple_dvfs", 4, &request,
			sizeof(request));
		if (status != B_OK) {
			fprintf(stderr, "dvfsctl: %s\n", strerror(status));
			return 1;
		}
		printf("change %s\n", request.done ? "made" : "not made (busy)");
		print_registers("before:", request.before);
		print_registers("after: ", request.after);
		return 0;
	}
	if (argc == 2 && (strcmp(argv[1], "on") == 0
			|| strcmp(argv[1], "off") == 0)) {
		uint32 enabled = strcmp(argv[1], "on") == 0;
		status_t status = _kern_generic_syscall("apple_dvfs", 2, &enabled,
			sizeof(enabled));
		if (status != B_OK) {
			fprintf(stderr, "dvfsctl: %s\n", strerror(status));
			return 1;
		}
	} else if (argc != 1) {
		fprintf(stderr, "usage: dvfsctl [on | off]\n");
		return 1;
	}

	apple_dvfs_status status;
	status_t result = _kern_generic_syscall("apple_dvfs", 1, &status,
		sizeof(status));
	if (result != B_OK) {
		fprintf(stderr, "dvfsctl: %s\n", strerror(result));
		return 1;
	}
	printf("clock changes: %s (%u made, %u timeouts)\n",
		status.enabled ? "on" : "off", status.changes, status.timeouts);
	const char* names[2] = { "efficiency", "performance" };
	for (int i = 0; i < 2; i++) {
		uint32 state = status.current[i] & 7;
		printf("%-11s state %u (%d MHz), up to %u, set %u; command %#llx, "
			"control %#llx\n", names[i], status.current[i], kMHz[i][state],
			status.maximum[i], status.requested[i],
			(unsigned long long)status.command[i],
			(unsigned long long)status.control[i]);
	}
	return 0;
}
