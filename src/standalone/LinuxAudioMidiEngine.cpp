#include "standalone/LinuxAudioMidiEngine.h"

#include "assets/UserDataMigration.h"
#include "plugin/rt_amp_plugin.h"

#include <alsa/asoundlib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rt_amp::standalone {
namespace {

struct AlsaPcmDevice {
  std::string id;
  std::string name;
};

struct AlsaMidiDevice {
  std::string id;
  std::string name;
  bool enabled = true;
  snd_rawmidi_t* handle = nullptr;
  std::atomic<uint64_t> last_msg_ms{0};
};

uint64_t steady_ms_now() noexcept {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

std::filesystem::path prefs_file_path() {
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg != '\0') {
    return std::filesystem::path(xdg) / "Reapertips" / "NamStage" / "standalone_linux_prefs.json";
  }
  const char* home = std::getenv("HOME");
  std::filesystem::path base =
      home ? (std::filesystem::path(home) / ".config") : std::filesystem::current_path();
  return base / "Reapertips" / "NamStage" / "standalone_linux_prefs.json";
}

std::vector<AlsaPcmDevice> enumerate_alsa_pcm(bool capture) {
  std::vector<AlsaPcmDevice> out;
  out.push_back({"default", capture ? "System Default Input" : "System Default Output"});

  void** hints = nullptr;
  if (snd_device_name_hint(-1, "pcm", &hints) != 0 || !hints) return out;

  const char* want_io = capture ? "Input" : "Output";
  for (void** n = hints; *n != nullptr; ++n) {
    char* name = snd_device_name_get_hint(*n, "NAME");
    char* desc = snd_device_name_get_hint(*n, "DESC");
    char* ioid = snd_device_name_get_hint(*n, "IOID");

    const bool io_ok = (!ioid || std::strcmp(ioid, want_io) == 0);
    if (io_ok && name && *name != '\0' && std::strcmp(name, "null") != 0 &&
        std::strcmp(name, "default") != 0) {
      const std::string id_str(name);
      if (id_str.rfind("plughw:", 0) == 0 || id_str.rfind("hw:", 0) == 0 ||
          id_str.rfind("pipewire", 0) == 0 || id_str.rfind("pulse", 0) == 0 ||
          id_str.rfind("sysdefault", 0) == 0) {
        std::string label = id_str;
        if (desc && *desc != '\0') {
          std::string d(desc);
          const size_t nl = d.find('\n');
          if (nl != std::string::npos) d.resize(nl);
          label = d + " (" + id_str + ")";
        }
        out.push_back({id_str, label});
      }
    }

    if (name) std::free(name);
    if (desc) std::free(desc);
    if (ioid) std::free(ioid);
  }
  snd_device_name_free_hint(hints);
  return out;
}

std::vector<std::pair<std::string, std::string>> enumerate_alsa_rawmidi_inputs() {
  std::vector<std::pair<std::string, std::string>> out;
  int card = -1;
  while (snd_card_next(&card) >= 0 && card >= 0) {
    snd_ctl_t* ctl = nullptr;
    const std::string card_id = "hw:" + std::to_string(card);
    if (snd_ctl_open(&ctl, card_id.c_str(), 0) < 0 || !ctl) continue;
    int dev = -1;
    while (snd_ctl_rawmidi_next_device(ctl, &dev) >= 0 && dev >= 0) {
      snd_rawmidi_info_t* info = nullptr;
      snd_rawmidi_info_alloca(&info);
      snd_rawmidi_info_set_device(info, static_cast<unsigned int>(dev));
      snd_rawmidi_info_set_stream(info, SND_RAWMIDI_STREAM_INPUT);
      if (snd_ctl_rawmidi_info(ctl, info) < 0) continue;
      const unsigned int sub_count = snd_rawmidi_info_get_subdevices_count(info);
      for (unsigned int sub = 0; sub < std::max(1u, sub_count); ++sub) {
        snd_rawmidi_info_set_subdevice(info, sub);
        if (snd_ctl_rawmidi_info(ctl, info) < 0) continue;
        const std::string dev_str =
            "hw:" + std::to_string(card) + "," + std::to_string(dev) + "," + std::to_string(sub);
        const char* nm = snd_rawmidi_info_get_subdevice_name(info);
        if (!nm || !*nm) nm = snd_rawmidi_info_get_name(info);
        out.emplace_back(dev_str, (nm && *nm) ? std::string(nm) : dev_str);
      }
    }
    snd_ctl_close(ctl);
  }
  return out;
}

bool configure_alsa_pcm(snd_pcm_t* pcm, unsigned int& sample_rate, unsigned int& buffer_frames,
                        unsigned int& channels) {
  snd_pcm_hw_params_t* hw = nullptr;
  snd_pcm_hw_params_alloca(&hw);
  if (snd_pcm_hw_params_any(pcm, hw) < 0) return false;
  if (snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED) < 0) return false;
  if (snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_FLOAT_LE) < 0) return false;

  unsigned int ch = channels;
  if (snd_pcm_hw_params_set_channels_near(pcm, hw, &ch) < 0) return false;
  channels = std::max(1u, ch);

  unsigned int sr = sample_rate;
  if (snd_pcm_hw_params_set_rate_near(pcm, hw, &sr, nullptr) < 0) return false;
  sample_rate = sr;

  snd_pcm_uframes_t period = buffer_frames;
  snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, nullptr);
  snd_pcm_uframes_t buf = period * 2u;
  snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buf);
  buffer_frames = static_cast<unsigned int>(std::clamp<snd_pcm_uframes_t>(period, 32u, 2048u));

  if (snd_pcm_hw_params(pcm, hw) < 0) return false;
  return snd_pcm_prepare(pcm) >= 0;
}

}  // namespace

