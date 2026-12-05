// libcuda.so.1, opened at runtime (see cuda_dl.c).
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Opens libcuda.so.1 and looks up the functions gpu.c and enc.c use, once per process.
// 0 on success; -1 with the reason in err (no NVIDIA driver, usually).
int ld_cuda_load(char *err, size_t errlen);

#ifdef __cplusplus
}
#endif
