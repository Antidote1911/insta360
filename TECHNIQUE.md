# insv360 technical reference

For instructions on opening a video, choosing an export format, or saving clips, see the [user guide](README.md). The measurements below compare insv360 with Insta360 Studio and the MediaSDK using the project's X5 recordings.

## Compilation

Building on Linux requires CMake 3.21 or later, a C++20 compiler, pkg-config, and the following development libraries.

- Qt 6 with Core, Gui, Widgets, OpenGL, Multimedia, and LinguistTools. LinguistTools compiles the French translation catalog bundled in the executable.
- FFmpeg with libavformat, libavcodec, libavutil, and libswresample.

Rendering requires a driver that supports OpenGL 4.5. Run `./build.sh` from the project root to configure and build the application. To build manually and launch it, run these commands.

```sh
cmake -S . -B build
cmake --build build --parallel
./build/insv360
```

The AIFLOW model is included in `models/aiflow_v4.mnn`. By default, CMake builds the CPU version of MNN 3.6.2 from `third_party/MNN` on the first build. This copy uses the Apache 2.0 license and includes a patch for GCC 16. To use a system installation of MNN, add `-DINSV360_SYSTEM_MNN=ON` to the CMake configuration command.

CUDA is optional for decoding. At runtime, insv360 loads `libcuda.so.1` to share NVDEC frames with OpenGL. Frames pass through system memory when exposure matching is enabled or the initial sharing check fails. A copy failure after a successful check stops the export. See the [TODO](TODO.md) for performance measurements and limitations of this decoding path.

## Lens calibration

insv360 reads the lens calibration from the metadata at the end of the `.insv` file. It uses `offset_v6` when available, as Studio does according to `capture_offset_version`, and falls back to `offset_v3`. Studio's mapping shader uses the Mei omnidirectional model (“model 6”). Its five radial coefficients, tangential terms that depend on r², and prism terms account for the six additional coefficients in `offset_v6`. The `window_crop_info` field gives the sensor crop (5376 → 5312 on the X5), and `rolling_shutter_time` gives the sensor readout time.

As in Insta360's MediaSDK 3.1.1, which produces the same rendering as Studio, each fisheye image uses the intrinsic parameters and the `ry` angle from the *other* calibration entry. The lens rotation is q = Ry(ry − 90) · Rz(−rx) · Rx(180 − rz). For the rear lens, multiply on the right by Rz(180).

A block-by-block comparison of unstabilized renders showed the effect of this pairing. Using the entries in file order produced a smooth displacement field relative to the SDK, with a root-mean-square (RMS) error of 1.2 pixels at 3840 pixels wide. The offsets reached 3 pixels in opposite directions for the two lenses, producing a visible wave as the camera turned. Switching the pairing reduced the error to the measurement noise floor of 0.18 pixels without fitting a correction between the lenses. A second, 16-minute recording showed a difference of 0.1 pixels from the SDK. Set `INSV360_LENSMODEL_LEGACY=1` to restore the previous pairing.

## Stabilization and timestamps

insv360 uses the camera's gyroscope and accelerometer to level the horizon, hold a fixed direction, or smooth the heading. It integrates the unfiltered gyroscope readings at 1 kHz. The vertical estimate follows the filter observed when tracing MediaSDK 3.1.1 on an X5 clip. Raw acceleration is rotated into the gyroscope coordinate frame, summed over a centered 10-second window, and normalized. A second-order Butterworth filter at 0.02 Hz then runs forward and backward for zero phase shift. On the test clip, the resulting orientation was within 0.006° of the SDK, and the exported horizon was within 0.03° of Studio. The previous Gaussian average gave a horizon difference of 0.25°. Set `INSV360_GRAVITY_LEGACY=1` to restore it.

Each frame uses its own camera timestamp. Subtract half the exposure duration from the end of the exposure, then add the file's `gyro_timestamp` offset (1.6 ms on the X5). The resulting timestamps agree with the SDK to within 5 µs.

Gyroscope bias estimation follows the SDK's `ins::InertialStatistic` implementation. Once the camera has been stationary for 0.5 seconds, the mean angular velocity over that interval becomes the bias subtracted from subsequent readings. Without this correction, the horizon drifted 4° over the final 20 seconds of a 16-minute ride that ended with the camera at rest. With the correction, the orientation stayed within 0.06° of the SDK throughout the ride. The exported horizon differed from the SDK by a median of 0.015° and a maximum of 0.05°. Set `INSV360_STILLBIAS=0` to disable bias correction.

