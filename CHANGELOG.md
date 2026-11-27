# Changelog

All notable changes to this fork are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

## [0.1.0] - 2026-11-27

Based on upstream `dsp56300/gearmulator` `2.2.28` (`00e1b17`).

### Added
- Win64 VST 3.8.1 build target (`88emuplayer_VST3`) built against Steinberg VST 3 SDK `v3.8.1_build_84` via `-Dgearmulator_VST3_SDK_PATH`.
- JUCE VST 3.8.1 compatibility and per-channel MIDI Program Change patch in `patches/juce-vst3-88emu.patch` (exposes 16 per-channel `IUnitInfo` program units and `IMidiMapping` assignments).
- Separate stereo output routing per MIDI channel (Main / Ch 1 plus Channels 2-16) with asynchronous background engine initialization and live status feedback in Settings.
- Global Reverb and Chorus override toggles (`Disable global Reverb (level 0)` and `Disable global Chorus (level 0)`) exposed both in Audio Settings and as VST3 automation parameters.

### Changed
- Grouped the output limiter toggle under a dedicated `Output` section in Audio Settings and hid standalone-only device/MIDI settings when running as a plugin.
- Synced open Settings controls and channel routing status with DAW automation, `setStateInformation()`, and background routing state changes.

### Fixed
- MIDI Program Change handling across all 16 channels, controller ordering, parameter flush behavior, and startup readiness in VST3 hosts.
- Settings UI thread stalls when toggling separate channel outputs, plus boot-failure and missing-ROM error reporting in `#channelRoutingStatus`.

[Unreleased]: https://github.com/cciacona/gearmulator/compare/v0.1.0...vst3-88emuplayer
[0.1.0]: https://github.com/cciacona/gearmulator/releases/tag/v0.1.0
