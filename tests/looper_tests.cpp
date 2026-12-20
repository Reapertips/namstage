#include "dsp/LooperEngine.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                         \
  do {                                                                                      \
    if (!(cond)) {                                                                          \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #cond << "\n";     \
      ++g_failures;                                                                         \
    }                                                                                       \
  } while (false)

constexpr double kPi = 3.14159265358979323846;

void feed_sine(rt_amp::dsp::LooperEngine& engine,
               double sample_rate,
               double freq_hz,
               float amp,
               uint64_t total_samples,
               std::vector<float>* out_l_capture = nullptr,
               std::vector<float>* out_r_capture = nullptr) {
  constexpr uint32_t kBlock = 128;
  std::vector<float> l(kBlock, 0.0f);
  std::vector<float> r(kBlock, 0.0f);
  uint64_t done = 0;
  while (done < total_samples) {
    const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(kBlock, total_samples - done));
    for (uint32_t i = 0; i < n; ++i) {
      const float s =
          amp * static_cast<float>(std::sin(2.0 * kPi * freq_hz * static_cast<double>(done + i) / sample_rate));
      l[i] = s;
      r[i] = s;
    }
    engine.process_post_fx(l.data(), r.data(), n);
    for (uint32_t i = 0; i < n; ++i) {
      CHECK(std::isfinite(l[i]));
      CHECK(std::isfinite(r[i]));
      if (out_l_capture) out_l_capture->push_back(l[i]);
      if (out_r_capture) out_r_capture->push_back(r[i]);
    }
    done += n;
  }
}

float peak_abs(const std::vector<float>& buf, size_t start = 0, size_t end = 0) {
  const size_t stop = (end == 0 || end > buf.size()) ? buf.size() : end;
  float p = 0.0f;
  for (size_t i = start; i < stop; ++i) {
    p = std::max(p, std::fabs(buf[i]));
  }
  return p;
}

void test_free_record_time_selection_and_loop() {
  rt_amp::dsp::LooperEngine looper;
  constexpr double kSr = 48000.0;
  looper.prepare(kSr, 10.0f);
  looper.set_count_in_bars(0);
  looper.set_loop_enabled(false);

  // Free record 2 seconds of 440 Hz into Layer 1.
  looper.toggle_record();
  feed_sine(looper, kSr, 440.0, 0.5f, 96000);
  looper.stop();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);

  rt_amp::dsp::LooperSnapshot snap{};
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Idle);
  CHECK(snap.timeline_samples == 96000u);
  CHECK(snap.layers[0].exists);
  CHECK(snap.layers[0].has_audio);
  CHECK(snap.layers[0].length_samples == 96000u);

  float max_bin = 0.0f;
  for (float b : snap.layers[0].peaks) max_bin = std::max(max_bin, b);
  CHECK(max_bin > 0.4f);

  // Drag Time Selection [24000, 72000] (1 second) and enable Loop + Play.
  looper.set_time_selection(24000, 72000);
  looper.set_loop_enabled(true);
  looper.toggle_play();

  std::vector<float> out_l, out_r;
  feed_sine(looper, kSr, 0.0, 0.0f, 72000, &out_l, &out_r);

  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Playing);
  CHECK(snap.playhead_samples == 48000u);
  CHECK(peak_abs(out_l, 1000, 40000) > 0.45f);
  CHECK(peak_abs(out_l, 50000, 70000) > 0.45f);
}

void test_zero_jitter_live_peak_cache() {
  rt_amp::dsp::LooperEngine looper;
  constexpr double kSr = 48000.0;
  looper.prepare(kSr, 10.0f);
  looper.set_bpm(120.0f);
  looper.set_time_sig(4, 4);
  looper.set_count_in_bars(0);
  looper.set_loop_enabled(false);

  const uint64_t view_end = looper.samples_per_bar() * 4u;  // Fixed 4-bar viewport
  looper.toggle_record();

  // Record 1 bar, capture snapshot peaks for bins 0..50.
  feed_sine(looper, kSr, 330.0, 0.6f, looper.samples_per_bar());
  rt_amp::dsp::LooperSnapshot snap1{};
  looper.copy_snapshot(snap1, 0u, view_end);

  // Continue recording a 2nd bar with a different amplitude; bins 0..50 MUST stay bit-identical!
  feed_sine(looper, kSr, 660.0, 0.25f, looper.samples_per_bar());
  rt_amp::dsp::LooperSnapshot snap2{};
  looper.copy_snapshot(snap2, 0u, view_end);

  for (size_t b = 0; b < 50u; ++b) {
    CHECK(snap1.layers[0].peaks[b] == snap2.layers[0].peaks[b]);
  }
  CHECK(snap2.layers[0].peaks[10] > 0.5f);
  CHECK(snap2.layers[0].peaks[80] > 0.2f && snap2.layers[0].peaks[80] < 0.35f);
}

