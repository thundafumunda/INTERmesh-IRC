#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void* lv_mem_psram_alloc(size_t size);
void  lv_mem_psram_free(void* p);
void* lv_mem_psram_realloc(void* p, size_t size);
#ifdef __cplusplus
}
#endif
