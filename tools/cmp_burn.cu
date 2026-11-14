// SPDX-License-Identifier: AGPL-3.0-or-later
// cmp_burn: bounded full-load burn of ONE CMP 170HX, used by fan_remap.py to map fans under load.
// Build: nvcc -O3 -arch=sm_80 -o cmp_burn cmp_burn.cu -lnvidia-ml
// usage: cmp_burn PCI_BUS_ID SECONDS STOP_FILE CORE_ABORT_C HBM_ABORT_C ROUNDS
// Refuses any device that is not "NVIDIA CMP 170HX" at that bus id. Exits on the deadline, on the stop file, or as
// soon as its own NVML core/HBM temperature reaches an abort limit (exit 3). Prints one status line every 10 s.
#include <cuda_runtime.h>
#include <nvml.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { EXIT_OK = 0, EXIT_FAIL = 1, EXIT_USAGE = 2, EXIT_THERMAL = 3, NVML_MEMORY_TEMP_FIELD = 82 };
static const size_t BUFFER_BYTES = (size_t)4 << 30;
static const double STATUS_PERIOD_S = 10, GUARD_PERIOD_S = 0.5;

static double now_s(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

__global__ void burn(const uint4 *__restrict__ in, uint4 *__restrict__ out, size_t count, int rounds)
{
	size_t stride = (size_t)gridDim.x * blockDim.x;
	for (size_t i = (size_t)blockIdx.x * blockDim.x + threadIdx.x; i < count; i += stride) {
		uint4 v = in[i];
		float f = __uint_as_float((v.x & 0x007fffffu) | 0x3f800000u);
		for (int r = 0; r < rounds; r++) {
			v.x = v.x * 1664525u + (v.y ^ 1013904223u);
			v.y = v.y * 22695477u + (v.z ^ v.w);
			f = fmaf(f, 1.0000001f, 0.5f);
		}
		v.w ^= __float_as_uint(f);
		out[i] = v;
	}
}

static int read_temperatures(nvmlDevice_t device, unsigned *core, unsigned *hbm)
{
	nvmlFieldValue_t field;
	memset(&field, 0, sizeof(field));
	field.fieldId = NVML_MEMORY_TEMP_FIELD;
	if (nvmlDeviceGetTemperature(device, NVML_TEMPERATURE_GPU, core) != NVML_SUCCESS ||
	    nvmlDeviceGetFieldValues(device, 1, &field) != NVML_SUCCESS || field.nvmlReturn != NVML_SUCCESS)
		return -1;
	*hbm = field.valueType == NVML_VALUE_TYPE_UNSIGNED_INT ? field.value.uiVal : (unsigned)field.value.ullVal;
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 7) {
		fputs("usage: cmp_burn PCI_BUS_ID SECONDS STOP_FILE CORE_ABORT_C HBM_ABORT_C ROUNDS\n", stderr);
		return EXIT_USAGE;
	}
	const char *bus = argv[1], *stop_file = argv[3];
	double seconds = atof(argv[2]);
	unsigned core_abort = (unsigned)atoi(argv[4]), hbm_abort = (unsigned)atoi(argv[5]);
	int rounds = atoi(argv[6]);
	if (seconds <= 0 || seconds > 7200 || core_abort < 40 || core_abort > 85 || hbm_abort < 40 || hbm_abort > 95 ||
	    rounds < 0 || rounds > 4096)
		return EXIT_USAGE;
	setvbuf(stdout, NULL, _IOLBF, 0);
	nvmlDevice_t nvml_device;
	char name[96];
	if (nvmlInit_v2() != NVML_SUCCESS || nvmlDeviceGetHandleByPciBusId_v2(bus, &nvml_device) != NVML_SUCCESS ||
	    nvmlDeviceGetName(nvml_device, name, sizeof(name)) != NVML_SUCCESS || strcmp(name, "NVIDIA CMP 170HX")) {
		fprintf(stderr, "refused: %s is not an NVML-visible NVIDIA CMP 170HX\n", bus);
		return EXIT_FAIL;
	}
	unsigned core = 0, hbm = 0;
	if (read_temperatures(nvml_device, &core, &hbm) || core >= core_abort || hbm >= hbm_abort) {
		fprintf(stderr, "refused: temperature unavailable or already at limit (core %u hbm %u)\n", core, hbm);
		return EXIT_THERMAL;
	}
	int device;
	cudaDeviceProp properties;
	if (cudaDeviceGetByPCIBusId(&device, bus) != cudaSuccess || cudaSetDevice(device) != cudaSuccess ||
	    cudaGetDeviceProperties(&properties, device) != cudaSuccess || strcmp(properties.name, name)) {
		fprintf(stderr, "refused: CUDA device for %s missing or name mismatch\n", bus);
		return EXIT_FAIL;
	}
	uint4 *a, *b;
	size_t count = BUFFER_BYTES / sizeof(uint4);
	if (cudaMalloc(&a, BUFFER_BYTES) != cudaSuccess || cudaMalloc(&b, BUFFER_BYTES) != cudaSuccess ||
	    cudaMemset(a, 0x5a, BUFFER_BYTES) != cudaSuccess) {
		fputs("allocation failed\n", stderr);
		return EXIT_FAIL;
	}
	int blocks = properties.multiProcessorCount * 8, threads = 256;
	double start = now_s(), deadline = start + seconds, next_status = start, next_guard = start;
	unsigned long long launches = 0;
	unsigned peak_core = core, peak_hbm = hbm;
	int result = EXIT_OK;
	printf("start bus=%s sms=%d rounds=%d seconds=%.0f core=%u hbm=%u\n", bus, properties.multiProcessorCount,
	       rounds, seconds, core, hbm);
	for (;;) {
		for (int k = 0; k < 4; k++, launches++)
			burn<<<blocks, threads>>>(launches & 1 ? b : a, launches & 1 ? a : b, count, rounds);
		if (cudaDeviceSynchronize() != cudaSuccess) {
			fprintf(stderr, "kernel failed: %s\n", cudaGetErrorString(cudaGetLastError()));
			result = EXIT_FAIL;
			break;
		}
		double t = now_s();
		if (t >= next_guard) {
			next_guard = t + GUARD_PERIOD_S;
			if (read_temperatures(nvml_device, &core, &hbm)) {
				fputs("abort: temperature read failed\n", stderr);
				result = EXIT_THERMAL;
				break;
			}
			peak_core = core > peak_core ? core : peak_core;
			peak_hbm = hbm > peak_hbm ? hbm : peak_hbm;
			if (core >= core_abort || hbm >= hbm_abort) {
				printf("abort: thermal limit core=%u hbm=%u\n", core, hbm);
				result = EXIT_THERMAL;
				break;
			}
			if (!access(stop_file, F_OK)) {
				printf("stop file seen\n");
				break;
			}
		}
		if (t >= next_status) {
			unsigned milliwatts = 0;
			nvmlDeviceGetPowerUsage(nvml_device, &milliwatts);
			printf("t=%.0f launches=%llu core=%u hbm=%u power_w=%.1f\n", t - start, launches, core, hbm,
			       milliwatts / 1000.0);
			next_status = t + STATUS_PERIOD_S;
		}
		if (t >= deadline)
			break;
	}
	printf("end t=%.0f launches=%llu peak_core=%u peak_hbm=%u result=%d\n", now_s() - start, launches, peak_core,
	       peak_hbm, result);
	cudaFree(a);
	cudaFree(b);
	nvmlShutdown();
	return result;
}