void test_grid_count_in_and_smart_takes() {
  rt_amp::dsp::LooperEngine looper;
  constexpr double kSr = 48000.0;
  looper.prepare(kSr, 10.0f);
  looper.set_bpm(120.0f);
  looper.set_time_sig(4, 4);
  looper.set_count_in_bars(1);  // 1 bar @ 120 BPM = 96,000 samples
  looper.set_auto_layer(false); // Smart Takes mode (default)

  looper.set_time_selection(0, 96000);
  looper.set_loop_enabled(true);
  looper.toggle_record();

  // Feed 0.5 bar: should still be in CountIn.
  feed_sine(looper, kSr, 220.0, 0.4f, 48000);
  rt_amp::dsp::LooperSnapshot snap{};
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::CountIn);
  CHECK(snap.count_in_remaining_beats >= 1);

  // Finish count-in + full Take 1 (0.4f) -> wraps and stays Recording into Take 2!
  feed_sine(looper, kSr, 220.0, 0.4f, 48000 + 96000);
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Recording);
  CHECK(snap.layers[0].has_audio);
  CHECK(snap.layers[0].take_count == 2);
  CHECK(snap.layers[0].active_take == 1);

  // Record full Take 2 (0.7f), then a tiny silent tail (1000 samples) and press Rec to finish!
  feed_sine(looper, kSr, 440.0, 0.7f, 96000);
  feed_sine(looper, kSr, 0.0, 0.0f, 1024);
  looper.toggle_record();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);

  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Playing);
  // Silent/short Take 3 tail should be auto-discarded, leaving Take 2 active!
  CHECK(snap.layers[0].take_count == 2);
  CHECK(snap.layers[0].active_take == 1);

  // Verify only Take 2 (0.7f) plays back.
  std::vector<float> out_l;
  feed_sine(looper, kSr, 0.0, 0.0f, 12000, &out_l);
  const float p2 = peak_abs(out_l, 2000, 10000);
  CHECK(p2 > 0.65f && p2 < 0.75f);

  // Switch back to Take 1 (0.4f) and verify!
  looper.set_active_take(0, 0);
  out_l.clear();
  feed_sine(looper, kSr, 0.0, 0.0f, 12000, &out_l);
  const float p1 = peak_abs(out_l, 2000, 10000);
  CHECK(p1 > 0.35f && p1 < 0.45f);

  // Hit Rec while Playing from Bar 1 -> frictionlessly auto-opens Layer 2 without overwriting Layer 1!
  looper.seek(0);
  looper.toggle_record();
  feed_sine(looper, kSr, 660.0, 0.3f, 96000);
  looper.toggle_record();  // Finish Layer 2
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Playing);
  CHECK(snap.layer_count == 3);
  CHECK(snap.active_layer == 2);
  CHECK(snap.layers[0].has_audio);
  CHECK(snap.layers[1].has_audio);
  CHECK(!snap.layers[2].has_audio);

  // Verify Layer 1 was NOT re-recorded into Layer 2.
  looper.set_layer_muted(0, true);
  out_l.clear();
  feed_sine(looper, kSr, 0.0, 0.0f, 12000, &out_l);
  const float p_l2 = peak_abs(out_l, 2000, 10000);
  CHECK(p_l2 > 0.25f && p_l2 < 0.36f);
}

