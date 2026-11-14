/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "thermal.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
const char *const cmp_bdfs[CARD_COUNT] = { "0000:01:00.0", "0000:41:00.0",
					   "0000:82:00.0", "0000:c1:00.0" };
const int measured_rpm[CARD_COUNT] = { 1800, 1600, 1800, 1800 };
void config_defaults(struct config *config)
{
	*config = (struct config){ .poll_s = 2,
				   .stale_s = 12,
				   .hysteresis_c = 2,
				   .slew_percent_s = 2,
				   .idle_s = 60,
				   .busy_util = 10,
				   .busy_mib = BUSY_MEMORY_MIB,
				   .core_limit = CORE_CEILING,
				   .hbm_limit = HBM_CEILING,
				   .clock_min = CLOCK_DEFAULT_MHZ,
				   .clock_max = CLOCK_DEFAULT_MHZ,
				   .dry_run = 1,
				   .floor_percent = 40,
				   .quiet_after_s = 300,
				   .quiet_core_limit = 50,
				   .quiet_hbm_limit = 60 };
	for (int fan = 0; fan < CARD_COUNT; fan++) {
		config->fan_card[fan] = -1;
		config->rpm_floor[fan] = measured_rpm[fan];
	}
}
int config_load(const char *path, struct config *config)
{
	config_defaults(config);
	FILE *stream = fopen(path, "r");
	if (!stream)
		return -1;
	char line[1024], key[64], value[512], extra[8];
	bool failed = false;
	while (fgets(line, sizeof(line), stream)) {
		if (line[0] == '#' || line[0] == '\n')
			continue;
		if (sscanf(line, "%63s %511s %7s", key, value, extra) < 2) {
			failed = true;
			break;
		}
		if (!strcmp(key, "curve")) {
			double temperature, duty;
			char trailing;
			if (config->points >= CURVE_CAPACITY ||
			    sscanf(line, "%*s %lf %lf %c", &temperature, &duty,
				   &trailing) != 2 ||
			    !isfinite(temperature) || !isfinite(duty)) {
				failed = true;
				break;
			}
			config->curve[config->points++] =
				(struct curve_point){ temperature, duty };
			continue;
		}
		if (!strcmp(key, "gate") || !strcmp(key, "log")) {
			if (sscanf(line, "%*s %*s %7s", extra) == 1 ||
			    value[0] != '/') {
				failed = true;
				break;
			}
			strcpy(!strcmp(key, "gate") ? config->gate :
						      config->log_path,
			       value);
			continue;
		}
		char *end;
		double number = strtod(value, &end);
		if (*end || !isfinite(number) ||
		    sscanf(line, "%*s %*s %7s", extra) == 1) {
			failed = true;
			break;
		}
#define NUMBER_FIELD(name)             \
	if (!strcmp(key, #name)) {     \
		config->name = number; \
		continue;              \
	}
		NUMBER_FIELD(poll_s)
		NUMBER_FIELD(stale_s)
		NUMBER_FIELD(hysteresis_c)
		NUMBER_FIELD(slew_percent_s)
		NUMBER_FIELD(idle_s)
		NUMBER_FIELD(busy_util)
		NUMBER_FIELD(busy_mib)
		NUMBER_FIELD(core_limit)
		NUMBER_FIELD(hbm_limit)
		NUMBER_FIELD(quiet_after_s)
		NUMBER_FIELD(quiet_core_limit)
		NUMBER_FIELD(quiet_hbm_limit)
#define INTEGER_FIELD(name)                                                    \
	if (!strcmp(key, #name)) {                                             \
		if (number != floor(number) || number < 0 || number > 10000) { \
			failed = true;                                         \
			break;                                                 \
		}                                                              \
		config->name = (int)number;                                    \
		continue;                                                      \
	}
		INTEGER_FIELD(clock_min)
		INTEGER_FIELD(clock_max)
		INTEGER_FIELD(dry_run)
		INTEGER_FIELD(floor_percent)
		failed = true;
		break;
#undef INTEGER_FIELD
#undef NUMBER_FIELD
	}
	failed = failed || ferror(stream);
	fclose(stream);
	if (failed || config->points < 2 || config->poll_s < 1 ||
	    config->poll_s > 10 ||
	    config->stale_s < config->poll_s + COMMAND_TIMEOUT_S ||
	    config->stale_s > 20 || config->hysteresis_c < 0 ||
	    config->hysteresis_c > 10 || config->slew_percent_s <= 0 ||
	    config->slew_percent_s > 10 || config->idle_s < 1 ||
	    config->idle_s > 3600 || config->busy_util < 0 ||
	    config->busy_util > 100 || config->busy_mib < 0 ||
	    config->busy_mib > 65536 || config->core_limit <= 0 ||
	    config->core_limit > CORE_CEILING || config->hbm_limit <= 0 ||
	    config->hbm_limit > HBM_CEILING || config->clock_min < 210 ||
	    config->clock_max < config->clock_min ||
	    config->clock_max > CLOCK_DEFAULT_MHZ || config->dry_run > 1 ||
	    config->floor_percent < DUTY_MINIMUM ||
	    config->floor_percent > DUTY_FULL || config->quiet_after_s < 300 ||
	    config->quiet_after_s > 3600 || config->quiet_core_limit < 1 ||
	    config->quiet_core_limit > 50 || config->quiet_hbm_limit < 1 ||
	    config->quiet_hbm_limit > 60 || !config->gate[0] ||
	    !config->log_path[0])
		return -1;
	for (int point = 0; point < config->points; point++) {
		struct curve_point current = config->curve[point];
		if (current.temperature < 0 ||
		    current.temperature > config->core_limit ||
		    current.duty < 0 || current.duty > DUTY_FULL ||
		    (point && (current.temperature <=
				       config->curve[point - 1].temperature ||
			       current.duty < config->curve[point - 1].duty)))
			return -1;
	}
	return config->curve[config->points - 1].duty == DUTY_FULL ? 0 : -1;
}
static char *trim(char *text)
{
	while (isspace((unsigned char)*text))
		text++;
	char *end = text + strlen(text);
	while (end > text && isspace((unsigned char)end[-1]))
		*--end = 0;
	return text;
}
static int decimal(const char *text, double *result)
{
	char *end;
	*result = strtod(text, &end);
	return end != text && !*end && isfinite(*result) ? 0 : -1;
}
int sample_parse(char *text, struct sample *sample)
{
	bool seen[CARD_COUNT] = { false };
	char *save_line;
	for (char *line = strtok_r(text, "\n", &save_line); line;
	     line = strtok_r(NULL, "\n", &save_line)) {
		enum { FIELD_COUNT = 9 };
		char *fields[FIELD_COUNT], *save_field;
		int count = 0;
		for (char *field = strtok_r(line, ",", &save_field); field;
		     field = strtok_r(NULL, ",", &save_field)) {
			if (count == FIELD_COUNT)
				return -1;
			fields[count++] = trim(field);
		}
		if (count != FIELD_COUNT)
			return -1;
		for (char *letter = fields[0]; *letter; letter++)
			*letter = (char)tolower((unsigned char)*letter);
		const char *bdf = fields[0];
		if (strlen(bdf) == 16 && !strncmp(bdf, "00000000:", 9))
			bdf += 4;
		int card = -1;
		for (int index = 0; index < CARD_COUNT; index++)
			if (!strcmp(bdf, cmp_bdfs[index]))
				card = index;
		if (card < 0) {
			if (strstr(fields[1], "CMP"))
				return -1;
			continue;
		}
		if (seen[card] || strcmp(fields[1], "NVIDIA CMP 170HX") ||
		    strcmp(fields[2], "0x20C210DE"))
			return -1;
		seen[card] = true;
		struct card_sample *output = &sample->cards[card];
		double clock;
		if (decimal(fields[3], &output->core) ||
		    decimal(fields[4], &output->hbm) ||
		    decimal(fields[5], &output->utilization) ||
		    decimal(fields[6], &output->memory_mib) ||
		    decimal(fields[7], &clock) || clock < 0 || clock > 10000 ||
		    strlen(fields[8]) >= sizeof(output->pstate))
			return -1;
		output->clock = (int)clock;
		size_t pstate_length = strlen(fields[8]);
		if (fields[8][0] != 'P' || pstate_length < 2 ||
		    pstate_length > 3 ||
		    strspn(fields[8] + 1, "0123456789") != pstate_length - 1 ||
		    strtol(fields[8] + 1, NULL, 10) > 15)
			return -1;
		strcpy(output->pstate, fields[8]);
	}
	for (int card = 0; card < CARD_COUNT; card++)
		if (!seen[card])
			return -1;
	return 0;
}
int sample_validate(const struct config *config, const struct sample *sample,
		    double now)
{
	if (!isfinite(sample->timestamp) || now < sample->timestamp ||
	    now - sample->timestamp >= config->stale_s)
		return -1;
	for (int card = 0; card < CARD_COUNT; card++) {
		const struct card_sample *value = &sample->cards[card];
		if (!isfinite(value->core) || !isfinite(value->hbm) ||
		    value->core <= 0 || value->hbm <= 0 ||
		    value->core > GPU_TEMPERATURE_MAXIMUM ||
		    value->hbm > GPU_TEMPERATURE_MAXIMUM ||
		    !isfinite(value->utilization) || value->utilization < 0 ||
		    value->utilization > 100 || !isfinite(value->memory_mib) ||
		    value->memory_mib < 0 || value->memory_mib > 65536 ||
		    sample->rpm[card] < config->rpm_floor[card] ||
		    sample->rpm[card] > RPM_MAXIMUM)
			return -1;
	}
	return 0;
}
double curve_duty(const struct config *config, double temperature)
{
	if (temperature <= config->curve[0].temperature)
		return config->curve[0].duty;
	for (int point = 1; point < config->points; point++) {
		struct curve_point left = config->curve[point - 1],
				   right = config->curve[point];
		if (temperature <= right.temperature)
			return left.duty +
			       (right.duty - left.duty) *
				       (temperature - left.temperature) /
				       (right.temperature - left.temperature);
	}
	return DUTY_FULL;
}
void control_step(const struct config *config, struct control_state *state,
		  const struct sample *sample, double elapsed, double now,
		  int duty[CARD_COUNT], int clock_action[CARD_COUNT])
{
	bool emergency = false, all_idle = true, cool = true, rising = false,
	     was_quiet = state->quiet;
	for (int card = 0; card < CARD_COUNT; card++) {
		const struct card_sample *value = &sample->cards[card];
		emergency = emergency || value->core >= config->core_limit ||
			    value->hbm >= config->hbm_limit;
		bool busy = value->utilization > config->busy_util ||
			    value->memory_mib > config->busy_mib;
		all_idle = all_idle && value->utilization < config->busy_util &&
			   value->memory_mib < config->busy_mib;
		cool = cool && value->core <= config->quiet_core_limit &&
		       value->hbm <= config->quiet_hbm_limit;
		rising = rising || (state->quiet &&
				    (value->core > state->quiet_core[card] ||
				     value->hbm > state->quiet_hbm[card]));
		clock_action[card] = 0;
		if (busy) {
			state->idle_since[card] = 0;
			if (state->clock_state[card] != 1)
				clock_action[card] = 1;
		} else {
			if (!state->idle_since[card])
				state->idle_since[card] = now;
			if (now - state->idle_since[card] >= config->idle_s &&
			    state->clock_state[card] != -1)
				clock_action[card] = -1;
		}
	}
	if (!all_idle || !cool || rising || emergency) {
		state->all_idle_since = 0;
		state->quiet = false;
	} else {
		if (!state->all_idle_since)
			state->all_idle_since = now;
		if (!state->quiet &&
		    now - state->all_idle_since > config->quiet_after_s) {
			state->quiet = true;
			for (int card = 0; card < CARD_COUNT; card++) {
				state->quiet_core[card] =
					sample->cards[card].core;
				state->quiet_hbm[card] =
					sample->cards[card].hbm;
			}
		}
	}
	if (state->quiet)
		for (int card = 0; card < CARD_COUNT; card++) {
			state->quiet_core[card] = sample->cards[card].core;
			state->quiet_hbm[card] = sample->cards[card].hbm;
		}
	for (int fan = 0; fan < CARD_COUNT; fan++) {
		int card = config->fan_card[fan];
		double target = DUTY_FULL;
		if (card >= 0) {
			double temperature = fmax(sample->cards[card].core,
						  sample->cards[card].hbm);
			if (!state->initialized[fan]) {
				state->temperature[fan] = temperature;
				state->duty[fan] = DUTY_FULL;
			}
			if (temperature >= state->temperature[fan] ||
			    temperature <= state->temperature[fan] -
						   config->hysteresis_c)
				state->temperature[fan] = temperature;
			/* The BMC accepts 20%, but FAN3 settles at 1600 RPM there, below
			 * its unchanged 1800 RPM safety floor. Leave quiet-mode tach margin. */
			target = state->quiet ?
					 QUIET_DUTY_PERCENT :
					 fmax(config->floor_percent,
					      curve_duty(
						      config,
						      state->temperature[fan]));
		}
		if (!state->initialized[fan])
			state->duty[fan] = DUTY_FULL;
		double limit = config->slew_percent_s * elapsed;
		state->duty[fan] =
			emergency ?
				DUTY_FULL :
			(state->quiet || was_quiet) ?
				target :
				fmax(state->duty[fan] - limit,
				     fmin(state->duty[fan] + limit, target));
		state->initialized[fan] = true;
		duty[fan] = (int)ceil(state->duty[fan]);
	}
}
void bank_prepare(const int before[BANK_SIZE], int after[BANK_SIZE],
		  const int values[CARD_COUNT])
{
	memcpy(after, before, BANK_SIZE * sizeof(int));
	enum { FIRST_CMP_SLOT = 2 };
	for (int fan = 0; fan < CARD_COUNT; fan++)
		after[FIRST_CMP_SLOT + fan] = values[fan];
}
