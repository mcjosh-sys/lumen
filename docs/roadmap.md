# Lumen roadmap

Device: Xiaomi 11T Pro (vili), Infinity X Android 17, stock CamX HAL v3.5. Written 2026-12-15.

**Citations.** `dump:` = reference/miui-camera/work-5.1/device_camera_dump.txt. `hal:` = tags_hal.txt. `DR` = docs/device-results.md. `spec` = docs/miui-hal-spec.md. `camx` = /vendor/etc/camera/camxoverridesettings.txt. `Vidhance` = /vendor/etc/camera/vidhance_calibration, decoded by XOR 0x43 and then subtracting 2 when the result is odd.

**Status tags.**
- `likely`: likely feasible from the evidence.
- `exp`: needs an on-device experiment first.
- `blocked`: not reachable on this phone or ROM.
- `root`: needs root (APatch).

**Effort** (one developer, rough): S = days, M = 1-2 weeks, L = 3-6 weeks, XL = 2+ months.

**Impact**: 1 (minor) to 5 (defining).

Items marked (+) were added by the completeness check against Pixel Camera, Xiaomi Leica Camera and Halide/ProCam-class apps.

**Device test update (2026-12-15, after this roadmap was drafted).** Pro and 108MP were tested in the app (DR, "Pro mode in the app"):
- Manual ISO 50-6400 and shutter 1/250-30 s are honoured exactly, and AF and AWB keep running with CONTROL_MODE=OFF.
- The Pro DNG path works (spec E3 closed for camera 0).
- Two exposure gaps appeared. ISO priority cannot go past about 83 ms, because the slowest AE FPS range is 12 fps. Shutter priority stops at ISO 2000. Both are covered by the new item 1.25.
- Leaving the app after a 108MP session stalls onPause for about 0.6 s. That is now part of 1.9.

**Tier A results (2026-12-15; details in DR, "Tier A experiments").**
- **E24 passes:** camera 4 keeps HAL MFNR with a RAW stream attached, so 3.8 path A is open and Photo can save DNG. The RAW is always the main sensor, though (at 0.6× the JPEG is ultrawide and the DNG main): offer DNG only while camera 0 is active, or add a physical camera 2 RAW stream (E33).
- **HAL HDR (1.6) is closed for now:** E10, E10c and E11 fail (scene HDR maps to tag 100/109, which has no descriptor or no JPEG/YUV mapping). E10b reaches the sensor's staggered MFHDR (`MFHDRFusion`, Long/Short IFE outputs) but the still stays single-frame. Lumen's own bracket merge (4.1) is the HDR path; E10b's MFHDR preview is a lead for 5.4 video HDR.
- **Night + RAW (2.6) is impossible in one session:** any RAW stream drops the night graph (`UsecaseVideoWithRawCapture`). The Cb/Cr swap belongs to the night graph only.
- **108MP:** no HAL key fixes the colour shading (E18a-c) and `inputNum` does not add frames (E17). Lumen's flat-field correction (3.11, E25) is required.
- **MIVI SDK (1.14) is closed by session keys:** `clientName` is only read with `cameraxConnection`=1 and no `operation` key, and even then no SDK graph runs (E19a-g). Only the root miviinfo overlay (M8) is left.
- **E13 (camera 4 non-MFNR hang) still fails** in all three variants: 1.7 stays blocked.

**Follow-up (2026-12-15, DR "Photo mode DNG", "E33", "E25").**
- **Photo saves DNG on camera 4** whenever the main sensor is the active camera (1× and up); at 0.6× it saves JPEG only and says so.
- **E33: no ultrawide DNG next to MFNR.** A physical camera 0 RAW works at 1×, but at 0.6× a camera 2 RAW in any form (same request, ZSL off, separate request) costs the MFNR JPEG. Physical YUV streams crash the HAL. For 3.8 this means a camera 4 RAW ring covers the main sensor only; the ultrawide needs its own session.
- **E25 flat field done, 108MP fix shipped (one illuminant):** `HiresShading` corrects the 108MP still's colour shading from a 17x13 flat-field table (cross-validated R/G 6.3→2.2%, B/G 8.8→3.1% RMS).
- **E25 daylight flat field: the fix now depends on the light.** In daylight the 108MP path already matches the 12MP path (R/G 1.5–1.7%, B/G 1.7–2.0% RMS), and the room table made it worse (6–10%). The whole fix is scaled by the still's white balance × light level, from full at the calibration (warm, EV −0.5) to none in daylight (EV 7.3). Brightness drops from 0.5 to 0.3 of the flat-field gain: on a real room-light scene only about a quarter to a third of the flat-field brightness gap is vignetting.
- **E25 more lights (in-between, dim window mix):** window light at EV 3.5 needs only ~0.15 of the fix, so the light ramp now reaches zero at EV 5 (was 7.3). Dim window-mix light (EV −1.3) needs 0.8–1, which the weight already gives. New finding: above boost ~8 (total ISO ~6400) the 108MP path turns weak signal magenta and at boost 16 the frame is unusable. This is a level × gain cast, not shading, so the table cannot fix it. Next: a boost bracket at fixed light to locate the onset, then warn or cap the 108MP boost.
- **E30 and 3.1 started (2026-12-16, DR "E30"):** apps may load the vendor OpenCL (public library). The Adreno 660 has OpenCL 2.0, fp16, zero-copy AHardwareBuffer import and a low-priority queue hint, so OpenCL is the 3.3 backend. `native/` builds `liblumen.so` (bundled libc++, RUNPATH stripped, ELF check) into the APK and `lumen-cli` for Termux. A 4000x3000 2x2 binning takes 1.5 ms on NEON, 0.85 ms as a GPU kernel and 1.3–1.7 ms through mapped GPU buffers; with copies it is 3.7–4.0 ms. The load inside the app is confirmed (`native.bench = on`).
- **E23 RAW10 ring works (2026-12-16, DR "E23"):** camera 0 op 0 streams RAW10 4000x3000 on the repeating request at 30.0 fps with 8 frames held (maxImages 13), with no drops, lost buffers or failed requests in 30 s. Frames arrive ~70 ms after exposure start. Every result carries the noise profile and dynamic black/white level. Copying 8 frames into an AHardwareBuffer pool takes ~40 ms, but writing them takes ~0.5 s, so decision 5 stays memory-first. RAW10 over RAW16 (same rate, 37% less traffic); op 0x8001 drops to 25 fps in room light. Next on this track: 3.5 burst format, then 3.10 noise calibration and the 4.1 merge.
- **3.5 and 4.1 started (2026-12-18, DR "LBF bursts and the first merge"):** the ring saves 8-frame LBF bursts at the shutter (`ring.burst = on`, docs/lbf.md) with every result key, the characteristics and 415 Hz gyro. `lumen-cli info | render | merge` reads them. The CPU reference merge (HDR+ tile alignment plus DFT Wiener merge) takes ~3.5 s for 8 frames of 12MP and cuts noise ~2.8–3.5x with sharp edges and no ghost copies on a moving hand. Findings: RAW frames are not lens-shading corrected (map gains up to 4.3), and the result colour transform is the identity (use the forward matrix). Next: hot pixels (3.10), OpenCL merge (3.3), a merged-DNG output (4.9) and in-app merging.
- **Merge mode and a merged DNG (2026-12-18, DR "4.9 v0 and Merge mode"):** the shutter in Merge mode saves the HAL JPEG plus an 8-frame merged 16-bit DNG with GainMap lens shading, colour matrices and a scaled noise profile. Android's DNG SDK decoder renders it correctly. Press to saved file takes 5.1–7.4 s on the CPU. Two fixes went in: pool buffers without GPU usage (GPU-usable AHardwareBuffers are uncached for CPU reads at ~1 GB/s) and an io thread outside the little-core background cpuset. The running camera still halves CPU merge speed, so next is the OpenCL merge (3.3), then hot pixels (3.10).
- **3.3 GPU merge (2026-12-18, DR "3.3: the merge on the GPU"):** the Wiener merge runs in OpenCL (`merge_cl.cpp`) and matches the CPU merge to 0.0004 DN; Merge mode uses it by default with a CPU fallback. Kernels take ~0.31 s for 8 frames of 12MP, with or without the camera running; splitting each 16-point FFT into two 8-point halves was the key change (3.9 s → 0.31 s on the Adreno 660). In the app, press to saved file is 2.8–3.0 s against 8.3 s for the CPU merge in the same session. Now the CPU alignment (1.4–2 s) and the frame upload (0.26–0.88 s under memory pressure) dominate. Building the kernel when the ring starts drops 3–11 frames; presses drop a few frames with either merge. Next: unpack straight into the GPU buffer with the grey pyramid in the same pass, then GPU alignment, a program binary cache, then hot pixels (3.10).
- **3.3 GPU alignment (2026-12-18, DR "3.3: alignment on the GPU"):** Merge mode runs on the GPU from start to finish: unpack of the packed RAW10 frames together with the grey level, the pyramid, the reference choice, the tile alignment and the merge. The alignment gives exactly the CPU's offsets on all six test bursts. Its kernels take ~0.34 s against 0.8–2 s on the CPU. In the app the merge job takes 1.06–1.75 s per shot (2.8–3.0 s with CPU alignment). The warm-up no longer drops ring frames, and a 30 s session with two presses drops 2 frames (14 before). Per-shot buffer allocation is now the largest overhead. Next: keep or avoid those buffers (reuse, merge from packed frames, zero-copy pool import), a program binary cache, then hot pixels (3.10).
- **3.3 no GPU buffers per shot (2026-12-18, DR "3.3: no GPU buffers per shot"):** Merge mode imports the ring's pool buffers into OpenCL without a copy and keeps the pipeline's 316 MB of GPU buffers from the warm-up until the ring closes. The output is unchanged. In the app the merge job takes 0.95–1.23 s per shot (1.06–1.75 s before); frames reach the GPU in 5–40 ms (upload 44–308 ms) and the unpack takes 36–51 ms (155–551 ms). The first shot is no longer the slowest. The warm-up makes the buffers in 81–274 ms; one of three sessions dropped 4 frames at the start under memory pressure. The kernels are now ~0.7 s of the ~1 s. Next: faster alignment and merge kernels, a program binary cache, then hot pixels (3.10).
- **3.3 faster alignment and a kernel cache (2026-12-18, DR "3.3: faster alignment and a kernel cache"):** the level-0 search covers all 5 search rows per work item (142 → 83 ms) and the L2 levels sum in 32 bits when no grey value can exceed 4095 (level 1: 125 → 80 ms), with 64-bit kernels built on demand otherwise. Offsets stay identical to the CPU. Alignment kernels take ~245 ms against ~350 ms. Compiled kernels are cached in the app's cache dir, so the warm-up drops from 1.4–2.0 s to 0.2–0.3 s after the first start. In the app the merge job takes 0.84–1.10 s against 0.93–1.36 s for the previous build in the same session. The merge kernel (~325 ms) is register-bound and is next, then hot pixels (3.10).
- **3.3 burst metadata at the shutter (2026-12-20, DR "3.3: burst metadata at the shutter"):** the manifest JSON written at each press took 89–206 ms, mostly `CaptureResult.getKeys()` (~10 ms per result). The ring now learns the result keys once, 1 s after it starts, and reads only those. Merge mode, which saves no LBF, writes just the 14 result keys the merge reads, from a list in the native code. Per press the JSON takes 5–8 ms in Merge mode (17–24 ms with the full LBF manifest) and the native parse 2–4 ms (22–37 ms). The DNG is byte-identical. Next: the merge kernel, then hot pixels (3.10).
- **3.3 faster merge kernel (2026-12-20, DR "3.3: a faster merge kernel"):** the merge kernel takes 249 ms in `lumen-cli` (310 before) and 270–284 ms in the app (337–352 ms). Four changes did it: no `reqd_work_group_size` attribute (the compiler's code is faster without it), `native_divide` for the Wiener weights, two Bayer planes per work-group of 64 (one wave) and a frame loop that indexes around the reference. The output is unchanged on all seven test bursts. Shuffles, prefetching, double buffering, a planar frame layout and coalesced stores were tried and dropped. In the app the merge job takes 678–753 ms against 736–922 ms. Next: the alignment kernels (~280 ms), then hot pixels (3.10).
- **3.3 faster alignment kernels (2026-12-20, DR "3.3: faster alignment kernels"):** the alignment kernels take 104.5 ms in `lumen-cli` at full clock (239 ms before) and 109–121 ms in the app (261–319 ms). The candidate and search kernels read the grey levels as images, through the texture cache, with the sampler clamping at the frame edges, and run once per frame. The level-0 search reads reference rows 4 pixels per texel and covers one search row per work item. Each frame of each grey level is an image over its part of the level buffer, whose rows are now padded to a pitch the images accept, so nothing is copied. Offsets stay identical to the CPU on all seven test bursts. In the app the merge job takes 507–583 ms against 629–720 ms. Next: hot pixels (3.10).
- **3.10 hot pixels (2026-12-20, DR "3.10: hot pixels"):** the defects are fixed to the sensor. At ISO 2000 a burst shows about 250–280 pixels that stay more than 12 DN above all 8 same-colour neighbours in every frame, and 95–98% of them recur in other bursts. A burst counts only if the gyro says the image moved at least 4 px; a still camera can't tell scene from sensor, and the mean gyro rate passed desk bursts shaken by screen taps. Such pixels are replaced in every frame with the median of their neighbours, before the alignment and the merge. A per-camera list in the app's files keeps every pixel found in 2 bursts, so still and short-exposure shots are fixed too. On the GPU finding takes 2.2 ms and fixing 0.7 ms, with results identical to the CPU. Dots above 32 DN in the merged output fall 4–30x in four of five dim handheld bursts, and 266 → 99 in a still burst from the list alone.
- **3.10 noise (2026-12-20, DR "3.10: noise"):** the HAL's noise profile on camera 0 is 4x the measured noise variance in slope and 2–7x in offset, at every ISO. Measured over time on still bursts and from single frames (a Haar estimator within 2% of the variance over time), the RAW noise is var = 0.69·level + 3.6 DN² at ISO 2000, the same at all four CFA positions, and the frames are independent. A calibration table for ISO 50–2000 now feeds the merge and the DNG's NoiseProfile, matching still bursts within 2% at ISO 400–2000. With it, the merge's c = 8 (the HDR+ paper's value) cuts the noise variance about 7x instead of 10x, and keeps a moving cable the old setting faded. Outlier blocks on a moving hand drop from 27 to 0 at 5σ. The HAL reports ISO 3200 but delivers the ISO 2000 RAW, so Lumen's AE must cap the ring at 2000. Still to do: dark frames (black level against temperature, fixed-pattern noise), cameras 2 and 3.
- **3.4 Lumen's AE (2026-12-20, DR "3.4: Lumen's AE for the RAW ring"):** Merge mode's ring is exposed by Lumen, from RAW statistics (`native/src/ae.h`, `ring.ae = on`), with the HAL's AE off and the post-RAW boost doing the brightening. The meter is a centre-weighted log-mean of green plus the brightest channel's p99.9, from 4x2 blocks every 16 pixels. The output target follows the HAL's own choices, −0.4 to +0.6 EV on 15 bursts. The RAW exposure keeps p99.9 at or below 0.85 of white (at most 8x under), and analog ISO stops at 2000. With a wall lamp in view, the RAW clips 0.08% of blocks against the HAL's 0.49%, and the lamp keeps its colour 2.4 EV down. Metering runs on its own thread from a copy of the rows it reads: on the ring thread it made the camera skip frames, down to 15 fps under load. Sessions now drop as few frames as with the HAL's AE, and stills no longer wait for AE. The HAL's JPEG gets darker (no ADRC with AE off, and no 80 ms low-light still), so the next step on this track is a JPEG rendered from the merged DNG, plus gyro-driven exposure times.
- **4.2–4.4 v0, Lumen's photo (2026-12-20, DR "4.2–4.4 v0: Lumen's photo for Merge mode"):** Merge mode's picture is a JPEG that Lumen renders from the merged RAW (`native/src/photo.cpp`, `ring.photo = on`). The HAL's JPEG is kept as the fallback and saved only if the merge or the photo fails. The renderer has six steps:
  - lens shading and white balance;
  - highlights fading to grey where the RAW nears white;
  - colour at half resolution, blurred by the noise model's SNR as ratios to green;
  - a bilateral-grid tone map whose key level follows the scene's brightness (fitted to the HAL's own-AE JPEGs), with a highlight roll-off;
  - a clamped Malvar-He-Cutler demosaic, then the forward matrix, a filmic display curve and SNR-gated sharpening;
  - libjpeg-turbo encoding.
  With the HAL's AE the photo is within 7 levels of the HAL's JPEG and within 0.04 in colour, and it is as bright when Lumen's AE exposed the ring (dark corner 71 against the HAL's 26, wall lamp 109 against 73). Lamps keep their shape (0.00–0.06% of pixels clipped against 0.84–0.89%). In the app the photo takes 1.2–1.9 s on the CPU, and the whole job takes 1.8–2.7 s from the press. The HAL still has more mid-tone contrast near lights and more neutral whites in warm light. Next: the render on the GPU, lateral chromatic aberration, AWB and colour (4.4), and Ultra HDR (4.7).
