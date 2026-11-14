/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef CMP_THERMAL_H
#define CMP_THERMAL_H
#include <stdbool.h>
#define CARD_COUNT 4
#define BANK_SIZE 16
#define CURVE_CAPACITY 16
#define BDF_SIZE 32
#define TEXT_CAPACITY 32768
#define DUTY_MINIMUM 20
#define QUIET_DUTY_PERCENT 30
#define DUTY_FULL 100
#define CORE_CEILING 85
#define HBM_CEILING 95
#define GPU_TEMPERATURE_MAXIMUM 125
#define RPM_MAXIMUM 50000
#define COMMAND_TIMEOUT_S 2
#define MILLISECONDS_PER_SECOND 1000
#define BUSY_MEMORY_MIB 1024
#define CLOCK_DEFAULT_MHZ 1695
#define LOG_ROTATE_BYTES (4 * 1024 * 1024)
#define LOG_GENERATIONS 5
#ifndef OWNERSHIP_PATH
#define OWNERSHIP_PATH "/run/cmp-thermal/clock.lock"
#endif
#ifndef FAN_LOCK_PATH
#define FAN_LOCK_PATH "/run/cmp-thermal/fan.lock"
#endif
#ifndef BOARD_NAME_PATH
#define BOARD_NAME_PATH "/sys/class/dmi/id/board_name"
#endif
#ifndef STATE_PATH
#define STATE_PATH "/run/cmp-thermal/state.json"
#endif
#ifndef INJECT_PATH
#define INJECT_PATH "/run/cmp-thermal/inject-transient"
#endif
#ifndef IPMI_TOOL_PATH
#define IPMI_TOOL_PATH "/usr/bin/ipmitool"
#endif
#ifndef GPU_TOOL_PATH
#define GPU_TOOL_PATH "/usr/bin/nvidia-smi"
#endif
/* A GPU job holds an exclusive flock on this file; build with -DGPU_LOCK_PATH=... to match the job runner. */
#ifndef GPU_LOCK_PATH
#define GPU_LOCK_PATH "/run/lock/gpu.lock"
#endif
/* The takeover latch. It lives on persistent storage (the unit's WorkingDirectory, created by install.sh) because the
 * state it guards, the BMC fan modes, survives a power cycle: a latch left by a failed stop makes the next start rescue
 * the bank to automatic before it may take over again. */
#ifndef ARMED_PATH
#define ARMED_PATH "/var/lib/cmp-thermal/armed"
#endif
struct curve_point {
	double temperature, duty;
};
struct config {
	double poll_s, stale_s, hysteresis_c, slew_percent_s, idle_s, busy_util,
		busy_mib;
	double core_limit, hbm_limit;
	double quiet_after_s, quiet_core_limit, quiet_hbm_limit;
	int clock_min, clock_max, dry_run, floor_percent;
	struct curve_point curve[CURVE_CAPACITY];
	int points;
	int fan_card[CARD_COUNT], rpm_floor[CARD_COUNT];
	char gate[512], log_path[512];
};
struct card_sample {
	double core, hbm, utilization, memory_mib;
	int clock;
	char pstate[16];
};
struct sample {
	struct card_sample cards[CARD_COUNT];
	int rpm[CARD_COUNT];
	double timestamp;
};
struct control_state {
	double temperature[CARD_COUNT], duty[CARD_COUNT],
		idle_since[CARD_COUNT];
	double all_idle_since, quiet_core[CARD_COUNT], quiet_hbm[CARD_COUNT];
	int clock_state[CARD_COUNT];
	bool initialized[CARD_COUNT], quiet;
};
extern const char *const cmp_bdfs[CARD_COUNT];
extern const int measured_rpm[CARD_COUNT];
void config_defaults(struct config *config);
int config_load(const char *path, struct config *config);
int sample_parse(char *text, struct sample *sample);
int sample_validate(const struct config *config, const struct sample *sample,
		    double now);
double curve_duty(const struct config *config, double temperature);
void control_step(const struct config *config, struct control_state *state,
		  const struct sample *sample, double elapsed, double now,
		  int duty[CARD_COUNT], int clock_action[CARD_COUNT]);
void bank_prepare(const int before[BANK_SIZE], int after[BANK_SIZE],
		  const int values[CARD_COUNT]);
#endif