struct LinuxAudioMidiEngine::Impl {
  const clap_plugin_t* plugin = nullptr;
  std::mutex state_mu;

  std::vector<AlsaPcmDevice> input_devices;
  std::vector<AlsaPcmDevice> output_devices;
  int active_input_idx = -1;
  int active_input_channel = 0;
  int active_output_idx = 0;
  int sample_rate = 48000;
  int buffer_size = 128;
  std::string saved_input_id;
  std::string saved_output_id;
  std::string last_preset_id;
  bool audio_setup_completed = false;

  std::vector<std::unique_ptr<AlsaMidiDevice>> midi_devices;
  std::atomic<float> raw_input_peak{0.0f};
  std::atomic<int> test_tone_samples{0};
  double test_tone_phase = 0.0;

  std::atomic<bool> running{false};
  std::thread audio_thread;
  std::thread midi_thread;

  void load_prefs() {
    std::ifstream ifs(prefs_file_path());
    if (!ifs) return;
    try {
      const auto j = nlohmann::json::parse(ifs);
      saved_input_id = j.value("input_id", std::string{});
      saved_output_id = j.value("output_id", std::string{});
      active_input_channel = std::clamp(j.value("input_channel", 0), 0, 7);
      sample_rate = std::clamp(j.value("sample_rate", 48000), 44100, 96000);
      buffer_size = std::clamp(j.value("buffer_size", 128), 16, 1024);
      last_preset_id = j.value("last_preset_id", std::string{});
      audio_setup_completed = j.value("audio_setup_completed", false);
    } catch (...) {
    }
  }

