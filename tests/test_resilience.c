/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
static char armed_path[512], state_path[512], inject_path[512], board_path[512];
static char fan_lock_path[512], clock_lock_path[512], fixture_directory[512];
static void fixture_iteration(void);
#define ARMED_PATH armed_path
#define STATE_PATH state_path
#define INJECT_PATH inject_path
#define BOARD_NAME_PATH board_path
#define FAN_LOCK_PATH fan_lock_path
#define OWNERSHIP_PATH clock_lock_path
#define THERMAL_TEST
#define THERMAL_MAIN_TEST
#define main thermal_program_main
#include "../src/daemon.c"
#undef main
#define CHECK(condition)                                           \
	do {                                                       \
		if (!(condition)) {                                \
			fprintf(stderr, "line %d: %s\n", __LINE__, \
				#condition);                       \
			exit(1);                                   \
		}                                                  \
	} while (0)
static int modes[BANK_SIZE], duties[BANK_SIZE], ipmi_calls, auto_writes,
	clock_calls, pin_fail, all_clock_fail;
static int ipmi_fault, gpu_fault, random_fail, mismatch, fail_once;
static unsigned random_state;
static bool partial, idle_fixture, quiet_tach_fixture;
static int forced_tach_rpm;
enum {
	LEGACY_QUIET_RPM = 1600,
	SAFE_QUIET_RPM = 2000,
	NORMAL_FIXTURE_RPM = 3000,
	SAFE_QUIET_DUTY = 30,
	QUIET_WAIT_S = 301
};
static void file_write(const char *path, const char *text)
{
	FILE *stream = fopen(path, "w");
	CHECK(stream != NULL);
	CHECK(fputs(text, stream) >= 0);
	CHECK(fclose(stream) == 0);
}
static void setup(const char *directory)
{
	snprintf(fixture_directory, sizeof(fixture_directory), "%s", directory);
	snprintf(armed_path, sizeof(armed_path), "%s/armed", directory);
	snprintf(state_path, sizeof(state_path), "%s/state.json", directory);
	snprintf(inject_path, sizeof(inject_path), "%s/inject-transient",
		 directory);
	snprintf(board_path, sizeof(board_path), "%s/board", directory);
	snprintf(fan_lock_path, sizeof(fan_lock_path), "%s/fan.lock",
		 directory);
	snprintf(clock_lock_path, sizeof(clock_lock_path), "%s/clock.lock",
		 directory);
	file_write(board_path, "TURIND8X-2T/500W\n");
	char config_path[1024], mapping_path[1024], gate_path[1024],
		log_path[1024];
	snprintf(config_path, sizeof(config_path), "%s/thermal.conf",
		 directory);
	snprintf(mapping_path, sizeof(mapping_path), "%s/mapping.conf",
		 directory);
	snprintf(gate_path, sizeof(gate_path), "%s/FINAL.md", directory);
	snprintf(log_path, sizeof(log_path), "%s/poll.jsonl", directory);
	file_write(gate_path, "CPU-only fixture\n");
	FILE *source = fopen("config/thermal.conf", "r"),
	     *target = fopen(config_path, "w");
	CHECK(source != NULL && target != NULL);
	char line[1024];
	while (fgets(line, sizeof(line), source)) {
		if (strncmp(line, "dry_run ", 8) && strncmp(line, "gate ", 5) &&
		    strncmp(line, "log ", 4))
			fputs(line, target);
	}
	fprintf(target, "dry_run 0\ngate %s\nlog %s\n", gate_path, log_path);
	CHECK(fclose(source) == 0);
	CHECK(fclose(target) == 0);
	file_write(
		mapping_path,
		"FAN3 0000:41:00.0 1 2 1 moderate\nFAN4 0000:c1:00.0 4 4 3 moderate\n"
		"FAN5 0000:82:00.0 3 3 2 moderate\nFAN6 0000:01:00.0 0 1 0 moderate\n");
}
static void reset_mock(void)
{
	for (int slot = 0; slot < BANK_SIZE; slot++) {
		modes[slot] = 0;
		duties[slot] = 30 + slot;
	}
	ipmi_calls = 0;
	auto_writes = 0;
	clock_calls = 0;
	pin_fail = 0;
	all_clock_fail = 0;
	ipmi_fault = 0;
	gpu_fault = 0;
	random_fail = 0;
	mismatch = 0;
	fail_once = 0;
	random_state = 1234567;
	partial = false;
	idle_fixture = false;
	quiet_tach_fixture = false;
	forced_tach_rpm = 0;
	bmc_qualified = true;
	writes_enabled = true;
	ipmi_retries = false;
	stop_requested = 0;
	urgent_rescue = false;
	operation_deadline = 0;
	retry_count = 0;
	reset_guard_blocked = false;
	unlink(armed_path);
}
static int command(char *const args[], char *output, size_t capacity)
{
	output[0] = 0;
	if (!io_available())
		return -1;
	if (!strcmp(args[0], GPU_TOOL_PATH)) {
		if (!strcmp(args[1], "-i")) {
			bool cmp = false;
			for (int card = 0; card < CARD_COUNT; card++)
				cmp = cmp || !strcmp(args[2], cmp_bdfs[card]);
			CHECK(cmp);
			clock_calls++;
			if (all_clock_fail ||
			    (pin_fail && !strcmp(args[3], "-lgc")))
				return -1;
			return 0;
		}
		if (gpu_fault == 4)
			return -1; /* query timeout */
		size_t used = 0;
		for (int card = 0; card < CARD_COUNT; card++) {
			if (gpu_fault == 2 && card == 3)
				continue;
			used += (size_t)snprintf(
				output + used, capacity - used,
				"%s, NVIDIA CMP 170HX, 0x20C210DE, %s, %s, 0, %d, 1485, P0\n",
				cmp_bdfs[card], gpu_fault == 3 ? "999" : "40",
				gpu_fault == 1 ? "N/A" : "50",
				idle_fixture ? 0 : 2048);
		}
		return 0;
	}
	CHECK(!strcmp(args[0], IPMI_TOOL_PATH));
	ipmi_calls++;
	if (ipmi_fault)
		return -1;
	random_state = random_state * 1664525u + 1013904223u;
	if (random_fail && random_state % 100 < 30)
		return -1;
	if (!strcmp(args[3], "mc")) {
		snprintf(
			output, capacity,
			"Firmware Revision : 2.03\nManufacturer ID : 49622\nProduct ID : 8295 (0x2067)\n");
		return 0;
	}
	if (!strcmp(args[3], "sensor")) {
		int first_rpm = forced_tach_rpm ? forced_tach_rpm :
				quiet_tach_fixture && duties[FIRST_CMP_SLOT] ==
							      DUTY_MINIMUM ?
						  LEGACY_QUIET_RPM :
				quiet_tach_fixture && duties[FIRST_CMP_SLOT] ==
							      SAFE_QUIET_DUTY ?
						  SAFE_QUIET_RPM :
						  NORMAL_FIXTURE_RPM;
		snprintf(output, capacity,
			 "FAN3 | %d\nFAN4 | 3000\nFAN5 | 3000\nFAN6 | 3000\n",
			 first_rpm);
		return 0;
	}
	int operation = (int)strtol(args[6], NULL, 16);
	if (operation == WRITE_DUTIES && fail_once) {
		fail_once = 0;
		return -1;
	}
	if (operation == WRITE_MODES || operation == WRITE_DUTIES) {
		int *values = operation == WRITE_MODES ? modes : duties;
		for (int slot = 0; slot < BANK_SIZE; slot++) {
			if (partial && slot >= 4 && slot <= 5)
				continue;
			values[slot] = (int)strtol(args[slot + 7], NULL, 16);
		}
		if (operation == WRITE_MODES && modes[2] == 0)
			auto_writes++;
		return 0;
	}
	int *values = operation == READ_MODES ? modes : duties;
	size_t used = 0;
	for (int slot = 0; slot < BANK_SIZE; slot++) {
		int value = values[slot];
		if (mismatch && operation == READ_DUTIES && slot == 2)
			value = value == 100 ? 99 : value + 1;
		used += (size_t)snprintf(output + used, capacity - used,
					 " %02x", value);
	}
	return 0;
}
static struct runtime fresh(void)
{
	reset_mock();
	struct runtime runtime = { .mode = MODE_STARTING,
				   .log_ok = true,
				   .state_ok = true };
	config_defaults(&runtime.config);
	char config[1024], mapping[1024];
	snprintf(config, sizeof(config), "%s/thermal.conf", fixture_directory);
	snprintf(mapping, sizeof(mapping), "%s/mapping.conf",
		 fixture_directory);
	CHECK(config_refresh(&runtime, config, mapping));
	for (int poll = 0; poll < HEALTHY_PROBES; poll++)
		runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_MANUAL);
	CHECK(runtime.verified);
	CHECK(access(armed_path, F_OK) == 0);
	return runtime;
}
static void fixture_iteration(void)
{
	char hook[1024];
	snprintf(hook, sizeof(hook), "%s/hang-main", fixture_directory);
	if (!unlink(hook))
		for (;;)
			pause_ms(1000);
}
static void signal_test(void)
{
	/* Run the actual product main loop against mocked tools and private paths. */
	reset_mock();
	char socket_path[1024], config_path[1024], mapping_path[1024];
	snprintf(socket_path, sizeof(socket_path), "%s/notify",
		 fixture_directory);
	snprintf(config_path, sizeof(config_path), "%s/thermal.conf",
		 fixture_directory);
	snprintf(mapping_path, sizeof(mapping_path), "%s/mapping.conf",
		 fixture_directory);
	int receiver = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	CHECK(receiver >= 0);
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	CHECK(strlen(socket_path) < sizeof(address.sun_path));
	strcpy(address.sun_path, socket_path);
	CHECK(bind(receiver, (struct sockaddr *)&address, sizeof(address)) ==
	      0);
	pid_t child = fork();
	CHECK(child >= 0);
	if (!child) {
		setenv("NOTIFY_SOCKET", socket_path, 1);
		setenv("WATCHDOG_USEC", "6000000", 1);
		char *args[] = { "cmp-thermal", config_path, mapping_path,
				 "--apply", NULL };
		_exit(thermal_program_main(4, args));
	}
	bool manual = false;
	double deadline = monotonic_s() + 12;
	while (monotonic_s() < deadline) {
		char text[TEXT_CAPACITY];
		if (!read_file(state_path, text, sizeof(text)) &&
		    strstr(text, "\"mode\":\"manual\"")) {
			manual = true;
			break;
		}
		pause_ms(50);
	}
	CHECK(manual);
	char saved_config[TEXT_CAPACITY];
	CHECK(read_file(config_path, saved_config, sizeof(saved_config)) == 0);
	file_write(config_path, "unknown_setting invalid\n");
	bool automatic = false;
	deadline = monotonic_s() + 8;
	while (monotonic_s() < deadline) {
		char text[TEXT_CAPACITY];
		if (!read_file(state_path, text, sizeof(text)) &&
		    strstr(text, "\"mode\":\"degraded-automatic\"")) {
			automatic = true;
			break;
		}
		pause_ms(50);
	}
	CHECK(automatic && kill(child, 0) == 0);
	file_write(config_path, saved_config);
	manual = false;
	deadline = monotonic_s() + 10;
	while (monotonic_s() < deadline) {
		char text[TEXT_CAPACITY];
		if (!read_file(state_path, text, sizeof(text)) &&
		    strstr(text, "\"mode\":\"manual\"")) {
			manual = true;
			break;
		}
		pause_ms(50);
	}
	CHECK(manual && kill(child, 0) == 0);
	puts("PASS actual main configuration repair: invalid => verified automatic => recovered, same PID");
	FILE *invalid_poll = fopen(config_path, "a");
	CHECK(invalid_poll != NULL);
	CHECK(fputs("poll_s 10\n", invalid_poll) >= 0);
	CHECK(fclose(invalid_poll) == 0);
	double incompatible_start = monotonic_s();
	while (monotonic_s() - incompatible_start < 8) {
		char note[256];
		recv(receiver, note, sizeof(note), MSG_DONTWAIT);
		pause_ms(50);
	}
	char latest[TEXT_CAPACITY];
	CHECK(read_file(state_path, latest, sizeof(latest)) == 0);
	CHECK(strstr(latest, "\"mode\":\"degraded-automatic\"") != NULL);
	CHECK(kill(child, 0) == 0);
	file_write(config_path, saved_config);
	manual = false;
	deadline = monotonic_s() + 10;
	while (monotonic_s() < deadline) {
		char note[256];
		recv(receiver, note, sizeof(note), MSG_DONTWAIT);
		if (!read_file(state_path, latest, sizeof(latest)) &&
		    strstr(latest, "\"mode\":\"manual\"")) {
			manual = true;
			break;
		}
		pause_ms(50);
	}
	CHECK(manual && kill(child, 0) == 0);
	puts("PASS actual main watchdog-incompatible poll: rejected before commit, no exit, repaired without restart");
	CHECK(kill(child, SIGTERM) == 0);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	char text[TEXT_CAPACITY];
	CHECK(read_file(state_path, text, sizeof(text)) == 0);
	CHECK(strstr(text, "\"mode\":\"degraded-automatic\"") != NULL);
	CHECK(strstr(text, "\"fan_verified\":true") != NULL);
	CHECK(access(armed_path, F_OK) != 0);
	close(receiver);
	unlink(socket_path);
	puts("PASS actual main SIGTERM: verified automatic, exit0, private mocked hardware");
}
int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "--rescue-fixture")) {
		setup(argv[2]);
		bool owned = access(armed_path, F_OK) == 0;
		reset_mock();
		if (owned) {
			file_write(armed_path, "");
			CHECK(chmod(armed_path, 0600) == 0);
			for (int fan = 0; fan < CARD_COUNT; fan++)
				modes[fan + 2] = 2;
		}
		char *args[] = { "cmp-thermal", "--rescue", "3", NULL };
		int result = thermal_program_main(3, args);
		char receipt[1024];
		snprintf(receipt, sizeof(receipt), "%s/rescued", argv[2]);
		if (!result)
			file_write(receipt, "automatic verified\n");
		return result;
	}
	if (argc == 3 && !strcmp(argv[1], "--fixture")) {
		setup(argv[2]);
		reset_mock();
		char config[1024], mapping[1024];
		snprintf(config, sizeof(config), "%s/thermal.conf", argv[2]);
		snprintf(mapping, sizeof(mapping), "%s/mapping.conf", argv[2]);
		char *args[] = { "cmp-thermal", config, mapping, "--apply",
				 NULL };
		return thermal_program_main(4, args);
	}
	const char *base = getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp";
	char directory[256];
	snprintf(directory, sizeof(directory),
		 "%s/cmp-thermal-resilience-XXXXXX", base);
	CHECK(mkdtemp(directory) != NULL);
	setup(directory);
	struct runtime runtime = fresh();
	idle_fixture = true;
	quiet_tach_fixture = true;
	runtime.control.all_idle_since = monotonic_s() - QUIET_WAIT_S;
	runtime_step(&runtime, true, false, false);
	CHECK(runtime.control.quiet && runtime.duty[0] == SAFE_QUIET_DUTY);
	for (int poll = 0; poll < HEALTHY_PROBES; poll++) {
		runtime_step(&runtime, true, false, false);
		CHECK(runtime.mode == MODE_MANUAL && runtime.control.quiet &&
		      runtime.failures == 0);
		CHECK(runtime.duty[0] == SAFE_QUIET_DUTY);
	}
	forced_tach_rpm = LEGACY_QUIET_RPM;
	runtime_step(&runtime, true, false, false);
	CHECK(runtime.mode == MODE_UNVERIFIED && !runtime.control.quiet);
	for (int fan = 0; fan < CARD_COUNT; fan++)
		CHECK(runtime.duty[fan] == DUTY_FULL);
	puts("PASS quiet RPM regression: calibrated 30% remains quiet; genuine below-floor tach still takes all fans to 100%");
	runtime = fresh();
	int rescues = auto_writes;
	fail_once = 1;
	runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_MANUAL && runtime.failures == 0 &&
	      auto_writes == rescues);
	puts("PASS single transient IPMI failure: retried, no rescue");
	random_fail = 1;
	for (int poll = 0; poll < 500; poll++)
		runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_MANUAL && auto_writes == rescues);
	printf("PASS intermittent 30%% of IPMI calls: 500 cycles, %u retries, no rescue\n",
	       retry_count);
	random_fail = 0;
	ipmi_fault = 1;
	for (int poll = 0; poll < FAILURE_CYCLES - 1; poll++) {
		runtime_step(&runtime, true, true, false);
		CHECK(runtime.mode == MODE_UNVERIFIED);
		CHECK(auto_writes == rescues);
	}
	runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_RESCUE);
	CHECK(!runtime.verified);
	CHECK(access(armed_path, F_OK) == 0);
	CHECK(state_write(&runtime) == 0);
	ipmi_fault = 0;
	runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_AUTO && runtime.verified);
	for (int poll = 0; poll < HEALTHY_PROBES; poll++)
		runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_MANUAL && runtime.verified);
	puts("PASS persistent outage: unverified => rescue => verified automatic => healthy streak => manual, no exit");
	runtime = fresh();
	duties[4] = 40;
	duties[5] = 40;
	partial = true;
	for (int poll = 0; poll < FAILURE_CYCLES; poll++)
		runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_RESCUE || runtime.mode == MODE_AUTO);
	partial = false;
	for (int poll = 0; poll < HEALTHY_PROBES + 2; poll++)
		runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_MANUAL);
	puts("PASS partial zone application/readback mismatch: no false verification, automatic recovery");
	runtime = fresh();
	mismatch = 1;
	for (int poll = 0; poll < FAILURE_CYCLES; poll++)
		runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_AUTO || runtime.mode == MODE_RESCUE);
	mismatch = 0;
	puts("PASS inconsistent readback: persistence threshold and rescue");
	for (int fault = 1; fault <= 4; fault++) {
		runtime = fresh();
		gpu_fault = fault;
		runtime_step(&runtime, true, true, false);
		CHECK(runtime.mode == MODE_HOT);
		CHECK(!runtime.control.quiet);
		for (int fan = 0; fan < CARD_COUNT; fan++)
			CHECK(duties[fan + 2] == 100);
		gpu_fault = 0;
		for (int poll = 0; poll < HEALTHY_PROBES; poll++)
			runtime_step(&runtime, true, true, false);
		CHECK(runtime.mode == MODE_MANUAL);
	}
	puts("PASS N/A, missing, implausible GPU data and query timeout: verified high duty, recover without restart");
	runtime = fresh();
	pin_fail = 1;
	for (int card = 0; card < CARD_COUNT; card++)
		runtime.control.clock_state[card] = 0;
	runtime_step(&runtime, true, true, false);
	for (int card = 0; card < CARD_COUNT; card++)
		CHECK(runtime.control.clock_state[card] == -1);
	CHECK(runtime.mode == MODE_MANUAL);
	pin_fail = 0;
	all_clock_fail = 1;
	for (int card = 0; card < CARD_COUNT; card++) {
		runtime.control.clock_state[card] = 0;
		runtime.clock_retry[card] = 0;
	}
	runtime_step(&runtime, true, true, false);
	for (int card = 0; card < CARD_COUNT; card++)
		CHECK(runtime.control.clock_state[card] == -2);
	all_clock_fail = 0;
	runtime_step(&runtime, true, true, false);
	for (int card = 0; card < CARD_COUNT; card++)
		CHECK(runtime.control.clock_state[card] == -1);
	puts("PASS clock failures: reset/stock confirmed or explicitly unverified; thermal loop stays alive");
	runtime = fresh();
	runtime_step(&runtime, false, true, false);
	CHECK(runtime.mode == MODE_AUTO);
	CHECK(access(armed_path, F_OK) != 0);
	CHECK(!runtime.control.quiet);
	for (int poll = 0; poll < HEALTHY_PROBES; poll++)
		runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_MANUAL);
	char bad[1024];
	snprintf(bad, sizeof(bad), "%s/bad.conf", directory);
	file_write(bad, "floor_percent 0\n");
	CHECK(!config_refresh(&runtime, bad, bad));
	unlink(bad);
	puts("PASS invalid configuration: automatic, no guessed curve; healthy config recovers");
	runtime = fresh();
	for (int card = 0; card < CARD_COUNT; card++)
		runtime.control.clock_state[card] = 0;
	int before = clock_calls;
	runtime_step(&runtime, true, false, true);
	CHECK(clock_calls == before);
	CHECK(!runtime.quiet_eligible);
	puts("PASS clock ownership conflict: no clock setter, guarded job inhibits quiet/reset");
	runtime = fresh();
	pin_fail = 1;
	for (int card = 0; card < CARD_COUNT; card++)
		runtime.control.clock_state[card] = 0;
	runtime_step(&runtime, true, true, true);
	for (int card = 0; card < CARD_COUNT; card++)
		CHECK(runtime.control.clock_state[card] == -2);
	before = clock_calls;
	pin_fail = 0;
	runtime_step(&runtime, true, true, true);
	CHECK(clock_calls == before);
	reset_guard_blocked = true;
	runtime_step(&runtime, true, true, false);
	CHECK(clock_calls == before);
	char config_path[1024], map_path[1024];
	snprintf(config_path, sizeof(config_path), "%s/thermal.conf",
		 directory);
	snprintf(map_path, sizeof(map_path), "%s/mapping.conf", directory);
	runtime.config_hash = 0;
	CHECK(config_refresh(&runtime, config_path, map_path));
	for (int card = 0; card < CARD_COUNT; card++)
		CHECK(runtime.control.clock_state[card] == -2);
	reset_guard_blocked = false;
	runtime_step(&runtime, true, true, false);
	for (int card = 0; card < CARD_COUNT; card++)
		CHECK(runtime.control.clock_state[card] == -1);
	puts("PASS pending stock reset survives config reload; active or newly acquired job lock prevents reset");
	runtime = fresh();
	file_write(inject_path, "");
	CHECK(chmod(inject_path, 0600) == 0);
	rescues = auto_writes;
	runtime_step(&runtime, true, true, false);
	CHECK(access(inject_path, F_OK) != 0);
	CHECK(runtime.mode == MODE_MANUAL && auto_writes == rescues);
	puts("PASS root-only one-shot transient hook: consumed, control held, no rescue");
	runtime = fresh();
	char healthy_log[512];
	snprintf(healthy_log, sizeof(healthy_log), "%s",
		 runtime.config.log_path);
	snprintf(runtime.config.log_path, sizeof(runtime.config.log_path),
		 "%s/nonexistent/poll.jsonl", directory);
	runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_AUTO && !runtime.log_ok);
	rescues = auto_writes;
	for (int poll = 0; poll < 5; poll++)
		runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_AUTO && auto_writes == rescues);
	snprintf(runtime.config.log_path, sizeof(runtime.config.log_path), "%s",
		 healthy_log);
	for (int poll = 0; poll < HEALTHY_PROBES + 1; poll++)
		runtime_step(&runtime, true, true, false);
	CHECK(runtime.mode == MODE_MANUAL);
	puts("PASS log outage: automatic remains steady, no repeated rescue writes; healthy output recovers manual");
	urgent_rescue = true;
	CHECK(rescue_owned_fans() == 0);
	urgent_rescue = false;
	/* A power cycle after a failed stop: the persistent latch and the BMC's manual bank both survive it. */
	reset_mock();
	file_write(armed_path, "");
	CHECK(chmod(armed_path, 0600) == 0);
	for (int fan = 0; fan < CARD_COUNT; fan++)
		modes[fan + 2] = 2;
	struct runtime boot = { .mode = MODE_STARTING,
				.log_ok = true,
				.state_ok = true };
	config_defaults(&boot.config);
	char boot_config[1024], boot_mapping[1024];
	snprintf(boot_config, sizeof(boot_config), "%s/thermal.conf",
		 fixture_directory);
	snprintf(boot_mapping, sizeof(boot_mapping), "%s/mapping.conf",
		 fixture_directory);
	CHECK(config_refresh(&boot, boot_config, boot_mapping));
	struct stat boot_marker;
	boot.owned = !lstat(armed_path, &boot_marker);
	CHECK(boot.owned);
	runtime_step(&boot, true, true, false);
	CHECK(boot.mode == MODE_AUTO && boot.verified && !boot.owned);
	CHECK(access(armed_path, F_OK) != 0);
	for (int fan = 0; fan < CARD_COUNT; fan++)
		CHECK(modes[fan + 2] == 0);
	for (int poll = 0; poll < HEALTHY_PROBES && boot.mode != MODE_MANUAL;
	     poll++)
		runtime_step(&boot, true, true, false);
	CHECK(boot.mode == MODE_MANUAL && boot.verified && boot.owned);
	CHECK(access(armed_path, F_OK) == 0);
	puts("PASS boot latch: latch and manual bank left by a failed stop => rescue to verified automatic => latch cleared => healthy streak => manual");
	signal_test();
	/* All fixtures are private; retain their receipt path for audit instead of deleting unrelated state. */
	printf("CPU fixture directory: %s\n", directory);
	return 0;
}