- **E25 first pass:** a RAW stream in the 108MP session crashes the HAL. The 108MP colour error is not the missing colour part of the 12MP lens-shading table (opposite sign), and a busy-scene 108MP/12MP pair cannot separate shading from the two paths' tone differences. 3.11 needs a real flat field (diffuser or evenly lit white wall) at two illuminants.

---

## a. Vision

- **Two engines in one camera.** Lumen drives the Xiaomi HAL engines that the stock MIUI app can no longer run on this ROM (the MIUI APK exits, spec 0.2): camera 4 MFNR, camera 0 RawSuperNight and the 108MP remosaic (DR). It adds its own RAW burst engine next to them. A planner picks the engine for each shot from measured lab results. Neither MIUI nor a GCam port can mix the two.
- **HDR+-class stills from a zero-lag RAW ring.** RAW10 at 4000x3000 runs at 30 fps with no stall (dump:375-377, 511-516; the stall table at 523-567 lists only JPEG), and every request's settings apply to exactly that frame (PER_FRAME_CONTROL, dump:733-734). That supports constantly underexposed bursts plus exact brackets. HAL HDR does not trigger on this ROM (DR HDR section), so this is the realistic route to real dynamic range. Output is Ultra HDR JPEG and 16-bit computational DNG.
- **Calibrated for this one phone.** The HAL publishes ForwardMatrix1 == ForwardMatrix2 (dump:693-704), all-zero distortion (dump:739-740), no shading-map result (dump:248-265) and no hot-pixel map (dump:721-722). Lumen measures its own noise, shading, colour, distortion and gyro data. The decoded Vidhance file gives free priors: main-camera rolling shutter 20.77 ms and gyro offset 0.0109 in the 1080p30 mode, plus LDC splines.
- **Resolution from what the hardware lacks.** There is no telephoto and no OIS (dump:202-203). The main sensor is 3x3-binned behind a lens that resolves past binned Nyquist (DR 108MP detail metric 0.014 vs 0.039-0.050). That combination is the ideal input for handheld multi-frame super-resolution (Wronski et al. 2019) for 2-10x zoom and a 48MP mode. The 108MP mode gets its colour shading fixed and is fused with merged frames.
- **Video modes no Play Store app can reach here.** Public AE ranges stop at 30 fps and there is no 10-bit capability (dump:128-130, 224-225). Xiaomi op modes, however, list 4K60, HDR10+ 4K30/60 and three EIS levels (dump:1615-1693, 3251-3254). Lumen adds its own gyro EIS calibrated from the Vidhance file.
- **Every shot can be reproduced.** Bursts are stored in a replayable format. A lab measures every pipeline change against HAL MFNR and HAL Night. Kept bursts can be re-developed later with a newer pipeline.

---

## b. Guiding architecture decisions

1. **RAW burst plus HAL hybrid: two engines, one planner.**
   - **Decision.**
     - The HAL engines stay first-class: camera 4 MFNR ("Fast"), camera 0 RawSuperNight ("XM Night") and the 108MP remosaic.
     - Lumen's RAW engine (camera 0, op 0) becomes the default for a scene class only after it beats the HAL engine on the lab metrics (3.7).
     - A pure-Java CapturePlanner chooses per shot from `capability.json` (probe results per Build.FINGERPRINT), the scene state and thermal headroom.
     - The HAL merged ideal RAW (1.10), if it can be reached, plugs into Lumen's renderer as a third source.
   - **Why.** HAL engines work today and are hardware-fast. Lumen's engine gives control over exposure, dynamic range and colour. Every HAL path is valid only for one exact tuple of camera, op mode, module and streams (DR), so a planner has to own that choice and its fallbacks.

2. **Capture model: RAW10 ZSL ring on camera 0 with Lumen-owned AE.**
   - **Decision.**
     - Run a repeating RAW10 4000x3000 stream next to the preview. Keep the newest 8-15 frames with their TotalCaptureResults.
     - Lumen runs its own AE from RAW statistics. It targets highlight protection and caps analog ISO at 2000 (dump:707-708; above 2000 the gain is digital and applied after RAW, DR Pro).
     - After the press, it appends exact longer frames with captureBurst.
     - Preview brightness is restored with a tone curve, CONTROL_POST_RAW_SENSITIVITY_BOOST (request key dump:231; per the API documentation the app value only holds with AE off, which matches Lumen-owned AE) or the GL viewfinder (E26).
     - Session keys such as aeTargetFpsRange (dump:294-295) are set when the session is created, never flipped on the repeating request.
   - **Why.** It gives zero shutter lag, one burst source for HDR, Night, SR and long exposure, and per-frame control. Ring frames inherit the preview AE, so AE ownership is part of the design, not an add-on.

3. **Lens coverage with one open device.**
   - **Decision.**
     - Treat cameras 0, 2 and 4 as mutually exclusive: each has resource cost 98 (dump:113, 6168, 11615).
     - First choice: a ring on logical camera 4 using physical-camera RAW streams (OutputConfiguration.setPhysicalCameraId).
     - Fallback: rebuild the session on each lens switch.
     - Calibration, CFA and size always key on the frame's activePhysicalId. Camera 4 advertises one 4000x3000 GBRG RAW (dump:11794-11799, 12140-12141), but its 0.6x master is camera 2, which is 3280x2464 RGGB (dump:6637-6638).
   - **Why.** Seamless 0.6-10x zoom on Lumen's pipeline is only possible inside camera 4. E24 and E33 decide which route.

