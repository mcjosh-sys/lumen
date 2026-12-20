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
    chroma planes restores correct colour (verified against a JPEG of the same scene). The swap is a
    property of the night graph: when the HAL falls back to another usecase (e.g. a RAW stream is
    added, E15) the chroma is normal.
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

### Phase 1 quick wins in the app (2026-12-15)
- Pro metering (roadmap 1.25): with one value on auto, Lumen meters the full-auto preview (ISO ×
  boost × exposure) and computes the other value. ISO 100 indoors → 0.97 s (mean luma 129 against
  121 for Night on the same scene; the HAL's ISO priority stopped at ~83 ms). Shutter 1/250 → ISO
  6400 (analog 2000 + boost), status "ISO 6400 A · 1/250 -1.9 EV" (the scene needed ~ISO 24000).
- Shutter: Photo on camera 4 shoots without an AF/AE lock sequence when 3A has settled; three
  presses ~1 s apart give three photos 1.1 s apart (a press between a shot's image and its result is
  queued, not dropped).
- AE/AF lock (long-press) engages from results sent after the press: "AE/AF lock after 552 ms
  (settled, 11 fresh frames)". EV drag: ±4 EV on camera 4, clamped during the drag. Tapping the
  focus ring returns to full auto.
- Lumen-encoded JPEGs (Night, 108MP) carry full EXIF. The framework ExifInterface silently drops
  "a/b" strings for FNumber and ExposureTime: write them as decimals.
- Leaving the app right after a 108MP session no longer logs "Activity pause timeout" (the close runs
  on the camera thread; the next controller waits for it).

## Tier A experiments (2026-12-15, harness v1, roadmap E10–E24)
Logs: CHI-filtered logcat per run; `chisum.sh` summaries. Verdicts:

| Exp | What | Verdict |
|---|---|---|
| E24 | Camera 4 Photo (MFNR) + RAW stream, zoom 1.0 / 0.6 / 5.0 | **PASS** with a catch (below) |
| E10 | Camera 0, op 0x8001 + `sessionparams.operation`=0x8001, `hdr.enabled`=1 | FAIL: Config OpMode stays 0, every HDR graph skipped, single frame |
| E10b | E10 + session `EnableMFHDR`=1 | **Partial**: Config OpMode becomes 0x8001 and the sensor runs staggered MFHDR (below), but the still is still single-frame `RTBayer2YUVJPEG` |
| E10c | E10 with `EnableSHDR`=1 instead of the op key | FAIL: same as E10 |
| E11 | Camera 0, scene mode HDR (`control.mode`=2, `sceneMode`=18) | FAIL: request becomes vendor tag 100 (HDR) → `no descriptor found` → -38, camera error 4 |
| E11 sat | Same on camera 4 (MFNR on) | FAIL: tag 102 becomes **109** ("RAW HDR processing 1") in `MCXSuperFG`, but the JPEG buffer is returned as an error ("unmaped stream ... fmt=0x21"); no image |
| E15 | Night + RAW stream, `RawCbSourceType` 0–3 | FAIL: any RAW stream makes the usecase selector fall back to `UsecaseVideoWithRawCapture`: single frame, no night graph |
| E17 | 108MP with `multiframe.inputNum`=4 | FAIL: echoed back, still single-frame `RTBayer2YUV` (1.1 s) |
| E17b | 108MP with `QCFASnapshot`=1 | No effect (same graph, timing and shading) |
| E18a/b/c | 108MP with `shading.mode`=HQ / QTI `enableShadingCorrection`=1 / `DisableOfflineLSC`=0 | No effect on the corner colour shading (edge chroma 5.9 base → 8.5 / 6.1 / 6.1) |
| E19a/b/d | MIVI SDK route: `operation` 0xff0a / 0xff0c + `clientName`=com.snapchat.android, as session key or session type | FAIL: HAL logs an empty `apk clientName`, `sdkinfo size: 0`, plain single frame |
| E19c | `cameraxConnection`=1 + `clientName` | Partial: the HAL now reads the client name ("apk clientName: com.snapchat.android") but still single frame |
| E13a/b/c | Camera 4 with MFNR 0: fusion/parallel off; `EnableMCXMasterCb`; preview template | FAIL: same `ZSLSnapshotYUVHAL:YUV_Out2 No TBM` hang in all three |
| E11c/d | E10b (MFHDR config) + scene mode HDR, with and without `hdr.enabled` | FAIL: tag 100 matches no sub-graph even with Config OpMode 0x8001 → -38 |
| E11e | Camera 4 scene HDR with a YUV still | FAIL: tag 109 → `no descriptor found` → -38 |
| E11f | Same with YUV + RAW | Inconclusive: session configured, no result or error within 8 s |
| E19f/g | All three SDK keys (`cameraxConnection`, `operation` 0xff0a, `clientName`), session type 0 / 0xff0a | FAIL: with `operation` set the client name is empty again; single frame |

### E24: RAW next to HAL MFNR on camera 4 — works
- One camera 4 session (op 0x8001, module 163) with JPEG + RAW_SENSOR streams: MFNR still runs
  (vendor tag 102, `MCXSuperFG`, 8 frames), shot ~1.2–1.4 s, JPEG + DNG saved per press.
- **The RAW stream always comes from the main sensor.** At 0.6× the JPEG is the ultrawide
  (EXIF 1.66 mm, 16 mm eq) but the DNG is the main camera (5.96 mm, its own ISO/exposure).
  Photo can offer DNG only when the active physical camera is 0 (zoom ≥ the switch-over); at 0.6×
  skip the DNG or add a physical camera 2 RAW stream (E33).
- The DNG is a single frame (not the MFNR merge): a clean base for Lumen's own RAW merge (3.8 path A).

### E10b: staggered sensor HDR (MFHDR) is reachable
- `sessionparams.operation`=0x8001 + session `EnableMFHDR`=1 on camera 0 (op 0x8001, module 163):
  BLM logs `MFHDR 1`; pipelines `MFHDRRealTimeFeatureZSLPreviewRaw` (IFE Long + Short outputs,
  `MFHDR_ZSL_In_Long_Raw` / `_Short_Raw`) and `MFHDRThreeFrameSnapshotFusion`; "HW HDR Fusion
  Selected" (feature `MFHDRFusion`).
- The selector then runs with Config OpMode 32769, so the HDR graphs (`HDRRTMFSR*`, `RT2MFHDR*FusionFG`)
  pass the op-mode filter, but the still (vendor tag 0) still lands in `RTBayer2YUVJPEG`.
  E11c/d added scene mode HDR (tag 100): the HDR descriptors pass the op-mode check, but none of
  their sub-graphs maps tag 100, so the request fails (-38). No HAL HDR still path found.

### E15: the Night chroma swap belongs to the night graph
- With a RAW stream the night graph is bypassed and the YUV has **normal** chroma; the recipe's
  `swapChroma` then turns brown blue. Swap only when the night graph actually ran (result
  `supernight.enabled`=1 and the capture took > 1 s / tag 1), never just because of op 0x800A.

### E19: MIVI SDK allowlist
- `/vendor/etc/camera/xiaomi/miviinfo.json`: AppList com.xiaomi.camera.sample, com.xiaomi.camera.mivi,
  com.snapchat.android; modes Normal (HDR, MFNR, BEAUTY, DEPURPLE on Rear/UltraWide), SuperNight,
  AntiShake, VideoHdr, VideoSuperNight, Bokeh, VideoNormal.
- The `clientName` session key is only read when `cameraxConnection`=1 and `operation` is unset
  (E19c); with all three keys (E19f/g) it is empty again. No combination ran an SDK graph.
  What is left: the root miviinfo overlay (roadmap M8).

### Harness notes
- A root-copied `experiment.txt` is unreadable to the app (EACCES) and the app silently shoots its
  default mode: chown it to the data dir's owner, mode 660 (run.sh does this).
- With CHI logging on, a run produces ~130 MiB of log; `logcat -d` afterwards takes minutes.
  run.sh streams `logcat -v time` to /data/local/tmp during the run instead.

## Photo mode DNG on camera 4 (2026-12-15)
- Photo offers RAW on the logical camera now (E24). Camera 4 reports
  `LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID` in every preview and still result: `0` from 1×, `2` at 0.6×.
- Lumen matches the logical camera's sensor geometry to a physical camera (`Lens.rawSourceId`: camera 0
  for cameras 4, 5 and 6). Every Photo shot with RAW on targets the RAW stream (harmless at 0.6×,
  E24); the still's own result decides: the DNG is written only if its active physical camera is that
  sensor. A preview-based decision went stale right after a zoom change. At 0.6× the shot is JPEG only
  and a toast says why (once per camera open).
- A failed shot's RAW frame is released (by the capture-start timestamp), and any older unpaired
  frame is dropped when a new one arrives: the RAW reader has only two buffers.
- Checked on the device: 1× JPEG + DNG (4000x3000 GBRG, ColorMatrix1/2, ForwardMatrix, AsShotNeutral,
  OpcodeList2 GainMap 17x13, NoiseProfile); 0.6× JPEG only ("no DNG: camera 2 active at 0.6×", MFNR
  JPEG unaffected by the RAW target); 1× chip then an immediate shot: JPEG + DNG.
- Camera 4's static sensor metadata is camera 0's (same matrices, CFA, black/white level), so the
  logical characteristics are right for the DNG.

## E33: physical camera streams on camera 4 (2026-12-15, harness `phys.<id>.raw|yuv`)
Camera 4, Photo recipe (op 0x8001, module 163, MFNR on), zoom set by `all.android.control.zoomRatio`.

| Exp | Streams (besides preview + JPEG) | Result |
|---|---|---|
| E33a | 0.6×, camera 2 RAW | Camera 2 RAW 3280x2464 + physical result (focal 1.66 mm, shading map) arrive; **the MFNR JPEG fails** (`MultiCameraReprocessRealtime` input dependencies errored, `JPEG_0` ERROR_BUFFER) |
| E33b | 1×, camera 0 RAW | Works: JPEG (MFNR) + camera 0 RAW + physical result. Same as the logical RAW stream |
| E33c | 0.6×, camera 2 + camera 0 RAW | Capture failed (reason 0) after the camera 2 frame |
| E33d | 0.6×, camera 2 YUV 1600x1200 | **Camera HAL crash** (SIGABRT in `CamX::ImageBuffer::Import`, thread Preview_4); provider restarts |
| E33e | 0.6×, logical RAW + camera 2 RAW | Both DNGs, no JPEG (as E33a) |
| E33f | E33a with ZSL off | Physical timestamps now match; JPEG still fails |
| E33g/h | Camera 2 RAW in a second request after the still (ZSL on/off) | Both the still and the RAW request fail |

- With ZSL the physical result's SENSOR_TIMESTAMP is ~0.65 s after the RAW image's timestamp (the
  image is a ZSL frame); the logical RAW stream's result and image timestamps match.
- Verdict: at 0.6× a matching DNG and the MFNR JPEG cannot come from one camera 4 session. Options left:
  open camera 2 directly when RAW is on at 0.6× (loses HAL MFNR), or Lumen's own merge from camera 2.
- Physical YUV streams crash the HAL: never configure them on this phone.

## E25: 108MP colour shading, first measurements (2026-12-15)
- **A RAW stream in the 108MP session (op 0x80F3) crashes the camera HAL** (SIGSEGV in
  `CamX::Session::CanSystemEventBeForwarded` from `IPENode::ProcessingNodeFinalizeInputRequirement`
  while configuring). The app never adds RAW in 108MP; experiments now get RAW only with `raw = on`.
- 108MP picks ISO 801 + post-RAW boost 3.78 where the 12MP path picks ISO 2009 + boost 1.22 (same
  scene, 1/16 s): the full-resolution mode caps analog gain lower.
- 108MP vs 12MP of the same static scene (`tools/calib/shadingpair.py`, 96x72 cells, sRGB-linearised,
  centre-normalised; 12MP vs 12MP noise floor ±1.5%): radial medians R/G +4% at mid-radius and +7–9%
  in the outer ring, B/G +1–2%, G −12% at the corners. The 2D map is not radial: B/G −10…−24% on the
  dark right side, G ±10% following scene brightness. The two paths differ in tone/colour processing
  as well as shading, so a busy scene cannot separate the two.
- The 12MP DNG's GainMap (the HAL's own LSC, `tools/calib/gainmap.py`): G gain 3.0 at the corners,
  colour part only R/G +3.9%, B/G −3%. A 108MP path that dropped just the colour part would make the
  corners less red, not more: the 108MP error is its own (full-resolution readout), not a missing table.
- A painted wall in an older 108MP shot is no flat field either (R/G 0.84 at the top to 1.53 at the
  bottom: warm bounce light from the floor and door).
- Next: a real flat field — 108MP + 12MP through a diffuser (white paper over the lens) or of an evenly
  lit white wall, at two illuminants — then a gain grid applied in the 108MP YUV path.

### E25 flat field and the fix (2026-12-15, harness T5/T6)
- Flat field: white paper over the lens, room light (DNG AsShotNeutral 0.69/1/0.49, 12MP ISO 2000
  1/16 s; 108MP ISO 800 1/14 s + boost). Shots (DCIM/Lumen): 12MP `LUMEN_20261215_142918_635.jpg`
  and `_143046_053.jpg` (+ DNGs), 108MP `_142945_605.jpg` and `_143014_325.jpg`.
