#pragma once
#include "willos/runtime/runtime.h"
extern const will_code_manifest_t will_pages;
extern const will_code_catalog_t will_pages_catalog;
const will_runtime_code_t *will_kernel_code_images(unsigned *count);
bool kernel_code_config(will_runtime_config_t *config,unsigned id);
bool will_kernel_code_bench(will_runtime_t *rt,unsigned mode,unsigned sample);
bool will_kernel_code_nested(will_runtime_t *rt,unsigned mode,unsigned sample,will_mem_ref_t ref);
bool kernel_code_command(will_runtime_t *rt,unsigned id,const char *cmd);
bool kernel_code_provider_stats(will_runtime_t *rt);