  void save_prefs() {
    nlohmann::json j;
    j["input_id"] = (active_input_idx >= 0 &&
                     static_cast<size_t>(active_input_idx) < input_devices.size())
                        ? input_devices[static_cast<size_t>(active_input_idx)].id
                        : std::string{};
    j["output_id"] = (active_output_idx >= 0 &&
                      static_cast<size_t>(active_output_idx) < output_devices.size())
                         ? output_devices[static_cast<size_t>(active_output_idx)].id
                         : std::string{};
    j["input_channel"] = active_input_channel;
    j["sample_rate"] = sample_rate;
    j["buffer_size"] = buffer_size;
    j["last_preset_id"] = last_preset_id;
    j["audio_setup_completed"] = audio_setup_completed;

    const auto p = prefs_file_path();
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::trunc);
    if (ofs) ofs << j.dump(2);
  }

  void scan_devices() {
    input_devices = enumerate_alsa_pcm(true);
    output_devices = enumerate_alsa_pcm(false);

    active_output_idx = output_devices.empty() ? -1 : 0;
    for (size_t i = 0; i < output_devices.size(); ++i) {
      if (output_devices[i].id == saved_output_id) {
        active_output_idx = static_cast<int>(i);
        break;
      }
    }

    active_input_idx = -1;
    if (audio_setup_completed && !saved_input_id.empty()) {
      for (size_t i = 0; i < input_devices.size(); ++i) {
        if (input_devices[i].id == saved_input_id) {
          active_input_idx = static_cast<int>(i);
          break;
        }
      }
    }

    // MIDI devices
    for (auto& m : midi_devices) {
      if (m && m->handle) {
        snd_rawmidi_close(m->handle);
        m->handle = nullptr;
      }
    }
    midi_devices.clear();
    for (const auto& [id, name] : enumerate_alsa_rawmidi_inputs()) {
      auto md = std::make_unique<AlsaMidiDevice>();
      md->id = id;
      md->name = name;
      md->enabled = true;
      snd_rawmidi_open(&md->handle, nullptr, id.c_str(), SND_RAWMIDI_NONBLOCK);
      midi_devices.push_back(std::move(md));
    }
  }

  void audio_loop() {
    std::string out_id;
    std::string in_id;
    unsigned int sr = 48000;
    unsigned int frames = 128;
    int in_ch_sel = 0;
    {
      std::lock_guard<std::mutex> lk(state_mu);
      if (active_output_idx >= 0 &&
          static_cast<size_t>(active_output_idx) < output_devices.size()) {
        out_id = output_devices[static_cast<size_t>(active_output_idx)].id;
      }
      if (active_input_idx >= 0 &&
          static_cast<size_t>(active_input_idx) < input_devices.size()) {
        in_id = input_devices[static_cast<size_t>(active_input_idx)].id;
      }
      sr = static_cast<unsigned int>(sample_rate);
      frames = static_cast<unsigned int>(buffer_size);
      in_ch_sel = active_input_channel;
    }

    snd_pcm_t* pcm_out = nullptr;
    unsigned int out_ch = 2;
    if (!out_id.empty() &&
        snd_pcm_open(&pcm_out, out_id.c_str(), SND_PCM_STREAM_PLAYBACK, 0) >= 0) {
      if (!configure_alsa_pcm(pcm_out, sr, frames, out_ch)) {
        snd_pcm_close(pcm_out);
        pcm_out = nullptr;
      }
    }

    snd_pcm_t* pcm_in = nullptr;
    unsigned int in_ch = 2;
    if (!in_id.empty() &&
        snd_pcm_open(&pcm_in, in_id.c_str(), SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK) >= 0) {
      unsigned int in_sr = sr;
      unsigned int in_frames = frames;
      if (!configure_alsa_pcm(pcm_in, in_sr, in_frames, in_ch)) {
        snd_pcm_close(pcm_in);
        pcm_in = nullptr;
      }
    }

    const uint32_t block = std::clamp<uint32_t>(frames, 32u, 2048u);
    bool plugin_active = false;
    if (plugin && plugin->activate) {
      plugin_active = plugin->activate(plugin, static_cast<double>(sr), 1u, block);
      if (plugin_active && plugin->start_processing) {
        plugin->start_processing(plugin);
      }
    }

    std::vector<float> in_interleaved(block * std::max(1u, in_ch), 0.0f);
    std::vector<float> out_interleaved(block * std::max(1u, out_ch), 0.0f);
    std::vector<float> in_l(block, 0.0f);
    std::vector<float> in_r(block, 0.0f);
    std::vector<float> out_l(block, 0.0f);
    std::vector<float> out_r(block, 0.0f);

    float* in_ptrs[2] = {in_l.data(), in_r.data()};
    float* out_ptrs[2] = {out_l.data(), out_r.data()};

    clap_input_events_t in_ev{};
    in_ev.ctx = nullptr;
    in_ev.size = [](const clap_input_events_t*) -> uint32_t { return 0u; };
    in_ev.get = [](const clap_input_events_t*, uint32_t) -> const clap_event_header_t* {
      return nullptr;
    };

    clap_output_events_t out_ev{};
    out_ev.ctx = nullptr;
    out_ev.try_push = [](const clap_output_events_t*, const clap_event_header_t*) -> bool {
      return true;
    };

    int64_t steady_time = 0;

    while (running.load(std::memory_order_acquire)) {
      std::fill(in_l.begin(), in_l.end(), 0.0f);
      std::fill(in_r.begin(), in_r.end(), 0.0f);

      if (pcm_in) {
        const snd_pcm_sframes_t got = snd_pcm_readi(pcm_in, in_interleaved.data(), block);
        if (got > 0) {
          const size_t n = std::min<size_t>(static_cast<size_t>(got), block);
          float peak = 0.0f;
          const unsigned int ch = std::clamp<unsigned int>(
              static_cast<unsigned int>(in_ch_sel), 0u, std::max(1u, in_ch) - 1u);
          for (size_t i = 0; i < n; ++i) {
            const float s = in_interleaved[i * in_ch + ch];
            in_l[i] = s;
            in_r[i] = s;
            peak = std::max(peak, std::abs(s));
          }
          raw_input_peak.store(peak, std::memory_order_relaxed);
        } else if (got == -EPIPE) {
          snd_pcm_prepare(pcm_in);
        }
      } else {
        raw_input_peak.store(0.0f, std::memory_order_relaxed);
      }

      int tone_rem = test_tone_samples.load(std::memory_order_relaxed);
      if (tone_rem > 0) {
        const int n = std::min<int>(tone_rem, static_cast<int>(block));
        const double inc = 2.0 * 3.14159265358979323846 * 440.0 / static_cast<double>(sr);
        for (int i = 0; i < n; ++i) {
          const float s = static_cast<float>(0.22 * std::sin(test_tone_phase));
          test_tone_phase += inc;
          in_l[static_cast<size_t>(i)] += s;
          in_r[static_cast<size_t>(i)] += s;
        }
        test_tone_samples.fetch_sub(n, std::memory_order_relaxed);
      }

      if (plugin_active && plugin && plugin->process) {
        clap_audio_buffer_t ab_in{};
        ab_in.data32 = in_ptrs;
        ab_in.channel_count = 2u;

        clap_audio_buffer_t ab_out{};
        ab_out.data32 = out_ptrs;
        ab_out.channel_count = 2u;

        clap_process_t proc{};
        proc.steady_time = steady_time;
        proc.frames_count = block;
        proc.audio_inputs = &ab_in;
        proc.audio_inputs_count = 1u;
        proc.audio_outputs = &ab_out;
        proc.audio_outputs_count = 1u;
        proc.in_events = &in_ev;
        proc.out_events = &out_ev;

        plugin->process(plugin, &proc);
        steady_time += static_cast<int64_t>(block);
      } else {
        std::fill(out_l.begin(), out_l.end(), 0.0f);
        std::fill(out_r.begin(), out_r.end(), 0.0f);
      }

      if (pcm_out) {
        for (size_t i = 0; i < block; ++i) {
          if (out_ch >= 2u) {
            out_interleaved[i * out_ch] = out_l[i];
            out_interleaved[i * out_ch + 1u] = out_r[i];
            for (unsigned int c = 2u; c < out_ch; ++c) out_interleaved[i * out_ch + c] = 0.0f;
          } else {
            out_interleaved[i] = 0.5f * (out_l[i] + out_r[i]);
          }
        }
        const snd_pcm_sframes_t written = snd_pcm_writei(pcm_out, out_interleaved.data(), block);
        if (written == -EPIPE) {
          snd_pcm_prepare(pcm_out);
        } else if (written < 0) {
          snd_pcm_recover(pcm_out, static_cast<int>(written), 1);
        }
      } else {
        // Headless/no-soundcard fallback pacing so standalone stays responsive on silent VMs.
        const auto sleep_us =
            static_cast<int64_t>(static_cast<double>(block) * 1000000.0 / static_cast<double>(sr));
        std::this_thread::sleep_for(std::chrono::microseconds(std::max<int64_t>(500, sleep_us)));
      }
    }

    if (plugin_active && plugin) {
      if (plugin->stop_processing) plugin->stop_processing(plugin);
      if (plugin->deactivate) plugin->deactivate(plugin);
    }
    if (pcm_in) snd_pcm_close(pcm_in);
    if (pcm_out) snd_pcm_close(pcm_out);
  }

  void midi_loop() {
    uint8_t buf[64]{};
    while (running.load(std::memory_order_acquire)) {
      bool any = false;
      {
        std::lock_guard<std::mutex> lk(state_mu);
        for (auto& m : midi_devices) {
          if (!m || !m->enabled || !m->handle) continue;
          const ssize_t n = snd_rawmidi_read(m->handle, buf, sizeof(buf));
          if (n > 0) {
            any = true;
            m->last_msg_ms.store(steady_ms_now(), std::memory_order_relaxed);
            for (ssize_t i = 0; i + 2 < n;) {
              if ((buf[i] & 0x80u) == 0u) {
                ++i;
                continue;
              }
              const uint8_t st = buf[i];
              const uint8_t d1 = buf[i + 1];
              const uint8_t d2 = buf[i + 2];
              rt_amp::push_external_midi_message(plugin, st, d1, d2);
              i += 3;
            }
          }
        }
      }
      if (!any) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
  }

  void restart_audio() {
    const bool was_running = running.exchange(false, std::memory_order_acq_rel);
    if (audio_thread.joinable()) audio_thread.join();
    if (midi_thread.joinable()) midi_thread.join();
    if (was_running) {
      running.store(true, std::memory_order_release);
      audio_thread = std::thread([this]() { audio_loop(); });
      midi_thread = std::thread([this]() { midi_loop(); });
    }
  }
};