- Repeatability: 12MP vs 12MP and 108MP vs 108MP agree within ±1.5–2% (radial medians).
- 108MP over 12MP (`tools/calib/flatmap.py`, float cell means, centre fifth = 1): R/G +10…+18% along
  the bottom edge and top-left corner, −3% top-right; B/G −14…−20% down the right side, +8% top-left;
  green 0.1–0.7 EV darker than the 12MP path (−0.73 EV bottom-right, −0.11 EV top-left): a smooth,
  lopsided field, not radial and not blocky.
- Grid size: bilinear grids from 9x7 up fit below the noise; cross-validation (fit on one 108MP shot,
  test on the other) is flat from 9x7 to 17x13. Table: 17x13, nodes on the image edges.
- Gamma model: applying k^(1/2.2) to R'G'B' matches the measured sRGB-linear field as well as an exact
  sRGB LUT (brightness slightly better: right edge +0.7% vs +2.2%). A refinement pass on shot A does
  not improve shot B: what is left is shot-to-shot variation.
- Cross-validated result (table from shot A, applied to shot B, 48x36 cells, RMS): R/G 6.3% → 2.2%,
  B/G 8.8% → 3.1%, G 10.9% → 1.4%.
- Real scene (earlier busy pair, same room light): R/G at the edges +3…+9% → ~0%. B/G overshoots on the
  dark brown door (the two paths render dark saturated colours differently), and full flat-field
  brightness leaves the edges 8–24% brighter than the 12MP shot. Hence: colour at full strength,
  brightness at half strength (log) with a 2× cap. (Revised after the daylight check below:
  brightness 0.3, and the whole fix scaled by the light.)
- The paths' absolute white balance differs per shot (centre R/G 1.00 / B/G 0.95 on the flat field,
  0.94 / 1.02 on the busy scene), so the table keeps each shot's own balance at the centre.
- App: `HiresShading` (pure Java, in place on the NV21 before the JPEG encode, recipe flag
  `still.lumenShading`, 12000x9000 only). JVM vs the Python reference (`applyfix.py`): ±1 on 0.02–0.03%
  of bytes; unity table: byte-identical; clipped highlights keep their chroma (0.59 → 0.59).
  On the phone: 893 ms per 108MP shot; an A/B pair agrees with the prediction only unflipped
  (correlation 0.78–0.86; mirrored 0.01–0.70).
- Still open at this point: daylight and ±1 EV (next section).

### E25 daylight flat field: the fix only belongs in dim, warm light (2026-12-15, harness T7/T8)
- Same paper setup by a window in daylight (DNG AsShotNeutral 0.60/1/0.68; 108MP 1/50 s ISO ~95:
  EV 7.3 at ISO 100). Shots (DCIM/Lumen), in order: 12MP `LUMEN_20261215_152104_343.jpg` (+ DNG),
  108MP `_152131_279.jpg` and `_152226_984.jpg`, 12MP `_152301_565.jpg` (+ DNG); −1 EV: 12MP
  `_152328_096.jpg`, 108MP `_152354_854.jpg`; +1 EV: 12MP `_152428_411.jpg`, 108MP `_152456_801.jpg`.
- The daylight on the paper changed between the two 108MP shots (both 12MP/12MP and 108MP/108MP show
  the same +15% / +10% brightness tilt and −8% B/G tilt), so each 108MP shot is compared with the
  12MP shot nearest in time.
- 108MP over 12MP, time-paired, RMS over 48x36 cells: R/G 1.5–1.7%, B/G 1.7–2.0%, G 3.0–4.4%; at +1 EV
  1.0 / 1.8 / 1.8%. At −1 EV 3.9 / 3.5 / 2.9%, but that map follows the 12MP/12MP drift of the same
  minutes (correlation 0.8 / 0.7): light drift again. No positional pattern (R² of a plane + radial
  fit ≤ 0.16 for colour): in daylight the 108MP path matches the 12MP path, within the same-path
  noise (room light: 1.6 / 2.1% for 12MP vs 12MP, 2.2 / 2.7% for 108MP vs 108MP). Room light was
  R/G 6.4%, B/G 8.1%, G 11.4%, and the two maps are uncorrelated (R/G 0.21, B/G −0.02).
- The shipped room-light table applied to the daylight shots: R/G 6.2–6.4%, B/G 8.3–10.3%, G 9.9–11.3%,
  much worse than no fix.
- Room-light colour error is positional: position explains about 80% of the R/G and B/G maps and
  level about 30%, and level adds nothing to position. A grid fitted on one room 108MP shot
  predicts the other with R² 0.73 / 0.87, and a level curve only manages 0.06 / 0.29.
- Room-light brightness cannot be separated on the flat field, because the light falls off towards
  the same edges as the vignetting. Position fits the G map with R² 0.93 and level with 0.89; the
  equal-level inner/outer split only overlaps in the top-left and flips sign between the shots.
  The busy room-light pair (108MP `_140150_843` vs 12MP `_140238_584`, `_140016_403`; the 12MP/12MP
  control is flat) settles it. Regressing ln G on a level cubic plus the flat-field pattern gives
  the pattern a coefficient of 0.22–0.35, and the same for R/G 0.78 and B/G 1.02. So about a
  quarter to a third of the flat-field brightness gap is vignetting on a real scene; the rest is
  the two paths' tone curves meeting the flat field's light falloff.
- Room light was very dim: 12MP ISO ~5600 at 1/17 s, 108MP ISO ~6100 (800 plus boost) at 1/14 s,
  EV −0.5 with the paper over the lens. Real scenes in that room read about EV 0.75.
- Fix (`HiresShading`, 2026-12-15): gamma-domain gains (kR/kG)^(w/2.2) and (kB/kG)^(w/2.2) for
  colour and min(kG, 2)^(0.3·w/2.2) for brightness. The shot's weight is w = ramp(ln(gainR/gainB):
  0.13 → −0.33) × ramp(EV100: 7.3 → −0.5), each linear and clamped. Inputs come from the still's
  COLOR_CORRECTION_GAINS and exposure × ISO × boost at f/1.75. The fix is skipped below w = 0.02.
  Two lights cannot say whether colour temperature or light level drives the error. The product
  is deliberately conservative: it falls as (1−s)² along the line between the two lights, so a
  fix where none is needed (the daylight case) is avoided before a partial fix is.
- Checks:
  - Cross-validated in room light (w = 1, table from one 108MP shot, applied to the other): R/G
    6.1–6.8% → 2.6–2.7%, B/G 7.8–8.5% → 3.2–3.7%, G 11.2–11.6% → 8.4–9.0%. The flat-field G is
    meant to stay: most of it is not vignetting.
  - Busy room-light scene (w = 0.84, what the app computes for it): the flat-field pattern
    coefficient drops from 0.78 to −0.03 (R/G), 1.02 to 0.21 (B/G) and 0.35 to 0.10 (G).
  - Daylight gets w = 0, so the image is untouched.
  - JVM vs `applyfix.py` (WEIGHT env): ±1 on ≤0.04% of bytes at w = 1 and 0.37; w = 0 is
    byte-identical; infinite or missing inputs give w = 0.
  - `applyfix.py`'s JPEG round trip alone adds about 0.5–1% to these RMS figures (it decodes at
    1/4 scale and clamps per pixel), so the after-fix numbers are slightly pessimistic.
- On the phone (T8, indoor room by a window): the 108MP still reports gains R 1.565 / B 1.992. A 12MP
  DNG of the same room 30 s later has 1/AsShotNeutral R 1.578 / B 1.914, so the white-balance
  ramp's DNG-derived ends hold for the 108MP still to within about 10% of the ramp (the 108MP
  centre also renders about 5% warmer on the flat field). EV 3.0 gives w = 0.44, and the colour-only
  build took 555 ms. The capture result arrives before the 108MP image (about 1.1–1.5 s vs
  1.3–1.8 s). Exposure compensation shifts EV100 and so the weight, by about 0.13 per EV.
- Superseded in part by the next section: the light ramp now ends at EV 5, not 7.3.

### E25 more lights: dim window mix, in-between, and the 108MP high-gain cast (2026-12-15, T9–T13)
- Three more flat-field sets (same paper over the lens). Each run is 12MP (+ DNG), 108MP, 108MP fixed
  on the phone, 12MP, 108MP, 12MP, with shots paired by time. "Need" below is the coefficient of the
  room flat-field pattern (f48) in the 108MP/12MP map, i.e. the share of the room fix this light
  needs. On-phone weights are what the build of 5ab0283 computed.
  - **EXTREME** (16:11, dim room by day, `LUMEN_20261215_161118_585.jpg` … `_161306_248.jpg`): 12MP at its
    AE limit (ISO 2000 × boost 8, 1/12.5 s). The 108MP still was ISO 801 × boost 16 (total ~12800),
    EV −1.7, and came out purple with vertical banding. G is ~3/255 at the edges, and even the centre
    is magenta. Unusable for shading.
  - **DIM-MIX** (16:18–16:20, facing the window 2–3 m away, `_161826_237` … `_162014_239`): 108MP ISO
    801 × boost 11.4, EV −1.3, still gains ln(R/B) −0.27, on-phone w 0.86. Colour need, once a
    level term absorbs the cast below: R/G 0.8–0.9, B/G 0.9–1.0 (block jackknife ±0.1–0.2). The
    on-phone fix removes the room pattern (residual 0.01–0.19 / 0.00–0.16). The last 12MP shot
    (`_162014_239`) follows a 20% light drop and is no reference for brightness.
  - **MID** (16:24–16:27, ~1 m from the window, `_162443_677` … `_162724_177`): 108MP ISO 800 × boost
    ~1.5, 1/50 s, EV 3.5, still gains ln(R/B) −0.20 (DNG −0.15…−0.19), on-phone w 0.35.
    - Uncorrected need: R/G 0.15–0.16 and B/G 0.08–0.19 (two shots, two analyses), with G 0.00 ± 0.035.
      In this light the paths already match in brightness (G RMS 0.6–1.0%).
    - At w 0.35 the phone over-corrects: residual R/G −0.14, B/G −0.13, G −0.05, colour RMS
      2.2 / 2.1% against 2.0–2.1 / 2.1–2.3% uncorrected, and G RMS 1.4% against 0.8–1.0%.
    - An `applyfix.py` sweep puts the optimum at w 0.15–0.2. Combined R/G+B/G RMS: 2.62 → 2.40%
      (108a) and 2.39 → 2.13% (108b) at w 0.15; 0.35 is no better than 0, 0.5 is worse (3.2%), and 1 is
      much worse (6.9%).
    - A second, smaller positional R/G pattern repeats between the two 108MP shots (9x7 grid
      cross-validated R² 0.68–0.77): +1…+3% on the left, −6…−8% at the right-hand corners in stored
      orientation. It is about 1.6% RMS, it is not the room pattern, and daylight holds little of it.
      Not corrected (one session).
- Weight rule: white balance alone (0.72 at MID), light level alone on the old ramp (0.49) and
  min() (0.51) all fail MID, and the old product (0.35) is about 2× too strong there. The light
  ramp now runs from EV −0.5 (full) to EV 5 (none), the white-balance ramp is unchanged, and the
  product stays. Computed weights against need:
  - room calibration 1 (1);
  - DIM-MIX 0.86 (0.8–1.0);
  - busy room scene 0.77 (R/G 0.78, B/G 1.02);
  - MID 0.19 (0.15 ± 0.05);
  - T8 indoor shots 0.23–0.29;
  - daylight 0 (0).
- Brightness stays at 0.3 × w. It needs ~0 at MID (gets 0.06) and 0.24 in the busy room (gets
  0.23). DIM-MIX wants more (0.4–0.75 of the pattern; DIM-MIX g also follows its own centre-hotspot
  level at +0.35 per ln, like ROOM), so its corners stay up to 10–20% darker than the 12MP path.
  That error is on the conservative side. The 108MP corner gain against the 12MP path itself
  changes with gain (1.10 daylight, 0.80 ROOM, 0.59 DIM-MIX, 0.35 EXTREME).
- **108MP high-gain cast.** This is not shading, and the table cannot fix it.
  - Above the boost of ROOM (7.7), the 108MP path turns weak signal magenta: G drops while R and B
    hold or rise. The 12MP DNG with its gain map stays neutral (2.5% RMS), so the 108MP path
    causes it.
  - It follows each pixel's raw level and the boost, not position. At equal level, the cast is
    the same left/right, top/bottom and inner/outer. A G offset of about −3 DN (108MP raw, estimated)
    explains 88% / 81% of the DIM-MIX R/G / B/G maps.
  - By set: none in daylight (boost ~1) or the busy room (3.8), at most +5% at 6–8 DN in ROOM
    (7.7). At DIM-MIX (11.4) it is over 2% wherever output G is below ~140/255 and about +45% at
    6–8 DN. At EXTREME (16) it covers the whole frame, G is crushed and nothing can be recovered.
  - The fix leaves it as it is (+44.7% → +45.1% at 6–8 DN). It is 97% of the DIM-MIX colour error
    (R/G ~30%, B/G ~37% RMS).
  - Fixed column banding, amplified by the boost, is in all three dim sets: about 1% in ROOM and
    6–7% of G in EXTREME.
  - Open: the onset (only bracketed by boost 7.7 → 11.4, and ROOM was shot 1h45 earlier, so session
    or heat is not ruled out) and the mechanism (black offset vs noise clipping; the 108MP RAW
    crashes the HAL, so raw levels are estimates).
  - Options for the app: warn when a 108MP still needs boost > ~8 (total ISO > ~6400 at analog
    800), keep the boost down with a longer 108MP exposure, or point to Photo mode in dim light.
    The test that would settle the onset: one session at fixed lamp light with the 108MP boost
    bracketed 6/8/10/12/16 (AE off), one shot at half the signal with the same boost, and a
    lens-capped 108MP frame at ISO 6400 and 12800.