void test_auto_layer_silence_and_musical_scrap() {
  rt_amp::dsp::LooperEngine looper;
  constexpr double kSr = 48000.0;
  looper.prepare(kSr, 10.0f);
  looper.set_count_in_bars(0);
  looper.set_time_selection(0, 24000);  // 0.5 s loop
  looper.set_loop_enabled(true);
  looper.set_auto_layer(true);

  // Pass 1: loud signal -> saves Layer 1 and auto-opens Layer 2.
  looper.toggle_record();
  feed_sine(looper, kSr, 330.0, 0.4f, 24000);
  rt_amp::dsp::LooperSnapshot snap{};
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Recording);
  CHECK(snap.layers[0].has_audio);
  CHECK(snap.active_layer == 1);
  CHECK(snap.layer_count == 2);

  // Pass 2: silence -> smart silence gate discards and stays on Layer 2.
  feed_sine(looper, kSr, 330.0, 0.0001f, 24000);
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Recording);
  CHECK(!snap.layers[1].has_audio);
  CHECK(snap.active_layer == 1);
  CHECK(snap.layer_count == 2);

  // Pass 3: loud signal -> saves Layer 2 and auto-opens Layer 3.
  feed_sine(looper, kSr, 550.0, 0.4f, 24000);
  looper.copy_snapshot(snap);
  CHECK(snap.layers[1].has_audio);
  CHECK(snap.active_layer == 2);
  CHECK(snap.layer_count == 3);

  // Now test Alejandro's Scrap scenario in Auto-Layer:
  // Record a bit into Layer 3, then press Scrap -> should collapse Layer 3, delete Layer 2,
  // jump back to empty Layer 2, and enter Standby ("Re-armed for Bar 1") because Layer 1 is playing!
  feed_sine(looper, kSr, 660.0, 0.2f, 4000);
  looper.scrap_recording();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Standby);
  CHECK(snap.active_layer == 1);
  CHECK(snap.layer_count == 2);
  CHECK(snap.layers[0].has_audio);
  CHECK(!snap.layers[1].has_audio);

  // Let playhead finish the loop in Standby -> should auto-punch back into Recording at Bar 1!
  feed_sine(looper, kSr, 550.0, 0.35f, 20000);
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Recording);
  CHECK(snap.active_layer == 1);

  // Press Scrap twice to also pop Layer 1 (no other layers left -> resets to Bar 1 Recording immediately).
  looper.scrap_recording();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Recording);
  CHECK(snap.active_layer == 0);
  CHECK(!snap.layers[0].has_audio);
}

void test_count_in_auto_preroll_and_trigger() {
  rt_amp::dsp::LooperEngine looper;
  constexpr double kSr = 48000.0;
  looper.prepare(kSr, 10.0f);
  looper.set_bpm(120.0f);
  looper.set_time_sig(4, 4);
  looper.set_count_in_mode(rt_amp::dsp::LooperCountInMode::Auto);
  looper.set_loop_enabled(false);

  looper.toggle_record();
  // Feed 0.3 s of quiet noise (-60 dB) -> should stay armed in CountInAuto with click running.
  feed_sine(looper, kSr, 220.0, 0.001f, 14400);
  rt_amp::dsp::LooperSnapshot snap{};
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::CountInAuto);
  CHECK(looper.should_sound_metronome_rt());

  // Now play guitar above -36 dB -> should immediately trigger Recording with pre-roll preserved!
  feed_sine(looper, kSr, 440.0, 0.5f, 24000);
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Recording);
  CHECK(snap.layers[0].clip_length >= 24000u);
}

