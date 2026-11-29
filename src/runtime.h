/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Runtime state machine; included by daemon.c so tests exercise the same IO paths. */
enum cooling_mode {
	MODE_STARTING,
	MODE_AUTO,
	MODE_MANUAL,
	MODE_HOT,
	MODE_UNVERIFIED,
	MODE_RESCUE
};
enum error_class {
	ERROR_IPMI,
	ERROR_GPU,
	ERROR_GPU_HELD,
	ERROR_CLOCK,
	ERROR_CONFIG,
	ERROR_OWNER,
	ERROR_STATE,
	ERROR_LOG,
	ERROR_SUPERVISOR,
	ERROR_COUNT
};
struct runtime {
	struct config config;
	struct control_state control;
	enum cooling_mode mode;
	/* hold_credit: good GPU reads since the last hold or failure, at most HEALTHY_PROBES. */
	unsigned failures, healthy, gpu_healthy, hold_credit;
	bool owned, verified, telemetry_valid, telemetry_held, quiet_eligible,
		job_active, ever_manual;
	bool log_ok, state_ok;
	int duty[CARD_COUNT], action[CARD_COUNT];
	long last_readback, last_error_time;
	char last_error[160];
	double error_logged[ERROR_COUNT], clock_retry[CARD_COUNT], previous;
	uint64_t config_hash;
	/* The previous cycle's valid GPU read; timestamp 0 after a failed read. */
	struct sample last_good;
};
static const char *mode_name(enum cooling_mode mode)
{
	static const char *const names[] = {
		"starting",   "degraded-automatic", "manual",
		"manual-hot", "manual-unverified",  "rescue"
	};
	return names[mode];
}
static void transition(struct runtime *runtime, enum cooling_mode mode)
{
	if (runtime->mode == mode)
		return;
	const char *event = (mode == MODE_MANUAL && runtime->ever_manual &&
			     runtime->mode != MODE_HOT) ?
				    "recovered" :
				    mode_name(mode);
	fprintf(stderr, "<5>state=%s mode=%s\n", event, mode_name(mode));
	runtime->mode = mode;
	if (mode == MODE_MANUAL || mode == MODE_HOT)
		runtime->ever_manual = true;
}
static void runtime_error(struct runtime *runtime, enum error_class error,
			  const char *reason, bool critical)
{
	snprintf(runtime->last_error, sizeof(runtime->last_error), "%s",
		 reason);
	runtime->last_error_time = (long)time(NULL);
	double now = monotonic_s();
	if (!runtime->error_logged[error] ||
	    now - runtime->error_logged[error] >= REPEAT_ERROR_S) {
		fprintf(stderr, "<%d>error=%s mode=%s failures=%u\n",
			critical ? 2 : 4, reason, mode_name(runtime->mode),
			runtime->failures);
		runtime->error_logged[error] = now;
	}
}
static void quiet_cancel(struct runtime *runtime)
{
	runtime->control.quiet = false;
	runtime->control.all_idle_since = 0;
	runtime->quiet_eligible = false;
}
static void full_duty(struct runtime *runtime)
{
	quiet_cancel(runtime);
	for (int fan = 0; fan < CARD_COUNT; fan++) {
		runtime->duty[fan] = DUTY_FULL;
		runtime->control.duty[fan] = DUTY_FULL;
		runtime->control.initialized[fan] = true;
	}
}
static bool config_refresh(struct runtime *runtime, const char *path,
			   const char *mapping)
{
	struct config next;
	struct stat before[2], after[2];
	if (stat(path, &before[0]) || stat(mapping, &before[1])) {
		runtime_error(runtime, ERROR_CONFIG,
			      "configuration-or-mapping-missing", true);
		return false;
	}
	char text[TEXT_CAPACITY];
	uint64_t digest = 14695981039346656037ull;
	const char *files[] = { path, mapping };
	if (config_load(path, &next)) {
		runtime_error(runtime, ERROR_CONFIG,
			      "configuration-missing-or-invalid", true);
		return false;
	}
	if (mapping_load(mapping, &next)) {
		runtime_error(runtime, ERROR_CONFIG,
			      "mapping-missing-or-invalid", true);
		return false;
	}
	if (writes_enabled && (next.dry_run || access(next.gate, R_OK))) {
		runtime_error(runtime, ERROR_CONFIG, "write-gate-closed", true);
		return false;
	}
	if (writes_enabled && getenv("WATCHDOG_USEC")) {
		char *end;
		double watchdog = strtod(getenv("WATCHDOG_USEC"), &end) / 1e6;
		if (*end || !isfinite(watchdog) ||
		    watchdog > next.stale_s / 2 ||
		    watchdog < 2 * LOOP_BUDGET_S ||
		    next.poll_s >= watchdog / 2) {
			runtime_error(
				runtime, ERROR_CONFIG,
				"watchdog-and-poll-configuration-incompatible",
				true);
			return false;
		}
	}
	for (unsigned file = 0; file < sizeof(files) / sizeof(files[0]);
	     file++) {
		if (read_file(files[file], text, sizeof(text)))
			return false;
		for (const unsigned char *byte = (const unsigned char *)text;
		     *byte; byte++)
			digest = (digest ^ *byte) * 1099511628211ull;
		if (stat(files[file], &after[file]) ||
		    before[file].st_ino != after[file].st_ino ||
		    before[file].st_size != after[file].st_size ||
		    before[file].st_mtim.tv_sec != after[file].st_mtim.tv_sec ||
		    before[file].st_mtim.tv_nsec !=
			    after[file].st_mtim.tv_nsec) {
			runtime_error(runtime, ERROR_CONFIG,
				      "configuration-changed-during-read",
				      true);
			return false;
		}
	}
	if (digest != runtime->config_hash) {
		int pending[CARD_COUNT];
		for (int card = 0; card < CARD_COUNT; card++)
			pending[card] = runtime->control.clock_state[card];
		runtime->config = next;
		runtime->config_hash = digest;
		runtime->control = (struct control_state){ 0 };
		for (int card = 0; card < CARD_COUNT; card++)
			if (pending[card] == -2)
				runtime->control.clock_state[card] = -2;
		runtime->healthy = 0;
		fprintf(stderr, "<5>configuration=validated\n");
	}
	return true;
}
static int state_write(const struct runtime *runtime)
{
	if (!writes_enabled)
		return 0;
	char temporary[1024];
	snprintf(temporary, sizeof(temporary), "%s.%ld.tmp", STATE_PATH,
		 (long)getpid());
	int descriptor = open(
		temporary,
		O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
	if (descriptor < 0)
		return -1;
	FILE *stream = fdopen(descriptor, "w");
	if (!stream) {
		close(descriptor);
		unlink(temporary);
		return -1;
	}
	fprintf(stream,
		"{\"mode\":\"%s\",\"pid\":%ld,\"updated_unix_s\":%ld,\"consecutive_failures\":%u,"
		"\"healthy_probes\":%u,\"last_error\":\"%s\",\"last_error_time\":%ld,"
		"\"last_successful_readback\":%ld,\"fan_verified\":%s,\"telemetry_valid\":%s,"
		"\"telemetry_held\":%s,\"quiet\":%s,\"quiet_eligible\":%s,\"gpu_job_active\":%s,\"io_retries\":%u,"
		"\"duties\":[",
		mode_name(runtime->mode), (long)getpid(), (long)time(NULL),
		runtime->failures, runtime->healthy, runtime->last_error,
		runtime->last_error_time, runtime->last_readback,
		runtime->verified ? "true" : "false",
		runtime->telemetry_valid ? "true" : "false",
		runtime->telemetry_held ? "true" : "false",
		runtime->control.quiet ? "true" : "false",
		runtime->quiet_eligible ? "true" : "false",
		runtime->job_active ? "true" : "false", retry_count);
	for (int fan = 0; fan < CARD_COUNT; fan++)
		fprintf(stream, "%s%d", fan ? "," : "", runtime->duty[fan]);
	fprintf(stream, "],\"clock_states\":[");
	for (int card = 0; card < CARD_COUNT; card++)
		fprintf(stream, "%s%d", card ? "," : "",
			runtime->control.clock_state[card]);
	fprintf(stream, "]}\n");
	int failed = ferror(stream);
	if (fclose(stream))
		failed = 1;
	if (failed || rename(temporary, STATE_PATH)) {
		unlink(temporary);
		return -1;
	}
	return 0;
}
static int retry_tach(struct sample *sample)
{
	for (unsigned attempt = 0; attempt < IO_ATTEMPTS && io_available();
	     attempt++) {
		if (!tach_query(sample))
			return 0;
		if (attempt + 1 < IO_ATTEMPTS)
			retry_backoff(attempt);
	}
	return -1;
}
static int retry_bank(const int duty[CARD_COUNT])
{
	for (unsigned attempt = 0; attempt < IO_ATTEMPTS && io_available();
	     attempt++) {
		if (!bank_apply(duty, false))
			return 0;
		if (attempt + 1 < IO_ATTEMPTS)
			retry_backoff(attempt);
	}
	return -1;
}
/* Observe the GPU job owner's flock on GPU_LOCK_PATH through procfs, without acquiring it or inspecting process arguments.
 * An unreadable lock inventory conservatively counts as a job, inhibiting resets and quiet mode. */
static bool gpu_job_active(void)
{
#ifdef THERMAL_TEST
	return false;
#else
	struct stat status;
	if (stat(GPU_LOCK_PATH, &status))
		return errno != ENOENT;
	FILE *stream = fopen("/proc/locks", "r");
	if (!stream)
		return true;
	char line[512], mode[16];
	unsigned device_major, device_minor;
	unsigned long long inode;
	bool held = false;
	while (fgets(line, sizeof(line), stream)) {
		if (sscanf(line, "%*u: FLOCK ADVISORY %15s %*d %x:%x:%llu",
			   mode, &device_major, &device_minor, &inode) == 4 &&
		    !strcmp(mode, "WRITE") &&
		    device_major == major(status.st_dev) &&
		    device_minor == minor(status.st_dev) &&
		    inode == (unsigned long long)status.st_ino) {
			held = true;
			break;
		}
	}
	if (ferror(stream))
		held = true;
	fclose(stream);
	return held;
#endif
}
enum { RESET_GUARD_NONE = -1, RESET_GUARD_SIMULATED = -2 };
#ifdef THERMAL_TEST
static bool reset_guard_blocked;
#endif
static int reset_guard_acquire(void)
{
#ifdef THERMAL_TEST
	return reset_guard_blocked ? RESET_GUARD_NONE : RESET_GUARD_SIMULATED;
#else
	int descriptor = open(GPU_LOCK_PATH,
			      O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (descriptor < 0)
		return RESET_GUARD_NONE;
	if (flock(descriptor, LOCK_SH | LOCK_NB)) {
		close(descriptor);
		return RESET_GUARD_NONE;
	}
	return descriptor;
#endif
}
static void clocks_step(struct runtime *runtime, bool clock_owned)
{
	if (!clock_owned || !runtime->telemetry_valid)
		return;
	double now = monotonic_s();
	static unsigned next_card;
	for (unsigned offset = 0; offset < CARD_COUNT && io_available();
	     offset++) {
		int card = (int)((next_card + offset) % CARD_COUNT);
		int action = runtime->action[card];
		if (runtime->control.clock_state[card] == -2)
			action = -1;
		else if (now < runtime->clock_retry[card])
			continue;
		if (!action)
			continue;
		if (runtime->job_active && action == -1)
			continue;
		int guard = RESET_GUARD_NONE;
		if (action == -1) {
			guard
				= reset_guard_acquire();
			if (guard == RESET_GUARD_NONE)
				continue;
		}
		bool success = false;
		for (unsigned attempt = 0;
		     attempt < IO_ATTEMPTS && io_available(); attempt++) {
			if (!clock_set(card, action, &runtime->config)) {
				success = true;
				break;
			}
			if (attempt + 1 < IO_ATTEMPTS)
				retry_backoff(attempt);
		}
		if (success) {
			runtime->control.clock_state[card] = action;
		} else {
			/* A failed pin may have partially applied. Reset before another pin is ever attempted. */
			runtime->control.clock_state[card] = -2;
			runtime->clock_retry[card] = now + CLOCK_RETRY_S;
			if (guard == RESET_GUARD_NONE && !runtime->job_active)
				guard
					= reset_guard_acquire();
			for (unsigned attempt = 0;
			     guard != RESET_GUARD_NONE &&
			     attempt < IO_ATTEMPTS && io_available();
			     attempt++) {
				if (!clock_set(card, -1, &runtime->config)) {
					runtime->control.clock_state[card] = -1;
					break;
				}
				if (attempt + 1 < IO_ATTEMPTS)
					retry_backoff(attempt);
			}
			runtime_error(
				runtime, ERROR_CLOCK,
				runtime->control.clock_state[card] == -1 ?
					"clock-call-failed-stock-confirmed" :
					"clock-call-failed-stock-unverified",
				true);
		}
		if (guard >= 0)
			close(guard);
	}
	next_card = (next_card + 1) % CARD_COUNT;
}
static bool automatic_probe(struct runtime *runtime)
{
	int modes[BANK_SIZE], duties[BANK_SIZE];
	if (bank_read(modes, duties))
		return false;
	for (int fan = 0; fan < CARD_COUNT; fan++)
		if (modes[FIRST_CMP_SLOT + fan] != AUTO_MODE)
			return false;
	runtime->verified = true;
	runtime->last_readback = (long)time(NULL);
	return true;
}
static void recover_automatic(struct runtime *runtime)
{
	full_duty(runtime);
	if (!writes_enabled) {
		runtime->owned = false;
		runtime->verified = true;
		transition(runtime, MODE_AUTO);
		return;
	}
	if (!bmc_qualified) {
		runtime->verified = false;
		return;
	}
	bool success;
	if (runtime->owned) {
		/* Keep this process alive; the independent --rescue entry uses the same urgent primitive. */
		rescue_logging = false;
		success = rescue_owned_fans() == 0;
		rescue_logging = true;
		if (success)
			runtime->owned = false;
	} else
		success = automatic_probe(runtime);
	if (success) {
		runtime->verified = true;
		runtime->last_readback = (long)time(NULL);
		runtime->healthy = 0;
		transition(runtime, MODE_AUTO);
	} else {
		runtime->verified = false;
		runtime_error(runtime, ERROR_IPMI,
			      "automatic-rescue-unverified-retrying", true);
	}
}
/* A cycle always returns to the main loop. Only its caller sends watchdog keepalives. */
static void runtime_step(struct runtime *runtime, bool config_valid,
			 bool clock_owned, bool job_active)
{
	double started = monotonic_s();
	operation_deadline = started + LOOP_BUDGET_S;
	ipmi_retries = true;
	runtime->job_active = job_active;
	/* Rescue gets first IO priority; a hung GPU query cannot starve cooling recovery. */
	if (runtime->mode == MODE_RESCUE) {
		if (!bmc_qualified)
			qualify_bmc();
		recover_automatic(runtime);
	}
	struct sample sample = { 0 };
	double cycle_deadline = operation_deadline;
	operation_deadline =
		fmin(cycle_deadline, monotonic_s() + GPU_READ_LIMIT_S);
	int gpu_status = gpu_query(&sample);
	bool gpu_ok = gpu_status == 0;
	operation_deadline = cycle_deadline;
	if (gpu_ok) {
		struct sample check = sample;
		for (int fan = 0; fan < CARD_COUNT; fan++)
			check.rpm[fan] = runtime->config.rpm_floor[fan];
		gpu_ok = sample_validate(&runtime->config, &check,
					 monotonic_s()) == 0;
	}
	/* In verified manual control, one read killed at its deadline reuses the previous cycle's valid sample while it is
	 * younger than stale_s, and only after HEALTHY_PROBES good reads since the last hold or failure. The timeout clears
	 * that sample, so a second consecutive failure takes the all-zones-hot path; so does a timeout after a recent
	 * hold, which bounds alternating faults. Error exits and bad answers are never held. */
	struct sample held_sample = runtime->last_good;
	runtime->last_good = gpu_ok ? sample : (struct sample){ 0 };
	bool held = gpu_status == GPU_READ_TIMED_OUT && config_valid &&
		    runtime->mode == MODE_MANUAL &&
		    runtime->hold_credit >= HEALTHY_PROBES &&
		    held_sample.timestamp > 0;
	if (held) {
		for (int fan = 0; fan < CARD_COUNT; fan++)
			held_sample.rpm[fan] = runtime->config.rpm_floor[fan];
		held = sample_validate(&runtime->config, &held_sample,
				       monotonic_s()) == 0;
	}
	runtime->telemetry_valid = gpu_ok || held;
	runtime->telemetry_held = held;
	if (gpu_ok) {
		if (runtime->gpu_healthy < HEALTHY_PROBES)
			runtime->gpu_healthy++;
		if (runtime->hold_credit < HEALTHY_PROBES)
			runtime->hold_credit++;
	} else
		runtime->hold_credit = 0;
	if (held) {
		memcpy(sample.cards, held_sample.cards, sizeof(sample.cards));
		sample.timestamp = held_sample.timestamp;
		runtime_error(runtime, ERROR_GPU_HELD,
			      "gpu-telemetry-timed-out-holding-last-sample",
			      false);
	} else if (!gpu_ok) {
		runtime->gpu_healthy = 0;
		for (int card = 0; card < CARD_COUNT; card++)
			runtime->control.idle_since[card] = 0;
		for (int card = 0; card < CARD_COUNT; card++)
			if (runtime->control.clock_state[card] != -2)
				runtime->control.clock_state[card] = 0;
		quiet_cancel(runtime);
		memset(sample.cards, 0, sizeof(sample.cards));
		runtime_error(runtime, ERROR_GPU,
			      "gpu-telemetry-unknown-all-zones-hot", true);
	}
	if (!bmc_qualified && io_available()) {
		for (unsigned attempt = 0;
		     attempt < IO_ATTEMPTS && io_available(); attempt++) {
			if (!qualify_bmc())
				break;
			if (attempt + 1 < IO_ATTEMPTS)
				retry_backoff(attempt);
		}
	}
	bool tach_known = retry_tach(&sample) == 0;
	bool tach_ok = tach_known;
	if (tach_ok)
		for (int fan = 0; fan < CARD_COUNT; fan++)
			tach_ok = tach_ok &&
				  sample.rpm[fan] >=
					  runtime->config.rpm_floor[fan];
	if (!tach_ok)
		runtime_error(runtime, ERROR_IPMI,
			      "fan-tachometer-unavailable-or-below-floor",
			      true);
	memset(runtime->action, 0, sizeof(runtime->action));
	runtime->quiet_eligible = config_valid && gpu_ok && tach_ok &&
				  !job_active;
	if (runtime->quiet_eligible)
		for (int card = 0; card < CARD_COUNT; card++) {
			const struct card_sample *value = &sample.cards[card];
			runtime->quiet_eligible =
				runtime->quiet_eligible &&
				value->utilization <
					runtime->config.busy_util &&
				value->memory_mib < runtime->config.busy_mib &&
				value->core <=
					runtime->config.quiet_core_limit &&
				value->hbm <= runtime->config.quiet_hbm_limit;
		}
	if (held) {
		/* A held sample never lowers the duty; its emergency limits still force 100%. */
		for (int card = 0; card < CARD_COUNT; card++)
			if (sample.cards[card].core >=
				    runtime->config.core_limit ||
			    sample.cards[card].hbm >= runtime->config.hbm_limit)
				full_duty(runtime);
	} else if (config_valid && gpu_ok) {
		struct sample demand = sample;
		/* gpu_hold uses ~600 MiB, below the normal threshold. A guarded job is nevertheless busy. */
		if (job_active)
			for (int card = 0; card < CARD_COUNT; card++)
				demand.cards[card].memory_mib =
					fmax(demand.cards[card].memory_mib,
					     runtime->config.busy_mib + 1);
		double elapsed =
			runtime->previous ? started - runtime->previous : 0;
		control_step(&runtime->config, &runtime->control, &demand,
			     elapsed, started, runtime->duty, runtime->action);
	} else
		full_duty(runtime);
	if (!config_valid && (runtime->owned || runtime->mode != MODE_AUTO)) {
		quiet_cancel(runtime);
		transition(runtime, MODE_RESCUE);
	}
	if (runtime->mode == MODE_STARTING)
		transition(runtime, runtime->owned ? MODE_RESCUE : MODE_AUTO);
	if (runtime->mode == MODE_RESCUE)
		recover_automatic(runtime);
	else if (runtime->mode == MODE_AUTO) {
		bool automatic = bmc_qualified && automatic_probe(runtime);
		bool healthy = config_valid && gpu_ok && tach_ok && automatic &&
			       runtime->log_ok && runtime->state_ok;
		if (healthy)
			runtime->healthy++;
		else
			runtime->healthy = 0;
		if (!automatic) {
			runtime->verified = false;
			runtime_error(
				runtime, ERROR_IPMI,
				"automatic-probe-unhealthy-or-foreign-manual-owner",
				true);
		}
		quiet_cancel(runtime);
		if (runtime->healthy >= HEALTHY_PROBES && io_available()) {
			if (!writes_enabled || arm_recovery() == 0) {
				runtime->owned = true;
				runtime->failures = 0;
				full_duty(runtime);
				transition(runtime, MODE_UNVERIFIED);
			} else
				runtime_error(runtime, ERROR_OWNER,
					      "cannot-arm-fan-ownership", true);
		}
	}
	if (runtime->mode == MODE_MANUAL || runtime->mode == MODE_HOT ||
	    runtime->mode == MODE_UNVERIFIED) {
		if (!runtime->telemetry_valid || !tach_ok ||
		    runtime->gpu_healthy < HEALTHY_PROBES || runtime->failures)
			full_duty(runtime);
		bool applied =
			!writes_enabled ||
			(bmc_qualified && retry_bank(runtime->duty) == 0);
		runtime->verified = applied;
		if (applied)
			runtime->last_readback = (long)time(NULL);
		if (applied && tach_ok) {
			runtime->failures = 0;
			transition(runtime,
				   runtime->telemetry_valid &&
						   runtime->gpu_healthy >=
							   HEALTHY_PROBES ?
					   MODE_MANUAL :
					   MODE_HOT);
		} else {
			runtime->failures++;
			full_duty(runtime);
			transition(runtime, MODE_UNVERIFIED);
			runtime_error(runtime, ERROR_IPMI,
				      "fan-cycle-unverified-holding-high-duty",
				      true);
			if (runtime->failures >= FAILURE_CYCLES) {
				runtime->healthy = 0;
				bmc_qualified = false;
				transition(runtime, MODE_RESCUE);
				recover_automatic(runtime);
			}
		}
	}
	if (config_valid && gpu_ok)
		clocks_step(runtime, clock_owned);
	{
		runtime->log_ok = poll_log(&runtime->config, &sample,
					   runtime->duty, runtime->action,
					   runtime->control.quiet,
					   mode_name(runtime->mode),
					   runtime->telemetry_valid, tach_known,
					   runtime->verified, held) == 0;
		if (!runtime->log_ok) {
			runtime_error(runtime, ERROR_LOG,
				      "poll-log-unavailable", true);
			if (runtime->owned || runtime->mode != MODE_AUTO) {
				transition(runtime, MODE_RESCUE);
				recover_automatic(runtime);
			}
		}
	}
	if (!held) /* the next control step slews over the held cycle too */
		runtime->previous = started;
	ipmi_retries = false;
	operation_deadline = 0;
}