- The 108MP still's own AWB reads about 0.03–0.06 warmer in ln(R/B) than the 12MP DNG of the same
  light (T8, EXTREME, MID). The white-balance ramp ends come from DNGs, so for 108MP stills the WB
  part runs about 0.1 high. The fitted needs above already include that.

## E30: OpenCL on the Adreno 660 and the native core (2026-12-16, no camera)
- `/vendor/lib64/libOpenCL.so` is in `/vendor/etc/public.libraries.txt`, so apps can load it (with
  `<uses-native-library android:name="libOpenCL.so" android:required="false"/>` at target SDK 31+).
  The same list also has `libcdsprpc.so` (Hexagon FastRPC) and `libSNPE.so`, which are leads for
  6.3.
- clinfo (Termux, `LD_LIBRARY_PATH=/vendor/lib64`): QUALCOMM Adreno 660, OpenCL 2.0 (C 2.0), driver
  build 05/19/25, 3 compute units, 1 GiB max allocation, 5.5 GiB global memory, 32 KiB local memory,
  work groups up to 1024, preferred multiple 128, images up to 16384², fp16 (`cl_khr_fp16`).
  - Extensions Lumen relies on are all present: `cl_qcom_android_ahardwarebuffer_host_ptr`
    (zero-copy import of camera buffers), `cl_qcom_ext_host_ptr` and `_iocoherent`,
    `cl_qcom_priority_hint`, `cl_qcom_perf_hint`, `cl_khr_image2d_from_buffer`, `cl_khr_subgroups`,
    `cl_qcom_reqd_sub_group_size`. Also present: `cl_qcom_ml_ops` and `cl_qcom_dot_product8`.
  - A context with `CL_CONTEXT_PRIORITY_HINT_QCOM` = `CL_PRIORITY_HINT_LOW_QCOM` (0x40C9 = 0x40CC,
    from Qualcomm's cl_ext_qcom.h, not in the Khronos headers) is accepted.
- Native core (`native/`, roadmap 3.1):
  - `liblumen.so` is built by `native/Makefile` from `build.sh` with Termux clang
    (`--target=aarch64-linux-android33`, 16 KB segments). It loads OpenCL with dlopen, so it also
    works without it.
  - Termux's `libc++_shared.so` is bundled; Termux has no static libc++.
  - Termux clang always adds RUNPATH=$PREFIX/lib, so `patchelf --remove-rpath` strips it.
    `native/check-elf.sh` fails the build on any RUNPATH or non-public NEEDED library.
  - The APK carries `lib/arm64-v8a/liblumen.so` (33 KB) and `libc++_shared.so` (1.4 MB), compressed
    and extracted at install.
  - `lumen-cli` (Termux, same sources) runs through a wrapper. Termux reaches the vendor library only
    with `LD_LIBRARY_PATH=/vendor/lib64`, whose own older `libc++_shared.so` would then shadow
    Termux's, so the wrapper preloads Termux's copy. The vendor path is tried before the soname,
    because under Termux the soname finds Termux's driverless ICD loader.
- 2x2 binning of a synthetic 4000x3000 16-bit frame (24 MB in, 6 MB out). Medians:

  | Path | Time |
  |---|---|
  | CPU scalar | 3.46 ms |
  | NEON, 1 thread | 1.47 ms |
  | NEON, 4 threads spawned per call | 15–20 ms |
  | memcpy of the input | 2.1–2.7 ms |
  | GPU kernel alone | 0.83–0.87 ms |
  | GPU copy in + kernel + copy out | 3.7–4.0 ms |
  | GPU mapped buffers (kernel + map output) | 1.3–1.7 ms |
  | GPU program build | 26 ms (108 ms in a fresh process) |

  Every path is bit-identical to the scalar reference.
- Conclusions for 3.3:
  - OpenCL is the backend.
  - Frames must reach the GPU through mapped or imported buffers (AHardwareBuffer), because copying
    costs more than the kernel.
  - Threads per call are counterproductive for millisecond kernels, so use a persistent pool on the
    big cores.
  - Cache program binaries.
- JNI: `NativeCore` (Java) → `liblumen.so` → vendor OpenCL works under ART. Checked with
  `app_process` as root and the APK on the class path, with the same report and identical results.
  In the app (2026-12-16, `native.bench = on`): the class-loader namespace lists
  `uses_libraries=libOpenCL.so`, `liblumen.so` loads, the probe matches and every output is
  identical. Times in the app at camera start (preview running) are slower: NEON 4.6 ms, GPU kernel
  1.05–1.15 ms, mapped GPU 2.1 ms, program build 74 ms.

## E23: RAW10 ring on camera 0 (2026-12-16, harness `ring = on`, E23/R1–R3)
- Harness: `RawRing` adds a RAW ImageReader to the session and to the repeating preview request,
  keeps the newest `ring.hold` frames on its own thread, and logs fps and gaps from sensor
  timestamps, lost buffers, failed requests, arrival delay, result keys and memory. At
  `ring.snapshot` seconds it copies the held frames into a pool of AHardwareBuffers (`liblumen.so`,
  BLOB, CPU + GPU data usage) and writes the pool to internal and shared app storage with an fsync
  per file. `ring.sh` runs a file without tapping. Indoor room light, phone still.
- Results (hold 8, maxImages 13, preview 1600x1200 on the same request):

  | Run | Frames | Rate | Dropped | Arrival delay | Copy 8 into pool | Write 8, internal / shared |
  |---|---|---|---|---|---|---|
  | R1 op 0, RAW10 (15.0 MB) | 887 in 29.5 s | 30.04 fps | 0 | 70/74 ms | 37 ms (120 MB) | 488 / 524 ms |
  | R2 op 0, RAW16 (24.0 MB) | 729 in 24.3 s | 29.96 fps | 2, both at start | 70/74 ms | 57 ms (192 MB) | 796 / 730 ms |
  | R3 op 0x8001, RAW10 | 611 in 24.4 s | 25.00 fps | 0 | 96/102 ms | 43 ms (120 MB) | 546 / 494 ms |

  Arrival delay = app receipt minus SENSOR_TIMESTAMP, median/p95. No buffer was lost and no request
  failed in any run, and frames kept arriving on time during the copy and the writes.
- RAW10 4000x3000: plane 15,024,000 bytes, row stride 5008 (5000 + 8 padding), min frame 33.3 ms,
  stall 0. RAW16: row stride 8000. Timestamp source is REALTIME.
- Every result (887/887, 729/729, 611/611) carries SENSOR_NOISE_PROFILE, SENSOR_DYNAMIC_BLACK_LEVEL
  and SENSOR_DYNAMIC_WHITE_LEVEL. At analog ISO ~2004: the noise model is S 0.00303, O 2.77e-05,
  the same for all four CFA channels and independent of the post-RAW boost. Black is 64 on every
  channel and white 1023. Rolling-shutter skew 27.51 ms.
- HAL AE on this request caps analog ISO at ~2004. In room light op 0 holds 30 fps (exposure
  20–30 ms) and makes up the rest with CONTROL_POST_RAW_SENSITIVITY_BOOST (1.1–4.7x, applied after
  RAW), so ring frames are already up to ~2 stops darker than the processed preview. Op 0x8001
  lets exposure run to 40 ms (25 fps) at the same fps range [12, 30], with a longer delay.
- Pool: the first copy into each fresh buffer costs 16–23 ms (mapping), later ones 2–5 ms (memcpy
  speed). Allocating the pool took 46–445 ms (the 445 ms case came with low-memory kills of cached
  apps), so the pool is allocated when the camera opens, not at the shutter. From Termux the same
  write runs at 144 MB/s (833 ms).
- App memory (in-app Debug.MemoryInfo): PSS ~112–116 MB with the ring running, ~142 MB after the
  write test (native heap +29 MB). Graphics shows ~85–92 MB for RAW10 and RAW16 alike, so it does
  not count the ring and pool buffers in full. A dmabuf-level measure is still open.
- Verdicts:
  - 3.4 works as planned: a RAW10 ring at 30 fps holding 8 frames with maxImages 13, no stalls.
    Zero-lag frames are in the app ~70 ms after exposure start.
  - RAW10, not RAW16: same rate with 37% less memory, copy and disk traffic. The merge unpacks on
    the GPU.
  - Op 0 for the ring: full 30 fps and the shortest delay.
  - Decision 5 stays memory-first. Writing 8 frames takes ~0.5 s (above the 300 ms persist-first
    bar), while copying them into the pool takes ~40 ms, so the shutter copies and the write runs
    in the background.
  - 3.10 can start from the HAL noise profile as a prior, and the per-frame black level removes the
    need to estimate black from optical-black rows.

## 3.5 and 4.1: LBF bursts and the first merge (2026-12-18, harness `exp/burst.txt`)
- Capture: with `ring.burst = on`, each shutter press copies the ring's 8 held RAW10 frames into
  the AHardwareBuffer pool and writes an LBF file (docs/lbf.md) to `files/bursts`. Six bursts by
  the owner (dim room detail ×3, moving hand ×2, bright window ×1), plus the two test bursts:
  - File 121 MB: 8 × 15.0 MB frames plus a ~0.9 MB manifest. The results have 218 keys (the
    `tonemap.curve` type is left out), and the Qualcomm `bayer_grid` and `bayer_exposure` stats
    blobs take ~16 KB each per frame. The characteristics have only the 82 public keys (getKeys
    lists no vendor characteristics).
  - Copy into the pool 18–27 ms, JSON 100–160 ms, write 0.59–0.66 s. The newest frame started
    66–110 ms before the press.
  - Gyro: LSM6DSO at 415 Hz (500 Hz requested, with HIGH_SAMPLING_RATE_SENSORS), ~260 samples per
    burst. Handheld |ω| was 0.035–0.05 rad/s on average; the moving-hand burst reached 0.27 rad/s.
- Metadata findings:
  - `colorCorrection.transform` in the ring's (preview-request) results is the identity, so
    colour comes from `forwardMatrix1` (FM1 == FM2, see the roadmap).
  - With `statistics.lensShadingMapMode` on, every result has a 17x13 lens shading map with gains
    up to 4.3 in the corners. The RAW frames are not shading-corrected, so the merge runs on
    uncorrected data and the map is applied afterwards.
  - Dim room: the HAL meters 30 ms at analog ISO ~2000 with a 4–5x post-RAW boost, so the RAW
    frames are ~2.2 stops under the HAL's output. The window scene ran at 10 ms, ISO 1309, no boost.
  - A first writer bug stored ColorSpaceTransform values as integers (Rational is a Number); it is
    fixed, and the first two test bursts were deleted.
- Merge v0 (`lumen-cli merge`, CPU, all cores; `native/src/merge.cpp`):
  - Method: 2x2-binned grey frames, a 4-level pyramid (×2, ×4, ×4) and 16x16 tiles at a stride
    of 8. Tile search is L2 on the coarse levels and L1 at the finest, ±4 per level and ±2 at the
    finest, from the best of 3 upsampled candidates. Then a pairwise Wiener merge per Bayer plane
    on the same tiles in the DFT domain (raised cosine window, c = 8), with the noise from the
    frames' own noise profile at each reference tile's level. Reference: the sharpest of the
    newest 3.
  - Time for 8 frames of 12MP: grey 40–70 ms, align 0.62–0.78 s, merge 2.7–3.4 s (~6 s with
    unpacking and renders).
  - Green noise (MAD of same-colour differences, whole frame) falls 2.7–3.5x (√8 = 2.83).
  - In 100% crops colour and luma noise are gone, edges and screen detail stay sharp, and the
    moving hand shows no duplicated copies. A slight smear remains along the moving fingertip.
    Shadows render lighter because less noise is clipped at black.
- Open:
  - Hot pixels survive as coloured dots, because shifted alternates are only partly rejected.
    This needs the 3.10 hot-pixel list.
  - Tile offsets in flat areas are random (mean shift 12–30 px in near-static bursts). That is
    harmless for the merge but wastes search; a gyro prior and a flatness test would fix it.
  - Speed: OpenCL port (3.3).
  - The development render has no tone mapping, sharpening or real demosaic (4.2–4.4).
  - No in-app merge yet (done the same day, see the next section).

## 4.9 v0 and Merge mode: a merged DNG from the shutter (2026-12-18, harness `mshot.sh`)
- Merge mode (mode bar "Merge", main camera): the RAW10 ring (hold 8, maxImages 13) with the lens
  shading map on and `ring.merge = on`. Each shutter press saves the normal HAL JPEG and copies the
  8 held frames into the pool; the io thread then merges them (`lumen_merge_dng`, the same code as
  `lumen-cli merge`) and saves `LUMEN_<stamp>_MERGE.dng` (24 MB) in DCIM/Lumen. Toasts show
  "Merging 8 frames…" and "Merged DNG saved (8 frames, x s)". A press during a merge is skipped
  with a notice; the JPEG is still taken.
- DNG writer (`native/src/dng.cpp`; also `lumen-cli dng <burst.lbf> <out.dng> [--single i]`):
  - 16-bit CFA (GBRG): merged value × 16 + 1024, so the merge's extra precision survives; black
    1024, white 1024 + 959 × 16.
  - ColorMatrix, ForwardMatrix and CameraCalibration from the characteristics, AsShotNeutral from
    the frame's WB gains, BaselineExposure = log2(post-RAW boost), orientation and EXIF tags.
  - The lens shading map goes into OpcodeList2 as four GainMaps, one per Bayer phase (as
    DngCreator does). NoiseProfile is the frame's profile divided by the frame count.
  - Android's platform DNG decoder (Skia's RAW codec on the Adobe DNG SDK; `DevCheck dng` runs it
    under app_process) decodes the merged and single-frame files with the right colour and
    brightness and no vignetting.