void test_clip_editing_move_trim_split_duplicate_reverse_fades() {
  rt_amp::dsp::LooperEngine looper;
  constexpr double kSr = 48000.0;
  looper.prepare(kSr, 10.0f);
  looper.set_count_in_bars(0);
  looper.set_loop_enabled(false);

  // Record 24,000 samples into Layer 1.
  looper.toggle_record();
  feed_sine(looper, kSr, 440.0, 0.5f, 24000);
  looper.stop();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);

  // Move clip right to start_sample = 12,000.
  looper.move_clip(0, 12000u);
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  rt_amp::dsp::LooperSnapshot snap{};
  looper.copy_snapshot(snap);
  CHECK(snap.layers[0].start_sample == 12000u);
  CHECK(snap.layers[0].clip_length == 24000u);
  CHECK(snap.timeline_samples == 36000u);

  // Non-destructive left/right trim: start=16000, src_offset=4000, len=16000.
  looper.trim_clip(0, 16000u, 4000u, 16000u);
  looper.set_clip_fades(0, 2000u, 2000u);
  looper.toggle_clip_reverse(0);
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.layers[0].start_sample == 16000u);
  CHECK(snap.layers[0].src_offset == 4000u);
  CHECK(snap.layers[0].clip_length == 16000u);
  CHECK(snap.layers[0].fade_in_samples == 2000u);
  CHECK(snap.layers[0].fade_out_samples == 2000u);
  CHECK(snap.layers[0].reversed);

  // Split at playhead (24,000 -> middle of [16000, 32000]) stays on SAME layer (multi-clip).
  looper.seek(24000u);
  looper.split_clip_at_playhead(0);
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.layers[0].clip_count == 2);
  CHECK(snap.layers[0].clips[0].clip_length == 8000u);
  CHECK(snap.layers[0].clips[1].start_sample == 24000u);
  CHECK(snap.layers[0].clips[1].clip_length == 8000u);

  // Duplicate Layer 0 clip 0 to start=0 stays on SAME layer (multi-clip).
  looper.select_clip(0, 0);
  looper.duplicate_clip(0, 0u, 0);
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.layers[0].clip_count == 3);
  CHECK(snap.layers[0].clips[2].start_sample == 0u);
  CHECK(snap.layers[0].clips[2].clip_length == 8000u);

  // Delete active clip on Layer 0.
  looper.delete_clip(0);
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.layers[0].clip_count == 2);
}

void test_solo_mute_undo_clear() {
  rt_amp::dsp::LooperEngine looper;
  constexpr double kSr = 48000.0;
  looper.prepare(kSr, 10.0f);
  looper.set_count_in_bars(0);
  looper.set_time_selection(0, 12000);
  looper.set_loop_enabled(true);
  looper.set_auto_layer(true);

  // Record Layer 1 (0.5f) and Layer 2 (0.25f) via Auto-Layer.
  looper.toggle_record();
  feed_sine(looper, kSr, 440.0, 0.5f, 12000);
  feed_sine(looper, kSr, 880.0, 0.25f, 12000);
  looper.toggle_record();  // Stop recording -> Playing (empty Layer 3 auto-cleaned!)
  feed_sine(looper, kSr, 0.0, 0.0f, 128);

  // Solo Layer 2.
  looper.set_layer_solo(1, true);
  std::vector<float> out_l;
  feed_sine(looper, kSr, 0.0, 0.0f, 12000, &out_l);
  const float solo_peak = peak_abs(out_l, 2000, 10000);
  CHECK(solo_peak > 0.20f && solo_peak < 0.30f);

  // Undo last layer (removes Layer 2, keeping Layer 1 + empty armed channel).
  looper.undo_last_layer();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  rt_amp::dsp::LooperSnapshot snap{};
  looper.copy_snapshot(snap);
  CHECK(snap.layer_count == 2);
  CHECK(snap.layers[0].has_audio);
  CHECK(!snap.layers[1].exists);

  // Clear all.
  looper.clear_all();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Idle);
  CHECK(snap.timeline_samples == 0u);
  CHECK(!snap.layers[0].has_audio);
}

void test_wav_24bit_export_mix_and_stems() {
  rt_amp::dsp::LooperEngine looper;
  constexpr double kSr = 48000.0;
  looper.prepare(kSr, 10.0f);
  looper.set_bpm(124.0f);
  looper.set_count_in_bars(0);
  looper.set_time_selection(4000, 20000);  // 16,000 frames trimmed
  looper.set_loop_enabled(false);

  looper.toggle_record();
  feed_sine(looper, kSr, 440.0, 0.4f, 24000);
  looper.stop();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);

  looper.toggle_record();
  feed_sine(looper, kSr, 660.0, 0.3f, 24000);
  looper.stop();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);

  const auto tmp_dir = std::filesystem::temp_directory_path() / "namstage_looper_test_wav";
  std::filesystem::create_directories(tmp_dir);
  const auto mix_path = tmp_dir / "NamStage_124bpm_Mix.wav";

  CHECK(looper.export_mix_wav(mix_path, true));
  CHECK(std::filesystem::exists(mix_path));
  CHECK(std::filesystem::file_size(mix_path) == 44u + 16000u * 6u);

  {
    std::ifstream in(mix_path, std::ios::binary);
    char hdr[12]{};
    in.read(hdr, 12);
    CHECK(std::string(hdr, 4) == "RIFF");
    CHECK(std::string(hdr + 8, 4) == "WAVE");
  }

  const auto stems = looper.export_stems_wav(tmp_dir / "stems", true);
  CHECK(stems.size() == 2u);
  if (stems.size() == 2u) {
    CHECK(stems[0].filename().string() == "NamStage_124bpm_Layer1.wav");
    CHECK(stems[1].filename().string() == "NamStage_124bpm_Layer2.wav");
    CHECK(std::filesystem::file_size(stems[0]) == 44u + 16000u * 6u);
    CHECK(std::filesystem::file_size(stems[1]) == 44u + 16000u * 6u);
  }

  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
}