LinuxAudioMidiEngine::LinuxAudioMidiEngine(const clap_plugin_t* plugin)
    : impl_(std::make_unique<Impl>()) {
  impl_->plugin = plugin;
  impl_->load_prefs();
  impl_->scan_devices();
}

LinuxAudioMidiEngine::~LinuxAudioMidiEngine() { stop(); }

bool LinuxAudioMidiEngine::start() {
  if (impl_->running.load(std::memory_order_acquire)) return true;
  impl_->running.store(true, std::memory_order_release);
  impl_->audio_thread = std::thread([this]() { impl_->audio_loop(); });
  impl_->midi_thread = std::thread([this]() { impl_->midi_loop(); });
  return true;
}

void LinuxAudioMidiEngine::stop() {
  impl_->running.store(false, std::memory_order_release);
  if (impl_->audio_thread.joinable()) impl_->audio_thread.join();
  if (impl_->midi_thread.joinable()) impl_->midi_thread.join();
  std::lock_guard<std::mutex> lk(impl_->state_mu);
  for (auto& m : impl_->midi_devices) {
    if (m && m->handle) {
      snd_rawmidi_close(m->handle);
      m->handle = nullptr;
    }
  }
}

std::string LinuxAudioMidiEngine::saved_last_preset_id() const {
  std::lock_guard<std::mutex> lk(impl_->state_mu);
  return impl_->last_preset_id;
}