- In-app time, first build: 7.8–8.4 s from press to saved file (unpack 1.35–1.8 s, merge
  5.9–7.0 s). Two causes found:
  - The pool's AHardwareBuffers had GPU data usage, which makes them uncached for the CPU.
    `lumen-cli pool` on both kinds:

    | 8 × 15 MB | CPU + GPU data | CPU only |
    |---|---|---|
    | copy in | 6.0–8.3 GB/s | 3.9–9.3 GB/s |
    | read back | 0.9–1.3 GB/s | 7.7–11.2 GB/s |
    | write to files (fsync each) | 251 MB/s | 398 MB/s |

    The pool is now CPU-only unless `ring.gpu = on` (for the OpenCL merge); a GPU-usable pool is
    bulk-copied out before unpacking. Unpack: 1.35 s → 0.44 s.
  - The io thread ran at `THREAD_PRIORITY_BACKGROUND`, which puts it, and the merge's worker
    threads that inherit it, in the background cpuset: cores 0–3, the 1.8 GHz little cores (big
    cores 2.42 GHz, prime 2.84 GHz). At nice 4 it stays in top-app: unpack 168–185 ms.
- In-app time now: 5.1–7.4 s (merge 4.9–7.2 s, DNG write 30–90 ms). The same merge in `lumen-cli`
  takes 2.5–3.3 s with the camera idle but 4.6–5.3 s (align 1.2 s) while Lumen streams the ring:
  the running camera roughly halves CPU merge speed, and the HAL's own still capture overlaps the
  merge. The OpenCL merge (3.3) is the fix.
- Open: hot pixels (3.10); the ring report stops at the press (`ring.seconds = 0`), so frame drops
  during a merge are not measured yet.

## 3.3: the merge on the GPU (2026-12-18, `lumen-cli mergecheck`, harness `exp/merge-gpu.txt`, `merge-cpu.txt`)
- `native/src/merge_cl.cpp` is the Wiener merge of 4.1 in OpenCL: the same 16x16 tiles at a stride
  of 8, raised cosine window, noise model and pairwise Wiener weights. Alignment stays on the CPU.
  `merge_bayer` runs it by default (`MergeParams::gpu`) and falls back to the CPU merge, with the
  reason in its report, when OpenCL fails. The app uses it in Merge mode (`ring.mergeGpu = off`
  for the CPU) and builds the kernel when the ring's pool is made. `lumen-cli merge` and `dng` take
  `--cpu`; `lumen-cli mergecheck <burst>` merges a burst both ways and compares.
- Kernel: one work-group of 128 per tile position covering all four Bayer planes. Each item does the
  even or the odd bins of one row, then of one column, of one plane: a 16-point DFT split into two
  8-point halves, X[2m + h] = FFT8((x[n] ± x[n + 8]) w^(hn)), with a local-memory transpose in
  between. FFTs are preprocessor-unrolled on scalar registers with literal twiddles. Tiles of one
  parity (i mod 2, j mod 2) don't overlap, so four launches add their outputs without atomics.
- Correctness on the six bursts of 3.5/4.1: GPU − CPU is at most 0.0004 DN (RMS ~1e-5 DN on a
  signal RMS of 16–133 DN), and the per-frame mean Wiener weights agree to 4 decimals. The merged
  DNG differs from the CPU one in 277 of 24 MB bytes, each by one code (1/16 DN, rounding at .5).
  The CPU fallback (OpenCL unloadable) writes a byte-identical DNG. The platform decoder renders the
  in-app GPU DNG cleanly.
- `lumen-cli`, camera idle (phone warm, CPU zone ~72 °C, RAM nearly full, so times vary up to
  1.7x): the merge step takes 2.0–3.7 s on the CPU. On the GPU the kernels take 308 ms (365 ms with
  the per-frame weight statistics), plus ~90 ms upload and 15–30 ms read back. The program build
  takes 130–210 ms on first use.
- Tuning on the Adreno 660 (8 frames of 12MP, kernel time; a synthetic harness reproduced the real
  times):

  | Kernel | Time | Notes |
  |---|---|---|
  | 64 items per tile, `float2[16]` arrays, 16-point FFT per row/column | 3.9 s | arrays in scratch (private 896 B) |
  | same with named scalars through macros | 1.05 s | private 968 B, max work group 128 |
  | ...without FFTs / without the frame loop | 0.91 s / 64 ms | latency-bound loop at low occupancy |
  | ...built with `-qcom-sched-rule=2` | 0.67 s | no gain on the split kernel |
  | 128 items, even/odd 8-point halves | 0.34 s | live state per item halved |
  | + two `vload16` row loads for interior tiles | **0.31 s** | used |

  Slower or no gain: the reference spectrum or the accumulator in local memory (17–26 KB per
  group), a double-buffered transpose (0.34 s), storing only the Hermitian half of the row spectra,
  `native_recip`/`native_divide`, `qcom_reqd_sub_group_size("half")` (the default; "full" fails
  to build). Per-frame weight statistics: one item summing 128 values doubled the time (0.74 s),
  `work_group_reduce_add` added 230 ms, `sub_group_reduce_add` (two sub-groups of 64) adds 55 ms,
  so statistics are optional and only lumen-cli asks for them.
- Upload: `clEnqueueWriteBuffer` of 8 x 24 MB took 65–460 ms; a mapped `CL_MEM_ALLOC_HOST_PTR`
  buffer filled by one `memcpy` thread per frame takes 82–101 ms in lumen-cli and is used. The
  mapping reads back at ~1.4 GB/s (uncached), so the CPU alignment can't read frames from it.
- In the app, press to saved DNG (same session, back to back, 2 shots each; first run 2.9–3.8 s):

  | Merge | Total | Unpack | Align | Merge step | DNG |
  |---|---|---|---|---|---|
  | GPU | 2.8–3.0 s | 370–458 ms | 1.37–1.46 s | 618–876 ms (upload 265–523, kernels 324–325) | 35–38 ms |
  | CPU | 8.3 s | 463–491 ms | 1.51 s | 6.0 s | 50–60 ms |

  The kernels take the same ~325 ms as with the camera idle: the camera doesn't slow the GPU merge
  as it halves the CPU merge. The upload is 3–9x slower than in lumen-cli and the unpack 2–4x slower
  than in the 4.9 v0 runs (168–185 ms): the GPU path holds the frames twice (192 MB unpacked on the CPU plus
  192 MB for the GPU) and the output twice (2 x 48 MB), and the low-memory killer ended cached apps
  during the runs.
- Ring drops over 30 s sessions (`ring.seconds = 30`, presses at ~5 s and ~17 s), per 5 s window:

  | Window | GPU | CPU |
  |---|---|---|
  | 0–5 s (start) | 7 | 0 |
  | 5–10 s (1st press and merge) | 4 | 6 |
  | 15–20 s (2nd press and merge) | 3 | 2 |
  | 30 s total | 14 | 8 |

  - Presses drop a few frames with either merge; this is the first measurement during merges.
  - Only the GPU sessions drop frames at the start: 3–11 across four sessions, from the warm-up
    (context ~0.3–0.5 s plus build 0.3–0.6 s in the app). On a background-priority thread instead
    of the io thread it dropped 11 and the p95 result delay rose from ~90 to 309 ms, so it is not CPU
    contention. The warm-up stays at the start, before any shot.
- Next: unpack RAW10 straight into the GPU buffer and build the grey pyramid in the same pass (no
  CPU copy of the frames, no upload copy), then alignment on the GPU (now the largest step, 1.4–2 s
  in the app). A program binary cache (roadmap 3.3) would shorten the warm-up. Hot pixels (3.10).

## 3.3: alignment on the GPU (2026-12-18, `lumen-cli mergecheck`, harness `exp/merge-gpu.txt`, `merge-cpu.txt`)
- `merge_packed_gpu` (`native/src/merge_cl.cpp`) runs the whole merge from the camera's packed
  frames:
  - one pass unpacks RAW10 or RAW16 into 16-bit frames and writes the 2x2-binned grey level;
  - then the grey pyramid, the reference choice (sharpness) and the tile alignment;
  - then the merge kernel of the section above, on the frames and offsets already on the GPU.

  The alignment reproduces `merge.cpp` exactly: integer sums, no float contraction, the candidate
  rounding done in integers. So its offsets are the CPU's. Merge mode and `lumen-cli merge`/`dng`
  use it (`merge_packed` in `merge_job.cpp`). If it fails, the frames are unpacked on the CPU and
  the earlier path runs: CPU alignment with the GPU merge, then the CPU merge. `lumen-cli
  mergecheck` now compares this pipeline with the CPU: the reference, every tile offset and the
  output.
- Correctness on the six bursts of 3.5/4.1: the same reference, all 379,512 tile offsets identical
  (8 frames x 47,439 tiles) and the output within 0.0004 DN. The same holds with 3 frames and with
  a fixed reference. The merged DNG differs from the CPU one in 341 values, each by one code.
- Alignment kernels, per pyramid level:
  - `align_cand_l1`/`_l2`: one item per tile and candidate (up to three offsets from the coarser
    level). A repeated candidate is skipped: it can't win under the CPU's strict `<`.
  - `align_search_l1_r2`/`_l2_r4`: one item per tile and row of 2r + 1 search positions. The
    reference row and the shifted row stay in scalar registers.
  - `align_pick`: the lowest row result, the first in row-major order among equals.

  L1 sums fit 32 bits (256 x 65535). L2 sums use 64 bits, with `mul24` for the squares. The spec
  leaves `mul24` implementation-defined above 2^24 − 1, so the program checks it against exact
  squares when it is built; if the check fails, the GPU path is off.
- Tuning on the Adreno 660 (all alignment kernels for 8 frames, lumen-cli):

  | Version | Time | Notes |
  |---|---|---|
  | one work-group of 64 per tile, distances through local memory | 0.86–1.14 s | 25 or 81 positions over 64 items: most idle |
  | one item per tile and search row, rows in registers | 755 ms | a wave's lanes on different rows: loads don't coalesce |
  | + lanes along a tile row, aligned 16-byte reference loads, separate pick | 494 ms | |
  | + `mul24` for the L2 squares | ~360 ms | level-1 search 257 → 120 ms |
  | + one item per (tile, candidate), explicit groups of 64 along tile rows, chunked loads in the candidate kernel | **323–345 ms** | used |

  The level-0 search takes ~130 ms, the level-1 search 100–126 ms and the level-0 candidates 52 ms.
  Without an explicit group size the runtime ran groups down columns: the tile count, 251, is
  prime. Slower or no gain:
  - chunked loads with a select shift in the search kernels (130 → 217 ms, register pressure);
  - 16-bit (`ushort`) registers (level-1 search 257 → 378 ms);
  - L2 sums split into 16-bit halves.

  `CL_KERNEL_PRIVATE_MEM_SIZE` doesn't reveal spills here: even the trivial `down` kernel reports
  56–72 B.
- `lumen-cli` timings, camera idle, after the first run (0.95–1.05 s in all):
  - upload of the packed frames: 36–58 ms;
  - unpack, pyramid and reference: 114–130 ms. The kernels take ~28 ms; creating the ~250 MB of
    frame and grey buffers takes 55–85 ms, because the driver allocates them up front. Creating
    them on a second thread during the upload slowed the upload by as much.
  - alignment: 349–399 ms;
  - merge kernels: 362–367 ms (with statistics);
  - read back: 19–33 ms.

  For comparison, the CPU alignment takes 0.8–1.2 s plus the unpack. On first use the alignment
  program builds in 274–372 ms.
- In the app, the merge job from lock to written DNG (the log's `total`, the same measure as the
  table above). GPU: 5 shots over two sessions; CPU: 1 shot.

  | Merge | Total | Lock | Upload | Unpack + pyramid | Align | Merge step | DNG |
  |---|---|---|---|---|---|---|---|
  | GPU, all of it | 1.06–1.75 s | 20–59 ms | 44–308 ms | 155–551 ms | 360–404 ms (kernels 347–379) | 353–439 ms (kernels 322–356) | 22–61 ms |
  | CPU | 6.3 s | | | 279 ms (CPU unpack) | 1.18 s | 4.66 s | 35 ms |

  - That is 2.8–3.0 s → 1.06–1.75 s per shot with the GPU.
  - The kernels take the same time as with the camera idle.
  - Allocation dominates what remains. The first shot of a session is slowest: unpack 316–551 ms
    against 155 ms later. In the first session the upload was 158–308 ms against 44–74 ms in the
    second.
  - The GPU path no longer keeps a CPU copy of the unpacked frames.
