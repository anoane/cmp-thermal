/* SPDX-License-Identifier: AGPL-3.0-or-later */
#if (!defined(THERMAL_TEST) || defined(THERMAL_MAIN_TEST)) && \
	!defined(THERMAL_NO_MAIN)
int main(int argc, char **argv)
{
	fputs("CMP thermal control. Copyright (C) 2026 Fabiano Anemone <fabiano.anemone@gmail.com>\n",
	      stderr);
	enum { FAILURE = 1, USAGE = 2 };
	if (argc == 2 && !strcmp(argv[1], "--status")) {
		char status[TEXT_CAPACITY];
		if (read_file(STATE_PATH, status, sizeof(status))) {
			puts("unavailable");
			return FAILURE;
		}
		char *mode = strstr(status, "\"mode\":\"");
		char *updated = strstr(status, "\"updated_unix_s\":");
		long timestamp =
			updated ?
				strtol(updated + strlen("\"updated_unix_s\":"),
				       NULL, 10) :
				0;
		if (!mode)
			return FAILURE;
		mode += strlen("\"mode\":\"");
		char *end = strchr(mode, '"');
		if (!end)
			return FAILURE;
		*end = 0;
		printf("%s%s\n", mode,
		       !timestamp || (long)time(NULL) - timestamp > 12 ?
			       "-stale" :
			       "");
		return 0;
	}
	if (argc >= 2 && !strcmp(argv[1], "--rescue")) {
		if (geteuid() != 0)
			return FAILURE;
		writes_enabled = true;
		int lock = acquire_lock(FAN_LOCK_PATH);
		if (lock < 0)
			return FAILURE;
		long attempts = 0;
		if (argc > 2) {
			char *end;
			attempts = strtol(argv[2], &end, 10);
			if (*end || attempts < 1)
				return USAGE;
		}
		signal(SIGTERM, stop_handler);
		signal(SIGINT, stop_handler);
		int result;
		double last_log = 0;
		bool had_latch = access(ARMED_PATH, F_OK) == 0;
		do {
			rescue_logging = !last_log ||
					 monotonic_s() - last_log >=
						 REPEAT_ERROR_S;
			if (rescue_logging)
				last_log = monotonic_s();
			urgent_rescue = true;
			result = rescue_owned_fans();
			urgent_rescue = false;
			if (had_latch) {
				struct runtime snapshot = {
					.mode = result ? MODE_RESCUE :
							 MODE_AUTO,
					.verified = !result,
					.last_readback =
						result ? 0 : (long)time(NULL)
				};
				if (result) {
					snprintf(
						snapshot.last_error,
						sizeof(snapshot.last_error),
						"automatic-rescue-unverified-retrying");
					snapshot.last_error_time =
						(long)time(NULL);
				}
				state_write(&snapshot);
			}
			if (!result && !rescue_logging)
				puts("rescue=automatic verified");
			if (result && !stop_requested)
				pause_ms(MILLISECONDS_PER_SECOND);
		} while (result && !stop_requested &&
			 (!attempts || --attempts > 0));
		close(lock);
		return result ? FAILURE : 0;
	}
	if (argc < 4 ||
	    (strcmp(argv[3], "--apply") && strcmp(argv[3], "--dry-run"))) {
		fputs("usage: cmp-thermal CONFIG MAPPING --apply|--dry-run [polls]; --rescue [attempts]; --status\n",
		      stderr);
		return USAGE;
	}
	writes_enabled = !strcmp(argv[3], "--apply");
	if (writes_enabled && (geteuid() != 0 || !getenv("NOTIFY_SOCKET") ||
			       !getenv("WATCHDOG_USEC")))
		return USAGE;
	long polls = 0, maximum = 0;
	if (argc > 4) {
		char *end;
		maximum = strtol(argv[4], &end, 10);
		if (*end || maximum < 1)
			return USAGE;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGTERM, stop_handler);
	signal(SIGINT, stop_handler);
	signal(SIGHUP, stop_handler);
	struct runtime runtime = { .mode = MODE_STARTING,
				   .log_ok = true,
				   .state_ok = true };
	config_defaults(&runtime.config);
	snprintf(runtime.config.log_path, sizeof(runtime.config.log_path),
		 "/var/log/cmp-thermal/thermal.jsonl");
	int fan_lock = -1, clock_lock = -1;
	while (!stop_requested) {
#ifdef THERMAL_MAIN_TEST
		fixture_iteration();
#endif
		double started = monotonic_s();
		if (writes_enabled && fan_lock < 0)
			fan_lock = acquire_lock(FAN_LOCK_PATH);
		if (!writes_enabled || fan_lock >= 0) {
			if (writes_enabled && clock_lock < 0)
				clock_lock = acquire_lock(OWNERSHIP_PATH);
			if (runtime.mode == MODE_STARTING) {
				struct stat marker;
				runtime.owned = !lstat(ARMED_PATH, &marker);
			}
			bool valid = config_refresh(&runtime, argv[1], argv[2]);
			if (writes_enabled && valid) {
				char *end;
				double watchdog =
					strtod(getenv("WATCHDOG_USEC"), &end) /
					1e6;
				if (*end || !isfinite(watchdog) ||
				    watchdog > runtime.config.stale_s / 2 ||
				    watchdog < 2 * LOOP_BUDGET_S ||
				    runtime.config.poll_s >= watchdog / 2) {
					runtime_error(
						&runtime, ERROR_CONFIG,
						"watchdog-and-poll-configuration-incompatible",
						true);
					valid = false;
				}
			}
			runtime_step(&runtime, valid,
				     !writes_enabled || clock_lock >= 0,
				     gpu_job_active());
			runtime.state_ok = state_write(&runtime) == 0;
			if (!runtime.state_ok) {
				runtime_error(&runtime, ERROR_STATE,
					      "runtime-state-write-failed",
					      true);
				if (runtime.owned ||
				    runtime.mode != MODE_AUTO) {
					transition(&runtime, MODE_RESCUE);
					operation_deadline =
						started + LOOP_BUDGET_S;
					recover_automatic(&runtime);
					operation_deadline = 0;
				}
			}
		} else
			runtime_error(&runtime, ERROR_OWNER,
				      "fan-owner-present-waiting", true);
		/* Progress includes bounded failed probes and rescue attempts, never worker-thread keepalives. */
		if (notify_systemd("READY=1\nWATCHDOG=1"))
			runtime_error(&runtime, ERROR_SUPERVISOR,
				      "watchdog-notification-failed", true);
		polls++;
		if (maximum && polls >= maximum)
			break;
		double period = runtime.config.poll_s;
		while (!stop_requested && monotonic_s() < started + period)
			pause_ms(50);
		/* Keep the sleep out of the next cycle's watchdog interval: that cycle alone may take
		 * LOOP_BUDGET_S + CHILD_REAP_S. */
		if (!stop_requested && notify_systemd("WATCHDOG=1"))
			runtime_error(&runtime, ERROR_SUPERVISOR,
				      "watchdog-notification-failed", true);
	}
	/* No bulk clock reset: jobs may still own CMPs. Only cooling is restored on process stop. */
	if (writes_enabled && fan_lock >= 0) {
		transition(&runtime, MODE_RESCUE);
		urgent_rescue = true;
		int result = rescue_owned_fans();
		urgent_rescue = false;
		runtime.verified = !result;
		if (!result) {
			runtime.owned = false;
			transition(&runtime, MODE_AUTO);
		}
		state_write(&runtime);
		if (result) {
			close(fan_lock);
			if (clock_lock >= 0)
				close(clock_lock);
			return FAILURE;
		}
	}
	if (clock_lock >= 0)
		close(clock_lock);
	if (fan_lock >= 0)
		close(fan_lock);
	return 0;
}
#endif