4. **GPU stack.**
   - **Decision.**
     - A C++17 core `lumen_core` with two backends: a NEON CPU reference (the correctness oracle) and OpenCL on the Adreno 660.
     - libOpenCL.so is loaded by dlopen after declaring `<uses-native-library>`. It is in /vendor/etc/public.libraries.txt.
     - Camera buffers are imported zero-copy through `cl_qcom_android_ahardwarebuffer_host_ptr` (present in libCB.so).
     - The viewfinder is GLES 3.1 from Java (SurfaceTexture, external OES texture, SurfaceView).
     - Vulkan (1.1 present) is deferred. The Hexagon HTP is used only through NNAPI. Direct FastRPC needs root (moonshot M7).
     - If the OpenCL probe (E30) fails, the same core gets a native GLES 3.1 compute backend.
   - **Why.**
     - Zero-copy HardwareBuffer import needs JNI in any case: Java EGL lacks eglGetNativeClientBufferANDROID, and Java has no Vulkan binding.
     - The same code builds into the app and into a Termux `lumen-cli`, so bursts replay bit-exactly. (The Debian chroot is glibc and cannot load the bionic vendor driver.)
     - Xiaomi ships OpenCL binaries for this GPU (/vendor/etc/camera/*opencl*), so this is a production path on this chip.

5. **Processing queue.**
   - **Decision.**
     - At the shutter, the chosen ring frames are copied into a pre-allocated pool of app-owned HardwareBuffers, and the camera Images are closed at once.
     - The pool goes to a `:proc` foreground service (type mediaProcessing) that runs a journaled job (CAPTURED, PROCESSING, ENCODED, PUBLISHED).
     - The burst is written to disk in LBF format in the background. It is deleted after publishing unless "keep bursts" is on. A MediaStore row is inserted with IS_PENDING=1 at the shutter.
     - If E23 shows that the disk write is fast (under about 300 ms for 8 frames), switch to persist-first for full crash safety. E23 measured ~0.5 s for 8 RAW10 frames (and ~40 ms for the pool copy), so memory-first stays.
   - **Why.** Shot-to-shot time stops depending on merge time. A GPU-driver crash in `:proc` cannot take down the viewfinder. Shots survive backgrounding. Holding camera Images would stall the ring under the ImageReader maxImages contract.

6. **One configuration language and three data formats.**
   - **Decision.**
     - The Experiment text grammar (Experiment.java) becomes the only configuration language: built-in recipes, probes (with `expect.*` lines), lab recipes and settings snapshots.
     - LBF is the burst container and `lumen-cli` replays it.
     - `capability.json` records probe verdicts and the published-key inventory for each graph.
   - **Why.** The grammar already drives the camera reliably on this phone. A second config system would drift from it.

7. **Build stays on the phone.**
   - **Decision.**
     - Keep build.sh: javac, d8 and apksigner, plus a Makefile for Termux clang 21 targeting aarch64-linux-android33. No Gradle.
     - Guards after linking reject any RUNPATH and any NEEDED library not on the public lists.
     - Link /system/lib64/libandroid.so by explicit path. Termux's libandroid-stub shadows it and lacks APerformanceHint/AThermal.
   - **Why.** Every missing piece is in the Termux repo (opencl-headers, vulkan-headers, shaderc, patchelf, libjpeg-turbo-static, clinfo). Gradle does not run well on an arm64 phone.

8. **Root policy.**
   - **Decision.**
     - Core features never need root or hidden APIs.
     - Root extras are optional and greyed out when the companion module (3.16) is absent: CHI logging, CamX and miviinfo overlays, system-app install, DSP sepolicy and hidden_api_policy.
   - **Why.** A ROM or APatch change must not break the camera. A sepolicy rule cannot be scoped to Lumen alone (all apps share untrusted_app), so root grants widen access for every app.

9. **Clean-room algorithms.**
   - **Decision.**
     - Algorithms come from published papers.
     - No GCam code, configs or models.
     - No Xiaomi models (.dlc) or algorithm binaries. Vendor tuning files are read only as numeric priors (Vidhance calibration, the hdr_ui9_params bracket).
   - **Why.** It is the owner's rule, and it keeps the pipeline fully understood and tunable.

10. **The lab is the quality gate.**
    - **Decision.** No pipeline change becomes a default without a golden-burst regression run and an A/B against HAL MFNR and HAL Night (3.7).
    - **Why.** HAL MFNR is visibly smoother than Night (DR). Quality trade-offs need numbers, not impressions.

---

## c. Phased roadmap

Phases are ordered by dependency first, then impact. Phase 5 (video) depends only on Phases 1-2, apart from 5.11-5.13. It can run alongside Phases 3-4 if video is wanted sooner. It sits after the stills pipeline because photo quality is the owner's stated priority.

### Phase 1: Fast and complete on the HAL engines

**Goal.** Make the existing HAL engines feel like a flagship camera, add the instrumentation every later phase needs, and run the cheap HAL unlock experiments. Java only, with no new streams on the proven recipes.

| # | Item | What (evidence) | Status | Effort | Impact | Key dependency |
|---|---|---|---|---|---|---|
| 1.1 | Experiment harness v2 | Adds:<br>- `base = <mode>`, which appends to a built-in recipe instead of replacing it (today a file replaces it, CameraController.java:154-165)<br>- `phys.<id>.*` outputs<br>- `raw.size/format/usage/maxImages/repeat`<br>- `burst.N` with per-frame keys<br>- `reprocess`<br>- a tonemap-curve value type<br>- `dump.every`, plus dump prefixes org.quic., com.qti.node., com.mi. and com.vidhance.<br>- `still.autoAnchor`<br>Enforces the stream limits [1 3 2] (dump:216-217). Sends keys that are not session keys per request, because cameraserver drops them from session parameters (dump:294-300). | likely | M | 4 | none |
| 1.2 | Telemetry and hang recovery | - JSONL log per capture: recipe, keys, timings, PSS, thermal<br>- uncaught-exception handler and ApplicationExitInfo on start<br>- per-capture watchdog that reopens the device and quarantines the recipe<br>The camera 4 "No TBM" hang gives the app no error (DR MFNR). | likely | M | 4 | none |
| 1.3 | HAL probe suite and capability.json | - Probe files with `expect.*` lines, run from a Self-test screen<br>- per-graph inventory of published result keys<br>- image checks for known quirks (Night Cb/Cr swap, 108MP corner chroma)<br>- automatic re-run when Build.FINGERPRINT changes<br>Root runs reuse $PREFIX/tmp/exp/run.sh, batch.sh and camxlog.sh. | likely | M | 4 | 1.1, 1.2 |
| 1.4 | Instant shutter on the HAL paths | - Skip the AF trigger when AF is focused and AE has converged. MIUI sends AF_TRIGGER IDLE (spec 2.7); Lumen always triggers (CameraController.java:216-225).<br>- Fire on touch-down and show an instant thumbnail from the viewfinder.<br>- Re-arm the shutter on capture completed, not on save (MainActivity.java:175-180). | likely | S | 5 | 1.2 |
| 1.5 | Exposure controls | - EV ±4 in 1/6 steps (dump:131-134)<br>- long-press AE/AF lock (dump:172-175)<br>- separate AE and AF reticles (maxRegions [1 0 1], dump:145-146)<br>- QTI metering: average, centre or spot (dump:755-756)<br>- EV100 readout<br>Check the effect through result ISO and exposure, because aeLock is not a result key. | likely | M | 5 | none |
| 1.6 | HAL HDR unlock | Try three triggers (E10, E11, E12):<br>- the operation session key; its static default 0 matches the logged "Config OpMode:0" (dump:3369-3370)<br>- public scene mode HDR (dump:139-140)<br>- the burst-tag bracket (spec 3.3)<br>Prior is low: MIUI never sends the operation key (spec 2.4). | exp | M | 5 | 1.1 |
| 1.7 | Camera 4 non-MFNR stills | Fix the "YUV_Out2 No TBM" hang with isFusionOn=0, isParallelSnapshot=0, the MCX master callback, the preview template, then physical outputs (E13, E33). This unlocks a fast mode and HAL HDR/SR on the zoom camera. | exp | M | 5 | 1.1 |
| 1.8 | Complete metadata | - Full EXIF from each still's TotalCaptureResult: ISO including boost, f/1.75, 5.96 mm, about 25 mm equivalent, LensModel from activePhysicalId (dump:11748)<br>- opt-in GPS and heading<br>- XMP provenance: mode, op, frames, pipeline version<br>- DNG location and thumbnail<br>Today Night and 108MP files carry only orientation (MediaSaver.java:102-112). | likely | M | 4 | none |
| 1.9 | Fast launch and mode switching | - Time each launch stage.<br>- Open the device before the surface exists.<br>- Cache lens probing per fingerprint (16 ids today, Lens.java:29).<br>- Keep the device open across camera-0 modes (open() always closes it, CameraController.java:141-152).<br>- Use instant AEC on the first frames (dump:1587-1588).<br>- Close without blocking: onPause joins the camera thread while device.close() runs (about 0.6 s after a 108MP session, "Activity pause timeout"). Quit the thread from StateCallback.onClosed instead, which also stops the onClosed post to a dead handler. | likely | M | 4 | 1.2 |
| 1.10 | HAL ideal RAW | Sweep RawCbSourceType (a session key, dump:294-300; hal:455) on Night with a RAW stream, and McxRawCallbackInfo on camera 4 (E15). If it works, save the HAL-merged Bayer frame as a DNG. | exp | S | 4 | 1.1 |
| 1.11 | MFNR control | Frame-count presets, a shutter-press anchor (hal:889), and QLL and SWMF tests (E16). camx sets MfnrDynamicFrameEnable twice (=0 at line 42, =1 at line 84), and the dynamic count is what runs. | exp | S | 4 | 1.1 |
| 1.12 | Multi-frame 108MP remosaic | inputNum 2, 4 and 6 on the HIRES recipe with mfnr kept at 0 first, because camera 0 with mfnr=1 gave camera error 4 (DR MFNR) (E17). | exp | S | 4 | none |
| 1.13 | 108MP colour shading via HAL keys | android.shading.mode HIGH_QUALITY (request key dump:239, modes dump:715-716), plus the enableShadingCorrection and DisableOfflineLSC request keys (E18). Fallback is 3.11. | exp | S | 4 | none |
| 1.14 | MIVI third-party SDK route | session.type 0 first, then 0xff0a. Set operation and clientName = com.snapchat.android (on the AppList, miviinfo.json:4-14) plus com.xiaomi.algo.* keys (E19). Could expose Xiaomi HDR, MFNR, depurple, LDC, bokeh and front night without root. SELinux is not the blocker: the engine runs inside the provider. | exp | M | 4 | 1.1 |
| 1.15 | Front camera HAL modes | 16MP QCFA via op 0x8007 (sensor mode 4608x3456@30, dump:4975-4979), and front MFNR and night via op 0x8005 (E20). | exp | M | 4 | 1.1 |
| 1.16 | HAL MFSR inventory at zoom | Read org.quic.camera2.mfsrconfigs.* (hal:650-651) from camera 4 MFNR stills at 2x and 5x (E14). This decides how much 6.1 adds at zoom. | exp | S | 4 | 1.1 |
| 1.17 | Shooting basics | Controls that rotate with hysteresis, grids, a level with haptic snap and auto-straighten, shutter haptics, a progress ring for MFNR and Night, TalkBack labels, self-timer, volume and Bluetooth-remote shutter, and aspect ratios on the YUV paths. | likely | M | 3 | none |
| 1.18 | Settings and custom modes | Typed, versioned settings in the Experiment grammar; C1-C3 presets; an in-app editor for experiment.txt (no adb needed); onboarding. | likely | M | 3 | 1.1 |
| 1.19 | 12MP HEIC output | Hardware c2.qti.heic.encoder (media_codecs_lahaina.xml:288-302) for the YUV paths. | likely | S | 3 | 1.8 |
| 1.20 | Face detection and face-priority 3A | SIMPLE mode with up to 10 faces (dump:717-720); face boxes; AE and AF regions from faces. The QTI blink and smile keys are tested separately. | likely | S | 3 | 1.5 |
| 1.21 | Flash, torch, front screen flash | - Public flash AE modes with precapture (dump:126-127)<br>- backwardfetchframe=1 on flash stills (hal:953), so ZSL does not return a pre-flash frame<br>- white overlay for the front camera, which has no flash (dump:3593-3594) (E37) | exp | S | 3 | 1.4 |
| 1.22 | Smart scene hints | Read the ASD, misd tripod and ultrawide-recommendation, lens-dirty and HDR detector results (hal:720-759). Show Night, HDR, 0.6x and clean-lens chips (E21). | exp | S | 3 | 1.1 |
| 1.23 | HAL Night variants | mivi.supernight.mode 1, 2, 5 and 6; the tripod hint; night inside the Photo session. Op 0x8014 is likely a dead end: MIUI uses it only for its app-side RAW merge (x4.java:1271). | exp | S | 3 | 1.1 |
| 1.24 | Macro PureShot | Xiaomi's macro multi-frame deblur on camera 3 (pureShot_parameter.xml: 5 frames, sharpest-frame selection). Test with mfnr=0 first (E22). | exp | M | 3 | 1.1 |
| 1.25 | Pro metering fixes | Two gaps seen on the device:<br>- ISO priority: auto shutter cannot exceed about 83 ms, because the slowest AE range is [12,12] (dump:128-130). ISO 400 indoors came out about 1 stop dark.<br>- Shutter priority: auto ISO stops at the analog 2000. 1/250 indoors came out about 3 stops dark.<br>Fix: meter in Lumen from the last auto ISO × exposure product, and send the computed shutter or ISO through the manual path, which reaches 30 s and ISO 6400 (DR Pro). Show a ±EV meter in the Pro bar. | likely | S | 4 | none |

**Exit criteria.**
- With AF converged, the still's SENSOR_TIMESTAMP is within 100 ms of touch-down in the median. Today the AF lock wait adds up to 1.5 s.
- In Photo, the shutter re-arms no more than 1.2 s after the press, and 3 presses in 4 s all produce files.
- A script over DCIM/Lumen finds ExposureTime, ISO, FNumber, FocalLength, LensModel and DateTimeOriginal with offset in 100% of files.
- Cold launch to first preview frame and the camera-0 mode-switch time are both at least 30% faster than the first measurement.
- The probe suite is green for PHOTO_SAT, NIGHT_MAIN, PRO_MAIN and HIRES_MAIN, and E10-E24 each have a pass, fail or hang verdict in DR.
- A 200-shot soak has no frozen shutter: every hang is recovered within 5 s.

### Phase 2: Pro viewfinder and controls

**Goal.** A GPU viewfinder with pro aids, manual control in every mode and on every lens, and an in-app viewer for A/B comparison. Still Java only.

| # | Item | What (evidence) | Status | Effort | Impact | Key dependency |
|---|---|---|---|---|---|---|
| 2.1 | GPU viewfinder | EGL14/GLES 3.1 render thread: an app-owned SurfaceTexture, then shader passes, then a SurfaceView. The texture consumer is the same as TextureView's, so the HAL stream set does not change. The TextureView path stays as a fallback. MIUI also does peaking and histograms on the GPU. | likely | L | 5 | 1.3 |
| 2.2 | Exposure aids | GPU histogram, zebras and false colour. RAW headroom comes from the HAL bayer_exposure stats and histogram.stats_hdr, which already appear in Lumen's result logs. | likely | M | 4 | 2.1 |
| 2.3 | Manual focus, peaking, magnifier | AF OFF plus LENS_FOCUS_DISTANCE on cameras 0, 4 and 3 (macro down to 33 dpt, dump:9055-9056); peaking threshold scaled by ISO; centred 4x punch-in (the crop is CENTER_ONLY, dump:568-569). | likely | M | 4 | 2.1 |
| 2.4 | White balance in Kelvin with tint | Three routes:<br>- A: AWB OFF plus AWBCCT, MIUI's route (hal:180)<br>- B: QTI manualWB (dump:1657-1660)<br>- C: COLOR_CORRECTION gains and transform<br>CCT readout comes from neutralColorPoint. The route is chosen per mode (E36). | exp | M | 4 | 1.1 |
| 2.5 | Looks and dual exposure sliders | Brightness (EV) and Shadows (LTM) sliders. Natural, Flat and Vivid profiles use the public route first: a 64-point curve plus EDGE and NR modes (dump:182-183, 214-215, 725-728). Then the QTI LTM, ADRC, saturation and sharpness keys (dump:751-752, 1577-1578, 1730-1735) (E35). | exp | M | 4 | 1.5 |
| 2.6 | Pro and RAW on every lens (+) | Manual ISO and shutter plus DNG on the ultrawide (public exposure up to 36.3 s, dump:6639-6642) and the macro. The Pro DNG path works on camera 0 (DR, 2026-12-15); the other lenses are untested. | exp | M | 4 | 1.1 |
| 2.7 | In-app viewer with A/B | Tiled deep zoom (108MP-safe), an EXIF/XMP info sheet, blinkies, a before/after wipe against a stored reference, and HDR window mode. | likely | L | 4 | 1.8 |
| 2.8 | Burst, intervalometer, stability shutter | - Repeating YUV 4000x3000 burst at about 30 fps capture, limited by encoding (HAL JPEG stalls 78 ms, dump:523-525)<br>- intervalometer in a camera foreground service that owns the device<br>- shutter that waits for gyro stillness | likely | M | 3 | 1.19 |
| 2.9 | Exposure bracketing capture | AEB of 3, 5 or 7 DNGs via captureBurst. Frames longer than 1 s use the QTI path, because the public range ends at 1 s (dump:649-652). Analog ISO stays at or below 2000. | exp | S | 3 | 2.6 |
| 2.10 | Thermal governor v1 | getThermalHeadroom, thermal zones (camera-0-usr and xo_therm are readable without root from Termux; re-test from Lumen) and xiaomi.thermal.thermalLevel/AlgoDisableMask. Battery temperature is a placeholder on this phone (dead fuel gauge), so never use it. | likely | S | 3 | 1.2 |
| 2.11 | System integration | Quick Settings tile, secure lock-screen camera with a session-only viewer, double-press power (config_doubleTapPowerGestureMode=2), launcher shortcuts. | likely | S | 3 | 2.7 |
| 2.12 | Release signing and manifest | Release key backed up off the phone; v2 and v3 signing; manifest entries for later phases (libOpenCL.so, FGS types, HIGH_SAMPLING_RATE_SENSORS, RECORD_AUDIO). | likely | S | 3 | none |

**Exit criteria.**
- The GL viewfinder is no more than 1 frame slower than TextureView (SENSOR_TIMESTAMP against vsync), and the four recipes still produce identical stills (probe suite green).
- Overlay passes cost at most 3 ms of GPU time per 1600x1200 frame (timer queries).
- In Pro, manual 3200 K under halogen puts a grey card within ±3 a*/b*. Photo and Night either meet the same bound or the failing route is documented.
- The viewer pans a 12000x9000 image at 100% with a Java heap under 100 MB.
- Double-press power to first frame takes at most 1 s from the lock screen.

### Phase 3: Own-pixel platform

**Goal.** A zero-lag RAW ring, the native GPU core, replayable bursts, the lab and per-lens calibration. The visible wins are the 108MP colour fix, burst DNG and quality numbers.

| # | Item | What (evidence) | Status | Effort | Impact | Key dependency |
|---|---|---|---|---|---|---|
| 3.1 | Native toolchain | Makefile called from build.sh: Termux clang with `--target=aarch64-linux-android33`, bundled libc++_shared, readelf guard (RUNPATH and non-public NEEDED), explicit /system/lib64/libandroid.so, 16 KB alignment. The same sources build `lumen-cli`. | likely | M | 4 | none |
| 3.2 | Capture core refactor | CameraHost; immutable SessionGraph (camera, op, module, session keys, stream list); pure-Java CapturePlanner; CaptureExecutor with several captures in flight and per-plan watchdogs; image listeners off the camera thread; built-in recipes kept byte-identical. | likely | L | 5 | 1.3 |
| 3.3 | GPU compute core (lumen_core) | NEON reference plus an OpenCL backend loaded by dlopen; zero-copy AHB import; program-binary cache keyed by driver version; low queue priority so the viewfinder stays smooth (E30). | likely | L | 5 | 3.1 |
| 3.4 | RAW ZSL ring on camera 0 | Repeating RAW10 4000x3000 at 30 fps (dump:375-377, 511-516); 8-15 frames plus their results; Lumen-owned AE with analog ISO at or below 2000 (E23). | likely | M | 5 | 3.2 |
| 3.5 | LBF burst format and lumen-cli | Each burst has a manifest, characteristics, raw frames exactly as delivered, per-frame result keys (including vendor blobs such as xiaomi.mivi.ellc.gyro) and gyro samples. Readers in C++ and numpy. CLI commands: `process`, `to-dng`, `import-hdrplus` (the public HDR+ dataset). | likely | M | 5 | 3.1, 3.2 |
| 3.6 | Processing queue | `:proc` foreground service (mediaProcessing), HardwareBuffer pool, job journal, background LBF write, IS_PENDING MediaStore rows, resume after a crash (decision 5). | likely | L | 5 | 3.4, 3.5 |
| 3.7 | Image-quality lab | Scene kit plus metrics: noise σ, MTF50 (Burns slanted edge), dead-leaves acutance, CIEDE2000, dynamic range, ghosting, clipped %. Golden bursts, HTML A/B pages against HAL MFNR, HAL Night and GCam, and a pre-push regression run. | likely | L | 5 | 3.5 |
| 3.8 | Lens coverage for the ring | Choose between a camera 4 ring with physical RAW streams (camera 4 lists RAW, dump:11794-11799) and a rebuild per lens. Key CFA, size and calibration on activePhysicalId (E24, E33). | exp | M | 5 | 3.4 |
| 3.9 | Gyro recorder and sync | LSM6DSO up to 500 Hz on the same REALTIME clock as the camera (dump:659-660). Vidhance priors: main camera 20.77 ms rolling shutter and 0.0109 offset, ultrawide 32.71 ms and 0.1784, front 14.64 ms and 0.0884, all for the 1080p30 mode only, units unconfirmed. Fit them per sensor mode (E34). | likely | M | 4 | 3.2 |
| 3.10 | Noise calibration | Poisson-Gaussian model (Foi et al. 2008) per CFA channel for analog ISO 50-2000 on cameras 0, 2 and 3; FPN; hot-pixel list (no HAL map, dump:721-722); black level against thermal-zone temperature; comparison with the HAL noiseProfile (dump:248-265). Single RAW stills are enough. | likely | M | 4 | 3.5 |
| 3.11 | Lens shading calibration and 108MP colour fix | A flat-field RAW settles whether lensShadingApplied=TRUE holds (dump:661-662). Build per-lens gain maps and a DNG GainMap. The 108MP chroma field comes from the 108MP/binned ratio, interpolated by neutralColorPoint (AWBCCT is not published) (E25). | exp | M | 4 | 3.10 |
| 3.12 | Colour and geometry calibration | ColorChecker matrices per physical camera under D65 and Standard A, with cross-lens matching. Only FM1 == FM2 is a real anomaly (dump:693-704); identity CalibrationTransforms are normal on Android. Checkerboard distortion calibration uses the Vidhance LDC splines as priors. | likely | M | 4 | 3.11 |
| 3.13 | Memory plan | No pixels on the Java heap. Today a 108MP shot allocates a 162 MB byte[] plus copies (CameraController.java:713, MediaSaver.java:57-62). Add per-mode budgets, 108MP strips, and onTrimMemory shrinking the ring. | exp | M | 4 | 3.3 |
| 3.14 | 108MP output pipeline | Strip pipeline: colour fix, then HEIC or a multithreaded libjpeg-turbo JPEG. The HEIC codec takes one full-frame input; real tiling needs the HEVC-tile grid route (E31). | exp | M | 4 | 3.11, 3.13 |
| 3.15 | HAL YUV reprocessing stage | Camera 0 YUV and PRIVATE reprocessing (dump:224-225, 302-305) for hardware JPEG and ISP finishing, A/B-tested in the lab. There is no effectiveExposureFactor request key, so watch for over-denoising. Camera 6 (cost 1, dump:18864) as a concurrent reprocess device is a separate test (E40). | exp | M | 3 | 3.2 |
| 3.16 | Root companion module | CHI-log toggle with provider restart, READ_LOGS grant, CamX and miviinfo overlays, system-app install. A safe-mode disable switch. | exp, root | M | 3 | 3.2 |

**Exit criteria.**
- The RAW10 ring holds at least 29.5 fps for 60 s with preview: no SENSOR_TIMESTAMP gap over 50 ms and a flat Java heap.
- The shutter re-arms within 300 ms after an 8-frame hand-off. Killing the app mid-queue loses none of 20 shots.
- `lumen-cli to-dng` reproduces DngCreator's pixel data exactly for the same frame.
- Noise fits for ISO 50-2000 on cameras 0, 2 and 3 have no more than 5% residual, and agreement with the HAL noiseProfile is recorded.
- On a 108MP flat field, the corner-to-centre chroma difference is at most ΔE2000 3, and a 108MP shot adds less than 50 MB to the Java heap.
- A golden set of at least 10 scenes is stored with baselines for single frame, HAL MFNR and HAL Night.

### Phase 4: Lumen stills pipeline

**Goal.** Lumen's own Photo and Night engines beat the HAL engines on the lab metrics, with Ultra HDR and computational DNG output.

| # | Item | What (evidence) | Status | Effort | Impact | Key dependency |
|---|---|---|---|---|---|---|
| 4.1 | HDR+ align and merge | Hasinoff et al. 2016 on Bayer data: reference is the sharpest of the first 3 frames, 4-level tile alignment with a gyro prior, DFT-domain Wiener merge using 3.10, plus 1-3 longer frames after the press (HDR+ with bracketing, 2021). Output is 16-bit linear Bayer (the source is 10-bit, white level 1023, dump:657-658). | likely | L | 5 | 3.3, 3.4, 3.10 |
| 4.2 | Local tone mapping | Exposure fusion of synthetic exposures (Mertens 2007) or fast local Laplacian filtering (Aubry 2014), a filmic curve and face weights. A bilateral-grid approximation (Chen 2016) covers previews and large outputs. | likely | L | 5 | 4.1 |
| 4.3 | Demosaic, denoise, sharpen | Malvar-He-Cutler or RCD demosaic; wavelet luma and quarter-resolution chroma denoise driven by the noise model; sharpening gated by SNR. | likely | L | 4 | 3.10 |
| 4.4 | Colour rendering and AWB | Matrices interpolated by CCT; FFCC (Barron and Tsai 2017) with the HAL neutral as prior; Display P3 output; 3D-LUT looks: Natural, Film, Mono. | likely | M | 4 | 3.12 |
| 4.5 | Photo engine selection | The planner picks the Lumen merge or HAL MFNR per scene from capability.json and lab thresholds. HAL MFNR stays as "Fast" and covers 0.6x until 3.8 lands. | likely | M | 5 | 4.1-4.4, 3.7 |
| 4.6 | Night Sight v1 | Motion metering from gyro and preview flow (Liba et al. 2019) sets exposure and frame count; streaming HDR+ merge; night tone curve; FFCC. HAL Night stays available as "XM Night". | likely | L | 5 | 4.1, 4.2, 3.9 |
| 4.7 | Ultra HDR output | Gainmap (API 34) from the linear merge. Rotate pixels before encoding, because the ExifInterface rewrite in MediaSaver.setOrientation may drop the gain map. 12MP through Bitmap.compress; 108MP only through native libultrahdr (a 432 MB ARGB bitmap otherwise). | likely | S | 4 | 4.2 |
| 4.8 | WYSIWYG viewfinder | Per-mode curve or LUT plus a bilateral grid refit from the analysis stream; a night viewfinder with temporal filter and gain. A global LUT alone cannot predict local tone mapping (E26). | exp | M | 4 | 2.1, 4.2 |
| 4.9 | Computational DNG | Own DNG 1.6 writer: 16-bit CFA or LinearRaw, our matrices, NoiseProfile scaled for the merge, BaselineExposure, GainMap opcode, ProfileGainTableMap. DngCreator is tied to white level 1023 and the HAL matrices. | likely | M | 4 | 4.1, 4.4 |
| 4.10 | Render the HAL ideal RAW | If 1.10 passes, run the HAL-merged Bayer through 4.2-4.4. Check its black level, whether LSC and WB are already applied, and its bit depth. | exp | S | 4 | 1.10, 4.4 |
| 4.11 | Re-develop from a kept burst (+) | The viewer re-renders a stored LBF burst with a newer pipeline, a different reference frame or a different look. Retention is a setting. | likely | M | 4 | 2.7, 3.5, 4.1 |
| 4.12 | Flicker-aware exposure (+) | Antibanding (dump:124-125) for short underexposed frames under 50 Hz lights; read xiaomi.NCSFlickerLightData (published in results); round exposure to multiples of 10 ms when flicker is seen. | exp | S | 3 | 3.4 |
| 4.13 | Hybrid HAL path | HAL MFNR and Night YUV with a known 64-point curve and LTM at minimum, linearised, then Lumen tone, colour, LUT and Ultra HDR, so every engine has one look. It cannot recover highlights the HAL already clipped (E26). | exp | S | 3 | 4.2 |
| 4.14 | Top Shot (+) | Pick the best ring frame by sharpness, blink and smile; offer the alternates in the viewer. | likely | M | 3 | 3.4, 1.20 |
| 4.15 | Motion photos | 1.5 s before and after the press, encoded to HEVC from the GL viewfinder with no extra camera stream (a VIDEO_ENCODE consumer changed the CamX usecase before, DR 108MP), stored in a Motion Photo 1.0 container. | likely | M | 3 | 2.1 |
| 4.16 | Exposure fusion and focus stacking | Merge the 2.9 brackets. Focus stacking for macro uses Laplacian-pyramid selection with alignment for focus breathing. | exp | M | 3 | 2.3, 2.9, 4.1 |

**Exit criteria.** On the golden set, against HAL MFNR at 1x:
- Clipped-highlight pixels are at most 1/4 of HAL's, meaning at least 1 EV more headroom.
- Shadow noise σ is no higher.
- MTF50 and dead-leaves acutance are within -5% or better.
- Ghosting on the moving target is no worse.

Also:
- ColorChecker mean ΔE2000 is at most 3 under D65 and halogen on cameras 0 and 2. The hue difference between ultrawide and wide on a shared scene is at most 2 ΔE.
- 12MP: press to published file in at most 1.5 s, shot-to-shot at most 0.5 s, and 10 back-to-back shots never block the shutter.
- Night Sight v1 matches or beats HAL Night on noise σ and texture in at least 3 of 4 dark scenes, with no longer capture time.

### Phase 5: Video

**Goal.** Pro video on the Xiaomi op modes, then Lumen's own stabilisation and processing.

| # | Item | What (evidence) | Status | Effort | Impact | Key dependency |
|---|---|---|---|---|---|---|
| 5.1 | Recording engine | - MediaCodec plus MediaMuxer. MediaRecorder is capped at 30 fps and 73.5 Mbps HEVC (media_profiles_lahaina.xml:1666-1680).<br>- Direct encoder surface on TEMPLATE_RECORD.<br>- setTimestampBase(SENSOR) keeps the BOOTTIME clock.<br>- 4 GB file rollover.<br>- Foreground service of type camera and microphone. | likely | L | 5 | 1.1 |
| 5.2 | HAL EIS presets | Standard 0x8004, Super 0x800D, Pro 0x800F, Off 0xF010, each with VIDEO_STABILIZATION_MODE=1 and module 162. Super and Pro run at 30 fps only, because MIUI forces 0x8004 or 0x803C at 60. The main camera has no OIS (E27). | exp | M | 5 | 5.1 |
| 5.3 | 4K60 | Op 0x803C or 0x8004 with AE [60,60] as both session and request key; sensor mode 3 is 4000x2252@60 (dump:1665-1669). The encoder load is 1,944,000 of a 1,958,400 MB/s budget (E27). | exp | M | 5 | 5.1 |
| 5.4 | HDR10 / HDR10+ | Op 0x8024; session HDRVideoMode=2 (int, dump:296) plus a per-request streamconfigs.HDRVideoMode (byte); HEVC Main10 with BT.2020 PQ (dump:3251-3254) (E28). | exp | L | 5 | 5.1 |
| 5.5 | Audio | AudioRecord UNPROCESSED stereo, which is the real two-mic endfire path ("camcorder-dmic" is a single mic); float 48 kHz; USB and wired mics; meters, limiter and monitoring; BOOTTIME timestamps. | likely | M | 4 | 5.1 |
| 5.6 | Slow motion | Constrained high-speed 1080p120 (dump:151-171), AVC first (the vendor profiles do not validate HEVC HFR); 240 fps as a test; speed ramps by rewriting PTS. | likely | M | 4 | 5.1 |
| 5.7 | Pro video controls | 24, 25, 30, 50 and 60 fps through the AE range, or AE OFF with SENSOR_FRAME_DURATION read back; shutter priority through the QTI keys; Kelvin from 2.4; focus pulls. | exp | M | 4 | 5.1, 2.3, 2.4 |
| 5.8 | Log profile and LUT monitor | 64-point log curve with NR minimal, EDGE off, ADRC off (hal:342) and LTM at minimum; .cube monitoring LUT, zebras and waveform. MIUI's own log is 8-bit on vili. | likely | M | 4 | 2.1, 5.1 |
| 5.9 | Zoom while recording | Camera 4 switches lenses only at 720p30 and 1080p30 (videoSATSupportedRange=0x03, camx:13). At 4K and 60 fps, use a damped digital-zoom ramp on the main lens. | exp | M | 4 | 5.1 |
| 5.10 | Thermal governor v2 | Step-down ladder: preview fps, then own EIS to HAL EIS, then bitrate, then 60 to 30 fps at a GOP boundary; an estimate of recording time left. | likely | M | 4 | 2.10, 5.1 |
| 5.11 | GL ingest path | ImageReader with PRIVATE format and VIDEO_ENCODE plus GPU_SAMPLED usage, so CamX keeps the video usecase; JNI AHB to EGLImage; shaders; encoder surface. | exp | M | 4 | 3.1, 5.1 |
| 5.12 | Own gyro EIS | Lookahead smoothing; per-row rolling-shutter warp (Karpenko et al. 2011); Vidhance LDC folded into the same mesh; horizon lock at 1080p or lower (diagonal 2203 px is under 2252). | likely | XL | 5 | 5.11, 3.9 |
| 5.13 | Night video | HAL op 0x8031 with module 214 first (check for the Night Cb/Cr swap). Then Lumen's own gyro-aligned temporal denoise, since the vendor software MCTF is a stub (libmctfengine_stub.so). | exp | L | 4 | 5.1, 5.11 |
| 5.14 | Live shot and frame grab | TEMPLATE_VIDEO_SNAPSHOT JPEG at 4000x3000 (recommended configs include VIDEO_SNAPSHOT, dump:572-579); a multi-frame grab. | likely | S | 3 | 5.1 |
| 5.15 | Timelapse and hyperlapse | Decimation with PTS rewrite; Joshi et al. 2015 frame selection plus EIS; night timelapse from Pro and Night shots with deflicker. | likely | M | 3 | 5.1, 5.12 |
| 5.16 | SDR video HDR | HAL MFHDR (op 0xF002, EnableMFHDR; dump:1748-1749), later Lumen's own alternating-exposure merge. | exp | L | 3 | 5.3 |
| 5.17 | Wind-noise reduction | Coherence between the UNPROCESSED mics (Nelke and Vary 2014). | likely | M | 3 | 5.5 |
| 5.18 | 8K check | 7680x4320 encoder surface. Offer it only if measured detail beats upscaled 4K: there is no 8K sensor mode and the IFE line width is 7296 (dump:1651-1652). | exp | M | 3 | 5.1 |
| 5.19 | Front camera video (+) | 4K30 and 1080p60 (dump:4926-4931) with own EIS from the Vidhance front entry. | likely | S | 3 | 5.1 |
| 5.20 | Cinematic bokeh video | extendedSceneMode 2 on camera 4 (only zoom 4.0 is advertised, dump:14799-14800) and com.xiaomi.algo.videoBokehRear* (hal:233-234). | exp | S | 2 | 5.1 |
| 5.21 | Audio zoom | Own MVDR beamformer on 3 UNPROCESSED channels with measured mic geometry. | exp | L | 2 | 5.5 |

**Exit criteria.**
- 10 minutes of 4K30 HEVC with HAL EIS has no timestamp gap over 1.5 frame intervals, and a clap test shows A/V offset of at most 1 frame at both start and end.
- If 5.3 passes, 5 minutes of 4K60 run without thermal shutdown. Otherwise 4K60 is marked blocked in capability.json.
- 1080p120 drops no more than 0.5% of frames.
- On a fixed walking route, own EIS leaves no more residual angular velocity than HAL EIS Standard.
- HDR10 output is tagged bt2020/smpte2084 and has more than 256 distinct luma codes on a gradient, or the route is recorded as blocked.

### Phase 6: Zoom, resolution, depth and extremes

**Goal.** Use the merge stack and the aliased binned sensor for zoom and resolution, then add depth, astro and the remaining flagship modes.

| # | Item | What (evidence) | Status | Effort | Impact | Key dependency |
|---|---|---|---|---|---|---|
| 6.1 | Handheld multi-frame super-resolution | Wronski et al. 2019 kernel regression straight from the Bayer burst: replaces demosaic at 1x, gives true SR up to 2x and SR plus upscaling up to 10x, and a 48MP mode. Distortion and lateral CA are folded into the output coordinates. Hand tremor without OIS supplies the sub-pixel shifts. | likely | XL | 5 | 4.1, 3.9 |
| 6.2 | Optics corrections | Own distortion correction (ultrawide first); lateral CA; depurple next to clipped edges; optional PSF deconvolution. Test the HAL LDC and depurple tags first (E38). | likely | M | 4 | 3.12 |
| 6.3 | ML runtime and semantic masks | LiteRT GPU delegate over OpenCL, plus an NNAPI probe for the HTP (apps cannot open the DSP directly). Sky, person and skin masks for tone mapping, AWB and portrait. | exp | M | 3 | 3.3 |
| 6.4 | Night Sight v2 | Kernel-regression merge from 6.1; tripod detection from gyro plus ELLTripod (hal:742); frames longer than 1 s in a RAW session (E29). | exp | M | 4 | 6.1, 4.6 |
| 6.5 | Portrait | - Matting and monocular depth on the linear merge.<br>- Stereo from camera 4's physical wide and ultrawide streams. The baseline is about 1 cm (dump:741-742), so expect about 15 ultrawide px of disparity at 1 m.<br>- Bokeh rendered in linear HDR, with the depth map saved in the file.<br>- HAL camera 5 op 0x8002 (zoom 4.0 only) as a comparison. | exp | XL | 4 | 6.3, 4.2, 3.8 |
| 6.6 | Front camera Lumen pipeline (+) | RAW 2304x1728 ring and merge for selfies, screen flash, mirror toggle, front-camera colour calibration. | exp | M | 3 | 4.1 |
| 6.7 | Long exposure and light trails | Handheld "ND filter": gyro plus tile alignment, then a running mean or max over 1-4 s of 30 fps frames on the GPU. | likely | M | 3 | 3.4, 3.9 |
| 6.8 | Astro | Main camera with vendor exposures up to 51.7 s (dump:3245-3248); a dark-frame library; star alignment on a sky mask. The ultrawide collects about 8x less light and is only a secondary target. | exp | L | 3 | 6.4, 3.10 |
| 6.9 | 108MP hybrid detail fusion | High frequencies from the 108MP frame; low frequencies and colour from a merge of binned YUV frames. The 0x80F3 mode has no RAW stream (spec 3.7). | exp | L | 3 | 3.14, 6.1 |
| 6.10 | Panorama (+) | Gyro-guided capture, cylindrical warp, seam finding and multiband blending; ultrawide option. | likely | M | 3 | 3.9, 4.2 |
| 6.11 | Subject tracking (+) | QTI tracker (dump:1746-1747) or Lumen's own tracker, driving the AF and AE regions. | exp | M | 3 | 1.20 |
| 6.12 | Flash/no-flash fusion | Petschnigg et al. 2004: ambient colour from a burst, detail from the flash frame. | likely | M | 2 | 4.1, 1.21 |
| 6.13 | QR and document scanning (+) | ZXing (pure Java) on analysis frames; document edge detection and perspective correction. | likely | S | 2 | 2.1 |
| 6.14 | Capture intents for other apps | IMAGE_CAPTURE and VIDEO_CAPTURE only reach system camera apps on Android 11+, so Lumen is installed as a system app through the root module. | exp, root | M | 2 | 3.16, 5.1 |

**Exit criteria.**
- Slanted-edge chart at 2x and 5x: MTF50 at least 1.3x a bicubic-upscaled single frame and at least equal to HAL camera-4 MFNR at the same zoom. No visible moiré on a Siemens star at 2x.
- The 48MP mode has higher dead-leaves acutance than Lumen 12MP and lower noise σ than the HAL 108MP remosaic in indoor light.
- After correction, straight lines on the ultrawide deviate by at most 0.3% of frame width.
- Portrait mattes reach IoU of at least 0.9 on 20 hand-labelled shots.
- Astro: at least 4 minutes of total exposure on a tripod with point stars and at most 0.1% residual hot pixels.

---

## d. Device experiments queue

**Rules.**
- Run only when the owner is not using the camera.
- Never run `dumpsys media.camera` while streaming; it kills the provider (DR).
- CHI checks use the root recipe in DR (or $PREFIX/tmp/exp/camxlog.sh). It restarts the provider and kills open sessions.
- Grep for `Selected feature graph`, `no descriptor found`, `Skip Graph`, `Not match OperationMode`, `mfnr frame number` and `Number of frames to process`.
- Harness v1 replaces the mode recipe, so `+PHOTO_SAT` means "paste Mode.java:50-60 first". The same applies to NIGHT_MAIN (63-78), PRO_MAIN (81-88) and HIRES_MAIN (90-103).

### Tier A: harness v1, no rebuild (run first)

**E24. Camera 4 RAW next to MFNR (the most consequential architecture test).**
```
+PHOTO_SAT
raw = on
all.android.control.zoomRatio:float = 1.0      # then 0.6 and 5.0
```
- Check: the JPEG still comes from MFNR (result `mfnr.enabled`=1, about 1 s); the RAW frame's timestamp and activePhysicalId; RAW size and CFA at 0.6x.
- CHI: `MCXSuperFG` still selected with 5-8 frames.
- Decides: whether one camera 4 session can host HAL MFNR and a Lumen RAW ring (3.8 path A), and whether Photo can offer DNG. With harness v2, repeat with a repeating RAW10 stream.

**E10. HAL HDR via the operation session key.**
```
camera = 0
session.type = 0x8001
all.xiaomi.app.module:int = 163
session.xiaomi.pro.video.movie.enabled:byte = 0
session.xiaomi.ai.misd.motionCaptureEnabled:byte = 0
session.com.xiaomi.sessionparams.operation:int = 0x8001
preview.xiaomi.hdr.hdrChecker.enabled:byte = 1
still.android.control.enableZsl:bool = 1
still.xiaomi.hdr.enabled:byte = 1
still.xiaomi.mfnr.enabled:byte = 0
still.xiaomi.superResolution.enabled:byte = 0
```
- Then add, one at a time: `session.org.codeaurora.qcamera3.sessionParameters.EnableMFHDR:int = 1`; `raw = on`.
- CHI: whether `Config OpMode` changes from 0 and whether an HDR or RawHDR graph is selected; capture time over 1 s.
- Decides: 1.6. If it fails, Lumen's merge (4.1) is the only HDR path.

**E11. Public scene-mode HDR.** Same as E10 without the operation line, plus:
```
still.android.control.mode:int = 2
still.android.control.sceneMode:int = 18
```
- Repeat as `+PHOTO_SAT` with the same two lines on camera 4.
- Decides: whether a standard key reaches the CamX HDR graphs (1.6).

**E13. Camera 4 non-MFNR snapshot hang.**
```
+PHOTO_SAT      (with still.xiaomi.mfnr.enabled:byte changed to 0)
still.xiaomi.capturefusion.isFusionOn:byte = 0
still.xiaomi.snapshot.isParallelSnapshot:byte = 0
```
- Then `session.org.codeaurora.qcamera3.sessionParameters.EnableMCXMasterCb:int = 1` (and `= 0`), then `still.template = preview`.
- CHI: whether `YUV_Out2 No TBM` persists and which node owns Out2.
- Decides: 1.7, and whether HAL HDR/SR and fast single-frame shots can run on the zoom camera.

**E15. Night ideal RAW.**
```
+NIGHT_MAIN     (still.size = 4000x3000)
raw = on
session.org.codeaurora.qcamera3.sessionParameters.RawCbSourceType:int = 1   # sweep 0..3
```
- Check: RAW timestamp equals the YUV timestamp; flat-patch high-frequency RMS below a single RAW frame (the DR metric); maximum code against 1023.
- CHI: still `RTRawSuperNightIdealRaw2YUV` with 12 frames; the "Restore RAW16" line.
- Decides: 1.10 and 4.10. Re-verify the YUV each time, because the RAW stream may change graph selection.

**E17. Multi-frame 108MP.**
```
+HIRES_MAIN     (still.xiaomi.multiframe.inputNum:int changed to 4; then 2, 6)
still.org.quic.camera.QCFASnapshot.QCFASnapshot:byte = 1    # second pass
```
- Check: capture time scales with N; flat-patch noise falls.
- CHI: `Multi frame remosaic snapshot`.
- Decides: 1.12. Keep mfnr at 0, since mfnr=1 on camera 0 gave error 4.

**E18. 108MP colour shading.** `+HIRES_MAIN`, then one line per run:
```
still.android.shading.mode:int = 2
still.org.codeaurora.qcamera3.shadingCorrection.enableShadingCorrection:byte = 1
still.com.qti.camera.offlineLSC.DisableOfflineLSC:byte = 0
```
- Target: white paper filling the frame in overcast light. Measure corner chroma against the centre and read back LSCControl.
- Decides: 1.13 (HAL fix) or the calibration in 3.11.

**E19. MIVI third-party SDK route.**
```
camera = 0
session.type = 0
session.com.xiaomi.sessionparams.operation:int = 0xff0a
session.com.xiaomi.sessionparams.clientName:str = com.snapchat.android
still.com.xiaomi.algo.mfnrEnable:byte = 1
still.com.xiaomi.algo.hdrMode:byte = 1
still.com.xiaomi.algo.depurpleEnable:byte = 1
```
- Variants: `session.type = 0xff0a`; `session.com.xiaomi.sessionparams.cameraxConnection:byte = 1`; 0xff0c with `still.com.xiaomi.algo.nightModeEnable:byte = 1` on cameras 0 and 1.
- logcat: `whitelist`, `ThirdParty`, `operationMode: 0x`. Check whether capture time or output differ from a single frame.
- Decides: 1.14. If clientName spoofing is rejected, the root miviinfo overlay (M8) is the next step.

**E29. Long frames in a RAW session.** Write the manual keys by hand; applyManual is disabled while an experiment file is active (CameraController.java:416).
```
camera = 0
session.type = 0x8003
all.xiaomi.app.module:int = 167
session.xiaomi.pro.video.movie.enabled:byte = 0
session.xiaomi.ai.misd.motionCaptureEnabled:byte = 0
raw = on
still.android.control.enableZsl:bool = 0
still.xiaomi.mfnr.enabled:byte = 0
still.xiaomi.superResolution.enabled:byte = 0
still.android.control.mode:int = 0
still.android.sensor.exposureTime:long = 10000000000          # then 30 s, 51.7 s
still.org.codeaurora.qcamera3.iso_exp_priority.select_priority:int = 1
still.org.codeaurora.qcamera3.iso_exp_priority.use_iso_exp_priority:long = 10000000000
```
- Check: the DNG opens, result exposure matches the request, and dark-frame mean equals 64.
- Decides: Night v2 tripod frames (6.4), astro (6.8) and the open spec E3 (Pro DNG).

### Tier A, compact (harness v1)

| ID | Recipe delta | CHI or measurement | Decides |
|---|---|---|---|
| E16 | `+PHOTO_SAT` plus `still.xiaomi.mfnr.frameNum:int` = 3, 8, 12; `still.com.xiaomi.customization.mfnr.frameNumber:int = 12`; `still.xiaomi.highqualityquickshot.needlimitMfnrNumFrames:byte = 0` | `mfnr frame number`; capture time; noise RMS | 1.11 quality presets |
| E20 | `camera = 1`, `session.type = 0x8007`, module 163, YUV 4608x3456, usage `cpu_read_often,0x100000`, `still.xiaomi.remosaic.enabled:byte = 1`. Then op 0x8005 with mfnr=1 (front MFNR), then module 173 with supernight=1 and `still.swapChroma = on` | output size; `no descriptor found`; colour | 1.15 |
| E21 | `+PHOTO_SAT` plus `preview.xiaomi.ai.asd.enabled:byte = 1`, `preview.xiaomi.ai.misd.enabled:byte = 1`, `preview.xiaomi.ai.add.enabled:byte = 1`, `preview.xiaomi.hdr.hdrChecker.enabled:byte = 1`. Point at backlight, darkness, a smudged lens and a table | the preview dump at frame 10 (all xiaomi.* keys) | 1.22 scene-id table |
| E22 | `camera = 3`, op 0x8001, module 163, `all.xiaomi.MacroMode.enabled:byte = 1`, `still.xiaomi.PureShot.enabled:byte = 1`, mfnr 0, YUV 2592x1944 | com.mi.node.pureShot results; capture time; sharpness | 1.24 |
| E25 | Pro (or a camera 2/3 Photo lens) with `raw = on`; a flat field through an opal diffuser at ISO 100 on cameras 0, 2 and 3; rotate the phone 180° between shots | G falloff and R/G, B/G from centre to corner | 3.11, DNG GainMap need |
| E35 | `+PHOTO_SAT`, one key per run: `all.org.quic.camera.ltmDynamicContrast.ltmDarkBoostStrength:float = 100` and `-100`, `all.org.codeaurora.qcamera3.adrc.disable:byte = 1`, `all.org.codeaurora.qcamera3.sharpness.strength:int = 0`, `all.org.codeaurora.qcamera3.saturation.use_saturation:int = 2` | preview and MFNR still histograms, MTF | 2.5, 5.8 |
| E36 | `+PHOTO_SAT` plus `all.android.control.awbMode:int = 0` and `all.com.qti.stats.awbwrapper.AWBCCT:int = 3200`, grey card under halogen; repeat on NIGHT_MAIN and Pro | grey-card a*/b* | 2.4 route |
| E37 | `+PHOTO_SAT` plus `all.android.control.aeMode:int = 3` and `still.xiaomi.snapshot.backwardfetchframe.enabled:byte = 1` in a dark room | flash frame used, no hang, MFNR still runs | 1.21 |
| E38 | `camera = 2`, op 0x8001, module 163, `all.xiaomi.distortion.ultraWideDistortionEnable:byte = 1`, `all.xiaomi.distortion.ultraWideDistortionLevel:byte = 1` (then 2); separately `still.xiaomi.depurple.enabled:byte = 1` on a backlit branch | grid line curvature; fringe width | 6.2: HAL or own correction |

### Tier B: needs harness v2 or a small code change

| ID | Recipe delta | Check | Decides |
|---|---|---|---|
| E12 | captureBurst with `xiaomi.burst.curReqIndex/totalReqNum` (hal:802, 804), `xiaomi.multiframe.inputNum = N` and `ae_bracket.mode = 1` (hal:344); EVs from the hdrChecker blob | N frames returned or one merged frame | 1.6, or a HAL-locked-3A bracket for 4.1 |
| E14 | `+PHOTO_SAT` at zoomRatio 2.0 and 5.0 with the dump prefix `org.quic.` | mfsrconfigs.MFSRTotalNumFrames and BlendFrameNum | 1.16, priority of 6.1 |
| E16b | `still.autoAnchor = on` on PHOTO_SAT; shoot a running stopwatch | output moment against the press | 1.4 / 1.11 zero-lag anchor |
| E23 | Camera 0, op 0: `raw.format = raw10`, `raw.repeat = on`, `raw.maxImages = 13`, 60 s; then op 0x8001. Also time copying 8 frames into a HardwareBuffer pool and writing 120 MB to app storage | fps from timestamp deltas, drops, PSS; whether noiseProfile and dynamicBlackLevel are published | 3.4; RAW10 or RAW16; persist-first or memory-first in 3.6 |
| E26 | Tonemap curve type: `preview/still android.tonemap.mode = 0` with a 64-point log curve in op 0, 0x8001 (camera 4) and 0x800A | result tonemap curves; preview histogram | 4.8, 4.13, 5.8 tier 1 |
| E27 | `record.*` lines. Camera 0, module 162: op 0x803C and 0x8004 with AE [60,60] at 3840x2160; 0x8004, 0x800D and 0x800F with VIDEO_STAB=1 at 30 fps; QTI 0xF004 and 0xF008 (speculative op values) | sensor_mode_index = 3; ~16.67 ms frame duration; EIS nodes in the CHI graph | 5.2, 5.3 |
| E28 | Op 0x8024, session `HDRVideoMode:int = 2`, request `org.quic.camera2.streamconfigs.HDRVideoMode:byte = 2`, HEVC Main10 | ffprobe: yuv420p10le with bt2020/smpte2084; more than 256 luma codes | 5.4 |
| E33 | `+PHOTO_SAT` with `phys.0.yuv = 4000x3000` and `phys.2.yuv = 3280x2464` (camera 2's real maximum, dump:6341-6345) | MFNR still intact; simultaneous frames; hang | 3.8 path A, 6.5 stereo, the 1.7 theory |
| E34 | RAW burst while panning and tapping the phone; phase correlation against gyro-predicted motion per sensor mode | readout time and gyro offset against the Vidhance values | 3.9, 5.12 priors |
| E39 | CameraManager.getCameraExtensionCharacteristics for ids 0 and 4 (does not open the camera) | supported extensions list | whether Xiaomi's camerax-vendor-extensions.jar exposes HDR, Night or Bokeh |
| E40 | Open camera 6 (cost 1) while camera 0 streams; a YUV reprocess round-trip | open succeeds; JPEG returned | 3.15 concurrent reprocess device |
| E41 | Camera 0, op 0x8031, module 214, TEMPLATE_RECORD, 1080p30 | noise against 0x8004; Cb/Cr check | 5.13 step 1 |
| E42 | Camera 5 (or 4), op 0x8002, module 171, `all.android.control.extendedSceneMode:int = 2`, zoomRatio 4.0, `still.xiaomi.bokeh.enabled:byte = 1` | still blurred or only the preview | HAL portrait comparison for 6.5 |
| E43 | Backlog probes: `preview.xiaomi.aiie.previewEnable:int = 1`; dump com.qti.node.superiq.*; op 0x9005 with `still.com.xiaomi.camera.algoup.disableIPEIQ:byte = 1` | node frame counters; output difference | AIIE/SuperIQ and ALGO_UP backlog items |

### Tier C: no camera needed

| ID | Action | Decides |
|---|---|---|
| E30 | `pkg install clinfo opencl-headers`; `LD_LIBRARY_PATH=/vendor/lib64 clinfo`; then a JNI probe in Lumen: list extensions, import a RAW Image through AHB, time a 2x2 binning kernel against the copy path | 3.3 backend: OpenCL, or GLES compute fallback |
| E31 | Encode a synthetic 12000x9000 frame with c2.qti.heic.encoder; log time and PSS | 3.14 output format for 108MP |

---

## e. Moonshots

| # | Bet | Why it could pay off | Status | Effort |
|---|---|---|---|---|
| M1 | Full-resolution Nonacell RAW via a CamX override (root) | Own remosaic, shading and full-resolution multi-frame merge in good light; fixes 108MP colour at the source. camx is a plain 114-line key=value file ("# K3S seting file", no signed block), so a bind-mounted overlay is plausible. No vendor stream list contains a 12000x9000 RAW (dump:1750-1805, 1807+), so this is blocked at the HAL without an override. The setting name is unknown: reading camera.qcom.so needs root. | exp, root | L |
| M2 | Real-time RAW video with 10-bit log | RAW10 4000x3000@30 (dump:511-516) into a GPU ISP and HEVC Main10 gives true 10-bit grading footage with Lumen colour and avoids the HAL's 8-bit tone curve. Costs about 337 MB/s of RAW bandwidth, and 10-bit EGL encoder input is unproven. | exp | XL |
| M3 | Learned RAW denoise and joint demosaic on the HTP via NNAPI | A small U-Net trained with "Unprocessing" (Brooks et al. 2019) on Lumen's calibrated noise model keeps more low-light texture than wavelet denoise. NNAPI reaches the HTP through the QTI NN HAL, which has DSP access that apps lack. NNAPI is deprecated and may fall back to CPU silently. | exp | L |
| M4 | A personal look learned from the owner's edits | Fit HDRnet-style bilateral-grid coefficients (Gharbi et al. 2017) to the owner's own edits of LBF bursts. The result is rendering tuned to one person, which no OEM ships. | exp | L |
| M5 | Action-pan and subject-sharp motion blur | Segmentation plus a gyro-aligned long-exposure merge with a sharp subject reference: a Pixel signature mode built from 6.3 and 6.7. | exp | M |
| M6 | Halide AOT pipelines from the Debian chroot | Separating algorithm from schedule (Ragan-Kelley et al. 2013) makes retuning for Cortex-X1, A78 and Adreno fast during the many merge iterations. | exp | L |
| M7 | Hexagon cDSP via FastRPC (root sepolicy) | Frees the GPU and may cut power. Apps get only ioctl and read on vendor_qdsp_device. The grant cannot be scoped to Lumen, the unsigned-PD policy is unknown, the SDK tools are x86-only, and energy cannot be measured here (dead fuel gauge). | exp, root | XL |
| M8 | Xiaomi MIVI graphs via a root miviinfo.json overlay | If E19 fails on clientName checks, adding com.mcjosh.lumen to the AppList may expose Xiaomi's HDR, depurple, LDC and bokeh graphs (thirdpartysnapshot.json) as A/B references. | exp, root | M |
| M9 | Lens flare and reflection removal | Backlit scenes are where phone images look cheapest. Learned flare removal (Wu et al., ICCV 2021) on the linear merge, using 6.3. | exp | L |

---

## f. Risks and non-goals

### Risks

- **Vendor graph fragility.** An added stream or key can change graph selection or hang silently. Seen so far: camera 4 with MFNR=0 hangs with "No TBM"; VIDEO_ENCODE usage on 0x80F3 gave -38 (DR). Mitigations: opt-in streams, byte-identical proven recipes, the probe suite and recipe quarantine (1.3).
- **RAW next to vendor graphs is unverified.** If E24 fails, Photo must pick either HAL MFNR or the Lumen ring per session, and each switch is a full rebuild.
- **One device at a time.** Every rear id costs 98 (dump:113, 11615), so a Photo-to-Night switch is a full close and open. Measure it (1.9) and let the planner weigh it.
- **ROM and vendor updates.** Any update can change HAL behaviour. Probes re-run automatically on a fingerprint change, and capabilities are disabled rather than hung.
- **Thermal limits.** The SD888 throttles under 4K60 with EIS, long merges and GPU overlays. The governors (2.10, 5.10) step down in a fixed order.
- **Memory.** A 108MP YUV frame is 162 MB; RAW pools are 120-360 MB; MemAvailable was about 2 GB when checked. LMK kills are possible. Mitigation: 3.13, strips, and at most one 108MP capture in flight.
- **No OIS.** Long frames blur, so Night needs motion metering. SR gets no sub-pixel shift on a tripod and falls back to a plain merge.
- **Measurement limits.** The dead fuel gauge makes battery temperature, current and energy placeholders. Use thermal zones and timing only.
- **Calibration needs equipment.** A ColorChecker, an opal diffuser, printed charts and a dimmable light. Results are valid for this unit only (which is fine here).
- **Toolchain drift.** Termux clang flags, the libandroid-stub shadowing and RUNPATH injection. The guards in 3.1 catch these.
- **Unofficial APIs.** OpenCL is a vendor public library, not an Android API. NNAPI is deprecated. Both have fallbacks (GLES compute, LiteRT GPU).
- **Root extras.** They can crash-loop the camera provider. Mitigations: a safe-mode disable, and never restarting the provider while the owner is using the camera.
- **Storage.** A RAW burst is 120-360 MB. Needs retention settings and a free-space guard.
- **Speculative vendor semantics.** The RawCbSourceType enum, Vidhance units, the operation-key gate and the SAT "Out2" theory are all unconfirmed. Each has a cheap experiment before any build work.
- **Scope.** Several XL items for one developer. The phase exit criteria are the stop and go points.

### Non-goals

- No GCam code, configs or models. No Xiaomi models (.dlc) or vendor algorithm code. Vendor config values are read as priors only.
- No support for other devices and no Play Store release.
- No cloud processing. No generative edits (object removal, face swap, synthetic moon).
- No beauty filter on by default.
- No concurrent multi-camera capture (cost 98 per device). Camera 4's physical streams are the only simultaneous wide-plus-ultrawide route.
- Not building, because the evidence rules them out:
  - public 10-bit dynamic-range API (no DYNAMIC_RANGE_TEN_BIT, dump:224-225)
  - preview stabilization (dump:141-142)
  - ultrawide 4K or 60 fps (dump:7605-7641)
  - 4K120 and native 480/960 fps (dump:151-171)
  - AVIF and APV (platform encoders disabled)
  - HAL 108MP JPEG/HEIC (jpeg.maxSize 18,167,944, dump:194-195; HEIC tops out at 4000x3000)
  - PDAF depth (no PD stream)
  - the Android 15-17 standard controls this HAL lacks: AE priority [0], no CCT colour mode, flash strength 1 (dump:3510-3527)
- No native HIDL client for the MIVI campostproc engine.
- No raising LED currents or thermal limits.

---

## g. Appendix: all items

| Name | Dimension | Status | Effort | Impact | Phase |
|---|---|---|---|---|---|
| Experiment harness v2 | hal | likely | M | 4 | 1 |
| Telemetry, crash capture and hang recovery | eng | likely | M | 4 | 1 |
| HAL probe suite and capability.json | eng | likely | M | 4 | 1 |
| Instant shutter on the HAL paths | ux | likely | S | 5 | 1 |
| Exposure controls (EV, AE/AF lock, metering) | ux | likely | M | 5 | 1 |
| HAL HDR unlock | hal | exp | M | 5 | 1 |
| Camera 4 non-MFNR stills (SAT hang) | hal | exp | M | 5 | 1 |
| Complete metadata (EXIF, GPS, XMP, DNG) | ux | likely | M | 4 | 1 |
| Fast launch and mode switching | ux | likely | M | 4 | 1 |
| HAL ideal RAW (merged DNG) | hal | exp | S | 4 | 1 |
| MFNR control (frames, anchor, QLL, SWMF) | hal | exp | S | 4 | 1 |
| Multi-frame 108MP remosaic | hal | exp | S | 4 | 1 |
| 108MP colour shading via HAL keys | hal | exp | S | 4 | 1 |
| MIVI third-party SDK route | hal | exp | M | 4 | 1 |
| Front camera HAL modes (16MP, MFNR, night) | hal | exp | M | 4 | 1 |
| HAL MFSR inventory at zoom | hal | exp | S | 4 | 1 |
| Shooting basics (orientation UI, grid, level, haptics, timer, keys, aspect, accessibility) | ux | likely | M | 3 | 1 |
| Settings and custom modes | ux | likely | M | 3 | 1 |
| 12MP HEIC output | ux | likely | S | 3 | 1 |
| Face detection and face-priority 3A | hal | likely | S | 3 | 1 |
| Flash, torch, front screen flash | ux | exp | S | 3 | 1 |
| Smart scene hints | hal | exp | S | 3 | 1 |
| HAL Night variants | hal | exp | S | 3 | 1 |
| Macro PureShot | hal | exp | M | 3 | 1 |
| Pro metering fixes | ux | likely | S | 4 | 1 |
| GPU viewfinder | ux | likely | L | 5 | 2 |
| Exposure aids (histogram, zebras, false colour, RAW headroom) | ux | likely | M | 4 | 2 |
| Manual focus, peaking, magnifier | ux | likely | M | 4 | 2 |
| White balance in Kelvin with tint | ux | exp | M | 4 | 2 |
| Looks and dual exposure sliders | ux | exp | M | 4 | 2 |
| Pro and RAW on every lens (+) | ux | exp | M | 4 | 2 |
| In-app viewer with A/B | ux | likely | L | 4 | 2 |
| Burst, intervalometer, stability shutter | ux | likely | M | 3 | 2 |
| Exposure bracketing capture | ux | exp | S | 3 | 2 |
| Thermal governor v1 | eng | likely | S | 3 | 2 |
| System integration (QS tile, lock screen, double-press) | ux | likely | S | 3 | 2 |
| Release signing and manifest | eng | likely | S | 3 | 2 |
| Native toolchain | eng | likely | M | 4 | 3 |
| Capture core refactor | eng | likely | L | 5 | 3 |
| GPU compute core (lumen_core, OpenCL) | eng | likely | L | 5 | 3 |
| RAW ZSL ring on camera 0 | pipeline | likely | M | 5 | 3 |
| LBF burst format and lumen-cli | eng | likely | M | 5 | 3 |
| Processing queue (:proc) | eng | likely | L | 5 | 3 |
| Image-quality lab | eng | likely | L | 5 | 3 |
| Lens coverage for the ring | pipeline | exp | M | 5 | 3 |
| Gyro recorder and sync | eng | likely | M | 4 | 3 |
| Noise calibration | pipeline | likely | M | 4 | 3 |
| Lens shading calibration and 108MP colour fix | pipeline | exp | M | 4 | 3 |
| Colour and geometry calibration | pipeline | likely | M | 4 | 3 |
| Memory plan | eng | exp | M | 4 | 3 |
| 108MP output pipeline | eng | exp | M | 4 | 3 |
| HAL YUV reprocessing stage | hal | exp | M | 3 | 3 |
| Root companion module | eng | exp, root | M | 3 | 3 |
| HDR+ align and merge | pipeline | likely | L | 5 | 4 |
| Local tone mapping | pipeline | likely | L | 5 | 4 |
| Demosaic, denoise, sharpen | pipeline | likely | L | 4 | 4 |
| Colour rendering and AWB | pipeline | likely | M | 4 | 4 |
| Photo engine selection | eng | likely | M | 5 | 4 |
| Night Sight v1 | pipeline | likely | L | 5 | 4 |
| Ultra HDR output | pipeline | likely | S | 4 | 4 |
| WYSIWYG viewfinder | pipeline | exp | M | 4 | 4 |
| Computational DNG | pipeline | likely | M | 4 | 4 |
| Render the HAL ideal RAW | pipeline | exp | S | 4 | 4 |
| Re-develop from a kept burst (+) | ux | likely | M | 4 | 4 |
| Flicker-aware exposure (+) | pipeline | exp | S | 3 | 4 |
| Hybrid HAL path | pipeline | exp | S | 3 | 4 |
| Top Shot (+) | ux | likely | M | 3 | 4 |
| Motion photos | pipeline | likely | M | 3 | 4 |
| Exposure fusion and focus stacking | ux | exp | M | 3 | 4 |
| Recording engine | video | likely | L | 5 | 5 |
| HAL EIS presets | video | exp | M | 5 | 5 |
| 4K60 | video | exp | M | 5 | 5 |
| HDR10 / HDR10+ | video | exp | L | 5 | 5 |
| Audio | video | likely | M | 4 | 5 |
| Slow motion | video | likely | M | 4 | 5 |
| Pro video controls | video | exp | M | 4 | 5 |
| Log profile and LUT monitor | video | likely | M | 4 | 5 |
| Zoom while recording | video | exp | M | 4 | 5 |
| Thermal governor v2 | video | likely | M | 4 | 5 |
| GL ingest path | video | exp | M | 4 | 5 |
| Own gyro EIS | video | likely | XL | 5 | 5 |
| Night video | video | exp | L | 4 | 5 |
| Live shot and frame grab | video | likely | S | 3 | 5 |
| Timelapse and hyperlapse | video | likely | M | 3 | 5 |
| SDR video HDR | video | exp | L | 3 | 5 |
| Wind-noise reduction | video | likely | M | 3 | 5 |
| 8K check | video | exp | M | 3 | 5 |
| Front camera video (+) | video | likely | S | 3 | 5 |
| Cinematic bokeh video | video | exp | S | 2 | 5 |
| Audio zoom | video | exp | L | 2 | 5 |
| Handheld multi-frame super-resolution | pipeline | likely | XL | 5 | 6 |
| Optics corrections | pipeline | likely | M | 4 | 6 |
| ML runtime and semantic masks | eng | exp | M | 3 | 6 |
| Night Sight v2 | pipeline | exp | M | 4 | 6 |
| Portrait | pipeline | exp | XL | 4 | 6 |
| Front camera Lumen pipeline (+) | pipeline | exp | M | 3 | 6 |
| Long exposure and light trails | pipeline | likely | M | 3 | 6 |
| Astro | pipeline | exp | L | 3 | 6 |
| 108MP hybrid detail fusion | pipeline | exp | L | 3 | 6 |
| Panorama (+) | ux | likely | M | 3 | 6 |
| Subject tracking (+) | ux | exp | M | 3 | 6 |
| Flash/no-flash fusion | pipeline | likely | M | 2 | 6 |
| QR and document scanning (+) | ux | likely | S | 2 | 6 |
| Capture intents for other apps | ux | exp, root | M | 2 | 6 |
| Full-resolution Nonacell RAW (CamX override) | pipeline | exp, root | L | 3 | moonshot |
| Real-time RAW video with 10-bit log | video | exp | XL | 4 | moonshot |
| Learned RAW denoise on HTP | pipeline | exp | L | 4 | moonshot |
| Personal look learned from edits (+) | pipeline | exp | L | 3 | moonshot |
| Action-pan and subject-sharp blur (+) | pipeline | exp | M | 2 | moonshot |
| Halide AOT pipelines | eng | exp | L | 3 | moonshot |
| Hexagon cDSP via FastRPC | eng | exp, root | XL | 2 | moonshot |
| MIVI graphs via miviinfo overlay | hal | exp, root | M | 3 | moonshot |
| Lens flare removal (+) | pipeline | exp | L | 2 | moonshot |
| AIIE and SuperIQ nodes | hal | exp | S | 3 | backlog |
| ALGO_UP sessions (0x9000-0x900C) | hal | exp | S | 2 | backlog |
| Dual-pixel / PDAF depth | pipeline | blocked | XL | 2 | blocked |
| Concurrent cameras / pre-warming a second camera | eng | blocked | S | 2 | blocked |
| HAL 108MP JPEG/HEIC and MIVI-engine-only features | hal | blocked | L | 2 | blocked |
| Android 15-17 standard controls absent from this HAL | ux | blocked | S | 1 | blocked |
| Public 10-bit API, preview stabilization, OIS, ultrawide 4K/60, 4K120, APV | video | blocked | S | 1 | blocked |
| AVIF output | ux | blocked | S | 1 | blocked |