- Ring drops over a 30 s session (`ring.seconds = 30`, presses at ~5 s and ~17 s):
  - none at the start, where the warm-up (both programs, 495–660 ms) used to drop 3–11;
  - one in each press window;
  - 2 in total, against 14 with the GPU merge alone.
- Next: stop allocating per shot. Options: keep the GPU buffers between shots, have the merge read
  the packed frames (no 192 MB unpacked copy), or import the pool's AHardwareBuffers without a copy.
  A program binary cache would shorten the warm-up. Hot pixels (3.10).

## 3.3: no GPU buffers per shot (2026-12-18, `lumen-cli mergecheck --pool`, harness `exp/merge-gpu.txt`)
- Two changes take buffer creation and copies out of the shot:
  - **Pool import.** Merge mode hands the pool's AHardwareBuffers to OpenCL
    (`cl_qcom_android_ahardwarebuffer_host_ptr`), so the unpack kernel reads the packed frames
    where the ring copied them. There is no CPU lock and no upload. The ring doesn't write the pool
    while a merge runs: a press during a merge is skipped.
  - **A kept workspace.** The pipeline's GPU buffers (frames, grey pyramid, candidates, search
    rows, offset fields and output: 316 MB for 8 frames of 12MP) are made once and reused. Merge
    mode makes them at the ring's warm-up (`lumen_merge_warmup(width, height, count)`) and frees
    them when the ring closes (`lumen_merge_release`). A larger burst or another frame size
    remakes them.

  If the import fails, the pool buffers are locked and the upload path of the section above runs.
  The report then ends with `pool import failed: ...`. `lumen-cli mergecheck --pool` (CPU-only
  pool) and `--pool-gpu` (GPU-usable pool) copy a burst into a pool and run the import path.
- Import on the Adreno 660, CPU-only BLOB AHardwareBuffers as the ring allocates them:
  - the host cache policy must be set: 0 fails with `CL_INVALID_VALUE`, while write-back,
    uncached and IO-coherent all work (IO-coherent is used);
  - an import takes 0.3–0.5 ms and a release ~0.1 ms per 15 MB buffer;
  - kernels read an imported buffer as fast as a GPU-allocated one;
  - what the CPU writes through lock and unlock is visible to the next kernel.
- Correctness: on the six bursts the import path gives the same reference, tile offsets and output
  as the upload path.
- `lumen-cli` timings with a pool, camera idle, after the first run: 795–843 ms in all, against
  0.95–1.05 s before.
  - import: 3 ms;
  - unpack, pyramid and reference: 28–31 ms, against 114–130 ms;
  - alignment ~363 ms, merge kernels ~365 ms (with statistics), as before.

  The first run makes the workspace in 231 ms.
- In the app, the merge job from manifest to written DNG (the log's `total`; the earlier `lock`
  included the manifest). New build: 6 shots over three 30 s sessions. Before: the 5 shots of the
  section above.

  | Build | Total | Manifest (+ lock) | Frames to GPU | Unpack + pyramid | Align | Merge step | DNG |
  |---|---|---|---|---|---|---|---|
  | before | 1.06–1.75 s | 20–59 ms | upload 44–308 ms | 155–551 ms | 360–404 ms | 353–439 ms | 22–61 ms |
  | now | 0.95–1.23 s | 29–72 ms | import 5–40 ms | 36–51 ms | 366–408 ms (kernels 364–406) | 343–448 ms (kernels 329–356) | 72–136 ms |

  - The first shot of a session is no longer the slow one: 1228, 1029 and 1001 ms against 951,
    970 and 960 ms for the second. The slowest (session 1) also had a slow read back, 89 ms
    against 7–8 ms.
  - Writing the DNG took longer than before (72–136 ms against 22–61 ms). Not looked into yet.
- Warm-up and ring drops (`ring.seconds = 30`, presses at ~5 s and ~17 s):
  - pool allocation 25–352 ms, then the warm-up in 642–1363 ms, of which the workspace takes
    81–274 ms;
  - drops at the start: 4 in the first session (pool 352 ms, workspace 274 ms, under memory
    pressure), none in the other two;
  - drops in 30 s: 5, 2 and 2, against 2 before.
- Merge mode now holds 316 MB of GPU memory next to the 120 MB pool for as long as it runs.
- Next: the kernels are now ~0.7 s of the ~1 s job (alignment ~375 ms, merge ~330 ms), so they
  are the target. A program binary cache would shorten the warm-up. Hot pixels (3.10).

## 3.3: faster alignment and a kernel cache (2026-12-18, `lumen-cli mergecheck --no-cpu`, harness `exp/merge-gpu.txt`)
- `LUMEN_CL_PROFILE=1` makes `lumen-cli` print each kernel's device time. Before this step, for 8
  frames of 12MP:
  - unpack 27–30 ms, pyramid 3 ms;
  - level 0: candidates ~52 ms, search 133–147 ms;
  - level 1: candidates 16–20 ms, search 128–150 ms;
  - levels 2 and 3: ~20 ms;
  - merge 365–369 ms (with statistics).
- Timing note: `mergecheck`'s CPU merge heats the phone enough that later GPU runs slow down (the
  same merge kernel measured 466–583 ms instead of 366 ms). `--no-cpu` runs only the GPU. Builds
  were compared run against run, alternating, with the GPU below 71 °C (the phone was charging,
  battery 50 °C, GPU idle 65–70 °C).
- Changes, all exact (the same reference and all 379,512 offsets on the six bursts, output within
  0.0004 DN, also with 3 frames, a fixed reference and the upload path):
  - **Level-0 search: one work item per tile for all 5 search rows.** The item walks the 20
    alternate rows once and adds each to the search rows whose reference row it meets, so it loads
    each row once instead of up to five times. 142 → 83 ms.
  - **L2 sums in 32 bits** when no grey value can exceed 4095, since 256 × 4095² < 2³². That holds
    for 10-bit frames at their own exposure (the grey level is at most (4 × 1023 − black) ×
    scale). The host checks it per merge; otherwise the 64-bit kernels run, in a second program
    built on first need. Level-1 search 125 → 80 ms, level 2 12.8 → 7.6 ms.
  - **Reference tile in the merge kernel:** two vector loads when inside the frame, as the other
    frames already used. 367 → 357 ms.
  - **Kernel binary cache.** Compiled programs go in the app's `cache/cl` (`lumen-cli`:
    `LUMEN_CL_CACHE=<dir>`), keyed by source, build options, device and driver version. A later
    start loads them in 1–3 ms against 0.6–1.3 s of compiling. A file that fails to load is
    deleted and rebuilt; saving a program removes its older binaries. The new kernels compile
    slower (alignment 0.56–0.66 → 1.34 s cold), so without the cache the warm-up would have grown.
- Tried and dropped:

  | Change | Result |
  |---|---|
  | Unaligned vector loads (`vload16`/`vload8` at any address) for the alternate rows | search 0: 133 → 195 ms, search 1: 128 → 165 ms |
  | 3 or 9 search rows per item at L2 | 125 → 234 / 1290 ms with 64-bit sums, 80 → 116 / 115 ms with 32-bit |
  | One item per tile for the three candidates (reference row loaded once) | candidates level 0: 52 → 64 ms (level 1: 15 → 14) |

- The merge kernel is register-bound and resisted small changes. The measurements:
  - Emptying its per-frame loop leaves 91 ms. Of the loop, the frame loads account for ~93 ms,
    the transposes through local memory ~71 ms and the Wiener division ~46 ms; the FFT arithmetic
    only ~6 ms.
  - More local memory per group (3 → 2 groups per compute unit) changes nothing. 16 extra live
    registers cost 20%.
  - Each wave of 64 holding one FFT half, so the twiddles become constants: 367 → 458 ms. The two
    halves of a row no longer share loads and local reads, so the traffic doubles. Twiddles by
    select: worse.
  - Shared, better-aligned loads for neighbouring Bayer planes: 365 → 376–397 ms.
  - No second barrier per frame: −11 ms (needs double buffering, which halves the groups).
  - Pairwise reciprocals for the Wiener weights: no clear change.
- `lumen-cli`, the third GPU run, alternating builds (8 frames, pool import):

  | Build | In all | Align (kernels) | Merge kernels |
  |---|---|---|---|
  | before | 788–792 ms | 348–352 ms (346–349) | 365–367 ms |
  | now | 675–676 ms | 243–246 ms (241–243) | 354–358 ms |

- In the app, alternating the two APKs (30 s sessions, two presses each, 3.5–3.9 GB available):

  | Build | Warm-up | Align step (kernels) | Merge step (kernels) | Merge job total | Drops in 30 s |
  |---|---|---|---|---|---|
  | before | 1.41–2.05 s (compiling) | 356–370 ms (352–363) | 341–368 ms (321–324) | 926–1359 ms | 8, 13 |
  | now | 0.22–0.31 s (cache) | 247–262 ms (245–257) | 343–401 ms (326–329) | 839–1099 ms | 9, 4 |

  - Seven more sessions of the new build: merge job 805–1268 ms, warm-up 0.22–0.77 s from the
    cache, 4–19 frames dropped. Both builds dropped more frames than in the morning (2 per
    session), with the phone hot and short of memory.
  - The workspace took 180–627 ms to make, against 81–162 ms in the morning.
  - The first start after installing compiles: a 6.3 s warm-up (alignment 3.7 s) on the hot phone,
    with 26 frames dropped.
  - Manifest, read back, DNG and JSON times vary most from shot to shot (DNG 64–321 ms), not the
    GPU steps.
- Next: the merge kernel (~325 ms in the app) is now the largest step. It needs fewer live values
  per item, for example four items per row with radix-4 steps and sub-group shuffles
  (`cl_qcom_subgroup_shuffle` is available). Then hot pixels (3.10).

## 3.3: burst metadata at the shutter (2026-12-20, harness `exp/merge-gpu.txt`, `exp/burst.txt` with `ring.merge = on`)
- At each press, before the merge job starts, the io thread writes the manifest JSON. In Merge
  mode the native merge then parses it. Before this step that took 89–206 ms for the JSON
  (this morning) and 26–138 ms for the parse (12-18 sessions, hot phone up to 802 ms of JSON).
- A frame's result has ~220 keys and ~115 KB of JSON. The Qualcomm `bayer_grid` and
  `bayer_exposure` r/g/b statistics are ~16 KB each and the lens-shading map 11 KB. Eight frames
  with the characteristics and gyro make ~910 KB.
- Breakdown for the 8 results:
  - `CaptureResult.getKeys()` took 74–87 ms, 9–11 ms per result. It reflects over
    CaptureResult's fields, rebuilds every vendor key and reads every value to see which are set.
  - `get()` of the keys took 6–7 ms. The slowest single read was ~40 µs, a statistics grid.
  - Writing the JSON took 8–11 ms.
- Changes:
  - **Result keys learned once.** At result 30 (about 1 s in), the ring posts the
    characteristics JSON and the key list to the io thread, off the shutter path (21–51 ms). The
    key list is that result's `getKeys()` plus the camera's available result keys. A burst
    then calls `get()` on each known key and skips those that aren't set. After each burst, the
    newest result's keys are added (8–23 ms, after the merge), so keys that appear later are
    written from the next burst on. In the app the written keys were compared with `getKeys()`
    for 16 results: the same keys, none missing, none extra.
  - **Primitive arrays without reflection.** `int[]`, `float[]` and the other primitive arrays
    are written directly instead of boxing each element through `Array.get`, with the same text.
    Writing the 8 results took 16 ms of CPU time against 26–27 ms, measured within one burst on
    the same data, alternating.
  - **Merge mode writes only the result keys the merge reads.** Without an LBF to save, the
    manifest only feeds the merge. `kMergeResultKeys` (`lbf.cpp`, read through
    `NativeCore.mergeResultKeys()`) lists the 14 result keys that `parse_manifest()` and the DNG
    writer read. The manifest drops from ~910 KB to 113 KB, most of it the characteristics, the
    lens-shading maps and the gyro. A burst rewritten with only those keys gives a byte-identical
    DNG with `lumen-cli dng`, on the GPU and on the CPU.
- In the app (8 frames, four presses per 30 s session, phone cooled to 45 °C first):

  | Build | Manifest | JSON (results) | Manifest parse | Merge job total |
  |---|---|---|---|---|
  | before | ~910 KB | 89–206 ms (80–160) | 26–138 ms | — |
  | now, LBF saved too | ~910 KB | 17–24 ms (14–21) | 22–37 ms | 728–759 ms |
  | now, Merge mode | 113 KB | 5–8 ms (4–8) | 2–4 ms | 721–756 ms |

  - In a full-manifest session on a hot phone, the first press took 88 ms of JSON, right after
    start-up.
  - Dropped frames follow the earlier pattern: about 5 at start-up, then about 2 per press while
    the burst is copied.
- Next: the merge kernel (~340 ms) is the largest step, then hot pixels (3.10).

## 3.3: a faster merge kernel (2026-12-20, `lumen-cli mergecheck --no-cpu --plain`, harness `exp/merge-gpu.txt`)
- `mergecheck --plain` times the merge kernel without statistics, as the app runs it. Before this
  step it took 310 ms on `111647_033` (the statistics variant 354–358 ms), and 337–352 ms in the
  app.
