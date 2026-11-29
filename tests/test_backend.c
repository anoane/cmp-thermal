/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
static char test_armed_path[512];
#define ARMED_PATH test_armed_path
#define THERMAL_TEST
#include "../src/daemon.c"
#define CHECK(condition)                                           \
	do {                                                       \
		if (!(condition)) {                                \
			fprintf(stderr, "line %d: %s\n", __LINE__, \
				#condition);                       \
			exit(1);                                   \
		}                                                  \
	} while (0)
static int fake_modes[BANK_SIZE], fake_duties[BANK_SIZE], commands, fail_at,
	fail_all, clock_commands;
static char inventory[TEXT_CAPACITY];
static void reset_fake(void)
{
	commands = 0;
	fail_at = -1;
	fail_all = 0;
	clock_commands = 0;
	writes_enabled = true;
	bmc_qualified = true;
	for (int slot = 0; slot < BANK_SIZE; slot++) {
		fake_modes[slot] = 0;
		fake_duties[slot] = 30 + slot;
	}
}
static int command(char *const arguments[], char *output, size_t capacity)
{
	output[0] = 0;
	int sequence = commands++;
	if (fail_all || sequence == fail_at)
		return -1;
	if (!strcmp(arguments[0], "/usr/bin/nvidia-smi")) {
		if (!strcmp(arguments[1], "-i")) {
			bool cmp = false;
			for (int card = 0; card < CARD_COUNT; card++)
				cmp = cmp ||
				      !strcmp(arguments[2], cmp_bdfs[card]);
			CHECK(cmp);
			CHECK(!strcmp(arguments[3], "-lgc") ||
			      !strcmp(arguments[3], "-rgc"));
			clock_commands++;
		} else
			snprintf(output, capacity, "%s", inventory);
		return 0;
	}
	CHECK(!strcmp(arguments[0], "/usr/bin/ipmitool"));
	if (!strcmp(arguments[3], "sensor")) {
		snprintf(
			output, capacity,
			"FAN3 | 3000\nFAN4 | 3000\nFAN5 | 3000\nFAN6 | 3000\n");
		return 0;
	}
	CHECK(!strcmp(arguments[3], "raw"));
	int operation = (int)strtol(arguments[6], NULL, 16);
	if (operation == WRITE_MODES || operation == WRITE_DUTIES) {
		int *bank = operation == WRITE_MODES ? fake_modes : fake_duties;
		for (int slot = 0; slot < BANK_SIZE; slot++)
			bank[slot] = (int)strtol(arguments[slot + 7], NULL, 16);
	} else {
		CHECK(operation == READ_MODES || operation == READ_DUTIES);
		int *bank = operation == READ_MODES ? fake_modes : fake_duties;
		size_t used = 0;
		for (int slot = 0; slot < BANK_SIZE; slot++)
			used += (size_t)snprintf(output + used, capacity - used,
						 " %02x", bank[slot]);
	}
	return 0;
}
int main(void)
{
	const char *base = getenv("TMPDIR");
	if (!base || !*base)
		base = "/tmp";
	char directory[256];
	snprintf(directory, sizeof(directory), "%s/cmp-thermal-unit-XXXXXX",
		 base);
	CHECK(mkdtemp(directory) != NULL);
	snprintf(test_armed_path, sizeof(test_armed_path), "%s/armed",
		 directory);
	int duty[CARD_COUNT] = { 40, 50, 60, 70 };
	reset_fake();
	CHECK(bank_apply(duty, false) == 0);
	for (int slot = 0; slot < BANK_SIZE; slot++) {
		CHECK(fake_modes[slot] == (slot >= 2 && slot <= 5 ? 2 : 0));
		CHECK(fake_duties[slot] ==
		      (slot >= 2 && slot <= 5 ? duty[slot - 2] : 30 + slot));
	}
	CHECK(rescue_fans() == 0);
	for (int slot = 0; slot < BANK_SIZE; slot++)
		CHECK(fake_modes[slot] == 0);
	for (int stage = 0; stage < 6; stage++) {
		reset_fake();
		fail_at = stage;
		CHECK(bank_apply(duty, false) != 0);
		CHECK(rescue_fans() == 0);
		for (int slot = 0; slot < BANK_SIZE; slot++)
			CHECK(fake_modes[slot] == 0);
	}
	for (int stage = 0; stage < 5; stage++) {
		reset_fake();
		fail_at = stage;
		CHECK(rescue_fans() == 0);
		for (int slot = 0; slot < BANK_SIZE; slot++) {
			CHECK(fake_modes[slot] ==
			      (slot >= 2 && slot <= 5 ? 2 : 0));
			CHECK(fake_duties[slot] ==
			      (slot >= 2 && slot <= 5 ? 100 : 30 + slot));
		}
	}
	reset_fake();
	fail_all = 1;
	CHECK(rescue_fans() != 0);
	reset_fake();
	CHECK(rescue_owned_fans() == 0);
	CHECK(commands == 0); /* foreign owner untouched */
	CHECK(arm_recovery() == 0);
	CHECK(arm_recovery() != 0); /* stale ownership cannot be overwritten */
	fail_all = 1;
	CHECK(rescue_owned_fans() != 0);
	CHECK(access(test_armed_path, F_OK) == 0);
	fail_all = 0;
	CHECK(rescue_owned_fans() == 0);
	CHECK(access(test_armed_path, F_OK) != 0);
	struct config config;
	config_defaults(&config);
	for (int card = 0; card < CARD_COUNT; card++) {
		CHECK(clock_set(card, 1, &config) == 0);
		CHECK(clock_set(card, -1, &config) == 0);
	}
	CHECK(clock_commands == 8);
	CHECK(clock_set(-1, 1, &config) != 0);
	CHECK(clock_set(4, 1, &config) != 0);
	fail_all = 1;
	CHECK(clock_set(0, 1, &config) != 0);
	writes_enabled = false;
	CHECK(clock_set(0, 1, &config) == 0);
	CHECK(rescue_fans() == 0);
	CHECK(raw(WRITE_DUTIES, fake_duties, NULL) != 0);
	reset_fake();
	snprintf(
		inventory, sizeof(inventory),
		"00000000:01:00.0, NVIDIA CMP 170HX, 0x20C210DE, 40, 50, 0, 1025, 1485, P0\n"
		"00000000:41:00.0, NVIDIA CMP 170HX, 0x20C210DE, 41, 51, 11, 0, 1485, P0\n"
		"00000000:81:00.0, NVIDIA RTX PRO 6000, 0x2BB110DE, 31, N/A, 0, 95581, 180, P8\n"
		"00000000:82:00.0, NVIDIA CMP 170HX, 0x20C210DE, 42, 52, 0, 0, 1485, P0\n"
		"00000000:C1:00.0, NVIDIA CMP 170HX, 0x20C210DE, 43, 53, 0, 0, 1485, P0\n");
	struct sample sample = { 0 };
	CHECK(telemetry(&sample) == 0);
	reset_fake();
	fail_at = 0;
	CHECK(telemetry(&sample) != 0); /* nvidia-smi error */
	reset_fake();
	fail_at = 1;
	CHECK(telemetry(&sample) != 0); /* tachometer IPMI error */
	reset_fake();
	inventory[0] = 0;
	CHECK(telemetry(&sample) != 0); /* missing inventory */
	reset_fake();
	fake_modes[0] = 9;
	int modes[BANK_SIZE], duties[BANK_SIZE];
	CHECK(bank_read(modes, duties) != 0);
	reset_fake();
	fake_duties[0] = 101;
	CHECK(bank_read(modes, duties) != 0);
	/* Rotation is part of the daemon's bounded-disk contract. Sparse fixtures avoid needless IO. */
	snprintf(config.log_path, sizeof(config.log_path), "%s/poll.jsonl",
		 directory);
	int no_actions[CARD_COUNT] = { 0 };
	for (int generation = 0; generation <= LOG_GENERATIONS; generation++) {
		FILE *log = fopen(config.log_path, "w");
		CHECK(log != NULL);
		CHECK(ftruncate(fileno(log), LOG_ROTATE_BYTES) == 0);
		CHECK(fclose(log) == 0);
		CHECK(poll_log(&config, &sample, duty, no_actions, false,
			       "manual", true, true, true, false) == 0);
	}
	for (int generation = 0; generation <= LOG_GENERATIONS; generation++) {
		char path[1024];
		if (generation)
			snprintf(path, sizeof(path), "%s.%d", config.log_path,
				 generation);
		else
			snprintf(path, sizeof(path), "%s", config.log_path);
		CHECK(access(path, F_OK) == 0);
		CHECK(unlink(path) == 0);
	}
	CHECK(rmdir(directory) == 0);
	puts("PASS backend: every IPMI stage, auto failure => 100%, both rescue failures/retry latch,");
	puts("no takeover => no rescue, dry-run write barrier, clock errors/CMP-only selectors, telemetry errors");
	return 0;
}
