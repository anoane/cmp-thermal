/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define THERMAL_NO_MAIN
static char gpu_tool[512] = "/usr/bin/nvidia-smi",
	    ipmi_tool[512] = "/usr/bin/ipmitool";
#define GPU_TOOL_PATH gpu_tool
#define IPMI_TOOL_PATH ipmi_tool
#include "../src/daemon.c"
#define CHECK(condition)                                           \
	do {                                                       \
		if (!(condition)) {                                \
			fprintf(stderr, "line %d: %s\n", __LINE__, \
				#condition);                       \
			exit(1);                                   \
		}                                                  \
	} while (0)
int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "--watchdog-fixture")) {
		CHECK(notify_systemd("READY=1\nWATCHDOG=1") == 0);
		for (;;)
			pause_ms(
				1000); /* Stop sending: prove systemd kills and runs ExecStopPost. */
	}
	char output[64];
	char *success[] = { "/bin/echo", "bounded output", NULL };
	CHECK(command(success, output, sizeof(output)) == 0);
	CHECK(!strcmp(output, "bounded output\n"));
	char *failure[] = { "/bin/false", NULL };
	CHECK(command(failure, output, sizeof(output)) != 0);
	char *missing[] = { "/tmp/nonexistent-cmp-thermal-command", NULL };
	CHECK(command(missing, output, sizeof(output)) != 0);
	char *overflow[] = { "/usr/bin/seq", "1", "10000", NULL };
	CHECK(command(overflow, output, sizeof(output)) != 0);
	char *hang[] = { "/bin/sleep", "10", NULL };
	double start = monotonic_s();
	CHECK(command(hang, output, sizeof(output)) != 0);
	double elapsed = monotonic_s() - start;
	CHECK(elapsed >= 2 && elapsed < 4);
	const char *base = getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp";
	char directory[256];
	snprintf(directory, sizeof(directory), "%s/cmp-thermal-timeout-XXXXXX",
		 base);
	CHECK(mkdtemp(directory) != NULL);
	snprintf(gpu_tool, sizeof(gpu_tool), "%s/hang", directory);
	snprintf(ipmi_tool, sizeof(ipmi_tool), "%s/hang", directory);
	FILE *script = fopen(gpu_tool, "w");
	CHECK(script != NULL);
	CHECK(fputs("#!/bin/sh\nexec /bin/sleep 10\n", script) >= 0);
	CHECK(fclose(script) == 0);
	CHECK(chmod(gpu_tool, 0700) == 0);
	struct sample sample = { 0 };
	start = monotonic_s();
	operation_deadline = start + 1;
	CHECK(gpu_query(&sample) != 0);
	elapsed = monotonic_s() - start;
	CHECK(elapsed >= 1 && elapsed < 2);
	start = monotonic_s();
	operation_deadline = start + 0.5;
	CHECK(tach_query(&sample) != 0);
	elapsed = monotonic_s() - start;
	CHECK(elapsed >= 0.5 && elapsed < 1.5);
	operation_deadline = 0;
	CHECK(unlink(gpu_tool) == 0);
	CHECK(rmdir(directory) == 0);
	puts("PASS genuine GPU/IPMI subprocess hangs: reserved cooling budget and hard deadlines respected");
	puts("PASS subprocess: success, nonzero exit, missing executable, bounded output, hung child killed/reaped");
	return 0;
}