- Kept, each on top of the previous, timed alternately with the GPU below 64 °C:

  | Change | Merge kernel |
  |---|---|
  | before | 310 ms |
  | no `reqd_work_group_size` attribute | 293 ms |
  | `native_divide` for the Wiener weights | 272 ms |
  | two planes per work-group of 64 (one wave), two groups per tile | 259 ms |
  | the frame loop indexes around the reference instead of skipping it | 249 ms |

  - The attribute changes the compiler's code, not the wave size: `qcom_reqd_sub_group_size("half")`
    with it still runs 310 ms. In the final kernel it costs 272 against 249 ms.
    `qcom_reqd_sub_group_size("full")` (waves of 128) spills: 913 ms.
  - `native_divide` gives the same output as the division on all seven test bursts: at most
    0.000427 DN from the CPU, the same as before.
  - Without its frame loop the kernel now takes 46 ms (91 ms in the last round's measurement, with
    four planes per group).
- The outputs, checked on all seven test bursts, also with 3 frames and a fixed reference, and
  with the pool import:
  - all tile offsets identical to the CPU;
  - at most 0.000427 DN from the CPU, the same as before;
  - per-frame Wiener weights equal to four decimals.
- The statistics variant takes ~306 ms.
- The 249 ms breaks down roughly as follows (each part measured by stubbing it out):
  - outside the frame loop: 46 ms;
  - transposes through local memory: 68 ms;
  - Wiener weights: 30 ms;
  - output stores: 27 ms;
  - the rest is loads, the FFTs and latency.
- Tried and dropped:

  | Change | Result |
  |---|---|
  | The two halves of a row each load 8 values and swap them with `qcom_sub_group_shuffle_xor` | 310 → 356 ms: lanes 2k and 2k + 1 already read the same addresses in one wave |
  | Odd-half twiddles made per frame from a value the compiler can't hoist | +7 ms |
  | `-cl-mad-enable`, `-cl-fast-relaxed-math` | no change |
  | One plane per work-group (32 items) | 390 ms, half of each wave idle |
  | Double-buffered transposes, one barrier per frame fewer | −1 to −2 ms for twice the local memory |
  | Reference spectrum in local memory instead of registers | 259 → 272 ms |
  | Loads for frame z + 1 issued before frame z's transforms | 270 ms against 242 ms for the same loads |
  | A planar frame layout, measured with wrong data and half the load bytes | ceiling 5–6 ms on the final kernel |
  | Output staged in local memory, one 8-wide read-modify-write per item | −1 ms |
  | The first parity pass writes instead of adding (it covers every value once) | +2 to +7 ms |
  | `#pragma unroll 1` on the frame loop | +14 to +28 ms |

- In the app, alternating the two APKs (two 30 s sessions each with four presses, kernels from
  the cache, skin 47–52 °C):

  | Build | Merge kernels | Merge step | Merge job total | Drops in 30 s |
  |---|---|---|---|---|
  | before | 337–352 ms | 355–396 ms | 736–922 ms | 11, 8 |
  | now | 270–284 ms | 290–312 ms | 678–753 ms | 12, 8 |

- Next: the alignment kernels (~280 ms in the app) are again the largest GPU step, a little ahead
  of the merge. Then hot pixels (3.10).

## 3.3: faster alignment kernels (2026-12-20, `lumen-cli mergecheck --no-cpu --plain`, harness `exp/merge-gpu.txt`)
- Before this step the alignment kernels took 239 ms on `111647_033` at full clock, 375 ms with
  the GPU capped at 540 MHz (charging, `max_pwrlevel` 5), and 262–320 ms in the app.
- Kept:
  - The candidate and search kernels read the grey levels as images (`read_imageui`, through
    the texture cache) instead of loading them from buffers. The sampler clamps coordinates to
    the frame as merge.cpp does, so the separate edge paths and the aligned vector loads with
    their shifts are gone.
  - Where a reference row is inside the frame, the level-0 search (L1) reads it as 4 RGBA texels
    of 4 pixels each. Each work item now covers one search row instead of all 5.
  - The search kernels have no `reqd_work_group_size` attribute.
  - Each grey level keeps its frames in one buffer, now with rows at a pitch of a multiple of
    256 pixels and frames at multiples of 512 bytes: about 1.6 MB more for 8 frames. Each frame
    of each level is an image over a sub-buffer, made once with the workspace, so nothing is
    copied. The candidate and search kernels run once per frame.
  - The device allows images from buffers with a row pitch and base address that are multiples of
    64 pixels, and sub-buffers at multiples of 128 bytes (`lumen-cli probe`).
- The steps, timed at 540 MHz on a prototype that copied each level into one image with the
  frames stacked (the copies took 15–20 ms, which the final layout avoids). Kernel times in ms,
  best of runs 2–6:

  | Change | Cand 0 | Search 0 | Cand 1 | Search 1 | Alignment kernels |
  |---|---|---|---|---|---|
  | before | 77 | 130 | 23 | 126 | 375 |
  | no attribute on the searches | 78 | 105 | 22 | 119 | 344 |
  | the searches read an image | 78 | 98 | 22 | 44 | 254–260 |
  | the candidates too | 35 | 98 | 6.5 | 43 | 194 |
  | RGBA reference rows and one search row per item at level 0 | 37 | 70 | 6.8 | 43.5 | 168 |

- The final build against main, alternately at full clock (`max_pwrlevel` 0, GPU 58–61 °C). Kernel
  times in ms, best of runs 2–6:

  | Build | Unpack + pyramid | Cand 0 | Search 0 | Cand 1 | Search 1 | Levels 2–3 | Alignment kernels |
  |---|---|---|---|---|---|---|---|
  | main | 35–40 | 50.5 | 82 | 14.5 | 79 | 10.4 | 238–240 |
  | now | 37–39 | 23.2 | 43.9 | 4.5 | 27.0 | 4.8 | 104.5 |

- Tried and dropped, at 540 MHz:

  | Change | Result |
  |---|---|
  | RGBA reference rows in the L2 search | level 1: 43 → 67 ms |
  | RGBA reference rows in the candidate kernels | level 0: 36 → 84 ms |
  | One search row per item at level 0 without the RGBA rows | 98 → 125 ms |
  | Each level's frames stacked in one image, as in the prototype | images are limited to 16384 rows: 8 frames of 1500 fit, larger sensors or more frames don't; and it needs the copies |

- The outputs were checked on all seven test bursts, also with 3 frames and a fixed reference,
  with the pool import (`--pool`, `--pool-gpu`) and with the 64-bit L2 kernels (forced in a test
  build):
  - all tile offsets identical to the CPU;
  - so the merged values are unchanged: at most 0.000427 DN from the CPU (0.000488 with 3
    frames).
- In the app, alternating the two APKs (two 30 s sessions each with four presses, kernels from
  the cache, skin 47–53 °C):

  | Build | Alignment kernels | Merge step | Merge job total | Drops in 30 s |
  |---|---|---|---|---|
  | main | 261–319 ms | 594–687 ms | 629–720 ms | 9, 9 |
  | now | 109–121 ms | 464–486 ms | 507–583 ms | 11, 8 |

- Next: the merge kernel (~280 ms in the app) is again the largest GPU step, but it was tuned in
  the last round. Hot pixels (3.10) are next.

## 3.10: hot pixels (2026-12-20, `lumen-cli hot`, `lumen-cli mergecheck --hot`, harness `exp/merge-gpu.txt`)
- The HAL publishes no defect map (dump:721-722) and the RAW frames are not corrected. A merge keeps
  every hot pixel of its reference frame and fainter copies of the others' where the alignment moves
  them, so merged DNGs showed coloured dots in dark areas.
- Measured on the seven test bursts, which are all on camera 0 at RAW10 4000x3000: six handheld from
  2026-12-18 and the still burst `080209_051`. A candidate is a pixel above all 8 of its same-colour
  neighbours (2 pixels away) by more than T in every frame of a burst. The table gives the candidates
  per burst and, before the slash, how many of them were candidates in at least 2 other bursts too:

  | T (DN) | 111538 | 111541 | 111545 | 111625 | 111630 | 111647 | 080209 (still) |
  |---|---|---|---|---|---|---|---|
  | 4 | 528/655 | 546/663 | 338/427 | 612/796 | 528/625 | 105/119 | 744/1225 |
  | 8 | 343/377 | 355/375 | 224/248 | 378/423 | 362/382 | 42/47 | 568/767 |
  | 12 | 250/255 | 267/276 | 157/166 | 257/271 | 274/279 | 26/27 | 426/498 |
  | 16 | 187/189 | 209/213 | 130/131 | 189/192 | 220/221 | 17/18 | 334/376 |
  | 32 | 98/98 | 104/104 | 52/52 | 97/97 | 119/119 | 7/7 | 184/208 |

  - The handheld bursts are ISO 2000 at 20–30 ms, except `111647`, the bright window at ISO 1309 and
    10 ms.
  - The defects are fixed to the sensor. 252 pixels were candidates above 8 DN in at least 4 of the
    6 handheld bursts: 62 R, 125 G and 65 B (the Bayer ratio), with 16 of them next to another. In
    the still burst two days later, 243 of them were still above their neighbours.
  - Their excess is 17–31 DN (median) and up to 505–529 DN at 20–30 ms. At 10 ms it is 5 DN, and 136
    of the 252 are not above their neighbours at all.
  - At T = 12, 95–98% of a handheld burst's candidates were candidates in at least 2 other bursts.
    At T = 8 this was 89–95%.
  - The still burst has 498 candidates. 211 of them are outside the handheld set and 50 of those were
    never above their neighbours in any handheld burst: a still camera keeps small bright points of
    the scene on one pixel, so a still burst can't tell scene from sensor.
- Rejected ways to tell a burst that moved from one that didn't:
  - A local motion test per candidate: does its neighbourhood change between frames by more than
    1.5 noise sigmas? The defects sit in flat dark areas, where nothing changes, so the test passed
    only 0–8 of the 26–230 known ones per burst, except in the burst of a moving hand.
  - The mean gyro rate, above 0.01 rad/s: handheld bursts give 0.032–0.096 rad/s and the phone lying
    still 0.002. Four bursts taken on a desk at 08:26 gave 0.012–0.019 rad/s, from the vibration of
    the harness taps, with only 2.6–3.5 px of image travel. One of them (`082618_500`) had 42
    candidates outside the handheld set, 11 of them never above their neighbours in a handheld burst.
- Kept:
  - A burst moved if the image travelled at least 4 px. The travel is the larger range of the gyro's
    integrated rotation about the device's x or y axis over the frames, times the focal length from
    `android.lens.intrinsicCalibration` (2838 px). Handheld bursts travel 9–35 px, the still burst
    0.2 px, the 08:26 desk bursts 2.6–3.5 px and the 11:44 desk bursts 6.9 and 43.5 px.
  - In such a burst of at least 4 frames, the candidates at T = (white − black) / 80, which is 12 DN
    for 10-bit data, are hot. If there are more than 16384, there are none: that is a scene.
  - Each hot pixel is replaced in every frame, before the alignment and the merge, with the median of
    its 8 same-colour neighbours: the mean of the middle two, rounded up. The neighbours are read
    before any pixel is replaced, so the order of the list doesn't matter, and pixels within 2 of the
    edge are left alone.
  - A list per camera and frame size, `files/calibration/hot-<camera>-<w>x<h>.txt` in the app's data,
    counts how many moving bursts found each pixel. Pixels found in 2 bursts are listed and replaced
    in every later merge, including still bursts and short exposures where they are too faint to
    find. The file holds at most 100000 pixels; past that, the unlisted ones found longest ago go.
- On the GPU, four kernels run after the unpack, in the alignment program:
  - `hot_find` covers 4 pixels per work item with `vload8` reads and appends what it finds after the
    listed pixels through an atomic counter. It takes 2.2 ms; at one pixel per work item it took
    7.8 ms.
  - `hot_value` computes the replacements with a sorting network. A private array had been placed
    in local memory.
  - `hot_put` writes them, and `hot_grey` recomputes the grey level of their 2x2 blocks for the
    pyramid.
  - The three fix kernels together take 0.7 ms, so the GPU path adds about 3 ms per shot. The CPU
    path takes 18–25 ms (`lumen-cli`, 8 threads).
  - The GPU finds the same pixels as the CPU and the merged output is unchanged at 0.000427 DN at
    most. Checked on all seven bursts, with and without a list, with `--pool` and with 3 frames
    (no finding, list only), and again after the travel gate.
- Isolated dots in the merged output, meaning pixels above all 8 same-colour neighbours by more than
  8 / 16 / 32 DN. The list is the 291 pixels learned from the six handheld bursts:

  | Burst | No correction | This burst's finding | List and finding |
  |---|---|---|---|
  | 111538 | 353 / 119 / 44 | 195 / 44 / 10 | 194 / 44 / 10 |
  | 111541 | 432 / 167 / 81 | 210 / 52 / 16 | 201 / 51 / 16 |
  | 111545 | 1233 / 393 / 147 | 1120 / 352 / 130 | 1110 / 352 / 130 |
  | 111625 | 467 / 153 / 64 | 230 / 29 / 2 | 219 / 29 / 2 |
  | 111630 | 269 / 86 / 36 | 71 / 17 / 6 | 70 / 17 / 6 |
  | 111647 (bright window) | 8516 / 4034 / 1291 | 8500 / 4026 / 1285 | 8493 / 4025 / 1285 |
  | 080209 (still) | 2120 / 666 / 266 | none sought | 1763 / 423 / 99 |

  - In the four other dim handheld bursts the dots above 16 DN fall 2.7–5.3x and those above 32 DN
    4–30x. `111545` and `111647` start with far more dots and keep most of them, presumably scene
    detail (not checked).
  - In 128x128 crops of the merge, a blue defect at (1175, 1216) that reads 673 against neighbours
    of at most 69 is gone, both still (from the list) and handheld (found).
  - T = 8 (a test build) found 36–56% more per burst and listed 405 pixels against 291. It removed few
    more dots (111625 above 16 DN: 29 → 27; 080209: 423 → 396), so T stays at 12.
