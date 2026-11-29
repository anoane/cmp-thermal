/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include "thermal.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop_requested;
static bool writes_enabled, bmc_qualified;
static double operation_deadline;
static bool ipmi_retries, rescue_is_automatic;
static bool urgent_rescue, rescue_logging = true;
static unsigned retry_count;
enum {
	IO_ATTEMPTS = 3,
	FAILURE_CYCLES = 3,
	HEALTHY_PROBES = 3,
	REPEAT_ERROR_S = 30,
	CLOCK_RETRY_S = 30,
	RETRY_BASE_MS = 20,
	RETRY_JITTER_MS = 21
};
/* One poll's IO budget. The GPU read has its own limit; a killed child is reaped within CHILD_REAP_S, so tach and the
 * fan write keep at least LOOP_BUDGET_S - GPU_READ_LIMIT_S - CHILD_REAP_S = 1 s. The worst cycle,
 * LOOP_BUDGET_S + CHILD_REAP_S = 4 s, stays 2 s inside the unit's WatchdogSec=6 (tests/test_resilience.c). */
#define LOOP_BUDGET_S 3.0
#define GPU_READ_LIMIT_S 1.0
#define CHILD_REAP_S 1.0
static void stop_handler(int signal_number)
{
	(void)signal_number;
	stop_requested = 1;
}
static double monotonic_s(void)
{
	struct timespec value;
	if (clock_gettime(CLOCK_MONOTONIC, &value))
		return -1;
	return value.tv_sec + value.tv_nsec / 1e9;
}
static void pause_ms(int milliseconds)
{
	struct timespec delay = { milliseconds / MILLISECONDS_PER_SECOND,
				  (milliseconds % MILLISECONDS_PER_SECOND) *
					  1000000L };
	nanosleep(&delay, NULL);
}
static void retry_backoff(unsigned attempt)
{
	retry_count++;
#ifndef THERMAL_TEST
	static uint32_t jitter;
	if (!jitter)
		jitter = (uint32_t)getpid() ^ (uint32_t)(monotonic_s() * 1e6);
	jitter = jitter * 1664525u + 1013904223u;
	int milliseconds = RETRY_BASE_MS * (int)(attempt + 1) +
			   (int)(jitter % RETRY_JITTER_MS);
	if (!operation_deadline ||
	    monotonic_s() + milliseconds / 1000.0 < operation_deadline)
		pause_ms(milliseconds);
#else
	(void)attempt;
#endif
}
static bool io_available(void)
{
	return (urgent_rescue || !stop_requested) &&
	       (!operation_deadline || monotonic_s() < operation_deadline);
}
/* Fixed argv only; no shell and no stderr/command line capture (secrets never enter logs).
 * Kill/reap only a child we created. The systemd cgroup supplies the final deadline for D-state IO.
 * COMMAND_TIMED_OUT: the child was still running at the deadline and was killed. Every other failure, including a
 * completed child with a non-zero exit, an exec failure, overflow or a previous child still unreaped, is
 * COMMAND_FAILED. */
