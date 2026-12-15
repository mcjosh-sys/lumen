# On-device results (Xiaomi 11T Pro / vili, Infinity X A17)

Confirmed by experiments with Lumen's experiment harness (`files/experiment.txt`). The spec
(`miui-hal-spec.md`) is what MIUI's code sends; this file is what this phone actually does.

## Gotchas
- **Never run `dumpsys media.camera` while camera 0 is streaming**: the Xiaomi ExtendHAL `dump()`
  kills the camera provider (DEAD_OBJECT, provider restarts, app gets ERROR_CAMERA_DEVICE).
- Hidden camera ids 2/3 (ultrawide/macro) open fine by id without the aux allowlist.
- cameraserver rounds "flexible" consumers (usage has CPU read / texture / composer and no
  video-encode/renderscript) to the public stream map, max ~1920 wide when no exact match:
  a plain 12000x9000 ImageReader silently becomes 1920x1080.
- **Logical camera 4 (SAT) opens by id** and is where MIUI's photo-mode features live (see MFNR).
- **HAL-side YUV colour bugs** (Lumen must correct them):
  - Night (op 0x800A, `supernight.enabled`=1) YUV output has **Cb/Cr swapped** (the HAL writes NV21
    into a buffer the framework exposes as Cb-first). Brown/beige turn navy/cyan; swapping the two
    chroma planes restores correct colour (verified against a JPEG of the same scene).
  - Op 0x800A with `mivi.supernight.mode`=10 and `supernight.enabled`=0 gives a uniform magenta
    image (both chroma channels high). Do not use that combination.
  - True 108MP (sensor mode 0) has a **purple vignette**, strongest in the corners: colour lens
    shading is not corrected in the remosaic path. Needs our own shading correction (or a RAW route).

## Seeing why the HAL rejects a request (CHI logging)
The Xiaomi CHI override only logs errors by default. Runtime-only (lost at reboot), as root:
```
logcat -G 16M
resetprop persist.vendor.camera.logInfoMask 0x50098      # CamX groups incl. CHI (0x40000)
resetprop persist.vendor.camlog.overrideloglevels 0x1F   # CHI override INFO/CONFIG lines
kill <pid of android.hardware.camera.provider@2.4-service_64>   # provider restarts and re-reads
```
Then the feature-graph selector logs every descriptor it tries (`SearchFeatureGraphinTable()
descriptorName:...` + `Not match OperationMode/customVendorTag/capture intent`), the request's
`XiaoMi vendor tag N`, the chosen graph (`Feature2Mapping: Selected feature graph : X`) and
multi-frame counts (`mfnr frame number`, `Number of frames to process`).
Do not use `pkill -f camera.provider` inside `su -c '...'`: it matches and kills the su shell.

## Operating modes (camera 0, 2026-12-15)
All accepted with `xiaomi.app.module` as session param + on every request; module echoes back:
| op | module | 4000x3000 YUV still latency |
|---|---|---|
| 0 | 163 | ~360 ms |
| 0x8001 photo | 163 | ~630 ms |
| 0x8003 pro | 167 | ~630 ms |
| 0x800A night | 173 | ~610 ms |
| 0x80F3 108MP | 175 | ~640 ms |

## 108MP (true remosaic) — WORKS
- Session op 0x80F3, module 175 (session + all requests), preview 1440x1080.
- Still reader: YUV_420_888 12000x9000, maxImages 1, usage `CPU_READ_OFTEN | 0x100000`
  (GRALLOC RENDERSCRIPT bit → non-flexible, so no rounding).
  - `VIDEO_ENCODE` instead of 0x100000 → HAL builds a PreviewVideo usecase → configure fails (-38).
- Still request: `xiaomi.remosaic.enabled` (byte) = 1, `xiaomi.multiframe.inputNum` (int) = 1,
  hdr/superResolution/mfnr enabled (byte) = 0.
  - Result `org.codeaurora.qcamera3.sensor_meta_data.sensor_mode_index` = 0 (12000x9000@10 mode),
    capture ~1.5 s, ISO chosen lower (800 vs 2000 in binned mode).
  - Without the remosaic key (MIUI e5 baseline): sensor mode 1 (4000x3000 binned) → the 12000x9000
    output is an upscale (pixel-detail metric 0.014 vs 0.039–0.050 with remosaic).
  - Preview remosaic key: no effect.