Rolling shutter correction follows Studio. It samples 51 orientations per frame across the sensor readout period (21.2 ms on the X5 at 29.97 fps) and uses spherical linear interpolation (slerp) at each pixel's row.

### Stabilization modes

The modes use Studio's names. Their algorithms were identified by disassembling the internal gyrolib library in Studio 6.0.8 and comparing the results with Studio exports.

- **`flowstate`** (internal type `kStill`) levels the horizon and holds a fixed direction in world coordinates. The view uses the fused orientation directly, without smoothing. Studio levels the view using a camera vertical rotated about 1.2° from the inertial measurement unit's vertical. insv360 applies the same fixed rotation. On the test clip, the view agreed with the MediaSDK's FlowState-only output to 0.02° on all three axes, including heading (standard deviation 0.05°).
- **`direction`** (direction lock, `kZDirectional`, the default) keeps the horizon level and follows the front lens heading. The heading is sampled once per frame and averaged over a 3-second window using a circular mean of the rotations, as in Studio. Smoothing then applies 300 passes of a three-frame moving average. `--smooth` controls the initial window, which defaults to Studio's 3 seconds. This mode uses the same vertical correction as `flowstate` and applies a residual bias of −0.07° to the smoothed heading. On the test clip, the horizon difference from Studio was 0.01–0.02° RMS. The median heading difference was 0.01°, with a standard deviation of 0.15° and a maximum of 0.8° during a fast turn.
- **`tilt`** (tilt recovery, type 23) preserves camera tilt. It averages the full camera orientation over 3 seconds, then applies 120 passes of the same three-frame moving average. The median difference from Studio was 0.08°.
- **`vibration`** (vibration reduction, type 24) skips the initial 3-second average and applies up to 30 smoothing passes. Smoothing stops when no orientation changes by more than 0.1°. The median difference from Studio was 0.06°.
- **`off`** disables stabilization and gives the same orientation as Studio.

The X5 has no magnetometer to provide an absolute heading reference. Like Studio, insv360 estimates heading through closed-loop sensor fusion. The accelerometer correction also constrains heading when the camera tilts. Over a 16-minute ride, the heading stayed within 4° of Studio.

## Stitching and color

On first launch, stabilization defaults to `direction` with 3 seconds of heading smoothing. The blend width is 6°, and sensor readout time is automatic. AI optical flow and image fusion are enabled. Extra passes for nearby subjects and exposure matching are disabled. **Restore reference settings** restores these values.

A GPU compute shader stitches the views and blends them at the seam. Studio logs `color adjust: OFF` during export, and its measured global gains were 0.999 and 1.001 for the two lenses. insv360 likewise leaves global exposure correction off by default. Use `--exposure-match` to match exposure along the seam. Conversion from full to limited range matches Studio, with neutral chroma at 128.

Studio identifies image fusion as `image fusion: 1` and `ImageFusionMGPCpu`. For each frame, insv360 samples color from both lenses along a 200 × 4 strip at the seam. A weighted least-squares solver uses conjugate gradients, with weights from normalized cross-correlation over 3 × 3 blocks. It produces a smooth YUV correction for each lens, converts it to a 200 × 100 RGB gain map, and applies the gain during rendering as `(c + 1) · g − 1`. The resulting maps had the same range (0.98–1.02) and row patterns as maps captured during a Studio export. In two sequences, fusion reduced the seam color difference from Studio from 1.04 to 0.96 and from 1.53 to 1.46. Use `--no-fusion` to disable it.

### Aligning the two views

The AIFLOW v4 model estimates the displacement of features visible through both lenses. The renderer applies these displacements before blending the colors. By default, the blend spans 6° around the seam, and the geometric correction tapers across a 32° band. At the center, each lens accounts for half the displacement.

- **X5 cylindrical projection.** When the calibration and model support it, the renderer computes a flow field for each frame pair. On an X5 without lens guards, it directly projects a 60 × 1080 pixel strip. At export, it averages the fields over five frames centered on the current frame by default. If the field needs correction, stereo alignment also uses a 240 × 1080 pixel luma strip.
- **Angular strips.** The network uses 60 × 540 pixel strips (0.74° per pixel), a 5 × 5 Gaussian blur, and temporal smoothing that gives the new field a 30% weight. By default, this path estimates flow every third frame. The shader refines the match using correlation over 5 × 5 windows.
- **Nearby subjects.** `--flow-refine 2` adds two network passes after the initial estimate. `--no-ai-flow` disables optical flow.
- **Adaptive seam.** When a nearby subject crosses the seam, the blend can narrow to 2.5° and shift by up to ±6.3° within the overlap. The renderer uses dynamic programming to find where the two images agree. `--no-adaptive-seam` disables this adjustment.

