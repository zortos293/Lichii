# NVIDIA Image Scaling SDK (subset)

The NVIDIA Image Scaling (NIS) spatial upscaler and adaptive directional sharpener (`NVScaler` /
`NVSharpen`), used by Lichii's `NIS` window adapting filter
(`src/video_core/nis.cpp`, `src/video_core/host_shaders/nis_common.glsl`,
`src/video_core/renderer_vulkan/present/nis.cpp`, `src/video_core/renderer_opengl/present/nis.cpp`).

- Source: https://github.com/NVIDIAGameWorks/NVIDIAImageScaling, tag `v1.0.3`
  (commit `35e13ba316c98eeecf16f37eae70ce88019911f6`).
- Licence: MIT (`licence.txt`; the same MIT notice is at the top of each header).
- Files taken from the repository:
  - `licence.txt` (unmodified).
  - `NIS/NIS_Config.h` (unmodified): `NISConfig`, `NVScalerUpdateConfig`, `NVSharpenUpdateConfig`,
    and the 64-phase 6-tap filter coefficient tables (`coef_scale`, `coef_usm`).
  - `NIS/NIS_Scaler.h` (modified for cross-API GLSL portability and Vulkan/SPIR-V safety):
    1. Guarded the GLSL `NVTEX_LOAD`, `NVTEX_SAMPLE`, `NVTEX_SAMPLE_RED/GREEN/BLUE`, and
       `NVTEX_STORE` macros with `#ifndef` so `src/video_core/host_shaders/nis_common.glsl` can
       bind combined `sampler2D` on both Vulkan and OpenGL and clamp reads to the active input
       viewport.
    2. Replaced `NVU(srcX) > kInputViewportWidth || NVU(dstX) > kOutputViewportWidth` (and the
       corresponding Y checks in `NVScaler` and `NVSharpen`) with signed `dstX >= NVI(kOutputViewportWidth)`
       / `dstY < NVI(kOutputViewportHeight)` bounds checks to avoid negative float-to-uint
       conversion UB on `dstX == 0` / `dstY == 0` when `kScale < 1.0`.
    3. Clamped the four 64-phase table indices (`fx_int`, `fy_int`, `pphase_p45`, `pphase_p135`)
       to `[0, kPhaseCount - 1]` so float rounding near `1.0` cannot index past `shCoefScaler[63]`.
    4. Converted `srcBlockStartX`/`srcBlockStartY`, `px`/`py`, and (when `NIS_VIEWPORT_SUPPORT`
       is enabled) `kInputViewportOriginX`/`kInputViewportOriginY` to `NVF(...)` before adding
       `kShift` in `NVScaler` so negative `srcBlockStartX`/`srcBlockStartY` (e.g. `-1` at 2x
       upscaling) cannot wrap to a large unsigned integer when added to `uint px`/`py`.
- `src/video_core/host_shaders/nis_common.glsl` adapts the binding/entry-point glue from the SDK's
  `NIS/NIS_Main.glsl` (MIT) and retains its full MIT notice.
