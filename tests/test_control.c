/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "../src/thermal.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#define CHECK(condition)                                           \
	do {                                                       \
		if (!(condition)) {                                \
			fprintf(stderr, "line %d: %s\n", __LINE__, \
				#condition);                       \
			exit(1);                                   \
		}                                                  \
	} while (0)
static struct sample cool_sample(void)
{
	struct sample sample = { .timestamp = 100 };
	for (int card = 0; card < CARD_COUNT; card++) {
		sample.cards[card] = (struct card_sample){ .core = 40,
							   .hbm = 50,
							   .memory_mib = 0 };
		sample.rpm[card] = 3000;
	}
	return sample;
}
int main(void)
{
	struct config config;
	CHECK(config_load("config/thermal.conf", &config) == 0);
	for (int fan = 0; fan < CARD_COUNT; fan++)
		config.fan_card[fan] = fan;
	CHECK(curve_duty(&config, 0) == 40);
	CHECK(curve_duty(&config, 60) == 47.5);
	CHECK(curve_duty(&config, 80) == 100);
	CHECK(curve_duty(&config, 100) == 100);
	struct sample sample = cool_sample();
	CHECK(sample_validate(&config, &sample, 101) == 0);
	CHECK(sample_validate(&config, &sample, 112) != 0);
	CHECK(sample_validate(&config, &sample, 99) != 0);
	for (int fan = 0; fan < CARD_COUNT; fan++) {
		sample.rpm[fan] = config.rpm_floor[fan] - 1;
		CHECK(sample_validate(&config, &sample, 101) != 0);
		sample.rpm[fan] = config.rpm_floor[fan];
		CHECK(sample_validate(&config, &sample, 101) == 0);
		sample.rpm[fan] = 3000;
	}
	double bad_values[] = { NAN, INFINITY, -1, 0, 126 };
	for (unsigned value = 0;
	     value < sizeof(bad_values) / sizeof(bad_values[0]); value++) {
		sample.cards[0].core = bad_values[value];
		CHECK(sample_validate(&config, &sample, 101) != 0);
		sample = cool_sample();
		sample.cards[1].hbm = bad_values[value];
		CHECK(sample_validate(&config, &sample, 101) != 0);
		sample = cool_sample();
	}
	struct control_state state = { 0 };
	int duty[CARD_COUNT], action[CARD_COUNT];
	control_step(&config, &state, &sample, 2, 100, duty, action);
	CHECK(duty[0] == 96);
	CHECK(action[0] == 0);
	control_step(&config, &state, &sample, 60, 160, duty, action);
	CHECK(duty[0] == 40);
	CHECK(action[0] == -1);
	for (int card = 0; card < CARD_COUNT; card++)
		state.clock_state[card] = action[card];
	control_step(&config, &state, &sample, 2, 162, duty, action);
	CHECK(action[0] == 0);
	sample.cards[0].memory_mib = 1025;
	control_step(&config, &state, &sample, 2, 164, duty, action);
	CHECK(action[0] == 1);
	state.clock_state[0] = 1;
	sample.cards[0].memory_mib = 0;
	sample.cards[0].utilization = 11;
	control_step(&config, &state, &sample, 2, 166, duty, action);
	CHECK(action[0] == 0);
	CHECK(state.idle_since[0] == 0);
	sample.cards[0].utilization = 0;
	control_step(&config, &state, &sample, 2, 168, duty, action);
	control_step(&config, &state, &sample, 2, 227, duty, action);
	CHECK(action[0] == 0);
	control_step(&config, &state, &sample, 2, 228, duty, action);
	CHECK(action[0] == -1);
	sample.cards[0].core = 65;
	sample.cards[0].hbm = 60;
	control_step(&config, &state, &sample, 2, 230, duty, action);
	CHECK(duty[0] == 44); /* rising slew */
	control_step(&config, &state, &sample, 10, 240, duty, action);
	CHECK(duty[0] == 55);
	sample.cards[0].core = 64;
	control_step(&config, &state, &sample, 2, 242, duty, action);
	CHECK(duty[0] == 55);
	sample.cards[0].core = 63;
	control_step(&config, &state, &sample, 2, 244, duty, action);
	CHECK(duty[0] == 52);
	for (int card = 0; card < CARD_COUNT; card++)
		for (int kind = 0; kind < 2; kind++) {
			sample = cool_sample();
			if (kind)
				sample.cards[card].hbm = 95;
			else
				sample.cards[card].core = 85;
			control_step(&config, &state, &sample, 0, 250, duty,
				     action);
			for (int fan = 0; fan < CARD_COUNT; fan++)
				CHECK(duty[fan] == 100);
		}
	sample = cool_sample();
	config.fan_card[0] = -1;
	control_step(&config, &state, &sample, 60, 310, duty, action);
	CHECK(duty[0] == 100);
	CHECK(duty[1] == 40);
	config.floor_percent = 60;
	control_step(&config, &state, &sample, 60, 370, duty, action);
	CHECK(duty[1] == 60);
	int before[BANK_SIZE], after[BANK_SIZE],
		values[CARD_COUNT] = { 40, 50, 60, 70 };
	for (int slot = 0; slot < BANK_SIZE; slot++)
		before[slot] = slot;
	bank_prepare(before, after, values);
	for (int slot = 0; slot < BANK_SIZE; slot++)
		CHECK(after[slot] == (slot >= 2 && slot <= 5 ?
					      values[slot - 2] :
					      before[slot]));
	char inventory[] =
		"00000000:01:00.0, NVIDIA CMP 170HX, 0x20C210DE, 40, 50, 0, 1025, 1485, P0\n"
		"00000000:41:00.0, NVIDIA CMP 170HX, 0x20C210DE, 41, 51, 11, 0, 1485, P0\n"
		"00000000:81:00.0, NVIDIA RTX PRO 6000, 0x2BB110DE, 31, N/A, 0, 95581, 180, P8\n"
		"00000000:82:00.0, NVIDIA CMP 170HX, 0x20C210DE, 42, 52, 0, 0, 1485, P0\n"
		"00000000:C1:00.0, NVIDIA CMP 170HX, 0x20C210DE, 43, 53, 0, 0, 1485, P0\n";
	char copy[sizeof(inventory)];
	strcpy(copy, inventory);
	CHECK(sample_parse(copy, &sample) == 0);
	CHECK(sample.cards[3].hbm == 53);
	CHECK(sample.cards[0].memory_mib == 1025);
	strcpy(copy, inventory);
	*strrchr(copy, '\n') = 0;
	*strrchr(copy, '\n') = 0;
	CHECK(sample_parse(copy, &sample) != 0);
	strcpy(copy, inventory);
	memcpy(strstr(copy, "170HX"), "PROXX", 5);
	CHECK(sample_parse(copy, &sample) != 0);
	strcpy(copy, inventory);
	memcpy(strstr(copy, "0x20C210DE"), "0x2BB110DE", 10);
	CHECK(sample_parse(copy, &sample) != 0);
	struct control_state quiet_state = { 0 };
	config.floor_percent = 40;
	config.fan_card[0] = 0;
	sample = cool_sample();
	control_step(&config, &quiet_state, &sample, 2, 100, duty, action);
	control_step(&config, &quiet_state, &sample, 300, 400, duty, action);
	CHECK(!quiet_state.quiet);
	control_step(&config, &quiet_state, &sample, 2, 402, duty, action);
	CHECK(quiet_state.quiet);
	for (int fan = 0; fan < CARD_COUNT; fan++)
		CHECK(duty[fan] == 30);
	sample.cards[2].hbm = 51;
	control_step(&config, &quiet_state, &sample, 0, 404, duty, action);
	CHECK(!quiet_state.quiet);
	for (int fan = 0; fan < CARD_COUNT; fan++)
		CHECK(duty[fan] >= 40);
	control_step(&config, &quiet_state, &sample, 2, 406, duty, action);
	CHECK(!quiet_state.quiet);
	control_step(&config, &quiet_state, &sample, 301, 707, duty, action);
	CHECK(quiet_state.quiet);
	sample.cards[1].memory_mib = 1025;
	control_step(&config, &quiet_state, &sample, 0, 709, duty, action);
	CHECK(!quiet_state.quiet);
	CHECK(duty[0] >= 40);
	CHECK(action[1] == 1);
	sample = cool_sample();
	sample.cards[0].memory_mib = 1024;
	control_step(&config, &quiet_state, &sample, 301, 1010, duty, action);
	CHECK(!quiet_state.quiet);
	sample = cool_sample();
	sample.cards[0].core = 51;
	control_step(&config, &quiet_state, &sample, 301, 1311, duty, action);
	CHECK(!quiet_state.quiet);
	sample = cool_sample();
	control_step(&config, &quiet_state, &sample, 2, 1313, duty, action);
	control_step(&config, &quiet_state, &sample, 301, 1614, duty, action);
	CHECK(quiet_state.quiet);
	sample.cards[3].core = 85;
	control_step(&config, &quiet_state, &sample, 0, 1616, duty, action);
	CHECK(!quiet_state.quiet);
	for (int fan = 0; fan < CARD_COUNT; fan++)
		CHECK(duty[fan] == 100);
	puts("PASS quiet: strictly more than five minutes, 30%, immediate busy/temperature exit, hot refusal, emergency");
	puts("PASS control: curve, slew, hysteresis, measured floors, every-card 85/95 override, idle/busy, stale,");
	puts("invalid temperatures, RPM loss, bank preservation, missing/wrong model/SKU, PRO exclusion");
	return 0;
}
