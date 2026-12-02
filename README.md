# ShaderOverlay

ReShade-style post-processing **and a lightweight 3D Spatial Lyrics engine** for games without DLL injection or heavy neural networks. Nothing is injected into the game process: ShaderOverlay captures the monitor (DXGI Desktop Duplication / Windows.Graphics.Capture), runs GPU post-processing & HLSL Compute Shaders in Direct3D 11, and presents the result in a topmost click-through window excluded from capture.

## What's new in 1.3: 3D Spatial Lyrics for Liner Desktop
Integrates directly with **[Liner Desktop](https://github.com/tryliner/desktop)** (Electron/React) and projects word-by-word synchronized lyrics into the game's 3D space:

- **4-tier zero-injection Liner ingestion (`LinerLyricsBridge.hpp`)**:
  1. **Local WebSocket Bridge (`ws://127.0.0.1:24891`)** — built-in RFC 6455 server accepting Liner's `OverlayStatePayload` directly (see `tools/liner-ws-bridge.js`).
  2. **Chrome DevTools Protocol (`127.0.0.1:9222`)** — launch Liner with `liner.exe --remote-debugging-port=9222` and ShaderOverlay auto-attaches to `window.linerElectron` + `window.__liner_audio` for word-level timings with zero Liner code changes.
  3. **Windows UI Automation (`IUIAutomation`)** — automatically scrapes Liner's overlay/lyrics text when neither WS nor CDP is active.
  4. **Windows SMTC fallback** — reads `GlobalSystemMediaTransportControls` (MSVC builds) for track title, artist, and live playback timeline.
- **Direct2D 1.1 / DirectWrite offscreen karaoke renderer**:
  - Uses `IDWriteTextLayout::HitTestTextRange` for exact per-word/syllable Braccato-style feathered gradient sweep, subtle vertical micro-lift, previous/next line context, and contrast-safe halos.
- **Real-time HLSL Compute Shader pseudo-depth pipeline (`SpatialLyricsEngine.hpp`, zero neural nets)**:
  - Runs on an aspect-matched downsampled grid (`<=320x180`, `<0.25 ms` on DX11 GPUs):
    - `CS_Downsample`: 4-tap anti-aliased perceptual luminance + chroma saturation.
    - `CS_OpticalFlow`: 5×5 Gaussian-weighted Lucas-Kanade dense optical flow with Sobel gradients & Shi-Tomasi confidence.
    - `CS_VisualOdometry`: parallel groupshared GPU reduction estimating camera yaw/pitch flow, radial divergence (forward/zoom), and rotational curl (roll), read back asynchronously via ping-pong staging buffers (zero pipeline stall) into a critically damped 3D spring-damper camera inertia model.
    - `CS_PseudoDepthHud`: fuses motion parallax (residual flow after camera rotation subtraction), Sobel/local-contrast sky-vs-foreground heuristics, perspective/viewmodel prior, and temporal stillness **HUD Masking** so static minimaps, health bars, and crosshairs never bias camera odometry and cleanly occlude lyrics.
    - `CS_BilateralDepth`: flow-reprojected 5×5 joint bilateral edge-preserving filter for sharp, flicker-free object boundaries.
  - Projects a curved 16×4 subdivided 3D lyric plane with perspective foreshortening, inertial camera lag/banking, foreground occlusion, and an optional corner **Depth Debug PIP** heatmap.

## Get the .exe
- **No install:** push to GitHub, open the **Actions** tab, run `build`, and download the `ShaderOverlay` artifact.
- **Visual Studio 2022:** open "x64 Native Tools Command Prompt", `cd` here, run `build.bat`.
- **MSYS2 / mingw-w64:** `sh build_mingw.sh` (or `build_gcc.bat` with w64devkit).

## Use
1. Set the game to **Borderless** or **Windowed** (exclusive fullscreen draws over any overlay).
2. Run `ShaderOverlay.exe`. The settings menu opens.
3. Hotkeys (defaults, configurable in **Hotkeys** tab or `ShaderOverlay.ini`):
   - **F7**: 3D spatial lyrics on/off
   - **F8**: post-processing effects on/off
   - **F9**: open/close the overlay menu
   - **F10**: ReShade input mode (focus overlay)
   - **Ctrl+F12**: quit (saves settings)

### Connecting Liner Desktop (`tryliner/desktop`)
- **Zero-mod CDP (recommended):** start Liner with `--remote-debugging-port=9222`. ShaderOverlay discovers and hooks `window.linerElectron` + `window.__liner_audio` automatically.
- **WebSocket bridge:** paste `tools/liner-ws-bridge.js` into Liner's DevTools console (or include it in a custom preload) to push `OverlayStatePayload` to `ws://127.0.0.1:24891`.
- **Automatic fallbacks:** if neither is running, ShaderOverlay falls back to Windows UI Automation (Liner overlay tray) and then Windows SMTC.
- **Testing without music:** enable **Demo Preview** and **Depth Debug PIP** in the **Lyrics 3D** tab to calibrate Depth Plane (`Z`), Occlusion, and Camera Inertia live in-game.

## Using real ReShade on top of ShaderOverlay
1. Run the ReShade installer, pick **ShaderOverlay.exe**, choose **DirectX 10/11/12**, install your shaders.
2. Start ShaderOverlay, press **F10**, open ReShade with **Home**, tweak, then press **F10** again to return control to the game.

## Labs (experimental): show effects in screen share
Menu > **Labs** > "Show effects in screen share". Captures the focused game window via `Windows.Graphics.Capture` so Discord / OBS full-screen share sees your post-processing, 3D lyrics, and ReShade.

## Limits
- Needs Windows 10 2004+ or Windows 11.
- Pseudo-depth is reconstructed from 2D optical flow, Sobel/contrast heuristics, and perspective priors rather than the game's native Z-buffer (since nothing is injected), so very dark featureless foregrounds without camera motion may occlude softly.
- About 1 frame of added latency.

## ???
There might be a crab. Try the version badge.