enum { COMMAND_FAILED = -1, COMMAND_TIMED_OUT = -2 };
#ifdef THERMAL_TEST
static int command(char *const arguments[], char *output, size_t capacity);
#else
static int command(char *const arguments[], char *output, size_t capacity)
{
	static pid_t pending[2];
	int channel = !strcmp(arguments[0], IPMI_TOOL_PATH) ? 1 : 0;
	output[0] = 0;
	if (!io_available())
		return -1;
	if (pending[channel] > 0) {
		int status;
		pid_t reaped = waitpid(pending[channel], &status, WNOHANG);
		if (!reaped)
			return -1;
		pending[channel] = 0;
	}
	int descriptors[2];
	if (pipe2(descriptors, O_CLOEXEC | O_NONBLOCK))
		return -1;
	pid_t child = fork();
	if (child == 0) {
		int null_fd = open("/dev/null", O_WRONLY);
		if (dup2(descriptors[1], STDOUT_FILENO) < 0 || null_fd < 0 ||
		    dup2(null_fd, STDERR_FILENO) < 0)
			_exit(126);
		close(null_fd);
		close(descriptors[0]);
		close(descriptors[1]);
		execv(arguments[0], arguments);
		_exit(127);
	}
	close(descriptors[1]);
	if (child < 0) {
		close(descriptors[0]);
		return -1;
	}
	double deadline = monotonic_s() + COMMAND_TIMEOUT_S;
	if (operation_deadline && deadline > operation_deadline)
		deadline = operation_deadline;
	size_t used = 0;
	int status = 0, result = COMMAND_FAILED;
	for (;;) {
		ssize_t received = read(descriptors[0], output + used,
					capacity - used - 1);
		if (received > 0)
			used += (size_t)received;
		else if (received < 0 && errno != EAGAIN && errno != EINTR)
			break;
		pid_t waited = waitpid(child, &status, WNOHANG);
		if (waited == child) {
			while ((received = read(descriptors[0], output + used,
						capacity - used - 1)) > 0)
				used += (size_t)received;
			result = WIFEXITED(status) &&
						 WEXITSTATUS(status) == 0 &&
						 used < capacity - 1 ?
					 0 :
					 COMMAND_FAILED;
			child = -1;
			break;
		}
		if (waited < 0 || used == capacity - 1)
			break;
		if (monotonic_s() >= deadline) {
			result = COMMAND_TIMED_OUT;
			break;
		}
		struct pollfd descriptor = { descriptors[0], POLLIN, 0 };
		poll(&descriptor, 1, 20);
	}
	if (child > 0) {
		kill(child, SIGKILL);
		double reap_deadline = monotonic_s() + CHILD_REAP_S;
		pid_t reaped;
		while ((reaped = waitpid(child, &status, WNOHANG)) == 0 &&
		       monotonic_s() < reap_deadline)
			pause_ms(20);
		if (!reaped)
			pending[channel] = child;
	}
	output[used] = 0;
	close(descriptors[0]);
	return result;
}
#endif
static int read_file(const char *path, char *text, size_t capacity)
{
	FILE *stream = fopen(path, "r");
	if (!stream)
		return -1;
	size_t length = fread(text, 1, capacity - 1, stream);
	text[length] = 0;
	bool failed = ferror(stream) || !feof(stream);
	fclose(stream);
	return failed ? -1 : 0;
}
static int raw_once(int operation, const int *values, int *readback)
{
	char opcode[16], bytes[BANK_SIZE][16], output[TEXT_CAPACITY];
	char *arguments[BANK_SIZE + 8] = { IPMI_TOOL_PATH, "-I",   "open",
					   "raw",	   "0x3a", "0xd0",
					   opcode,	   NULL };
	snprintf(opcode, sizeof(opcode), "0x%x", operation);
	if (values) {
		if (!writes_enabled || !bmc_qualified)
			return -1;
		for (int slot = 0; slot < BANK_SIZE; slot++) {
			snprintf(bytes[slot], sizeof(bytes[slot]), "0x%x",
				 values[slot]);
			arguments[slot + 7] = bytes[slot];
		}
		arguments[BANK_SIZE + 7] = NULL;
	}
	/* The only live fault hook fails one duty write before any hardware action. Root-only and one-shot. */
	if (values && operation == 0x0e && writes_enabled) {
		struct stat hook;
		if (!lstat(INJECT_PATH, &hook) && S_ISREG(hook.st_mode) &&
		    hook.st_uid == 0 && !(hook.st_mode & 0077) &&
		    unlink(INJECT_PATH) == 0) {
			fputs("<5>test_hook=ipmi-transient consumed\n", stderr);
			return -1;
		}
	}
	if (command(arguments, output, sizeof(output)))
		return -1;
	if (readback) {
		char *cursor = output;
		for (int slot = 0; slot < BANK_SIZE; slot++) {
			while (isspace((unsigned char)*cursor))
				cursor++;
			char *end;
			long value = strtol(cursor, &end, 16);
			if (end == cursor || value < 0 || value > 255)
				return -1;
			readback[slot] = (int)value;
			cursor = end;
		}
		while (isspace((unsigned char)*cursor))
			cursor++;
		if (*cursor)
			return -1;
	}
	return 0;
}
static int raw(int operation, const int *values, int *readback)
{
	unsigned attempts = ipmi_retries ? IO_ATTEMPTS : 1;
	for (unsigned attempt = 0; attempt < attempts && io_available();
	     attempt++) {
		if (!raw_once(operation, values, readback))
			return 0;
		if (attempt + 1 < attempts)
			retry_backoff(attempt);
	}
	return -1;
}
enum {
	READ_MODES = 0x12,
	READ_DUTIES = 0x0f,
	WRITE_MODES = 0x11,
	WRITE_DUTIES = 0x0e,
	AUTO_MODE = 0,
	MANUAL_MODE = 2,
	FIRST_CMP_SLOT = 2
};
static int bank_read(int modes[BANK_SIZE], int duties[BANK_SIZE])
{
	if (raw(READ_MODES, NULL, modes) || raw(READ_DUTIES, NULL, duties))
		return -1;
	for (int slot = 0; slot < BANK_SIZE; slot++)
		if ((modes[slot] != AUTO_MODE && modes[slot] != MANUAL_MODE) ||
		    duties[slot] > DUTY_FULL)
			return -1;
	return 0;
}
static int qualify_bmc(void)
{
	char output[TEXT_CAPACITY], board[256];
	char *arguments[] = { IPMI_TOOL_PATH, "-I", "open", "mc", "info", NULL };
	if (read_file(BOARD_NAME_PATH, board, sizeof(board)) ||
	    strcmp(board, "TURIND8X-2T/500W\n") ||
	    command(arguments, output, sizeof(output)))
		return -1;
	char *firmware = strstr(output, "Firmware Revision"),
	     *manufacturer = strstr(output, "Manufacturer ID");
	char *product = strstr(output, "Product ID");
	if (!firmware || !manufacturer || !product)
		return -1;
	char version[64], trailing;
	int manufacturer_id, product_id;
	if (sscanf(firmware, "Firmware Revision : %63s", version) != 1 ||
	    strcmp(version, "2.03") ||
	    sscanf(manufacturer, "Manufacturer ID : %d%c", &manufacturer_id,
		   &trailing) < 1 ||
	    manufacturer_id != 49622 ||
	    sscanf(product, "Product ID : %d", &product_id) != 1 ||
	    product_id != 8295)
		return -1;
	bmc_qualified = true;
	return 0;
}
/* The caller exclusively owns FAN3..6. Fresh bank reads preserve CPU/unassigned slots.
 * Other whole-bank writers must be absent: no host mutex can serialize an unrelated tool. */
