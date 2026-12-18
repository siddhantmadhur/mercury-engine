# Audio Architecture {#audio_backends}

[TOC]

The audio subsystem (`mercury/audio/`) separates the public `AudioSystem` API from the playback and
DSP backend behind `IAudioBackend` (`mercury/audio/audio_backend.h`).

## Built-in Backends {#audio_builtin}

### Miniaudio (`"miniaudio"`, default)

- Single-file C backend (`third_party/miniaudio/`, MIT / Public Domain), compatible with %Mercury's
  MPL-2.0 license.
- Runs on macOS, Linux, Windows, WebAssembly (WebAudio), and headless offline mixing
  (`no_device = true`) for deterministic tests.
- 3D and directional playback: continuous `spatial_blend` (`0..1`), distance attenuation
  (`none`, `inverse`, `linear`, `exponential`), `rolloff_factor`, `min_gain`/`max_gain`, directional
  cones (`cone_inner_angle`, `cone_outer_angle`, `cone_outer_gain`), and Doppler velocity.
- Dynamic mixing: hierarchical buses (`Master` &rarr; `Music`, `SFX`, `Ambience`, `UI`, `Voice`,
  plus custom buses), per-bus low-pass and high-pass filters (`ma_lpf_node` / `ma_hpf_node`), bus
  volume fades, audio snapshots (`TransitionToSnapshot`), and runtime RTPC parameters
  (`SetParameter`) mapped through curves.
- Reads `.wav`, `.ogg`, `.mp3`, and `.flac` through `os::ReadBytes` (including packed `.mpack`
  release archives) with optional streaming (`AudioSource::stream = true`).

### Null (`"null"`)

No-op backend for headless servers or code paths that pass `"null"` as the backend name to
`AudioSystem::Initialize(..., backend_name)`.

## Optional Custom Backends (FMOD) {#audio_plugins}

FMOD is not bundled as a default backend because its proprietary license prohibits redistributing
FMOD binaries inside an MPL-2.0 repository or SDK, whereas miniaudio builds natively across desktop
and Emscripten without external SDK downloads.

Projects with an FMOD license can register a custom backend through `AudioBackendRegistry`:

1. Implement `Mercury::IAudioBackend` wrapping `FMOD::System` or `FMOD::Studio::System`, bridging
   `FMOD_FILE_OPEN_CALLBACK` to `Mercury::os::ReadBytes` so `.mpack` archives load.
2. Register the backend in `MERCURY_APP_HOOK::OnPreInit`:

```cpp
Mercury::AudioBackendRegistry::Instance().Register(
    "fmod", [] { return std::make_unique<FmodAudioBackend>(); });
Mercury::AudioBackendRegistry::Instance().SetPreferred("fmod");
```

*(Note: declarative `[modules]` / `[[plugin]]` `.mproj` keys are not currently parsed by
`Mercury::Project`; select custom backends via `AudioBackendRegistry::SetPreferred`.)*

`AudioSystem::SetBusVolume`, `TransitionToSnapshot`, and `SetParameter` map directly onto FMOD
Studio buses, snapshots, and RTPC parameters.