- Sensor modes (org.quic.camera2.sensormode.info.SensorModeTable): 0 12000x9000@10, 1 4000x3000@30,
  2 4000x2252@30, 3 4000x2252@60, 4 1920x1080@120, 5 1920x1080@240.
- Low light: remosaic output is very noisy (expected for Quad Bayer); use it in good light only.
- In the app (108MP mode, 2026-12-15): HAL result after 1.4 s (ISO 803, 1/33 s indoors), 12000x9000
  JPEG of 19.7 MB. The colour-shading error shows as blocky purple/grey patches (~250 px cells) in
  the corners of a flat wall. Memory: the 162 MB NV21 copy plus the Image plus the JPEG encode made
  the low-memory killer drop three cached apps (MemAvailable ~2 GB of 11 GB).
- Leaving the app right after a 108MP session: onPause blocked ~0.6 s in device.close()
  ("Activity pause timeout"); the camera thread had quit before CameraDevice.onClosed was posted
  ("sending message to a Handler on a dead thread"). Harmless today; fix in roadmap 1.9.

## MFNR (HAL hardware multi-frame) — WORKS on logical camera 4 only
- Camera **4** (logical SAT), op 0x8001, module 163 (session + all requests),
  session `pro.video.movie.enabled`=0, `ai.misd.motionCaptureEnabled`=0; JPEG 4000x3000 still.
- Still: `xiaomi.mfnr.enabled`=1, hdr/superResolution/supernight=0, `mivi.supernight.mode`=0,
  `android.control.enableZsl`=true. Preview `mfnr.enabled`=0.
- HAL: request vendor tag becomes 102 → graph `MCXSuperFG` → `MFSR_1` feature with AEC-chosen frame
  count (`CalculateMFNRTotalFrameByAEC`: 8 frames at lux index 451, ISO 2000 80 ms), RDI (RAW)
  inputs via AnchorSync, prefilter/blend/postfilter. Capture ~1.0 s. Result echoes `mfnr.enabled`=1.
- Quality (same scene, back to back, ISO 2000/80 ms): single frame is heavily grained; MFNR frame is
  clean with edges kept. High-frequency RMS 4.91 → 3.53.
- **Camera 0 + MFNR=1 fails**: tag 102 matches no descriptor in the single-camera table
  (`no descriptor found!`, request -38, camera error 4). Not fixed by YUV output, adding the
  preview target, or both. Camera 0's table has no single-camera MFNR graph.
- Camera 4 with MFNR=0 (tag 0) and ZSL: the snapshot hangs (`Bayer2Yuv ZSLSnapshotYUVHAL:YUV_Out2
  No TBM for port`), no image, no error to the app. Untested: ZSL off.
- Camera 0 + MFNR=0: graph `RTBayer2YUVJPEG` (single frame), ~480 ms.
- Camera 4 = logical {2 ultrawide, 0 wide}, `CONTROL_ZOOM_RATIO` 0.6–10, the HAL picks the lens
  (MCC master). MFNR across the range (`all.android.control.zoomRatio`):
  - 0.6×: master camera 2 (ultrawide), 5 frames, ISO 800, 0.6 s.
  - 2×: 8 frames, 0.87 s. 5×: master camera 0, 8 frames, 0.9 s.
