#pragma once

#include <clap/clap.h>

#include <cstddef>
#include <cstdint>

namespace rt_amp {

namespace ui {
class UiHostBridge;
class StandaloneAudioBridge;
}  // namespace ui

const clap_plugin_descriptor_t* get_plugin_descriptor() noexcept;
const clap_plugin_t* create_plugin(const clap_host_t* host) noexcept;
ui::UiHostBridge* get_ui_bridge(const clap_plugin_t* plugin) noexcept;
ui::UiHostBridge* get_ui_bridge_for_test(const clap_plugin_t* plugin) noexcept;

void attach_standalone_audio_bridge(const clap_plugin_t* plugin,
                                    ui::StandaloneAudioBridge* audio_bridge) noexcept;
void push_external_midi_message(const clap_plugin_t* plugin, uint8_t status, uint8_t data1,
                                uint8_t data2) noexcept;
void drain_external_midi_on_main_thread(const clap_plugin_t* plugin) noexcept;
void set_standalone_resize_callback(const clap_plugin_t* plugin,
                                    void (*cb)(void* ctx, uint32_t w, uint32_t h),
                                    void* ctx) noexcept;
bool parse_namstage_rig_deep_link(const char* uri, char* out_slug, size_t out_cap) noexcept;
void open_community_rig_by_slug(const clap_plugin_t* plugin, const char* slug) noexcept;

}  // namespace rt_amp
