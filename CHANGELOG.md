# Changelog

| Version | Date | Summary |
|---|---|---|
| 1.0.2 | 2026-12-16 | Added acoustic feedback & runaway oscillation detector that auto-mutes output and displays a prominent alert banner with quick `Audio Settings` and `Unmute` buttons; cleaned up macOS DMG layout (installer, User Guide PDF, and README at root; uninstaller and licenses tucked inside `Extras/`). |
| 1.0.1 | 2026-12-16 | TONE3000 tag chips now run server-side paginated searches with infinite scroll (respecting your active sort and gear filter); expanded tone cards show clickable tag chips; bundled `NamStage User Guide.pdf` in macOS and Windows installers + added a `Help` button in the bottom bar; added GitHub Releases fallback to the update checker; added Windows x64 installer and portable zip. |
| 1.0.0 | 2026-12-14 | First public release of NamStage (macOS Universal `arm64 + x86_64` and Windows x64: Standalone, VST3, and CLAP): 32-slot modular pedalboard with 20+ DSP effects, NeuralAmpModelerCore amp/pedal engine with fast_tanh and mono auto-detection, Dual Cab IR loader with 15 mix-ready IRs, 24 embedded factory NAM captures, 53 curated factory presets, Dual Split parallel/stereo routing with mixer, External VST3/AU hosting, 8 gapless Scenes, visual MIDI Learn, built-in TONE3000 browser ("Powered by TONE3000"), multi-layer DAW-style Looper with 24-bit WAV Mix/Stems export, real-time DSP CPU meter and breakdown popover, update checker, unified `Reapertips/NamStage` user data storage, and signed/packaged installers with EULA and third-party notices. |
| 0.4.0 | 2026-12-05 | Early pre-release milestone: Blend2D + pugl native UI foundation and headless snapshot harness. |
| 0.3.0 | 2026-12-05 | Early pre-release milestone: Embedded binary asset pack, CLAP preset discovery, and deterministic state recall. |
| 0.2.0 | 2026-12-05 | Early pre-release milestone: Core C++20 DSP chain (Gate, TightDrive, NamAmp, DualCab, StereoDelay, SpaceVerb). |
| 0.1.0 | 2026-12-05 | Initial project scaffold: CMake + FetchContent dependencies, CLAP/VST3 targets, and validator pipeline. |