- Camera 4 is the natural main "Photo" camera (it is MIUI's SAT camera), with MFNR always on.

## HDR / super resolution — NOT WORKING YET
- Camera 4, `hdr.enabled`=1 or `superResolution.enabled`=1 (MFNR 0): same snapshot hang as
  camera 4 + MFNR 0 (`YUV_Out2 No TBM`). Not fixed by ZSL off or an extra 1600x1200 YUV stream
  fed by the preview. Only the MFNR branch of `MCXSuperFG` has a working buffer pool.
- Camera 0, op 0x8001, `hdr.enabled`=1 (+ preview hdrChecker keys): JPEG in 630 ms, but the HAL
  classifies the still as capture intent 1 and runs a single frame through `ZSLSnapshotYUVHAL`;
  no bracket. At config time the selector logs `Skip Graph : HDRRTMFSR... Graph Opmode:32769
  Config OpMode:0` for every HDR graph, so some config value other than the session type gates them.
  The `RawHDR` feature (`SWMFMergeRaw`) is built but not selected.
- Camera 0, `superResolution.enabled`=1 at 2× (op 0x8001 or 0): vendor tag stays 0 →
  `RTBayer2YUVJPEG` single frame. The `RTMFSR*` graphs say `Not match OperationMode:8001`.
- Fallback: Lumen's own bracket + merge (milestone 3) using manual exposure, which works.

## Night (HAL RAW multi-frame) — WORKS, needs chroma swap
- Camera 0, op 0x800A, module 173, YUV 4000x3000 still, no preview target.
- Still: `supernight.enabled`=1, `mivi.supernight.mode`=0, `multiframe.inputNum`=1, hdr/sr/mfnr=0.
- HAL: `enableRawSuperNight 1`, tag 1 → graph `RTRawSuperNightIdealRaw2YUV`. Feature RawSuperNight
  (`SWMFMergeIdealRaw`): **12 RAW frames** at lux index 449, EV −27/−12 (1/10 EV units) for the
  first two then EV 0 ×10, 3A locked (`Supernight-Lock3A`), merged to an ideal RAW, then
  IdealRaw2Yuv. Capture 3.3–4.5 s; result reports ISO 2003, 140 ms.
- Quality: after the Cb/Cr fix, clean and with more fine texture than MFNR (MFNR is smoother).

## Pro / manual exposure (op 0x8003, module 167, camera 0) — WORKS
- `android.control.mode`=0 (OFF) + `android.sensor.exposureTime`, plus QTI
  `org.codeaurora.qcamera3.iso_exp_priority.select_priority` (int)=1 and `use_iso_exp_priority`
  (long)=exposure ns; still `enableZsl`=false, mfnr/sr=0:
  0.5 s, 2 s and 10 s honoured with auto ISO (similar brightness in all three).
- ISO above 2000 = analog 2000 + digital post-RAW boost. At 100 ms: QTI `select_priority`=0 (ISO)
  with `use_iso_exp_priority`=7 → ISO 3200 (boost 160); 8 + `use_iso_value` (int)=6400 → boost 320.
- Standard `CONTROL_AE_MODE`=OFF + `SENSOR_SENSITIVITY`=6400 gives the same brightness as QTI 6400
  (mean 42.3 vs 41.9; 3200 → 21.0).
- Untested: the 51.7 s maximum.

### Pro mode in the app (2026-12-15, Lumen 1b97845)
| Setting | Preview (status line) | Still result | Shot time |
|---|---|---|---|
| ISO auto, shutter auto | ISO 1360, 1/20 | ISO 1307, 50 ms | 0.53 s |
| ISO 400, shutter auto | ISO 400, 1/13 | ISO 400, 80 ms | 0.70 s |
| ISO 400, 1/4 s | ISO 800, 1/8 (clamped, ISO scaled) | ISO 400, 250 ms | 1.23 s |
| ISO 50, 2 s | ISO 800, 1/8 | ISO 50, 2 s | 2.99 s |
| ISO 50, 30 s | ISO 800, 1/8 (ISO clamp 6400 not hit) | ISO 50, 30 s | 31.0 s |
| ISO auto, 1/250 | ISO 2000, 1/250 | ISO 2000, 4 ms | 0.41 s |
- Every manual value is honoured exactly. The 125 ms preview clamp and ISO scaling work. The 30 s
  exposure completes without a HAL timeout; the busy overlay ("Exposing 30 s…") shows for its length.
- With CONTROL_MODE=OFF (manual shutter), tap-to-focus still moves the lens (114 cm → 97 cm on a
  nearer target) and AWB still adapts: the CamX 3A keeps AF/AWB running, unlike AOSP semantics.
- **ISO priority underexposes in dim light**: auto shutter stops at ~83 ms because camera 0's
  slowest AE target FPS range is 12 fps (`aeAvailableTargetFpsRanges` = [12,12] [15,15] [30,30]
  [12,30], dump:128-130). ISO 400 indoors came out ~1 stop dark.
- **Shutter priority auto ISO stops at 2000** (the analog maximum; no digital boost in auto). At
  1/250 indoors it needed ~ISO 16000, so the shot was ~3 stops dark. Fix for both: meter ourselves
  (from the last auto ISO × exposure product or preview luma) and send the computed value through
  the manual path, which reaches ISO 6400 and 30 s+.
- RAW in Pro: one shutter press saves DNG + JPEG. DNG 4000x3000, 16-bit container of 10-bit data
  (white 1023, black 64), CFA GRBG, ISO/exposure, ColorMatrix1/2 + ForwardMatrix, AsShotNeutral,
  NoiseProfile and a lens-shading GainMap in OpcodeList2. Software tag carries the spoofed MIUI
  fingerprint (V816.0.22.0.UKDMIXM).