static int bank_apply(const int duty[CARD_COUNT], bool automatic)
{
	int modes[BANK_SIZE], duties[BANK_SIZE], after_modes[BANK_SIZE],
		after_duties[BANK_SIZE];
	int verify_modes[BANK_SIZE], verify_duties[BANK_SIZE],
		requested_modes[CARD_COUNT];
	if (bank_read(modes, duties))
		return -1;
	for (int fan = 0; fan < CARD_COUNT; fan++)
		requested_modes[fan] = automatic ? AUTO_MODE : MANUAL_MODE;
	bank_prepare(modes, after_modes, requested_modes);
	if (automatic)
		memcpy(after_duties, duties, sizeof(duties));
	else
		bank_prepare(duties, after_duties, duty);
	if (automatic) {
		if (raw(WRITE_MODES, after_modes, NULL))
			return -1;
	} else if (raw(WRITE_DUTIES, after_duties, NULL) ||
		   raw(WRITE_MODES, after_modes, NULL))
		return -1;
	if (bank_read(verify_modes, verify_duties) ||
	    memcmp(verify_modes, after_modes, sizeof(after_modes)) ||
	    memcmp(verify_duties, after_duties, sizeof(after_duties)))
		return -1;
	return 0;
}
static int rescue_fans(void)
{
	rescue_is_automatic = false;
	if (!writes_enabled) {
		if (rescue_logging)
			puts("rescue=dry-run automatic; fallback=100%");
		return 0;
	}
	if (!bmc_qualified && qualify_bmc())
		return -1;
	int full[CARD_COUNT];
	for (int fan = 0; fan < CARD_COUNT; fan++)
		full[fan] = DUTY_FULL;
	if (bank_apply(full, true) == 0) {
		rescue_is_automatic = true;
		if (rescue_logging)
			puts("rescue=automatic verified");
		return 0;
	}
	if (bank_apply(full, false) == 0) {
		if (rescue_logging)
			puts("rescue=100% verified (automatic failed)");
		return 0;
	}
	if (rescue_logging)
		fputs("<2>rescue=failed; retry required\n", stderr);
	return -1;
}
static int rescue_owned_fans(void)
{
	struct stat status;
	if (lstat(ARMED_PATH, &status))
		return errno == ENOENT ? 0 : -1;
	if (!S_ISREG(status.st_mode) || status.st_uid != 0 ||
	    (status.st_mode & 0077))
		return -1;
	if (rescue_fans())
		return -1;
	if (!rescue_is_automatic)
		return -1;
	return unlink(ARMED_PATH);
}
static int arm_recovery(void)
{
	int descriptor = open(
		ARMED_PATH,
		O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (descriptor < 0)
		return -1;
	/* ARMED_PATH (persistent, like the BMC fan modes) is the takeover latch. Create it before the first bank write;
	 * never clear on error. */
	return close(descriptor);
}
/* GPU_READ_TIMED_OUT: the query was killed at its deadline without an answer. GPU_READ_FAILED: every other failure,
 * including an error exit (for example a GPU fallen off the bus) and an answer without four valid CMP rows. */
enum { GPU_READ_TIMED_OUT = -1, GPU_READ_FAILED = -2 };
static int gpu_query(struct sample *sample)
{
	char output[TEXT_CAPACITY];
	char *arguments[] = {
		GPU_TOOL_PATH,
		"--query-gpu=pci.bus_id,name,pci.device_id,temperature.gpu,temperature.memory,utilization.gpu,memory.used,clocks.sm,pstate",
		"--format=csv,noheader,nounits", NULL
	};
	sample->timestamp = monotonic_s();
	int result = command(arguments, output, sizeof(output));
	if (result)
		return result == COMMAND_TIMED_OUT ? GPU_READ_TIMED_OUT :
						     GPU_READ_FAILED;
	return sample_parse(output, sample) ? GPU_READ_FAILED : 0;
}
static int tach_query(struct sample *sample)
{
	char output[TEXT_CAPACITY];
	char *rpm_arguments[] = { IPMI_TOOL_PATH, "-I",	  "open", "sensor",
				  "reading",	  "FAN3", "FAN4", "FAN5",
				  "FAN6",	  NULL };
	if (command(rpm_arguments, output, sizeof(output))) {
		return -1;
	}
	bool seen[CARD_COUNT] = { false };
	char *save;
	for (char *line = strtok_r(output, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		int header;
		double rpm;
		char extra;
		if (sscanf(line, "FAN%d | %lf %c", &header, &rpm, &extra) !=
			    2 ||
		    header < 3 || header > 6 || !isfinite(rpm) || rpm < 0 ||
		    rpm > RPM_MAXIMUM || seen[header - 3]) {
			return -1;
		}
		sample->rpm[header - 3] = (int)rpm;
		seen[header - 3] = true;
	}
	for (int fan = 0; fan < CARD_COUNT; fan++)
		if (!seen[fan]) {
			return -1;
		}
	return 0;
}
#if defined(THERMAL_TEST) || defined(THERMAL_NO_MAIN)
static int telemetry(struct sample *sample)
{
	return gpu_query(sample) || tach_query(sample) ? -1 : 0;
}
#endif
static int clock_set(int card, int action, const struct config *config)
{
	if (card < 0 || card >= CARD_COUNT || (action != 1 && action != -1))
		return -1;
	if (!writes_enabled)
		return 0;
	char range[64], output[TEXT_CAPACITY];
	snprintf(range, sizeof(range), "%d,%d", config->clock_min,
		 config->clock_max);
	char *arguments[] = { GPU_TOOL_PATH,
			      "-i",
			      (char *)cmp_bdfs[card],
			      action == 1 ? "-lgc" : "-rgc",
			      action == 1 ? range : NULL,
			      NULL };
	return command(arguments, output, sizeof(output));
}
static int mapping_load(const char *path, struct config *config)
{
	FILE *stream = fopen(path, "r");
	if (!stream)
		return -1;
	char line[512], bdf[BDF_SIZE], confidence[32], extra;
	bool seen[CARD_COUNT] = { false }, assigned[CARD_COUNT] = { false };
	while (fgets(line, sizeof(line), stream)) {
		if (line[0] == '#' || line[0] == '\n')
			continue;
		int fan, index, ordinal, stage;
		if (sscanf(line, "FAN%d %31s %d %d %d %31s %c", &fan, bdf,
			   &index, &ordinal, &stage, confidence, &extra) != 6 ||
		    fan < 3 || fan > 6 || seen[fan - 3]) {
			fclose(stream);
			return -1;
		}
		seen[fan - 3] = true;
		if (!strcmp(bdf, "unassigned"))
			continue;
		int card = -1;
		for (int candidate = 0; candidate < CARD_COUNT; candidate++)
			if (!strcmp(bdf, cmp_bdfs[candidate]))
				card = candidate;
		if (card < 0 || assigned[card] ||
		    (strcmp(confidence, "moderate") &&
		     strcmp(confidence, "high")) ||
		    index < 0 || ordinal < 0 || stage < 0) {
			fclose(stream);
			return -1;
		}
		assigned[card] = true;
		config->fan_card[fan - 3] = card;
	}
	bool failed = ferror(stream);
	fclose(stream);
	for (int fan = 0; fan < CARD_COUNT; fan++)
		if (!seen[fan])
			failed = true;
	return failed ? -1 : 0;
}
static int notify_systemd(const char *message)
{
	const char *path = getenv("NOTIFY_SOCKET");
	if (!path)
		return 0;
	struct sockaddr_un address = { .sun_family = AF_UNIX };
	size_t length = strlen(path);
	if (!length || length >= sizeof(address.sun_path))
		return -1;
	memcpy(address.sun_path, path, length + 1);
	if (path[0] == '@')
		address.sun_path[0] = 0;
	int descriptor =
		socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (descriptor < 0)
		return -1;
	ssize_t result =
		sendto(descriptor, message, strlen(message), MSG_NOSIGNAL,
		       (struct sockaddr *)&address,
		       (socklen_t)(offsetof(struct sockaddr_un, sun_path) +
				   length + 1));
	close(descriptor);
	return result == (ssize_t)strlen(message) ? 0 : -1;
}
static int poll_log(const struct config *config, const struct sample *sample,
		    const int duty[CARD_COUNT], const int action[CARD_COUNT],
		    bool quiet, const char *mode, bool gpu_valid,
		    bool tach_valid, bool verified, bool held)
{
	struct stat status;
	if (!stat(config->log_path, &status) &&
	    status.st_size >= LOG_ROTATE_BYTES) {
		char source[1024], target[1024];
		for (int generation = LOG_GENERATIONS - 1; generation >= 0;
		     generation--) {
			if (generation)
				snprintf(source, sizeof(source), "%s.%d",
					 config->log_path, generation);
			else
				snprintf(source, sizeof(source), "%s",
					 config->log_path);
			snprintf(target, sizeof(target), "%s.%d",
				 config->log_path, generation + 1);
			if (rename(source, target) && errno != ENOENT)
				return -1;
		}
	}
	FILE *stream = fopen(config->log_path, "a");
	if (!stream)
		return -1;
	fprintf(stream,
		"{\"unix_s\":%ld,\"dry_run\":%s,\"quiet\":%s,\"mode\":\"%s\","
		"\"telemetry_valid\":%s,\"fan_verified\":%s,\"cards\":[",
		(long)time(NULL), writes_enabled ? "false" : "true",
		quiet ? "true" : "false", mode, gpu_valid ? "true" : "false",
		verified ? "true" : "false");
	for (int card = 0; card < CARD_COUNT; card++) {
		if (!gpu_valid) {
			fprintf(stream,
				"%s{\"bdf\":\"%s\",\"core\":null,\"hbm\":null,\"util\":null,"
				"\"mib\":null,\"mhz\":null,\"pstate\":\"unknown\",\"clock_action\":0}",
				card ? "," : "", cmp_bdfs[card]);
			continue;
		}
		const struct card_sample *value = &sample->cards[card];
		fprintf(stream,
			"%s{\"bdf\":\"%s\",\"core\":%.0f,\"hbm\":%.0f,\"util\":%.0f,\"mib\":%.0f,"
			"\"mhz\":%d,\"pstate\":\"%s\",\"clock_action\":%d}",
			card ? "," : "", cmp_bdfs[card], value->core,
			value->hbm, value->utilization, value->memory_mib,
			value->clock, value->pstate, action[card]);
	}
	fprintf(stream, "],\"fans\":[");
	for (int fan = 0; fan < CARD_COUNT; fan++) {
		fprintf(stream,
			"%s{\"fan\":%d,\"duty\":%d,\"rpm\":", fan ? "," : "",
			fan + 3, duty[fan]);
		if (tach_valid)
			fprintf(stream, "%d}", sample->rpm[fan]);
		else
			fprintf(stream, "null}");
	}
	fprintf(stream, "],\"held\":%s}\n", held ? "true" : "false");
	int failed = ferror(stream);
	if (fclose(stream))
		failed = 1;
	return failed ? -1 : 0;
}
static int acquire_lock(const char *path)
{
	int descriptor =
		open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0644);
	if (descriptor < 0)
		return -1;
	if (flock(descriptor, LOCK_EX | LOCK_NB)) {
		close(descriptor);
		return -1;
	}
	return descriptor;
}
#include "runtime.h"
#include "main.h"