### Rendering grid and blend masks

- **Rendering grid.** Like Studio's final rendering shader (`m0173`), insv360 computes geometry (both lenses' fisheye coordinates, optical flow, and rolling shutter correction) and blend alpha at the nodes of a 200 × 100 grid in camera coordinates. It uses bilinear interpolation at each pixel, wraps at the longitude boundary, and ignores nodes outside the field of view. It uses Studio's approximations of `atan` and `acos` and the same texture coordinate, `(p + 0.5) / size`. Set `INSV360_GRID=0` to compute geometry and alpha per pixel.
- **Dynamic alpha.** In the blend region, Studio's `AlphaRefine` shaders (`m0199`/`m0200`) change the weight α to α·m0 / (α·m0 + (1 − α)·m1). Here m0 and m1 are Studio's X5 fisheye masks (`calcFisheyeMaskONEX5AndProtector`, version 7). Each 800 × 800 pixel lens mask starts with a 95° circle, clipped along the camera body using Studio's curves. A 5 × 5 OpenCV distance transform is then divided by 15 and capped at 1. Both the circle and the distance transform were verified to match OpenCV bit for bit.

## Export formats and clips

- **Video.** ProRes 422 Proxy, LT, 422, and HQ produce 10-bit 4:2:2 MOV files. H.265 and H.264 produce 8-bit or 10-bit MP4 files. FFmpeg uses NVENC when the encoder is available. For 10-bit H.264 or H.264 wider than 4096 pixels, insv360 selects libx264. If FFmpeg lacks the requested NVENC encoder, insv360 looks for libx265 or libx264. An error opening the selected encoder stops the export.
- **Frame rate, bitrate, and audio.** As in Studio, you can keep the source frame rate or select a constant rate (for example, `--fps 25`). At a constant rate, each output frame uses the nearest source frame. You can also set the video bitrate and color depth. Audio is copied by default. Use `--audio aac` to re-encode it as 128 kb/s AAC, as Studio does.
- **Metadata.** Exports retain the audio track and spherical metadata. H.265 `.mp4` files use `sv3d`. For `.mov` files, FFmpeg writes Apple's `vexu` box, while Studio writes the older Google Spherical V1 XML block.

At source resolution, the output width is twice the width of one lens image, rounded down to a multiple of four. The height is half the output width. When exporting a clip, insv360 calculates stabilization over the entire recording. It processes up to 30 source frames before the clip's start to prepare stitching and fusion for the first output frame.

When joining clips, insv360 copies their streams in clip order. The parts must have matching dimensions, video codecs, and pixel formats. They must either all contain an audio track or all omit it.

## Command line

Run these examples from the project directory and substitute your own filenames. For batch exports with `-o exports/`, create the destination directory first. Run `./build/insv360 --help` for the full list of options.

```sh
./build/insv360 VID_xxx_00_003.insv                    # ProRes 422 LT at source resolution
./build/insv360 -c hq -o exports/ *.insv              # Batch export to the existing exports/ directory in ProRes HQ
./build/insv360 -c h265 --bitrate 189 VID.insv         # H.265
./build/insv360 --stab flowstate VID.insv              # FlowState only, with a fixed heading as the motorcycle turns
./build/insv360 --preview 12.5 VID.insv                # Preview PNG at 12.5 seconds
./build/insv360 --info VID.insv                        # Show calibration and gyroscope information
./build/insv360 --readout 0 VID.insv                   # Disable rolling shutter correction
./build/insv360 -c h265 --bit-depth 10 --fps 25 VID.insv  # 10-bit H.265 at a constant 25 fps
./build/insv360 --audio aac VID.insv                   # 128 kb/s AAC audio, as in Studio
./build/insv360 --flow-refine 2 VID.insv               # Refine AI flow for a subject very close to the seam
./build/insv360 --no-adaptive-seam VID.insv            # Keep the blend centered on the seam
./build/insv360 --range 1:05-2:10 --range 5:00-5:30 VID.insv  # Write VID_360_01.mov and VID_360_02.mov
./build/insv360 --range 1:05-2:10 --range 5:00-5:30 --assemble VID.insv  # Join both clips into one video
./build/insv360 --jobs 1 -o exports/ *.insv            # Run one export at a time
```