- Learning with `lumen-cli hot` over all 13 bursts in time order:
  - The six handheld bursts listed 291 pixels.
  - The still burst and the 08:26 desk bursts were not searched.
  - The 11:44 desk bursts found 315 and 336 pixels and took the list to 350 of 471 seen.
- In the app (Merge mode, 4 presses, no list at the start):
  - The first press was still (0 listed). The others found 400, 406 and 435 pixels, more than the
    2026-12-18 bursts did (the reason wasn't checked).
  - The list held 323 pixels after 2 moving bursts and 383 after 3. 307 of the 350 that `lumen-cli`
    listed are among them.
  - The merge step took 480–505 ms and the job 556–616 ms, including 42–119 ms of DNG writing. The
    ring dropped 10 frames in 29 s.

## 3.10: noise (2026-12-20, `lumen-cli noise`, harness manual-exposure bursts, `exp/merge-gpu.txt`)
- The merge's Wiener weights and the DNG's NoiseProfile used the HAL's `android.sensor.noiseProfile`.
  Android's model is var = S·x + O with x the level as a fraction of the range; in raw units
  var = a·level + b with a = S·959 and b = O·959² on camera 0. The HAL's S and O are the same at every
  CFA position, with S ∝ ISO and O roughly ∝ ISO² (S 0.00303, O 2.78e-05 at ISO 2000).
- Over time on the still burst `080209_051` (ISO 2000, 30 ms), the variance at each pixel across the
  8 frames is a quarter of the HAL's model:
  - var = 0.69·level + 3.7 DN² at all four CFA positions, with fit residuals of 2–3% rms. The HAL's
    model is var = 2.91·level + 25.6.
  - The frames are independent: the residuals of neighbouring frames correlate at −0.143 (−1/7 is
    the value for 8 independent frames), and var(f_a − f_b)/2 is 6.40–6.42 DN² for every pair at
    2–8 DN. So there is no temporal filtering.
- Single-frame estimate (`noise_add_frame`, for handheld bursts):
  - On each colour plane, 2x2 Haar blocks of same-colour pixels give the level and the diagonal
    detail D, whose variance is the noise for white noise whatever the gradient.
  - Blocks whose horizontal or vertical detail exceeds 4σ of a first fit are dropped as texture, and
    D is cut at 4σ.
  - On `080209_051` it gives a slope 2% below to 2% above the variance over time, and an offset
    2–3% below.
  - A median of D² is quantised by the integer data, and a 3σ cut biased the slope 9% low.
- Over time, the light can change during a burst. At ISO 200 and 200 ms, the last frame's mean rose
  1.6 DN, at a mean only about 3.6 DN above black. The over-time fit therefore scales each frame to
  the burst's mean level first. That took the ISO 800 slopes from 0.301–0.329 to 0.289–0.296; the
  single-frame estimate gives 0.282–0.292.
- Calibration: two series of manual-exposure ring bursts (`preview.android.control.aeMode:byte = 0`,
  sensitivity, exposure and frame duration), with ISO × exposure held at 40000 ISO·ms (ISO 2000 at
  20 ms to ISO 50 at 800 ms).
  - The first series was handheld (single-frame estimates). The second was taken with the phone lying
    still (0.6–1.2 px of travel; the ISO 50 burst 7.5 px), giving variance over time.
  - Bursts over 100 ms lost their oldest capture results; the settings were fixed, so all their
    frames were used.
  - The table in `noise.cpp`: over time at ISO 400–2000, single-frame (green positions) at ISO
    50–200. Slope a (DN per DN) and offset b (DN²), with the HAL as a multiple:

  | ISO | a | b | HAL a | HAL b |
  |---|---|---|---|---|
  | 50 | 0.0188 | 0.25 | x4.6 | x2.4 |
  | 100 | 0.0386 | 0.39 | x4.1 | x1.7 |
  | 200 | 0.0756 | 0.36 | x4.0 | x2.3 |
  | 400 | 0.146 | 0.67 | x4.0 | x2.4 |
  | 800 | 0.294 | 1.1 | x4.0 | x4.1 |
  | 1600 | 0.538 | 2.49 | x4.3 | x6.6 |
  | 2000 | 0.690 | 3.6 | x4.2 | x7.1 |

  - The slope per ISO unit falls from about 3.8e-4 at ISO 50–200 to 3.4e-4 at ISO 1600–2000. The
    offset grows roughly with ISO². At low ISO it includes some dark current from the long exposures.
  - At ISO 1309 (`111647`, bright window, 10 ms) the single-frame slope is 0.469, 4% above the
    table's interpolation.
- Checked against the calibration, over time on the still series:
  - At ISO 400–2000 the slope is within 0–2% at all four positions, and the offset within 4%
    except ISO 800 (x0.88–1.15 by position). Fit residuals are 0.3–5.6% rms.
  - At ISO 100, green is within 6%, while red and blue read 1–22% lower, also over time. They have
    only 3–4 bins in this dim scene, but this may be real.
  - ISO 200 is x0.84–0.96, from the light change that the gain doesn't fully undo.
  - The single-frame slopes of red and blue at ISO 50–200 read 4–27% below green in both series.
    From ISO 400 up the positions mostly agree. In the darkest scenes, with only 3–6 bins, any
    position can be off by up to 15%.
- ISO 3200: the HAL accepts and reports it (S 0.00483, O 7.07e-05) with a post-RAW boost of 100. But
  the RAW has the slope of ISO 2000 (0.70–0.79 single-frame) and no missing codes, so it is the ISO
  2000 RAW (`maxAnalogSensitivity` 2000, `sensitivityRange` 50–2000). The extra gain comes after
  the RAW. Lumen's AE has to stop the ring at ISO 2000, and `noise_calibrated` clamps to
  `maxAnalogSensitivity`.
- The merge: c in A = |D|² / (|D|² + c·2·Σwin²·var) stays at 8, the HDR+ paper's value. With the
  HAL's model that c acted like about 36. Compared on four bursts (CPU merge, all 8 frames):
  - The noise left is measured as the variance cut: mean D² of the reference over that of the merge,
    on blocks that are flat in the reference.
  - The outliers are the 16x16 blocks of each Bayer plane where merge − reference, averaged over the
    block's 64 same-colour pixels, is beyond 3 or 5 of the reference's σ for that mean. The other
    bursts have no moving subject: `111538` and `111545` are handheld, and `080209` is still. Of
    187000 blocks, Gaussian noise at the spread each setting leaves (0.96σ before, 0.78σ at c 8)
    would put about 350 and 20 beyond 3σ.
  - The variance cuts are for levels below 128 DN. Still: `080209`; handheld: `111538` and `111630`.

  | Setting | Variance cut, still / handheld | Mean Wiener weight | Outliers 3σ / 5σ, moving hand `111630` | Other bursts |
  |---|---|---|---|---|
  | HAL model, c 8 (before) | 9.0–10.1 / 10.1–11.6 | 0.02–0.03 | 2612 / 27 | 366–482 / 0–4 |
  | calibrated, c 36 | 9.0–9.9 / 9.9–11.6 | 0.03 | 2021 / 22 | 312–448 / 0–4 |
  | calibrated, c 16 | 8.1–8.7 / 8.8–9.9 | 0.06 | 255 / 1 | 117–149 / 0 |
  | calibrated, c 8 (now) | 6.7–7.0 / 7.1–7.7 | 0.10–0.11 | 16 / 0 | 19–26 / 0 |
  | calibrated, c 4 | | | 1 / 0 | 0–1 / 0 |

  - A plain average of 8 frames cuts the variance 8x. The cut above 8 with the HAL's model comes
    from fading moving detail and from the random tile offsets in flat areas, which mix neighbouring
    pixels.
  - c 8 cuts the variance about 7x (2.6–2.8x in σ against √8 = 2.83). A pairwise Wiener merge always
    rejects some pure noise: the mean weight for an exponential |D|² at c 8 is about 0.1.
  - In 400x400 crops of `111630`, the merge with the HAL's model fades the lower half of a thin cable
    that moved during the burst. c 16 keeps more of it, and c 8 keeps it closest to the reference,
    with slightly more grain.
  - The merged noise is about the single-frame noise / 7 at c 8. The DNG's NoiseProfile divides by
    the frame count, 8.
- In code:
  - `noise.h`/`noise.cpp`: both estimators, the line fit and `noise_calibrated()`. The table is keyed
    by device model, camera id and frame size, interpolated in ISO and clamped to
    `maxAnalogSensitivity`.
  - `merge_inputs` uses the calibration where it has one, or the newest frame's profile otherwise (or
    with `MergeParams::hal_noise`).
  - The DNG's NoiseProfile carries the merge's model. The merged DNG of `080209_051` now gives
    a = 0.690 and b = 3.60 per frame (HAL 2.909 and 25.55).
  - `lumen-cli noise [--temporal] [--max f] [--bins]`; `--hal-noise` on `merge`, `dng` and
    `mergecheck`.
  - The GPU merge still matches the CPU merge (same offsets, values within 0.5 DN) on three bursts,
    including ISO 800.
- In the app (Merge mode, 4 presses): every report says "noise model calibrated". The merge step took
  498–529 ms, as before, and the totals were 618–639 ms. The first press's DNG write took 397 ms.
- Not done in 3.10 yet:
  - the black level against temperature and the fixed-pattern noise (both need dark frames, with the
    lens covered);
  - cameras 2 and 3;
  - per-position slopes at low ISO;
  - the noise of the 108MP mode.

## 3.4: Lumen's AE for the RAW ring (2026-12-20, `lumen-cli ae`, harness `exp/merge-gpu.txt`, `mshot.sh`)
- Until now the HAL's AE exposed Merge mode's ring, for its own preview and JPEG. With a wall lamp in
  view it ran 10 ms at ISO 816 with no boost, and 0.49% of the RAW clipped. Decision 2 says Lumen
  meters the RAW itself, protects highlights and stops analog ISO at 2000.
- The post-RAW boost works with the HAL's AE off. With `CONTROL_POST_RAW_SENSITIVITY_BOOST` set by the
  app at ISO 1000 and 20 ms, boost 100 against 400 gave a JPEG centre mean of 2.6 against 18.1 and a
  DNG BaselineExposure of 0 against 2 EV, and the preview brightened too. The RAW stays as exposed,
  and the boost brightens what the user sees.
- The meter (`native/src/ae.h`) uses 4x2-pixel blocks every 16 pixels, 46,750 for 12MP, read straight
  from packed RAW10:
  - the key is the centre-weighted log-mean of green (Gaussian, σ 0.2 of the frame; 0.06 around a
    tapped point), floored at half a DN;
  - p99 and p99.9 of each block's brightest channel, and the fraction of blocks at 97% of white or
    above.
  - It takes 0.7–0.9 ms on a big core and 2.5–6 ms on a little core in `lumen-cli`. A log table
    replaced `log()`, which alone made it 9.4 ms on a little core.
- The target is fitted to the HAL. Each frame gives the scene brightness as key per ISO·second,
  however it was exposed. Over the HAL's own bursts:
  - For scenes of 2.5e-4 and up, the HAL's output key (key × boost) is 0.042–0.081, geometric mean
    0.062 over 9 bursts. It falls in darker scenes: 0.044 at 1.0e-4.
  - The centre-weighted log-mean tracks the HAL as well as a centre-weighted linear or gamma mean
    (0.31–0.32 EV sd), and better than unweighted means (0.46–0.64) or the median (0.74).
  - So the target is key 0.062, falling 0.5 EV per EV of scene below 2.5e-4 (floor 0.02), plus
    exposure compensation.
- Highlights: the RAW exposure is the output exposure, unless that would put p99.9 of the brightest
  channel above 0.85 of white. A frame whose p99.9 reaches 0.97 halves it at once. The RAW is never
  more than 8x under the output, and the boost stops at 8x.