void test_internal_metronome_and_live_recording_peaks() {
  rt_amp::dsp::LooperEngine looper;
  constexpr double kSr = 48000.0;
  looper.prepare(kSr, 10.0f);
  looper.set_bpm(120.0f);
  looper.set_time_sig(4, 4);
  looper.set_count_in_bars(1);
  looper.set_loop_enabled(false);

  looper.set_metronome_enabled(true);
  CHECK(!looper.should_sound_metronome_rt());

  looper.set_metronome_enabled(false);
  looper.toggle_record();
  feed_sine(looper, kSr, 440.0, 0.5f, 12000);
  CHECK(looper.should_sound_metronome_rt());

  feed_sine(looper, kSr, 440.0, 0.5f, 84000 + 24000);
  CHECK(!looper.should_sound_metronome_rt());
  rt_amp::dsp::LooperSnapshot snap{};
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Recording);
  CHECK(snap.layers[0].length_samples >= 24000u);
  float live_max = 0.0f;
  for (float b : snap.layers[0].peaks) live_max = std::max(live_max, b);
  CHECK(live_max > 0.4f);

  looper.set_metronome_enabled(true);
  CHECK(looper.should_sound_metronome_rt());

  // Record & Count-In Only click mode: silent on Play, audible on Recording!
  looper.set_click_mode(rt_amp::dsp::LooperClickMode::RecordAndCountInOnly);
  CHECK(looper.should_sound_metronome_rt());

  looper.stop();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  CHECK(!looper.should_sound_metronome_rt());

  looper.toggle_play();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  CHECK(!looper.should_sound_metronome_rt());

  looper.set_click_mode(rt_amp::dsp::LooperClickMode::OnPlayAndRecord);
  CHECK(looper.should_sound_metronome_rt());
}

void test_defaults_tempo_stable_selection_and_90pct_discard() {
  constexpr double kSr = 48000.0;
  rt_amp::dsp::LooperEngine looper;
  looper.prepare(kSr, 30.0f);

  // 1. Out-of-the-box defaults: 4 Bars + Loop ON + Metronome ON + Count-In 2 Bars
  rt_amp::dsp::LooperSnapshot snap{};
  looper.copy_snapshot(snap);
  CHECK(snap.loop_enabled);
  CHECK(snap.metronome_enabled);
  CHECK(snap.count_in_mode == rt_amp::dsp::LooperCountInMode::TwoBars);
  CHECK(snap.has_time_selection);
  const uint64_t four_bars_120 = looper.samples_per_bar() * 4u;
  CHECK(snap.sel_start_samples == 0u);
  CHECK(snap.sel_end_samples == four_bars_120);

  // 2. Changing BPM from 120 -> 90 -> 150 must keep 4 Bars rock-solid (never 5.3 Bars!)
  looper.set_bpm(90.0f);
  looper.copy_snapshot(snap);
  const uint64_t four_bars_90 = looper.samples_per_bar() * 4u;
  CHECK(snap.sel_start_samples == 0u);
  CHECK(snap.sel_end_samples == four_bars_90);

  looper.set_bpm(150.0f);
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  const uint64_t four_bars_150 = looper.samples_per_bar() * 4u;
  CHECK(snap.sel_start_samples == 0u);
  CHECK(snap.sel_end_samples == four_bars_150);

  // 3. REAPER-style 90% incomplete-take discard on Stop + live monitor fader scaling
  looper.set_bpm(120.0f);
  looper.set_count_in_mode(rt_amp::dsp::LooperCountInMode::Off);
  looper.set_auto_layer(false);
  looper.set_layer_volume(0, 0.25f);
  const uint64_t one_bar = looper.samples_per_bar();
  looper.set_time_selection(0u, one_bar);
  feed_sine(looper, kSr, 0.0, 0.0f, 128);

  // Record 1 full pass (Take 1) + 50% of Take 2, then press Stop -> Take 2 discarded (< 90%)
  looper.toggle_record();
  std::vector<float> mon_l(4096, 0.8f);
  std::vector<float> mon_r(4096, 0.8f);
  looper.process_post_fx(mon_l.data(), mon_r.data(), 4096u);
  // After 8ms smoothing (~384 smp), live output must match active layer fader (0.8 * 0.25 = 0.20)
  CHECK(std::fabs(mon_l.back() - 0.20f) < 0.02f);

  // Record 1 full pass (Take 1) + 0.5 beat stub of Take 2, then press Stop -> Take 2 discarded (< 1 beat)
  feed_sine(looper, kSr, 220.0, 0.45f, one_bar - 4096u + looper.samples_per_beat() / 2u);
  looper.stop();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.layers[0].take_count == 1);
  CHECK(snap.layers[0].active_take == 0);
}