With the default `--jobs auto`, two exports can run in parallel. Use `--jobs n` to select a limit from 1 to 8. When joining several clips from one source with `--assemble`, use `-o` to name the output file, for example `-o montage.mov`.

## Comparisons with Insta360 Studio and known limitations

- **Camera coverage.** Testing used standard 360 video from an Insta360 X5 running firmware v1.10.7. Other models or modes, including log, 10-bit, and bullet time, may use different calibration or IMU formats.
- **Geometry away from the seam.** After correcting the lens pairing, the difference from Studio on the test clip was 0.1 pixels at the equator at 3840 pixels wide, plus 0.01–0.02° of orientation difference. The rotation common to both lenses comes directly from the first calibration entry (rx, ry, rz − 90) because the gyroscope coordinate frame is tied to that lens. The direction-mode heading bias was fitted to a Studio export from one camera.
- **Occlusions at the seam.** An object such as a hand against one lens limits the features visible in both views. The X5 test compared local displacements on a face in frames 317, 323, and 329 at 3840 × 1920 after aligning the heading with each reference. At frame 323 (10 seconds and 23 frames), 90% of matched facial features were within 1 pixel of Studio and within 1.42 pixels of the SDK. Before stereo alignment, the 90th-percentile displacement exceeded 4 pixels in both comparisons.
- **Sharpness.** Even in ProRes HQ, the Studio export had 1.3–1.7 times as much spectral energy above 0.3 cycles/pixel. Studio's intermediate 8-bit RGBA image before encoding explains the difference at 0.4–0.5 cycles/pixel. The 0.27–0.38 band remains unexplained. Studio's export logs show no sharpening filter, and `sharpen_param.json` applies to a different device. FFmpeg's ProRes LT also loses more detail than Apple's encoder, so `-c hq` is recommended. In an 8K ProRes HQ comparison after correcting the lens pairing, insv360's spectrum was within 1–4% of Studio's up to 0.3 cycles/pixel. This agreement is consistent with bilinear interpolation of the fisheye images. Set `INSV360_CUBIC=1` to try bicubic (Catmull–Rom) interpolation. It produced 10–30% more energy than Studio between 0.12 and 0.3 cycles/pixel, so it is disabled by default.
- **Studio-only image filters.** Studio's AI purple-fringe removal (`DefringeAlgoFilter`) uses a small U-Net with YUV input and two chroma output channels. It processes the dual-fisheye image at 1920 × 960 and affected a median of 0.4% of pixels on the test ride, with a maximum of 3%. Studio's AI selfie-stick removal uses an ONNX detector (`self_stick_det_320x160.insnx`) and an 800 × 400 grid. It had no visible effect on the motorcycle-mounted footage, which contained no selfie stick. The fringe detector and its blending rule have yet to be decompiled. The relevant symbols in `studio_worker.dll` are `bac::DefringeInstance::RunDefringe`, `DefringeDetector::CalculateFringeRatio`, `DefringeProcessorBase::PreprocessCPU`, and `PostprocessCPU`.
- **Dynamic alpha masks.** To convert angle to radius, insv360 averages over azimuth using its lens model. Studio reads this mapping from its stitching map.
- **Image fusion.** Individual grid node values differed from Studio's (correlation ≈ 0.2) because Studio samples the seam strip through its own maps. This measurement predates the lens-pairing correction and has yet to be repeated.
- **AI optical flow.** Studio and insv360 apply flow over a band from 74° to 106° from each lens axis, a 32° ramp. Exactly how Studio extrapolates flow outside the overlap remains unknown. An earlier test on angular strips gave the best result at 3° among values from 0.5° to 8°.
- **Audio.** Before encoding 128 kb/s AAC, Studio applies AI wind noise reduction (`AIDenoiseWindFilter`). Its export measured −12 dB below 100 Hz. insv360 does not implement this filter.
- **Bottom stitching optimization.** The effect of Studio's `enable_bottom_stitching_optimize` export option remains unknown because there was no reference export with it enabled. insv360 does not offer this option. Studio's internal “ai bottom precision” setting is active even in exports with the option unchecked.
- **Color.** insv360 follows the source file's color rendering, as Studio does when color adjustment is off.