- Program: the exposure time rises to 10 ms at ISO 50, then ISO rises to 800, then time to 30 ms in
  whole flicker half-periods (the HAL's `sceneFlicker` said 50 Hz here), then ISO to 2000. The boost
  supplies the rest.
  - The HAL's program is shorter: 10 ms up to ISO 1309, then 20 ms and 30 ms only at ISO 2000.
  - The knee at ISO 800 is a guess between blur and noise. The merge cuts the noise about 7x in
    variance (3.10 noise), but this phone has no OIS.
- Smoothing: each update closes 0.3 of the error in EV. A change starts when the target moves 0.2 EV
  and stops within 0.04 EV. A clipping frame cuts the RAW exposure at once.
  - Simulated with a 3-frame pipeline delay and 3% key noise: no changes at rest.
  - A clipping window halves the RAW exposure once per delay down to the 8x limit, then climbs back
    to p99.9 0.83.
  - Dark-to-bright and back settle in about 12 updates.
- Against the HAL on recorded bursts (`lumen-cli ae`, one decision per frame without smoothing), on
  the 15 HAL-exposed bursts:
  - the output exposure is −0.4 to +0.6 EV from the HAL's;
  - the RAW exposure is the same, except where highlights clip, where it is 1 EV lower per halving,
    and in `111545_059`, where the HAL ran 20 ms at ISO 2008 ×2.13 and Lumen's program gives 30 ms
    (+0.6 EV). The meter takes 0.6–0.8 ms per frame on these runs.

  | burst | HAL | Lumen | p99.9 | out / RAW EV |
  |---|---|---|---|---|
  | `082618_500` dark corner | 30 ms ISO 2003 ×6.99 | 30 ms ISO 2000 ×6.40 | 0.036 | −0.1 / 0 |
  | `111630_079` dim room | 30 ms ISO 2001 ×4.01 | 30 ms ISO 2000 ×3.06 | 0.130 | −0.4 / 0 |
  | `111647_033` window | 10 ms ISO 1309 ×1.00 | 10 ms ISO 655 ×1.85 | 1.000 | −0.1 / −1.0 |
  | `080209_051` window | 30 ms ISO 2006 ×2.42 | 30 ms ISO 1000 ×7.15 | 1.000 | +0.6 / −1.0 |
  | `134627_119` wall lamp | 10 ms ISO 816 ×1.00 | 10 ms ISO 408 ×2.72 | 1.000 | +0.4 / −1.0 |

- In the app (`ring.ae = on`, now in Merge mode's recipe), the ring copies the rows the meter reads
  out of every third frame: 2 rows in 16, 1.9 MB, 0.6–1.5 ms on average. A separate AE thread meters
  the copy (3–8 ms on average) and pairs it with the frame's capture result by timestamp, since
  either may arrive first. When the decision changes, the camera thread sets the preview to AE off
  with Lumen's exposure, ISO, a 33.3 ms frame and the boost. The still copies them, so the shutter
  waits for focus only.
  - The HAL's AE runs for the first 8 frames: the first frames of a session can be black whatever
    their result says.
  - A tap meters around the tapped point. A long press locks Lumen's AE after 8 frames on the new
    point. Exposure compensation scales the target. The status line shows the boost (e.g.
    "ISO 108 ×7.9").
- Bugs found on the way:
  - The preview template carries a whole-frame AE region with weight 0, which first read as a tap.
    Spot metering made the key 2.3x the frame-wide one and the preview 1 EV too dark. Only a weighted
    region under half the frame counts now.
  - Metering on the ring thread made the camera skip frames. Under load from other apps it took
    10–90 ms, the ring returned its buffers late (13 ImageReader buffers, 8 held), and one 30 s
    session fell to 15 fps with 123 frames dropped.
    - Changing the request about 10 times a second dropped nothing at rest, so the request churn
      was not the cause.
    - With the copy and the AE thread, idle sessions drop 0–7 frames, all in the first 5 s,
      against 0–4 for the HAL's AE.
  - A still left to the HAL's AE while the preview had AE off came out at 60 ms ×1.6, darker than
    the preview. The ring then ran at 15 fps (44 and 22 frames dropped in two 5 s windows), so the
    still keeps Lumen's values.
  - `ring.snapshot = 0` was documented as "never", but the E23 write test ran at every camera open
    in Merge mode, once the burst pool existed. It copied 8 frames and wrote 240 MB with fsync to
    the cache and app storage (1.8 s and 3.2 s). The ring now checks for 0.
- Results with three presses each, back to back in the wall-lamp scene:

  | | HAL's AE | Lumen's AE |
  |---|---|---|
  | ring frames | 10 ms ISO 816 ×1.00 | 10 ms ISO 159 ×6.95 |
  | RAW blocks clipped, p99.9 | 0.49%, 1.000 | 0.08%, 0.81 |
  | frames dropped (20 s, 3 presses) | 26 | 9 |
  | still result after press | 553–621 ms | 489–597 ms |
  | merged DNG BaselineExposure | 0 EV | +2.98 EV |

  - Rendered 2.4 EV down, the HAL frame's lamp and backlit panels are clipped flat and turn
    magenta. Lumen's keep their colour and the lamp's shape.
  - At normal brightness the two look alike, with Lumen's single frame noisier (2.4 EV less light,
    which the merge averages down).
- The JPEG (the HAL's single frame) is darker with Lumen's AE:
  - In the lamp scene it has mean 88 against 103–115, with 0.72% of pixels clipped against 0.3–0.5%,
    at a higher output exposure (8.5 against 4.2–6.4 ISO·s). The HAL's ISP seems to apply its
    AE-driven local tone mapping (ADRC) only when its own AE runs. With AE off, the boost is a plain
    gain: mid-tones come out darker and the JPEG clips what the RAW kept. The preview looks the same
    way next to Photo mode.
  - In the dark corner it has mean 39–43 against 70–80. The ring's boost matches the HAL's preview
    (6–8 against 6.99), but the HAL's still runs 80 ms at ISO 2000 ×6–8 there, about 1.4 EV more
    than its preview. Lumen's still keeps the preview's exposure, so the JPEG matches the preview and
    the merged DNG.
  - In both scenes, the merged DNG is as bright as or brighter than with the HAL's AE.
- Not done yet:
  - exposure time from the gyro (longer when still, shorter when moving);
  - longer frames after the press;
  - a JPEG rendered by Lumen from the merged DNG, which would remove the HAL's tone mapping from the
    picture;
  - 60 Hz flicker (only 50 Hz was seen) and cameras other than 0;
  - a live check of exposure compensation (the UI path is the same as the HAL's).

## 4.2–4.4 v0: Lumen's photo for Merge mode (2026-12-20, `lumen-cli photo`, harness `exp/merge-gpu.txt`)
- With Lumen's AE the HAL's JPEG comes out darker (3.4), so Merge mode's picture is now rendered by
  Lumen from the merged RAW (`ring.photo = on`, in Merge mode's recipe). The HAL's JPEG of each
  press waits as the fallback and is saved only if the merge or the photo fails. With
  `ring.halJpeg = on` (both harness recipes) it is also kept as `LUMEN_<time>_HAL.jpg`. The merged
  DNG is unchanged.
- The HAL's rendering, from a scratch tool that compares each 16x16 block's linear luminance (RAW
  with white balance, lens shading and matrix) with the JPEG's mean over the four AE pairs of 3.4:
  - In the wall-lamp scene a block at luminance 0.056 comes out at 107 with the HAL's AE and at 58
    with AE off. This is the AE-driven lift 3.4 suspected.
  - The dark corner has no lift. There the HAL's still is about twice the preview's exposure (the
    80 ms still).
  - The JPEG's curve has a log-log slope of about 1.8 below the key and 1.2 above it.
  - At the renderer's key (the centre-weighted log-mean the AE uses), the HAL's own-AE JPEGs sit at
    about 78 in dark scenes, 115–122 in dim ones and 133 in bright ones.
- The renderer (`native/src/photo.cpp`, CPU, all cores) takes the merged Bayer and the reference
  frame's metadata:
  1. The mosaic gets lens shading, white balance and the boost. A value above 1.6x its brightest
     same-colour neighbour plus 8 DN takes that neighbour's value, which removes the coloured
     dots the merge leaves.
  2. At half resolution, one value per 2x2 quad:
     - Highlights: where the brightest raw channel goes from 0.8 to 1.0 of white, the quad fades to
       grey at that channel (smoothstep), since its colour is unknown there.
     - The key: a log2 luminance and its centre-weighted log-mean (σ 0.2, as in the AE). The scene
       brightness is key / boost / (time × ISO).
     - The SNR at the key, from the noise model (3.10) and the frames merged (×0.88).
  3. Colour: R − G, B − G and the highlight lift are blurred (σ = 24 / SNR, 1–8 half-resolution
     pixels; three box blurs). Each is divided by green plus three times the merged dark noise,
     blurred with the same kernel. The full-resolution pass scales the ratio back by its own green.
  4. Tone: a bilateral grid on log2 luminance (64-pixel cells, 0.5 EV bins).
     - The gain takes the key to a display level set by the scene's brightness: 78 at 1e-4, 115 at
       2.5e-4 and 130 at 5e-3 and above, log-linear in between.
     - The gain is held between −1 and +2 EV, plus exposure compensation.
     - Above 0.25 the base rolls off as x / (1 + a·x) in log terms, so that its p99.5 lands at 0.9.
  5. Full resolution, in 32-row bands:
     - Malvar-He-Cutler green, clamped to its four green neighbours; the colour from step 3;
     - the forward matrix; the base and detail ratio from the grid;
     - saturation falling by up to 0.6 as the linear luminance goes from 0.3 to 1.2;
     - the display curve: pivot 0.14, slopes 1.8 and 1.2, a shoulder from 0.35, then sRGB, as a
       4096-entry table;
     - luma sharpening 0.6 × clamp((SNR − 3) / 12) with 1.5/255 coring.
  6. JPEG: libjpeg-turbo, linked statically with its symbols hidden in `liblumen.so`, quality 95,
     the EXIF orientation only. The app adds the shot's EXIF when it publishes the file.
- Bugs found on the way:
  - The first look was hazy: shadows lifted and highlights compressed from the key up. The roll-off
    now starts at 0.25, and the toe went to slope 1.8 (the deepest shadows were 29 against the
    HAL's 17).
  - Levels fitted to tonefit's plain log-mean came out too dark with the renderer's
    centre-weighted key. They were refitted on that key, and the gain cap went to +2 EV.
  - Clipping highlights at the lowest channel's saturation turned unsaturated red in yellow lights
    into dark outlines. The per-quad fade to grey replaced it.
  - Colour blurred as plain differences painted the bright outline of a TV button with a saturated
    cyan halo, with red at 0 next to it. A bright line's difference is large against its dark
    neighbours' green. As ratios (step 3) the halo is gone, and flat noisy areas render the same:
    mean Y 71.3 against 71.4 in the dark corner.
  - Next to clipped lights the Malvar-He-Cutler term overshot below zero and left black dots along
    the edges: 267 isolated dark pixels in the TV scene, 0 with the clamp. Text and fine
    detail look the same.
- Against the HAL's JPEG of the same press, as mean Y over the frame, with "clipped" the pixels at
  250 and above:

  | burst | ring exposed by | Lumen's photo | HAL's JPEG | r/g, b/g (Lumen / HAL) |
  |---|---|---|---|---|
  | `132046_486` dark corner | HAL | 70, 0.04% clipped | 77, 0.03% | 0.91, 0.92 / 0.91, 0.90 |
  | `132210_460` dark corner | Lumen | 71, 0.05% | 26, 0.02% | 0.89, 0.88 / 0.91, 0.88 |
  | `134627_119` wall lamp | HAL | 107, 0.00% | 109, 0.89% | 0.99, 0.87 / 1.02, 0.91 |
  | `134549_634` wall lamp | Lumen | 109, 0.06% | 73, 0.84% | 1.08, 0.88 / 1.07, 0.86 |

  - Lumen's photo comes out at the same brightness whichever AE exposed the ring. With the HAL's
    AE it is within 7 levels of the HAL's JPEG, and the colour is within 0.04.
  - The lamp keeps its shape, and the light panels keep their pattern where the HAL clips them.
  - In the app, in a living room with a TV and wall lamps (scene 8.5e-3), Lumen's AE gave a photo
    of 128–131 against the HAL's 83–90. With the HAL's AE, the photo was 113 and the HAL's own
    JPEG 127.
- Where the HAL still looks better:
  - Mid-tone contrast near lights. A black lamp fixture, lit by its lamp's glare, is only 0.8 EV
    below the wall in the RAW. The HAL renders it 45 and Lumen 130. A wider range in the grid
    (σ 0.5 to 1.5 EV) changed only the glow.
  - Whites in warm light are more neutral in the HAL's JPEG.
- In the app the photo runs in the merge job after the merge, before the DNG:
  - photo 1.16–1.94 s (statistics 282–446 ms, grid 40–119 ms, render 829–1361 ms), then the JPEG
    99–197 ms;
  - the whole job, from the press to the saved photo and DNG, takes 1.8–2.7 s;
  - `lumen-cli` renders the same bursts in 0.61–0.75 s (JPEG 75–89 ms). In the app the camera runs
    alongside, and the CPUs were at 72–76 °C.
  - The photo is published with the press's token, so the thumbnail and the last-photo link follow
    it. Its orientation is the EXIF tag; the pixels are not rotated.
- The fallback, from three presses in the ring's first 1.2 s:
  - one press found the pool not ready;
  - one merge had a frame without a capture result;
  - one press found the previous burst still running.

  Each press saved its HAL JPEG, one picture per press. The still and the merge report on
  different threads, so whichever finishes second settles the press, and only once: two threads
  that both saw it complete could otherwise have saved the fallback twice.
- Not done yet:
  - the render on the GPU;
  - lateral chromatic aberration (thin orange and blue edges at hard contrast);
  - luma noise reduction (only the colour is filtered; the merge does the rest);
  - AWB and colour (4.4): the HAL's white balance and the forward matrix are used as given;
  - local contrast in the mid-tones;
  - Ultra HDR (4.7) and Display P3.