void test_v19_mini_daw_features() {
  constexpr double kSr = 48000.0;
  rt_amp::dsp::LooperEngine looper;
  looper.prepare(kSr, 30.0f);
  looper.set_bpm(120.0f);
  looper.set_time_sig(4, 4);
  looper.set_count_in_mode(rt_amp::dsp::LooperCountInMode::Off);
  looper.set_auto_layer(false);
  looper.set_loop_enabled(false);
  looper.clear_time_selection();
  const uint64_t one_bar = looper.samples_per_bar();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);

  // 1. Record 1 bar on Layer 0 with Preset A -> Stop auto-opens empty Layer 1!
  looper.set_current_preset_metadata("preset_clean", "Clean Twin", "Clean");
  looper.toggle_record();
  feed_sine(looper, kSr, 220.0, 0.5f, one_bar);
  looper.stop();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);

  rt_amp::dsp::LooperSnapshot snap{};
  looper.copy_snapshot(snap);
  CHECK(snap.layer_count == 2);
  CHECK(snap.active_layer == 1);
  CHECK(!snap.layers[1].has_audio);
  CHECK(snap.layers[0].has_audio);
  CHECK(snap.layers[0].clip_count == 1);

  // 2. Live monitor volume on selected empty Layer 1 works even in Idle!
  looper.set_layer_volume(1, 0.4f);
  std::vector<float> idle_l(4096, 0.5f);
  std::vector<float> idle_r(4096, 0.5f);
  looper.process_post_fx(idle_l.data(), idle_r.data(), 4096u);
  CHECK(std::fabs(idle_l.back() - 0.20f) < 0.02f);

  // Selecting recorded Layer 0 returns live monitor to unity (1.0)
  looper.select_layer(0);
  looper.set_layer_volume(0, 0.25f);
  std::vector<float> rec_sel_l(4096, 0.5f);
  std::vector<float> rec_sel_r(4096, 0.5f);
  looper.process_post_fx(rec_sel_l.data(), rec_sel_r.data(), 4096u);
  CHECK(std::fabs(rec_sel_l.back() - 0.50f) < 0.02f);
  looper.set_layer_volume(0, 1.0f);

  // 3. Multi-clip on same layer: seek to Bar 3 (2 * one_bar) on Layer 0 with Preset B -> 2 clips!
  looper.set_current_preset_metadata("preset_lead", "Lead Solo", "Lead");
  looper.seek(one_bar * 2u);
  looper.toggle_record();
  feed_sine(looper, kSr, 440.0, 0.4f, one_bar);
  looper.stop();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.layers[0].clip_count == 2);
  CHECK(snap.layers[0].has_mixed_presets);
  CHECK(snap.layers[0].clips[0].start_sample == 0u);
  CHECK(snap.layers[0].clips[1].start_sample == one_bar * 2u);

  // 4. go_to_start(): 1st press -> sel_start, 2nd press -> 0
  looper.set_time_selection(one_bar, one_bar * 3u);
  looper.seek(one_bar * 2u);
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.go_to_start();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.playhead_samples == one_bar);
  looper.go_to_start();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);
  looper.copy_snapshot(snap);
  CHECK(snap.playhead_samples == 0u);

  // 5. Musical Pre-Roll during 1-bar Count-In starting at Bar 2 plays Layer 0's Bar 1!
  looper.select_layer(1);
  looper.set_loop_enabled(true);
  looper.set_count_in_mode(rt_amp::dsp::LooperCountInMode::OneBar);
  looper.set_metronome_enabled(false);
  looper.toggle_record();
  std::vector<float> pr_l(4096, 0.0f);
  std::vector<float> pr_r(4096, 0.0f);
  looper.process_post_fx(pr_l.data(), pr_r.data(), 4096u);
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::CountIn);
  float pr_peak = 0.0f;
  for (float s : pr_l) pr_peak = std::max(pr_peak, std::fabs(s));
  CHECK(pr_peak > 0.25f);
  looper.stop();
  feed_sine(looper, kSr, 0.0, 0.0f, 128);

  // 6. Live Punch-In while Playing starts recording immediately at current playhead!
  looper.set_count_in_mode(rt_amp::dsp::LooperCountInMode::Off);
  looper.set_loop_enabled(false);
  looper.clear_time_selection();
  looper.seek(one_bar / 2u);
  looper.toggle_play();
  feed_sine(looper, kSr, 0.0, 0.0f, 1024);
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Playing);
  looper.toggle_record();
  feed_sine(looper, kSr, 330.0, 0.35f, 4096);
  looper.copy_snapshot(snap);
  CHECK(snap.state == rt_amp::dsp::LooperState::Recording);
  CHECK(snap.playhead_samples >= one_bar / 2u + 4096u);
}