void LinuxAudioMidiEngine::save_last_preset_id(const std::string& preset_id) {
  std::lock_guard<std::mutex> lk(impl_->state_mu);
  impl_->last_preset_id = preset_id;
  impl_->save_prefs();
}

void LinuxAudioMidiEngine::read_state(ui::StandaloneAudioState& out) {
  std::lock_guard<std::mutex> lk(impl_->state_mu);
  out.is_standalone = true;
  out.input_devices.clear();
  for (const auto& d : impl_->input_devices) out.input_devices.push_back(d.name);
  out.active_input_device = impl_->active_input_idx;
  out.input_channels = {"Input 1", "Input 2"};
  out.active_input_channel = std::clamp(impl_->active_input_channel, 0, 1);

  out.output_devices.clear();
  for (const auto& d : impl_->output_devices) out.output_devices.push_back(d.name);
  out.active_output_device = impl_->active_output_idx;

  out.sample_rates = {44100, 48000, 88200, 96000};
  out.active_sample_rate = impl_->sample_rate;
  out.buffer_sizes = {16, 32, 64, 128, 256, 512};
  out.active_buffer_size = impl_->buffer_size;
  out.recommended_buffer_size = (std::thread::hardware_concurrency() >= 8u) ? 64 : 128;

  out.raw_input_peak = impl_->raw_input_peak.load(std::memory_order_relaxed);
  out.input_muted = (impl_->active_input_idx < 0);
  out.feedback_risk = false;
  out.auto_muted_feedback = false;
  out.needs_first_launch_setup = !impl_->audio_setup_completed;

  out.midi_inputs.clear();
  const uint64_t now = steady_ms_now();
  for (const auto& m : impl_->midi_devices) {
    if (!m) continue;
    ui::MidiDeviceEntry e{};
    e.name = m->name;
    e.enabled = m->enabled;
    const uint64_t last = m->last_msg_ms.load(std::memory_order_relaxed);
    e.active_recently = (last > 0 && now >= last && (now - last) < 400u);
    out.midi_inputs.push_back(std::move(e));
  }
}

