#pragma once

#include <clap/clap.h>

extern "C" {
bool rt_amp_entry_init(const char* plugin_path);
void rt_amp_entry_deinit(void);
const void* rt_amp_entry_get_factory(const char* factory_id);
}
