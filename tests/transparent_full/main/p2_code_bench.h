#pragma once
#include "willos/runtime/runtime.h"
extern const will_code_manifest_t will_pages;
extern const will_code_catalog_t will_pages_catalog;
extern const will_code_footer_manifest_t will_footer_manifest;
bool p2_code_config(will_runtime_config_t *,unsigned);
bool p2_code_command(will_runtime_t *,unsigned,const char *);
