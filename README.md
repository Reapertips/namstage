# NamStage

Free, open-source standalone guitar rig and CLAP / VST3 plugin powered by Neural Amp Modeler, by [Reapertips](https://www.reapertips.com) 💙

<img src="docs/screenshots/main-amp.png" alt="NamStage Main View" width="800">

I made NamStage so you can just plug in your guitar and play without juggling five different plugins. Everything is ready out of the box with 53 factory presets, 20 NAM amps, 15 phase-aligned IRs, 18 built-in FX pedals, a built-in TONE3000 browser, Dual Split routing, and a multi-layer looper.

NamStage was designed and thoroughly tested by me, and programmed with the help of AI.

# 📦 Download & Install

Grab the latest installer from [namstage.com](https://namstage.com) or the [Releases](../../releases) page.

Available for **macOS Universal** (Apple Silicon + Intel, macOS 11+), **Windows x64**, and **Linux x86_64** as a **Standalone app**, **VST3**, and **CLAP** plugin.

### First-launch security notes

NamStage isn't notarized with a paid Apple/Windows certificate yet, so your OS will show a security popup the first time you open it. Totally normal!

- **macOS:** Double-click the installer, click **Done** (or **OK**) on the warning, then open `System Settings` > `Privacy & Security`, scroll down, and click **Open Anyway**. If your DAW shows the same warning when scanning `NamStage.vst3` or `NamStage.clap`, repeat **Open Anyway** and restart your DAW.
- **Windows:** If SmartScreen pops up, click **More info** and then **Run anyway**.
- **Linux:** Extract the `.tar.gz` archive and run `./install.sh` to install Standalone (`~/.local/bin/NamStage`), CLAP (`~/.clap`), and VST3 (`~/.vst3`).

# 🎸 What's Inside

## Modular Pedalboard & Built-in FX
<img src="docs/screenshots/fx-pedals.png" alt="NamStage Built-in FX Pedalboard" width="800">

Drag up to 32 pedals anywhere in your chain: before the amp, after the cab, or right between the amp and cab like a real FX loop. You get 18 built-in modules including Comp, Drive (DSP + 4 NAM pedals), Fuzz (DSP + 3 NAM fuzzes), NAM Pedal loader, Phaser, Chorus, Flanger, Tremolo, Auto-Wah, Octaver, Guitar Synth, Delay, Reverb (7 modes incl. Shimmer & 80s Space), Lo-Fi Tape, 6-Band Stereo/Mid-Side EQ with Chug Tamer, Widener, Utility, plus **External VST3 / AU plugin hosting** right inside your chain.

## Built-in TONE3000 Browser

Browse, search, and audition thousands of free community NAM captures and IRs directly from the sidebar (Powered by [TONE3000](https://www.tone3000.com)). Turn on **Auto-Load** and step through tones with your arrow keys without leaving the app.

## Dual Split & Stereo Mixer
<img src="docs/screenshots/dual-mixer.png" alt="NamStage Dual Split and Stereo Mixer" width="800">

Run two full rigs (Chain A and Chain B) in parallel with shared Pre and Post FX. Blend two amps together, pan them hard left/right with Haas delay, flip phase, or hit **Mono Check** from the built-in mixer.

## Looper, Scenes & Practice Tools
<img src="docs/screenshots/looper.png" alt="NamStage Multi-Layer Looper" width="800">

Record multi-layer ideas with count-in, Auto-Trigger, per-layer Mute/Solo, and **24-bit WAV Mix or Stems export** straight into your DAW. You also get **8 gapless Scenes** per preset, visual **MIDI Learn**, Transpose, Doubler, Chromatic Tuner, Metronome, and a per-module **CPU breakdown**.

# 🛠 Building from Source

### macOS Universal (`arm64` + `x86_64`)

```bash
# Build Universal NamStage.app, NamStage.vst3, NamStage.clap + .pkg and .dmg
bash scripts/build_macos_installer.sh

# Fast incremental rebuild
QUICK=1 bash scripts/build_macos_installer.sh
```

Set `RT_AMP_ALLOW_NO_T3K_KEY=1` if building without a TONE3000 OAuth client ID (or pass `TIPRIG_TONE3000_CLIENT_ID`).

### Windows x64 (MSVC + Inno Setup 6)

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release --target rt_amp_clap rt_amp_vst3 tiprig_standalone namstage_vst3_scanner
```

Run `installer\windows\NamStage.iss` with Inno Setup (`ISCC.exe`) after staging `dist\windows`.

### Linux (x86_64 / arm64)

```bash
sudo apt install cmake ninja-build build-essential libx11-dev libxext-dev libxcursor-dev libxrandr-dev libasound2-dev libcurl4-openssl-dev
cmake -G Ninja -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target rt_amp_clap rt_amp_vst3 tiprig_standalone namstage_vst3_scanner
```

# License & Credits

MIT. Check [LICENSE](LICENSE), [EULA.txt](EULA.txt), [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md), and [assets/ASSETS_LICENSES.md](assets/ASSETS_LICENSES.md) for full details.

- **Steven Atkinson** - Neural Amp Modeler (`NeuralAmpModelerCore`, MIT): https://github.com/sdatkinson/NeuralAmpModelerCore
- **Steffen Dangmann (`guitarlum`)** - VoLum (MIT): https://github.com/guitarlum/VoLum
- **TONE3000** (MIT & API): https://www.tone3000.com
- **Bastian Karschewski** - Jester Dyne Productions (CC0 1.0): [Brutal IR Pack 1.0](https://www.jester-dyne-productions.com/brutal-ir-pack/) & [Emerald IR Pack 1.0](https://www.jester-dyne-productions.com/emerald-ir-pack/)
- **Core libraries:** `clap`, `clap-wrapper`, `vst3sdk`, `Eigen` (`-DEIGEN_MPL2_ONLY`), `nlohmann/json`, `FFTConvolver`, `pugl`, `Blend2D`, `AsmJit`.

*All product names and trademarks belong to their respective owners. NamStage and Reapertips are not affiliated with or endorsed by any amplifier, pedal, cabinet, or microphone manufacturer, Neural Amp Modeler, TONE3000, Steinberg Media Technologies GmbH (VST), or Cockos Incorporated (REAPER).*
