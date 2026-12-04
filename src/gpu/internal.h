// Shared between gpu.c and enc.c only.
#pragma once
#include <cuda.h>

#include "gpu.h"

CUcontext gpu_cuda_ctx(gpu_ctx *g);
int gpu_verbose(gpu_ctx *g);
// The slot's CUarray and current slot size if a reader holds the slot, else NULL.
CUarray gpu_slot_array(gpu_ctx *g, int slot, uint32_t *width, uint32_t *height);