void LinuxAudioMidiEngine::select_input_device(int index) {
  {
    std::lock_guard<std::mutex> lk(impl_->state_mu);
    if (index < 0 || static_cast<size_t>(index) >= impl_->input_devices.size()) {
      impl_->active_input_idx = -1;
    } else {
      impl_->active_input_idx = index;
    }
    impl_->save_prefs();
  }
  impl_->restart_audio();
}

void LinuxAudioMidiEngine::select_input_channel(int index) {
  {
    std::lock_guard<std::mutex> lk(impl_->state_mu);
    impl_->active_input_channel = std::clamp(index, 0, 1);
    impl_->save_prefs();
  }
  impl_->restart_audio();
}

void LinuxAudioMidiEngine::select_output_device(int index) {
  {
    std::lock_guard<std::mutex> lk(impl_->state_mu);
    if (index >= 0 && static_cast<size_t>(index) < impl_->output_devices.size()) {
      impl_->active_output_idx = index;
      impl_->save_prefs();
    }
  }
  impl_->restart_audio();
}

void LinuxAudioMidiEngine::select_sample_rate(int sample_rate) {
  {
    std::lock_guard<std::mutex> lk(impl_->state_mu);
    impl_->sample_rate = std::clamp(sample_rate, 44100, 96000);
    impl_->save_prefs();
  }
  impl_->restart_audio();
}

void LinuxAudioMidiEngine::select_buffer_size(int buffer_size) {
  {
    std::lock_guard<std::mutex> lk(impl_->state_mu);
    impl_->buffer_size = std::clamp(buffer_size, 16, 1024);
    impl_->save_prefs();
  }
  impl_->restart_audio();
}

void LinuxAudioMidiEngine::trigger_test_tone() {
  std::lock_guard<std::mutex> lk(impl_->state_mu);
  impl_->test_tone_samples.store(impl_->sample_rate / 2, std::memory_order_relaxed);
}

void LinuxAudioMidiEngine::set_midi_input_enabled(int index, bool enabled) {
  std::lock_guard<std::mutex> lk(impl_->state_mu);
  if (index >= 0 && static_cast<size_t>(index) < impl_->midi_devices.size() &&
      impl_->midi_devices[static_cast<size_t>(index)]) {
    impl_->midi_devices[static_cast<size_t>(index)]->enabled = enabled;
  }
}

void LinuxAudioMidiEngine::refresh_devices() {
  {
    std::lock_guard<std::mutex> lk(impl_->state_mu);
    impl_->scan_devices();
  }
  impl_->restart_audio();
}

void LinuxAudioMidiEngine::complete_first_launch_setup() {
  std::lock_guard<std::mutex> lk(impl_->state_mu);
  impl_->audio_setup_completed = true;
  impl_->save_prefs();
}

}  // namespace rt_amp::standalone