void test_r4_practice_live_regressions() {
  constexpr double kSr = 48000.0;

  // L1 / Q1=1: prepare() at same SR preserves recorded layers.
  {
    rt_amp::dsp::LooperEngine looper;
    looper.prepare(kSr, 16.0f);
    looper.set_bpm(120.0f);
    looper.set_count_in_mode(rt_amp::dsp::LooperCountInMode::Off);
    looper.clear_time_selection();
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    looper.toggle_record();
    feed_sine(looper, kSr, 220.0, 0.5f, 24000u);
    looper.stop();
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    rt_amp::dsp::LooperSnapshot before{};
    looper.copy_snapshot(before);
    CHECK(before.timeline_samples >= 24000u);
    looper.prepare(kSr, 16.0f);
    rt_amp::dsp::LooperSnapshot after{};
    looper.copy_snapshot(after);
    CHECK(after.timeline_samples == before.timeline_samples);
    CHECK(after.layers[0].has_audio);
  }

  // L2: Soloing Layer 0 does NOT mute live guitar in Idle/Playing.
  {
    rt_amp::dsp::LooperEngine looper;
    looper.prepare(kSr, 16.0f);
    looper.set_bpm(120.0f);
    looper.set_count_in_mode(rt_amp::dsp::LooperCountInMode::Off);
    looper.clear_time_selection();
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    looper.toggle_record();
    feed_sine(looper, kSr, 220.0, 0.5f, 12000u);
    looper.stop();
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    looper.set_layer_solo(0, true);
    looper.select_layer(1);
    std::vector<float> mon_l(4096, 0.5f), mon_r(4096, 0.5f);
    looper.process_post_fx(mon_l.data(), mon_r.data(), 4096u);
    CHECK(std::fabs(mon_l.back() - 0.5f) < 0.05f);
  }

  // L3: 110 BPM 1-Bar Count-In fires Beat 1 at sample 0 with all 4 clicks.
  {
    rt_amp::dsp::LooperEngine looper;
    looper.prepare(kSr, 16.0f);
    looper.set_bpm(110.0f);
    looper.set_time_sig(4, 4);
    looper.set_count_in_mode(rt_amp::dsp::LooperCountInMode::OneBar);
    const uint64_t bar_smp = looper.samples_per_bar();
    looper.toggle_record();
    std::vector<float> zl(bar_smp, 0.0f), zr(bar_smp, 0.0f);
    std::vector<int8_t> trig(bar_smp, -1);
    looper.process_post_fx(zl.data(), zr.data(), static_cast<uint32_t>(bar_smp), trig.data());
    CHECK(trig[0] == 0);
    int clicks = 0;
    for (int8_t t : trig) {
      if (t >= 0) ++clicks;
    }
    CHECK(clicks == 4);
  }

  // L3: Free-length Layer 2 overdub wraps cleanly on Layer 1 length.
  {
    rt_amp::dsp::LooperEngine looper;
    looper.prepare(kSr, 16.0f);
    looper.set_bpm(120.0f);
    looper.set_count_in_mode(rt_amp::dsp::LooperCountInMode::Off);
    looper.set_loop_enabled(true);
    looper.clear_time_selection();
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    looper.toggle_record();
    feed_sine(looper, kSr, 220.0, 0.5f, 16000u);
    looper.stop();
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    looper.go_to_start();
    looper.select_layer(1);
    looper.toggle_record();
    feed_sine(looper, kSr, 440.0, 0.4f, 17000u);
    rt_amp::dsp::LooperSnapshot snap{};
    looper.copy_snapshot(snap);
    CHECK(snap.playhead_samples < 8000u);
  }

  // L4: Structured Undo removes Take 3 without deleting Layer 0.
  {
    rt_amp::dsp::LooperEngine looper;
    looper.prepare(kSr, 16.0f);
    looper.set_bpm(120.0f);
    looper.set_count_in_mode(rt_amp::dsp::LooperCountInMode::Off);
    looper.set_auto_layer(false);
    looper.set_loop_enabled(true);
    const uint64_t len = 12000u;
    looper.set_time_selection(0u, len);
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    looper.toggle_record();
    feed_sine(looper, kSr, 220.0, 0.5f, len * 3u + len / 2u);
    looper.stop();
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    rt_amp::dsp::LooperSnapshot s1{};
    looper.copy_snapshot(s1);
    CHECK(s1.layers[0].take_count == 3);
    looper.undo_last_layer();
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    rt_amp::dsp::LooperSnapshot s2{};
    looper.copy_snapshot(s2);
    CHECK(s2.layers[0].has_audio);
    CHECK(s2.layers[0].take_count == 2);
  }

  // L5 / Q3=1: Loop OFF exports full timeline; Loop ON exports selection; clipping reported.
  {
    rt_amp::dsp::LooperEngine looper;
    looper.prepare(kSr, 16.0f);
    looper.set_bpm(120.0f);
    looper.set_count_in_mode(rt_amp::dsp::LooperCountInMode::Off);
    looper.set_loop_enabled(false);
    looper.clear_time_selection();
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    looper.toggle_record();
    feed_sine(looper, kSr, 220.0, 0.8f, 24000u);
    looper.stop();
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    looper.set_time_selection(0u, 12000u);
    feed_sine(looper, kSr, 0.0, 0.0f, 128);
    const std::filesystem::path tmp_dir =
        std::filesystem::current_path() / "build" / "r4_looper_test_wav";
    std::error_code ec;
    std::filesystem::create_directories(tmp_dir, ec);
    rt_amp::dsp::LooperExportResult r_sel{}, r_full{};
    const auto p_sel = tmp_dir / "sel.wav";
    const auto p_full = tmp_dir / "full.wav";
    CHECK(looper.export_mix_wav(p_sel, true, &r_sel));
    CHECK(looper.export_mix_wav(p_full, false, &r_full));
    CHECK(std::filesystem::file_size(p_full) > std::filesystem::file_size(p_sel));
    std::filesystem::remove_all(tmp_dir, ec);
  }
}

}  // namespace

int main() {
  test_free_record_time_selection_and_loop();
  test_zero_jitter_live_peak_cache();
  test_grid_count_in_and_smart_takes();
  test_auto_layer_silence_and_musical_scrap();
  test_count_in_auto_preroll_and_trigger();
  test_clip_editing_move_trim_split_duplicate_reverse_fades();
  test_solo_mute_undo_clear();
  test_wav_24bit_export_mix_and_stems();
  test_internal_metronome_and_live_recording_peaks();
  test_defaults_tempo_stable_selection_and_90pct_discard();
  test_v19_mini_daw_features();
  test_r4_practice_live_regressions();

  if (g_failures == 0) {
    std::cout << "[PASS] All LooperEngine v1.9 Mini-DAW DSP & WAV export tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " LooperEngine assertions failed.\n";
  return 1;
}
