# Audio System & Backend Architecture

Mercury's audio subsystem (`mercury/audio/`) separates the public `AudioSystem` facade from the underlying playback/DSP engine via `IAudioBackend` (`mercury/audio/audio_backend.h`).

## Built-in Backends

### Miniaudio (`"miniaudio"`, default)
- Zero-dependency single-file C backend (`third_party/miniaudio/`) licensed under MIT/Public Domain, fully compatible with Mercury's MPL-2.0 license.
- Works across macOS, Linux, Windows, WebAssembly (WebAudio), and headless offline mixing (`no_device = true`) for deterministic CI tests.
- Supports:
  - **3D & Directional Audio**: continuous `spatial_blend` (`0..1`), distance attenuation models (`none`, `inverse`, `linear`, `exponential`), `rolloff_factor`, `min_gain`/`max_gain`, directional cones (`cone_inner_angle`, `cone_outer_angle`, `cone_outer_gain`), and Doppler velocity.
  - **Dynamic Mixing**: hierarchical mix buses (`Master` -> `Music`, `SFX`, `Ambience`, `UI`, `Voice`, plus custom buses), per-bus real-time low-pass & high-pass filters (`ma_lpf_node` / `ma_hpf_node`), smooth bus volume fades, audio snapshots (`TransitionToSnapshot`), and named runtime RTPC parameters (`SetParameter`) mapped via curves.
  - **Streaming & Packed Assets**: reads `.wav`, `.ogg`, `.mp3`, and `.flac` through `os::ReadBytes` (works transparently from `.mpack` release packs) with optional streaming (`AudioSource::stream = true`).

### Null (`"null"`)
- Silent no-op backend for headless servers or projects that disable audio via the Modular Feature System (`[modules] audio = "none"`).

## FMOD Evaluation & Optional Plugin Integration

**Why FMOD is an optional plugin rather than the default backend:**
1. **Licensing**: FMOD is proprietary closed-source software whose EULA prohibits redistributing its binaries inside an open-source MPL-2.0 repository or SDK.
2. **Footprint**: miniaudio adds negligible binary size and builds identically for native and Emscripten targets with zero external SDK downloads.
3. **Clean Plug-in Point**: Projects with an FMOD license can plug FMOD Core or FMOD Studio into Mercury via the Modular Feature System (#523):
   - Set `[modules] audio = "fmod"` and add `[[plugin]] name = "fmod" path = "plugins/fmod"` in `.mproj`.
   - Implement `Mercury::IAudioBackend` wrapping `FMOD::System` / `FMOD::Studio::System` (bridging `FMOD_FILE_OPEN_CALLBACK` to `Mercury::os::ReadBytes` so `.mpack` archives work).
   - Register it in `MERCURY_APP_HOOK::OnPreInit` (or module registrar):
     ```cpp
     Mercury::AudioBackendRegistry::Instance().Register(
         "fmod", [] { return std::make_unique<FmodAudioBackend>(); });
     Mercury::AudioBackendRegistry::Instance().SetPreferred("fmod");
     ```
   - `AudioSystem`'s high-level `SetBusVolume`, `TransitionToSnapshot`, and `SetParameter` calls map directly onto FMOD Studio buses, snapshots, and RTPC parameters.
