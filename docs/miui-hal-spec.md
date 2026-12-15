# Lumen milestone 2: how to drive Xiaomi HAL features on vili (camera 0)

## 0. Read this first

### 0.1 Citation shorthand

- `s1:` `s2:` `s3:` = `$W/src{1,2,3}/sources/`. Here `$W` is `/storage/emulated/0/Dev/camera-app/reference/miui-camera/work-5.1`.
- `dump:` = `$W/device_camera_dump.txt`; `hal:` = `$W/tags_hal.txt` (line number).
- `BaseImpl` / `QcomImpl` = `s2:com/android/camera2/compat/MiCameraCompat{Base,Qcom}Impl.java`.
- `C0118` = `s3:defpackage/C0118.java` (`com.mi.device.Common`).
- `dev:` = a check a verifier ran on the phone (getprop, ls, sepolicy files). It cannot be re-checked from `$W`.
- "binary claim" = taken from disassembly of a vendor `.so`. A non-root shell gets Permission denied on these files, so the verifier could not re-check them. Treat every binary claim as a hypothesis.

### 0.2 What the evidence is, and what it is not

**Nothing here was observed on the phone.** Every value is what MIUI Camera 5.1.001250.0's code *would* send, resolved against vili's static metadata.

- **The APK refuses to run on vili.** I checked this myself.
  - Device-profile lookup fails: `hashCode("com.mi.device.Vili")` is not in `s3:d/j/f/a/c/b.java:10-42`.
  - The app falls back to `C0118` and sets `e.b.a=true` (`s3:e/b.java:24-37`). `E2()` returns that flag (`s3:d/i/a/b.java:485-487`).
  - The camera activity then skips setup (`s1:com/android/camera/Camera.java:1634-1636`) and posts message 11 (`Camera.java:3112-3114`). That message shows an exit dialog: "on APK version error, finish activity" (`s1:com/android/camera/ActivityBase.java:292-297`).
  - So the MIUI app cannot be used as a live reference on this ROM. Stock MIUI on vili had its own profile, so it may differ, mainly in which shot path runs.
- **Device-flag branches take Common defaults.**
  - Parallel/AlgoUp is off: `s1:d/c/a/m6/s7.java:2701-2706`, `s1:d/c/a/n3.java:2529-2531`, `C0118:1908-1910`.
  - MIVI2 is off: `s3:d/i/a/b.java:2611-2620`, and dev: `persist.vendor.camera.mivi.version` is unset.
  - Branches driven by HAL capabilities (night `h0`, QCFA) still use vili's real metadata.
- **Preference defaults**, resolved by me from the APK resource table with `aapt2 dump resources` (read-only):
  - `pref_camera_dual_sat_enable_default=true` (0x7f050016 = `s1:d/c/a/u4.java:1383`). So the photo operating mode is 0x8001 (`s1:d/c/a/n3.java:4499-4502`).
  - `pref_camera_mfnr_sat_enable_default=true` (`u4.java:1399`). MFNR preference defaults to on (`n3.java:3982-3985`).
  - `pref_camera_asd_night_default=true` (`u4.java:1378`). The photo-mode preview sends `mivi.supernight.mode=0` (`n3.java:1438-1443`).
- **AOSP cameraserver behaviour** cited below comes from AOSP knowledge: size rounding, JPEG buffer clamp, session-key filtering, vendor operating-mode pass-through. The ROM's `/system/bin/cameraserver` is unreadable (dev: Permission denied), so a Lineage patch could change any of it. The experiment plan tests each point.

### 0.3 Key typing rules (apply everywhere)

- **The HAL type in `tags_hal.txt` decides the Java type.**
  - byte → `Byte`; int32 → `Integer`; int64 → `Long`; float → `Float`.
  - Arrays → `byte[]` / `int[]` / `long[]`.
  - A `Boolean` key also marshals onto a byte tag. This spec uses `Byte` throughout.
- **Never put an `Integer` key on a byte tag.** AOSP has no Integer↔byte marshaler, so `set()` throws.
  - MIUI does this, so do not copy its key types.
  - On this ROM, MIUI's `h4.L0` → `applyMiviSuperNightMode(Integer)` would throw. Under the Common profile `hp.o` rethrows (`s2:d/c/b/v5/hp.java:20,83-102`; `C0118:1283-1285`). That aborts `A2` (`s2:d/c/b/m4.java:958`), and the preview session start fails (`m4.java:2589-2590`).
- **Constructing keys.** `new CaptureRequest.Key<>(name, Class)`, `CaptureResult.Key` and `CameraCharacteristics.Key` are public from API 29.
  - `set()` on a tag the HAL does not define throws. Wrap every vendor `set()` in try/catch and log failures.
  - MIUI gates keys on "the tag is defined in the vendor tag descriptor", not on availableRequestKeys (`s2:d/c/b/a4.java:172-195,1451-1454`).
- **Results.** Read blob results as `byte[]`. For scalar byte results, read `byte[]` and take `[0]` in case the HAL publishes count > 1.
- **The HAL's TEMPLATE_STILL_CAPTURE defaults for vendor tags are unknown.** Always set every algorithm flag explicitly.

#### MIUI key types that do not match the HAL

All of these need Lumen's type. Without it, MIUI's own sets and gets fail on AOSP.

| Tag | MIUI Java | HAL (line) | Lumen | MIUI behaviour on AOSP |
|---|---|---|---|---|
| xiaomi.mivi.supernight.mode | Integer (BaseImpl:553-555, hp.o) | byte (hal:899) | Byte | rethrows (fatal for preview and still) |
| xiaomi.hdr.hdrMode (request and result) | Integer (BaseImpl:399-402, hp.p; s1:d/c/a/m6/p8/b/m0.java:23-28) | byte (hal:874) | Byte | silently dropped; result reads null, so MIUI auto-HDR can never trigger |
| xiaomi.flash.mode | Integer (BaseImpl:345-348) | byte (hal:859) | Byte | silent drop |
| xiaomi.imageQuality.forceDisableLLS | Integer (QcomImpl:72-75, hp.o) | byte (hal:884) | Byte | rethrows |
| xiaomi.imageQuality.available (characteristic) | Integer (a4.java:4067-4073, hp.a) | byte (hal:883) | Byte | rethrows |
| com.xiaomi.params.captureRatio | Integer (BaseImpl:360-363, hp.q) | byte (hal:336) | Byte | logged as VTNF, dropped |
| xiaomi.ai.asd.isHDRHighThermal (result) | Integer (m0.java:23-28) | byte (hal:727) | Byte | null |
| xiaomi.Ellc.mode (result) | Integer (s2:d/c/b/v5/ip/o.java:65) | byte (hal:710) | Byte | null, so MIUI defaults to 1 |
| xiaomi.ai.misd.superNightCaptureMode (result) | Integer (s2:d/c/b/i4.java:251) | byte (hal:758) | Byte | null |
| xiaomi.mivi.algo.disable (result) | Integer (i4.java:242) | byte (hal:893) | Byte | null |
| xiaomi.ai.misd.motionCaptureType (request and result) | Integer (b5.java:542, i4.java:27) | byte (hal:754) | Byte | drop |
| xiaomi.FakeSat.enabled / capturefusion.fusionType / snapshot.front.ScreenLighting.level / videofilter.filterApplied | Integer | byte (hal:711, 831, 956, 997) | Byte | drop |
| com.xiaomi.camera.supportedfeatures.supportedAlgoEngineHdr | Integer | byte (hal:274) | Byte | drop |
| com.xiaomi.fakesat.FakeSatYuvSizeV2 | byte[] | int32 (hal:297) | int[] | drop |
| org.codeaurora.qcamera3.exposure_metering.available_modes | Integer (a4.java:3977-3984) | int32[3] (hal:373; dump:755-756) | int[] | reads element 0 only |

---

## 1. Summary table

Confidence uses two axes. **Code** = how certain we are of what MIUI sends. **Engages** = how likely the feature actually works for Lumen on this ROM.

| Feature | Where the processing runs | What Lumen sends (camera "0") | Code | Engages |
|---|---|---|---|---|
| Session baseline | HAL usecase selection | SessionConfiguration(op mode), sessionParams: `xiaomi.app.module` (Integer), `xiaomi.pro.video.movie.enabled` (Byte 0), `xiaomi.ai.misd.motionCaptureEnabled` (Byte 0); same keys repeated on every request | high | medium (vendor op-mode acceptance untested) |
| 108MP remosaic | HAL (CamX QCFA; dev: `/vendor/lib64/libremosaiclib.so`, `libremosaic_wrapper.so`, `com.qti.feature2.qcfa.so` exist) | op 0x80F3, module 175, preview PRIVATE 1440x1080, still YUV 12000x9000 through a **non-flexible** ImageReader; MIUI's 0x80F3 path sends no remosaic key; variant adds `xiaomi.remosaic.enabled`=1 | high | **low until E1 passes** (AOSP size rounding, see 2.5) |
| MFNR / normal photo | HAL, driven by a request tag | op 0x8001, module 163; still `xiaomi.mfnr.enabled`=1 (preview 0) | high | medium |
| HDR | HAL for MIUI's single-request path (in-HAL merge is a hypothesis) | preview `hdrChecker.enabled`/`status`/`hdrMode`; still `xiaomi.hdr.enabled`=1, MFNR 0, SR 0 | high | medium-low |
| Super resolution | Unclear. MIUI's non-parallel path only sets the flag; binary claim: the Xiaomi SR plugin runs only in the app-driven MIVI engine | still `xiaomi.superResolution.enabled`=1 at zoom > 1.0, MFNR 0 | high | low |
| Night | HAL multi-frame from one request. Stock MIUI adds an app-side MIVI pass; per the vendor graph JSON it is cosmetic | op 0x800A, module 173; still `supernight.enabled`=1, `mivi.supernight.mode`=0, `multiframe.inputNum`=1, HDR 0, SR 0, YUV output, no preview target | high | medium |
| Extended ISO (to 6400) | HAL (QTI AEC) | `iso_exp_priority` vendor tags: select_priority=0, use_iso_exp_priority=8, use_iso_value=ISO | high | medium (mode 8 not in iso_available_modes) |
| Long exposure (to 30 s / 51.7 s) | HAL | CONTROL_MODE=OFF + SENSOR_EXPOSURE_TIME (AE_MODE stays ON on Qcom), op 0x8003, module 167 | high | medium |
| RAW | HAL, standard | RAW_SENSOR 4000x3000 + DngCreator; no 108MP RAW exists | high | high |
| Xiaomi third-party SDK (session `operation` / `clientName`) | binary claim: camera.xiaomi.so + MIVI graph | see 3.8; MIUI never sends these | n/a | hypothesis |

---

## 2. Session setup

### 2.1 Camera id

Use camera **"0"**: the main HM2, role 0 (dump:3385-3386).

- MIUI opens camera 0 for 108MP (`s1:d/c/a/m6/q8/b/r.java:576,1026-1040` → `v()`), Night (`r.java:954-956`), and photo unless SAT conditions hold (`r.java:351-356,81-91` → `N(0)` → `v()`).
- Cameras 2-7 are hidden from apps not on `vendor.camera.aux.packagelist` (dev: list = snapchat, Aperture, MTSL83). Adding Lumen to it needs a root setprop.
- Cameras 6/7 are Xiaomi's VT reprocess cameras (role 100/101; dump:22072-22073, 24746-24747).

### 2.2 API (MIUI pattern)

1. Outputs first.
2. `builder = createCaptureRequest(TEMPLATE_PREVIEW)`. MIUI uses TEMPLATE_RECORD for video.
3. Apply the preview keys (2.6) and the session keys (2.4) to that builder.
4. `new SessionConfiguration(opMode, outputs, executor, cb)`, then `setSessionParameters(builder.build())`, then `device.createCaptureSession(config)`.
5. Use the same builder as the repeating request.

Sources: `s1:d/c/a/k6/a/b/a.java:95-104`; `s2:d/c/b/m4.java:2557-2592` (startPreviewSession); `m4.java:4457-4459` (template 1); `m4.java:4753-4755` (template 3); `m4.java:2801-2807` (setRepeatingRequest of the same builder).

- `createCustomCaptureSession` is dead code (`s3:d/l/i/b/d.java:16-18`, no callers).
- AOSP accepts operating modes ≥ 0x8000 and passes them to the HAL. If the HAL rejects one, `onConfigureFailed` fires; fall back to 0.
- Confirm the accepted mode with `dumpsys media.camera` (section 5, E0).

### 2.3 Operating modes (non-parallel path, rear camera)

| Use | Mode | Source |
|---|---|---|
| Photo (module 163) | 0x8001 (32769, MIUI_BACK). MIUI uses 0 for IMAGE_CAPTURE intents when 3rdLightWeightSupported=1 (dump:2921-2922), or when the SAT pref is off | s1:d/c/a/d6/b/b.java:60-85; d6/b/i/b0.java:9-27 |
| Pro (167) | 0x8003 (32771, MANUAL); 0x80F5 (33013) for Pro+108MP | s1:d/c/a/d6/b/x/a/k.java:9-37 |
| Night (173) | 0x800A (32778, SUPER_NIGHT) | s1:d/c/a/d6/b/t/a/c.java:9-30 |
| 108MP Ultra Pixel (175) | 0x80F3 (33011, NORMAL_ULTRA_PIXEL_PHOTOGRAPHY) | s1:d/c/a/d6/b/v/i.java:10-33 |
| Portrait (171) | 0x8002 | d6/b/w/n.java:8-45 |
| Front (any photo) | 0x8005 (32773) | b.java, k.java, c.java, i.java |
| ALGO_UP (parallel) | 0x9000-0x900C (e.g. 0x9004 108MP, 0x9008 manual) | a4.java:52-127; CameraOperationMode.java:9-29 |

Do not use the 0x9000-series in production. In MIUI those sessions feed an app-side MIVI engine that does not exist on this ROM (section 4).

### 2.4 Session parameters

MIUI's `applyConfigurationParam` is `m4.B2` (`m4.java:1059-1185`). The keys that take effect on camera 0 are below. Camera 0's availableSessionKeys are at dump:294-300. AOSP forwards only those keys to configure_streams.

| Key | HAL | Java | Value | Source |
|---|---|---|---|---|
| xiaomi.app.module | int32 hal:765 | Integer | 163 photo / 167 pro / 173 night / 175 108MP / 171 portrait | m4.java:1063-1068; BaseImpl:94-97; ids s2:d/c/a/e7/f.java:118-150 |
| xiaomi.pro.video.movie.enabled | byte hal:908 | Byte | 0 | m4.java:1126-1135 |
| xiaomi.ai.misd.motionCaptureEnabled | byte hal:753 | Byte | 0 (1 = AI-shutter pref on; gated on MotionCaptureSupported=1, dump:2655-2656) | m4.java:1062, 5007-5012; s2:d/c/b/v5/ep.java:1901-1903 |
| android.control.aeTargetFpsRange | std | Range<Integer> | MIUI sets it on preview (h4.q0); value unresolved. Matters for long exposure (3.6) | s2:d/c/b/h4.java:1116-1126 |

MIUI never sends these:

- `com.xiaomi.sessionparams.{operation,clientName,cameraxConnection,thirdPartyYUVSnapshot}` (hal:337-340).
- `org.codeaurora.qcamera3.sessionParameters.{enableMFNR,enableQLL,EnableSHDR}` (hal:461, 462, 450). EnableMFHDR is video only.
- The strings are absent from all 6 dex files.

MIUI sets these, but the HAL does not define them, so they fail: `com.xiaomi.sessionparams.processId` (`m4.java:1073-1077`), bokehRole, previewFullSize, selfieUnfold, initAperture, EnableInsensorZoom.

`ExtendedMaxZoom` is not set, because platform ExtendedMaxZoom is 10, not 100 (dump:1663-1664).

**Replay rule.** MIUI keeps the session keys in an `n5` cache and replays it onto **every** preview and still request (`h4.java:858-863`, called at `m4.java:1593` and `m4.java:3122`). Lumen should do the same.

### 2.5 Streams and AOSP constraints

- Limits: `maxNumOutputStreams` = [raw 1, processed 3, stalling 2] (dump:216-217).
- MIUI normal photo: preview SurfaceTexture (PRIVATE), plus a JPEG reader at the picture size with maxImages 2 (`m4.java:2126-2186`; `s2:d/c/b/g5.java:214-221`; `s2:d/c/b/d4.java:186-190`). Optional YUV callback, optional RAW_SENSOR.
- Public map: camera 0 tops out at 4000x3000 for formats 33/34/35, and includes 1440x1080 (dump:306+).
- Per-op-mode xiaomi lists, used only for size choice inside the app (`a4.java:310-320,541-590`):
  - ops {0x80F3, 0x9004, 0x80F5, 0x9007, 0x900C, 0x9009} → `xiaomi.scaler.availableSuperResolutionStreamConfigurations` (int32[], hal:925). Camera 0 entries: {33,34,35} × {12000x9000, 4000x3000, 1440x1080}, each as output (4th element 0) and as reprocess input (4th element 1) (dump:2868-2886).
  - other ops → `xiaomi.scaler.availableLimitStreamConfigurations` (largest 7680x4320, no 12000x9000).
- **AOSP size rounding (blocker risk for 108MP).** AOSP knowledge; the ROM binary is unreadable.
  - cameraserver treats a consumer as "flexible" if its usage includes SW_READ, HW_TEXTURE or HW_COMPOSER and excludes VIDEO_ENCODER and RENDERSCRIPT.
  - A flexible consumer's size is rounded to the nearest public-map size, and only sizes ≤1920 wide are candidates unless there is an exact match.
  - A plain `ImageReader` or `SurfaceTexture` at 12000x9000 is therefore configured at about 1920 wide, and the ImageReader then rejects the size mismatch.
  - Camera 0 has no ULTRA_HIGH_RESOLUTION_SENSOR capability (dump:224-225), so the AOSP max-resolution path does not exist.
  - Workaround to test: `ImageReader.newInstance(12000, 9000, YUV_420_888, 1, HardwareBuffer.USAGE_CPU_READ_OFTEN | HardwareBuffer.USAGE_VIDEO_ENCODE)`. VIDEO_ENCODE makes the consumer non-flexible, so no rounding.
- **JPEG buffer clamp.** `android.jpeg.maxSize` = 18,167,944 bytes (dump:194-195). AOSP caps the BLOB buffer at this value, so a 108MP HAL JPEG may be truncated. Prefer YUV and encode in the app.
- **Memory.** One 12000x9000 YUV_420_888 buffer is about 162 MB. Use maxImages 1 and close each Image immediately.

### 2.6 Repeating (preview) request baseline

MIUI builds it in `M2` → `A2(applyType=1)` (`m4.java:1579-1605`, `m4.java:929-1033`). The algorithm switches are forced off on preview; the real values go only on the still.

| Key | HAL | Java | Preview value | Source |
|---|---|---|---|---|
| CONTROL_MODE | std | Integer | AUTO (1) | m4.java:932 |
| xiaomi.app.module (+ the 2.4 keys) | int32 | Integer | module id | n5 replay, h4.java:858-863 |
| xiaomi.mfnr.enabled | byte hal:890 | Byte | 0 | h4.java:109-124 |
| xiaomi.hdr.enabled | byte hal:863 | Byte | 0 | h4.java:1261-1271 |
| xiaomi.superResolution.enabled | byte hal:974 | Byte | 0 | h4.java:1128-1146 |
| xiaomi.supernight.enabled | byte hal:981 | Byte | 0 | h4.java:1067-1105 |
| xiaomi.mivi.supernight.mode | byte hal:899 | Byte | 0 (auto-night allowed; photo default) or 10 (MIVI night off) | h4.java:323-338; s1:d/c/a/m6/n8/j1.java:174-188 |
| xiaomi.ai.asd.enabled | byte hal:726 | Byte | 1 | h4.java:886-893 |
| xiaomi.device.orientation | int32 hal:846 | Integer | device orientation (units unresolved, probably degrees) | M2 (h4.Y) |
| HDR checker keys | see 3.3 | | | |

- Do not set CONTROL_ENABLE_ZSL on preview. MIUI sets it only on stills (`h4.O1` via `m4.java:3113`).
- `xiaomi.smoothTransition.enabled` (byte hal:942) = 1 is optional; MIUI sets it (`h4.java:981-985`).

### 2.7 Common part of every MIUI still

`m4.H2(builder, 3)` (`m4.java:3105-3146`) on a fresh TEMPLATE_STILL_CAPTURE request. Lumen should replicate it:

- CONTROL_AF_MODE copied from preview; CONTROL_AF_TRIGGER = IDLE.
- Flash off: CONTROL_AE_MODE = ON (1), FLASH_MODE = OFF (`m4.java:1272-1283`).
- CONTROL_MODE = AUTO.
- JPEG_GPS_LOCATION, JPEG_ORIENTATION, JPEG_THUMBNAIL_SIZE, JPEG_QUALITY = JPEG_THUMBNAIL_QUALITY (`m4.java:3163-3180`).
- CONTROL_ENABLE_ZSL: true in photo (`s7.java:4789-4794`), false in Pro (`s1:d/c/a/d6/b/x/a/j.java:376-385`).
- Video stabilization/OIS (`h4.t`) and AE_TARGET_FPS_RANGE (`h4.q0`).
- n5 replay: app.module, movie.enabled, motionCaptureEnabled.
- `xiaomi.shootingtime.timestamp` (int64 hal:936, Long) = `SystemClock.elapsedRealtimeNanos()` at shutter (`h4.java:907-913`; `s1:d/c/a/m6/n8/i1.java:164`).

---

## 3. Features

### 3.1 108MP remosaic

**MIUI flow (module 175, non-parallel, `e5`).**

- Session op is 0x80F3. app.module = 175 on the session, preview and still.
- Picture size is 12000x9000: `r4.k` keeps the largest size per aspect ratio (`s2:d/c/b/r4.java:168-171,216-251`). The SR list has no 16:9 size.
- Preview is 1440x1080 PRIVATE (`s1:d/c/a/j5.java:4778-4850`; `s7.java:1039-1063`).
- Still: TEMPLATE_STILL_CAPTURE targeting **only** the photo reader. The preview surface is excluded in QCFA op modes (`s2:d/c/b/e5.java:255-257` + `s2:d/c/b/t4.java:208-212`).
- AF mode copied; `H2(…,3)`; JPEG_QUALITY clamped to ≤ 90 (`s7.java:828,4476-4477`).
- **No `xiaomi.remosaic.enabled`** in this path. `e5` sets it only when `n3.q6()` = 108MP switch + Pro (167) + RAW format (`e5.java:268-274`; `n3.java:4087-4089`; `s1:d/c/a/v5/e/j/w.java:64-69`).
- Shot routing: `s1:d/c/a/m6/s8/b.java:31-38`, then `m4.java:1826-1829`.

**MIUI's other remosaic path (parallel only, never on vili with this APK).** `b5` legacy-QCFA (`s2:d/c/b/b5.java:391-406,477-496,194-198`):

- `xiaomi.remosaic.enabled` = doRemosaic, where doRemosaic is the latest preview result `xiaomi.remosaic.detected` (`s7.java:1305-1316`; `i4.java:263-267`). A missing value reads as false. doRemosaic is forced false during HDR, front beauty or bursts (`b5.java:575-581`; `s7.java:2340-2341`).
- If doRemosaic is true the target is the 12000x9000 YUV; otherwise a binning YUV of about 4000x3000.
- Also sends `multiframe.inputNum`=1, HDR 0, SR 0.
- `com.xiaomi.qcfa.expectSize` is not defined on this HAL.
- `applyRemosaicHint` is MTK-only and empty on Qcom (`BaseImpl:687-689`).

**Keys**

| Key | HAL | Java | Value |
|---|---|---|---|
| xiaomi.app.module | int32 hal:765 | Integer | 175 (session, preview, still) |
| xiaomi.remosaic.enabled | byte hal:914 | Byte | not sent in baseline (MIUI e5); 1 in variant B |
| xiaomi.multiframe.inputNum | int32 hal:901 | Integer | variant B: 1 |
| xiaomi.mfnr.enabled | byte hal:890 | Byte | baseline 0; test 1 (MIUI: `configs.o2()`, `h4.java:109-124`) |
| xiaomi.hdr.enabled / superResolution.enabled | byte | Byte | 0 |
| xiaomi.remosaic.detected (result) | byte hal:913 | Byte | read from preview; not in camera 0's result-key list, so it may never appear |
| org.codeaurora.qcamera3.quadra_cfa.is_qcfa_sensor (char.) | byte hal:430 | Byte | 1 (dump:1644-1647) |

**Lumen flow**

1. Camera 0. Session op 0x80F3 with the 2.4 keys (module 175).
2. Outputs:
   - preview PRIVATE 1440x1080 (it is in both the public map and the SR list);
   - YUV_420_888 12000x9000 with maxImages 1 and **non-flexible usage** (2.5).
3. Still: TEMPLATE_STILL_CAPTURE, YUV reader only, plus the 2.7 keys.
   - Variant A: no remosaic key.
   - Variant B: remosaic=1, inputNum=1, HDR/SR/MFNR=0.
4. Expected output:
   - a 12000x9000 Image with real detail, not an upscale (compare against a 4000x3000 crop);
   - a sensor-mode switch to 12000x9000 at 10 fps (SensorModeTable, dump:1665-1670);
   - capture latency longer than a binned shot.
5. Encode JPEG in Lumen.
6. HAL JPEG (BLOB) at 12000x9000 is a separate experiment, because of the 18.2 MB clamp.

Fallback op 0x9004 is risky: it expects an app-side engine. Do not use 0x8007 on the rear camera; MIUI uses it only for front QCFA (`v/i.java:10-17`).

### 3.2 MFNR / normal photo

**MIUI flow (module 163, Common profile).**

- `captureEngineType`=1 → shot type 0 → `e5` (`s7.java:1510-1539`; `s8/b.java:31-38`; `m4.java:1828-1830`).
- One `session.capture()` of TEMPLATE_STILL_CAPTURE (`e5.java:200,235-283`) to the JPEG reader. The preview surface is also added (Common `B2()`=true; `e5.java:253-257`).
- The HAL returns the encoded JPEG; plane 0 holds the bytes (`e5.java:319-323`).
- **Mode mutex** (`s7.java:228-257,3125-3142`; `s1:d/c/a/n4.java:79-98`). Exactly one of:
  - MFNR: pref on, rear, zoom 1.0, no HDR or SR;
  - HDR (3.3): MFNR off;
  - SR (3.4): MFNR off.
  - In Pro, MFNR is also off for RAW or exposure ≥ 250 ms (`j.java:172-197`).
- `xiaomi.mfnr.frameNum` is never sent on vili: `J0()` = `C0118.I0()` = 0 (`s3:d/i/a/b.java:733-735`; `C0118:371-373`; `h4.java:117-122`). Other device profiles send 5.
- App-side ClearShot software MFNR is front-camera only (`x4.java:1550-1557`; `n3.java:1628-1629`) and needs a missing library. Rear MFNR is purely the HAL tag.
- `xiaomi.swmf.*` is not defined on this HAL (`i4.java:288-302`; `a4.java:1702-1704,1770-1772`).

**Still keys (on top of 2.7)**

| Key | HAL | Java | Value | Source |
|---|---|---|---|---|
| xiaomi.mfnr.enabled | byte hal:890 | Byte | 1 for MFNR, else 0 | h4.java:109-124 |
| xiaomi.mfnr.frameNum | int32 hal:891 | Integer | omit (MIUI on vili); experiment 5 | QcomImpl:158-162 |
| xiaomi.mfnr.anchorTimeStamp | int64 hal:889 | Long | last preview SENSOR_TIMESTAMP; MIUI sends it only with AI shutter on | h4.java:1148-1157 |
| xiaomi.hdr.enabled / superResolution.enabled / supernight.enabled | byte | Byte | 0 | |
| xiaomi.mivi.supernight.mode | byte hal:899 | Byte | 0 (same as preview; still sends `configs.t0()`) | h4.java:323-338 |
| xiaomi.snapshot.backwardfetchframe.enabled | byte hal:953 | Byte | 1 only if flash fires, else 0 | h4.java:27-33 |
| xiaomi.depurple.enabled | byte hal:845 | Byte | 1 (MIUI `configs.Q1()`, source unresolved) | h4.java:586-598 |
| CONTROL_ENABLE_ZSL | std | Boolean | true | s7.java:4789-4794 |

Skip these:

- Not defined on this HAL: `xiaomi.hht.enabled`, `xiaomi.pureView.enabled`, `com.xiaomi.capture.hint`, `xiaomi.algoup.enabled`, `xiaomi.quicksnapshot.isQuickSnapshot`.
- Watermark: never sent with Common (`b4.java:795-797`).

`xiaomi.super.night.mode` (int32) is the light-trail ambilight key; leave it unset.

**Expected output.** A HAL JPEG or YUV that is visibly cleaner than the MFNR=0 shot, with longer capture latency. Logcat should show MFNR activity (binary claim: chi override logs "MFNR usecase selected").

### 3.3 HDR

Gate: `com.xiaomi.camera.supportedfeatures.hdrSupported`=1 (byte hal:265; dump:2897-2898; `a4.java:3700-3707`).

**Preview detection keys.** MIUI pushes them onto the preview builder from c4 update lambdas only (`c4.java:452-454,470-472,495`; `h4.java:1313-1363`; `BaseImpl:389-402`).

| Key | HAL | Java | Value |
|---|---|---|---|
| xiaomi.hdr.hdrChecker.enabled | byte hal:867 | Byte | 1 if HDR auto/on, else 0 |
| xiaomi.hdr.hdrChecker.status | int32 hal:869 | Integer | 0 off, 1 on, 2 auto (`s1:d/c/a/v5/e/j/q.java:60-65`) |
| xiaomi.hdr.hdrMode | byte hal:874 | Byte | same values (MIUI sends Integer, which is lost) |

**Preview results** (`m0.java:21-75`; `s1:d/c/a/m6/n8/w1/e.java:80-95,204-207`):

- Read `xiaomi.hdr.hdrDetected` (byte hal:870), `xiaomi.ai.misd.hdrmotionDetected` (byte hal:750), `xiaomi.ai.asd.isHDRHighThermal` (byte hal:727) and `xiaomi.hdr.hdrMode` (byte).
- Auto trigger: `hdrDetected==1 && motion==0 && !(thermal>0) && resultHdrMode == configured mode (2)`.
- "On" mode enters HDR directly.
- A detected HDR scene overrides an active SR (`w1/e.java:83-86`).

**Still (MIUI non-parallel e5).** One request with `xiaomi.hdr.enabled`=1 (byte hal:863), MFNR 0, SR 0 (`h4.java:1261-1271`). In-HAL bracketing is a hypothesis (binary claim: com.mi.node.hdr, "send HDR subrequest"; dev: `/vendor/lib64/camera/components/com.mi.node.hdr.so` exists).

**MIUI parallel bracket (x4; not used on vili with this APK).** Useful if the single request does nothing (`x4.java:600-725`). N TEMPLATE_STILL_CAPTURE requests are sent as one `captureBurst`. Each request sets:

- CONTROL_AE_EXPOSURE_COMPENSATION = EV[i];
- `xiaomi.burst.curReqIndex` = i+1 (int32 hal:802, Integer);
- `xiaomi.burst.totalReqNum` = N (int32 hal:804, Integer);
- `xiaomi.multiframe.inputNum` = N;
- `org.codeaurora.qcamera3.ae_bracket.mode` = 1 (byte hal:344, Byte);
- `xiaomi.hdr.hdrChecker.sceneType` / `.adrc` (int32 hal:868/866, Integer);
- `xiaomi.ai.asd.isZSLHDR` (int32 hal:730);
- `xiaomi.mfnr.enabled` per frame. This is not "EV0 only": with Common, MFNR is on when `(E6 && O() && K<4) || W || P` (`x4.java:670-683`).

EV plan comes from the preview result `xiaomi.hdr.hdrChecker` (byte[] hal:865) (`s2:d/c/b/v5/ip/i.java:108-136`):

- The blob is invalid if b[0]==0.
- If it starts with the 'hdr ' magic, skip an 8-byte header (type at b[4]).
- count = b[off]; EV[k] = b[off + 4*(k+1)], in AE-compensation steps (1/6 EV on camera 0; dump:131-134).
- Fallback EVs are {-6, 0, 6} (`C0118:1051-1053`).

### 3.4 Super resolution

**MIUI (Qcom).** `xiaomi.superResolution.enabled` (byte hal:974) = 1 on the still only, when SR mutex mode 2 is active (`h4.java:1128-1146`; `s7.java:3835-3883`). Conditions:

- rear wide camera and zoom > 1.0;
- the threshold tag `zoomRatioThresholdToStartSr` is absent, so any zoom > 1 counts (`a4.java:2435-2445`; `s7.java:2434-2457`);
- not ultrawide, macro or front (`s7.java:4391-4415`);
- super-night pref off (`s7.java:3873-3877`);
- no HDR.

MFNR is off while SR is on. Camera 0 reports `superResolution.isZSLSupported`=1 and `disableRTStream`=1 (dump:3300-3303).

**Lumen.** Apply digital zoom with CONTROL_ZOOM_RATIO (range 1.0-10.0, dump:180-181), then send SR=1 and MFNR=0 on the still. Compare against SR=0 at the same zoom.

Where SR runs is unknown:

- binary claim: Xiaomi SR (`com.xiaomi.plugin.sr`, `libsdk_sr.so`) runs only inside the app-orchestrated MIVI engine;
- CamX also has Qualcomm MFSR with an unknown trigger.

Expect no effect until E8 proves otherwise.

### 3.5 Night (Super Night)

**Capabilities.** On all 8 camera ids: `xiaomi.capabilities.MIVISuperNightSupportMask` = 1 (int32 hal:813, Integer; dump:3206-3207) and `isNightYuvReprocSupported` = 1 (byte hal:814, Byte; dump:3208-3209). Bit 0 means MIVI YUV night. Bit 1 (RAW night) is not set.

**MIUI path on vili (resolved; the native report's "shot type 0" is refuted).**

- `isNightYuvReprocSupported`=1 → `h0()` true for module 173 on the rear camera (`s2:d/c/b/l4.java:430-439,638-640`; `s1:d/c/a/v5/e/l/e.java:561-570`).
- That gives shot type 5 (`s1:d/c/a/m6/s8/j.java:24-29`, checked by me) → `b5` ShotParallelStill (`m4.java:1786-1797,2550-2555`).
- Op mode 0x800A (`t/a/c.java:18-23`).
- The still:
  - one TEMPLATE_STILL_CAPTURE request (`b5.java:391`) targeting the YUV surface (BufferFormat 35, `b5.java:341-347`), **without the preview surface** (`b5.java:464-470`);
  - `H2(…,3)`;
  - then `g0()` sets HDR=0, SR=0, `inputNum`=1 (`b5.java:193-198`);
  - one `capture()` (`b5.java:328-358`).
- `supernight.enabled` = `M2()` = true in module 173 (`h4.java:1067-1105`; `s1:d/c/a/m6/n8/q1.java:526-538`).
- `mivi.supernight.mode` stays 0: the trigger mapping and reset do not run in 173 (`ip/o.java:123-129`).
- Flash disables night on non-front lenses (`h4.java:1077`; `b4.java:413-415`).

**App-side stage on stock MIUI (cannot be reached here).**

- The session-level descriptor `NightModule.Ih()` returns GraphDescriptorBean(32778) and names vili explicitly (`s1:d/c/a/d6/b/t/a/b.java:59-68`, checked; `d.i.a.c.s` = "vili", `s3:d/i/a/c.java:92`).
- The per-shot descriptor in `w4` uses op 0 on vili, because neither `g0()` nor mask bit 1 holds (`s2:d/c/b/w4.java:88`, checked).
- The vendor graphs are `rearsupernightsnapshot.json` (LDC only) and `normalsnapshot.json` (depurple, LDC, body/skin). dev: the JSON was read. Either way the app stage is cosmetic, so the HAL YUV is probably near-final. That is a hypothesis to test.

**Keys**

| Key | HAL | Java | Preview | Still |
|---|---|---|---|---|
| xiaomi.app.module | int32 hal:765 | Integer | 173 | 173 |
| xiaomi.supernight.enabled | byte hal:981 | Byte | 0 | 1 |
| xiaomi.mivi.supernight.mode | byte hal:899 | Byte | 0 | 0 (control shot: 10 = MIVI night off) |
| xiaomi.multiframe.inputNum | int32 hal:901 | Integer | n/a | 1 |
| xiaomi.hdr.enabled / superResolution.enabled | byte | Byte | 0 | 0 |
| xiaomi.mfnr.enabled | byte hal:890 | Byte | 0 | unresolved (MIUI `configs.o2()`); test 0 vs 1 |
| xiaomi.ai.asd.enabled | byte hal:726 | Byte | 1 (not shown that Night enables it; the blobs may publish without it) | n/a |

Still: CONTROL_AF_MODE copied, flash off, no AE lock, no AE compensation, YUV_420_888 4000x3000 only (JPEG in 0x800A is unverified).

**Preview results**

| Key | HAL | Java | Layout and use |
|---|---|---|---|
| xiaomi.ai.misd.SuperNightCaptureExpTime | byte hal:747 | byte[] | int32 count, then count × {int32 type, int32 ms}, native order (`ip/g.java:37-136`) |
| xiaomi.Ellc.mode | byte hal:710 | byte[] → [0] | selects the exp-time entry: 1 or missing → type 1; 2 → type 2; other → type 3 (`ip/o.java:64-73`) |
| xiaomi.supernight.checker | byte hal:980 | byte[] | N=b[0], ev[i]=(signed)b[4*(i+1)]; if length > 68 the last 4 bytes (LE) are the total duration (`ip/t.java:15-53`); default rear {-18,-12,-6,0,6,6,6,6} in 1/6-EV steps (`C0118:19-20`) |
| xiaomi.ai.misd.NonSemanticScene | byte hal:744 | byte[] | {int32 type, int32 value} pairs; type 3 → value>>8 = night trigger; type 10 → night-motion (`i4.java:35-51,356-372`) |
| xiaomi.ai.misd.SuperNightExif | byte hal:748 | byte[] | floats: lux, light, dark/middle/bright ratio (`ip/m.java`) |
| xiaomi.ai.misd.superNightCaptureMode | byte hal:758 | byte[] → [0] | 0 = HAL disabled night (MIUI honours this only with feature G2) |
| com.qti.stats_control.is_lls_needed | int32 hal:183 | Integer | 1 = low light |
| xiaomi.ai.misd.ELLTripod | int32 hal:742 | Integer | MIUI never reads it; tripod hint for Lumen |

**UX timing** (`q1.java:66-76,398-476`; `t1.java:81-110`; `t/a/b.java:84-87`):

- Show a "hold still" tip at 300 ms.
- Countdown = max(selected exp-time entry, 1000) ms (`ip/o.java:132-137`). The entry is selected by Ellc.mode as in the results table. If the selected entry is missing, the countdown is 1000 ms. If the blob is absent, use 2000 ms.
- Capture timeout 24 s.

**Photo-mode "Super Night SE" (hypothesis for Lumen).**

- Applies in module 163 when `pref_camera_super_night_mode` is on and the trigger is not 0.
- Capture sends `supernight.enabled`=0 and `mivi.supernight.mode` from the trigger mapping 7→6, 6→2, 2→5, 1→1 (`q1.java:303-316`). Module 171 can map 1→5 for extreme dark.
- Value semantics are unresolved.

**Never use `xiaomi.super.night.mode` / `.target` / `.exposure` for Night.** They belong to the light-trail (ambilight) module (`s1:d/c/a/m6/p7.java:206-212`).

**Fallback burst (x4, full algo-up; not taken on vili).** TEMPLATE_STILL_CAPTURE builds, each per checker frame:

- CONTROL_AE_EXPOSURE_COMPENSATION = ev[i];
- `burst.curReqIndex` = i+1, `burst.totalReqNum` = N, `inputNum` = N;
- MFNR 0;
- **also** `supernight.enabled`=1 and the mivi mode, because x4 runs H2 once on a shared builder (`x4.java:749-807,1138,1387`).

Algo 10 is chosen because the op is 0x800A. Lumen would have to merge the frames itself.

### 3.6 Pro: extended ISO and long exposure

**Ranges** (characteristics):

| Key | HAL | Java | Camera 0 value |
|---|---|---|---|
| xiaomi.sensor.info.sensitivityRange | int32 hal:928 | int[] | [50, 6400] (dump:3243-3244); public [50, 2000] (dump:645-646) |
| xiaomi.sensor.info.exposureTimeRange | int64 hal:926 | long[] | [56000, 51710528000] ns (dump:3245-3246); public max 1 s |
| xiaomi.sensor.info.maxFrameDuration | int64 hal:927 | Long | 51710638700 (public 1 s, dump:651-652) |
| org.codeaurora.qcamera3.iso_exp_priority.exposure_time_range | int64 hal:409 | long[] | [56000, 51710528000] (dump:760-761) |
| org.codeaurora.qcamera3.iso_exp_priority.iso_available_modes | int32 hal:410 | int[] | [0..7], with no 8 (dump:757-759) |

MIUI combines each vendor range with its public range: lower = min, upper = max (`a4.java:1914-1921,2685-2693`). The combined ISO max also caps the stored ISO and the preview boost.

For mode 167 a config string caps exposure at 30 s (`s3:d/i/a/b.java:579-592`; `C0118:89-91`). The Common UI list stops at 16 s (`s1:d/c/a/v5/e/j/j0.java:42-70,110-120`).

**Session.** Op 0x8003, module 167, and the 2.4 keys.

**Request keys** (Qcom implementation; vili uses it: `s3:d/i/a/c.java:166-177`):

| Key | HAL | Java |
|---|---|---|
| org.codeaurora.qcamera3.iso_exp_priority.select_priority | int32 hal:411 | Integer |
| org.codeaurora.qcamera3.iso_exp_priority.use_iso_exp_priority | int64 hal:413 | Long |
| org.codeaurora.qcamera3.iso_exp_priority.use_iso_value | int32 hal:414 | Integer |
| org.codeaurora.qcamera3.exposure_metering.exposure_metering_mode | int32 hal:374 | Integer: 0 average, 1 center, 2 spot (sent in every photo module; `s1:d/c/a/v5/e/j/t.java:36-38`) |
| com.qti.stats.awbwrapper.AWBCCT | int32 hal:180 | Integer: CCT, probably Kelvin (QcomImpl:36-39) |

**Per-request algorithm** (`QcomImpl:52-62,103-136`; `BaseImpl:287-294`; order ISO then exposure, `m4.java:1017-1023`). Base keys: CONTROL_MODE=1, CONTROL_AE_MODE=ON (1), FLASH_MODE=OFF. AE_MODE=OFF is MTK-only (`m4.java:1272-1280`).

```
// ISO (never set SENSOR_SENSITIVITY)
SEL = 0
PRI = iso==0 ? 0L
    : {100:2L, 200:3L, 400:4L, 800:5L, 1600:6L, 3200:7L}.getOrDefault(iso, 8L)
if (PRI == 8) ISOV = iso          // only path above 2000 in MIUI; 8 is not in iso_available_modes

// exposure
if (exp > 0 && PRI == 0) {        // ISO auto -> exposure priority
    SEL = 1
    PRI = exp_ns
    SENSOR_SENSITIVITY = null
}
CONTROL_MODE = exp > 0 ? OFF(0) : AUTO(1)
if (exp > 0) SENSOR_EXPOSURE_TIME = exp_ns
```

**Preview only** (`h4.java:21,207-217,651-668,727-737`):

- Clamp exposure to 125 ms.
- Manual ISO: preview ISO = min(iso × exp / 125 ms, 6400).
- Auto ISO: **replace** AE compensation with min(log2(exp / 125 ms) / step, maxComp). On camera 0 this saturates at +4 EV for exposures ≥ 2 s.

**Still:**

- Full exposure and ISO.
- CONTROL_ENABLE_ZSL = false.
- MFNR = 0 and SR = 0 when exposure ≥ 250 ms or RAW is on.
- Result timeout = exp_ms + 12000 ms (`j.java:172-197,252-273,288-290,376-385`).

MIUI never uses SENSOR_FRAME_DURATION, `org.quic.camera.manualExposure.disableFPSLimits` (byte hal:593, Byte), `overrideSensorFrameDuration` (int64 hal:594, Long) or `use_gain_value` (float hal:412). These are experiment levers only.

CONTROL_MODE=OFF with AE_MODE=ON relies on CamX-specific behaviour. Check that AF and AWB still behave; under AOSP semantics they would stop.

### 3.7 RAW

- Stream: ImageReader RAW_SENSOR (32) at **4000x3000** with maxImages 2. That is the largest RAW in every stream configuration.
  - `com.xiaomi.scaler.availableManualRawStreamConfigurations`, `ultraRawSupported` and `dng.postprocsupported` are not defined on this HAL (`s1:d/c/a/m6/n8/o1.java:202-223`; `a4.java:1040-1051`).
  - Legacy `android.scaler.availableRawSizes` lists 12000x9000 (dump:517-518), but no stream configuration offers it.
  - Pro+108MP+RAW (op 0x80F5 + remosaic) has no RAW size, so drop it.
- Still: TEMPLATE_STILL_CAPTURE targeting JPEG + RAW (`e5.java:256-262`), with 3.6 rules: ZSL off, MFNR/SR off.
- DNG: `new DngCreator(characteristics, totalCaptureResult).setOrientation(...)` then write (`s2:d/c/a/f7/y.java:846-856`).
- Camera 0 has RAW and MANUAL_SENSOR capabilities and is hardware level 3 (dump:224-225, 729-730).

### 3.8 Xiaomi third-party SDK route (hypothesis only)

These are binary claims about camera.xiaomi.so `isPassThrough` (all unverified). The extend HAL engages its MultiFrameUsecase and the thirdparty*snapshot MIVI graphs when either:

- `com.xiaomi.sessionparams.operation` (int32 hal:339, Integer) is non-zero **and** `clientName` (byte hal:338, byte[]) is on the AppList in `/vendor/etc/camera/xiaomi/miviinfo.json`. dev: the list is com.xiaomi.camera.sample, com.xiaomi.camera.mivi, com.snapchat.android. Or:
- `cameraxConnection` (byte hal:337, Byte) = 1 and a platform flag is set. Camera 0 has algoSDKEnabled=1 and algoCameraXEnabled=1 (hal:291/289; dump:3151-3154).

All four sessionparams are camera 0 session keys.

Claimed operation values: Normal 0xff0a, SuperNight 0xff0c. The phone's miviinfo.json has no "Hq" mode, so 0xff0b is doubtful.

Claimed per-request keys, all byte unless noted: `com.xiaomi.algo.mfnrEnable` (hal:228), `hdrMode` (hal:226), `nightModeEnable` (hal:230), `depurpleEnable` (hal:224), `deviceOrientation` (int32 hal:225). None are in availableRequestKeys.

clientName encoding (NUL terminator, length) is unknown. MIUI's own app can push the AppList at runtime through a direct Java HIDL call `IMiPostProcService.setMiViInfo` (`s2:d/c/a/b6/e/c.java:46-52,208-221`). Lumen cannot make that call (section 4).

---

## 4. Things that will NOT work on this ROM

1. **The MIUI APK itself.** It has no vili profile and exits on start (0.2). Stock MIUI request traffic therefore cannot be captured for comparison.
2. **App-side MIVI post-processing.**
   - These JNI libraries are loaded but are in neither the APK nor the ROM: `libcamera_algoup_jni.xiaomi.so` (`s3:com/xiaomi/engine/MiCamAlgoInterfaceJNI.java:11-22`), `libcamera_mianode_jni.xiaomi.so` (`MiaNodeJNI.java:85-94`), `libcamera_imagecodec_jni.xiaomi.so`, `libcamera_ispinterface_jni.xiaomi.so`, `libcamera_jpegutil_jni.xiaomi.so`. dev: absent from /system, /system_ext, /product and /vendor lib64; `apk_libs.txt`.
   - The vendor service `vendor.xiaomi.hardware.campostproc@1.0::IMiPostProcService` is unreachable. dev: `vendor_hal_camerapostproc_xiaomi_client` has no member domains (`vendor_sepolicy.cil:1181`); `hal_camera_client` may only `find`.
   - `libmialgoengine.so` is not in `/vendor/etc/public.libraries.txt` and cannot be read by apps.
   - Lost as a result: Xiaomi SR plugin processing, ClearShot (front software MFNR), the app-merged HDR/night bursts, the 0x9000-series ALGO_UP sessions (which expect that engine), and MIUI's MIVI cosmetic graphs (depurple/LDC/beauty).
3. **MIUI's JPEG reprocessing.**
   - VirtualCameraReprocessor uses cameras 6/7 (`s3:com/xiaomi/camera/imagecodec/impl/VirtualCameraReprocessor.java:232-243,314`; `i4.java:362-370`), which are hidden without root.
   - The HW codec and ISP reprocessors need the missing libraries.
   - Lumen must encode JPEG from YUV itself, or use HAL BLOB at ≤4000x3000.
4. **MIUI framework and cameraserver extensions.**
   - Sizes from `xiaomi.scaler.*` only: flexible consumers are rounded to the public map (2.5).
   - A 108MP HAL JPEG is clamped at 18.2 MB.
   - Any clientName injection by MIUI's framework (speculative) does not happen here.
5. **Tags the app uses that this HAL does not define:**
   - `xiaomi.swmf.enabled/disabled`, `com.xiaomi.qcfa.expectSize/customSizes`, `com.xiaomi.sessionparams.processId`, bokehRole, previewFullSize, selfieUnfold, initAperture;
   - `sessionParameters.EnableInsensorZoom`;
   - `xiaomi.hht.enabled`, `xiaomi.pureView.enabled`, `xiaomi.algoup.enabled`, `com.xiaomi.capture.hint`;
   - `xiaomi.supernight.{mfnr,raw}.enabled`, `xiaomi.supernight.aeplinechecker`, `xiaomi.nightmotioncapture.mode`;
   - `xiaomi.superResolution.zoomRatioThresholdToStartSr`, `xiaomi.ai.misd.CaptureExpTime`, `xiaomi.ai.asd.extremeDarkSeResult`;
   - `com.xiaomi.scaler.availableManualRawStreamConfigurations`, ultraRawSupported, dng.postprocsupported.
   - Sources: hal grep by the verifiers; tagmap.
6. **Integer keys on byte tags** (table in 0.3).
7. **No-ops on Qcom:** `applyRemosaicHint`, `applyIspMetaType`, `applyIspTuningHint`, `applyMtkProcessRaw` (`BaseImpl:483-497,575-577,687-689`).
8. **Inactive on vili:** FakeSat remosaic paths. `FakeSatYuvSizeV2` is defined but absent from every camera's static metadata (dump:25840-25841).
9. **108MP RAW.** No stream configuration exists.
10. **Cameras 2-7** (ultrawide, macro, logical SAT 4/5, VT 6/7) without a root `setprop vendor.camera.aux.packagelist`.

---

## 5. On-device experiment plan

### E0. Harness (do first; everything else depends on it)

- **On configure**, log: op mode, each output's format/size/usage, and the session-parameter keys and values.
  - While the session is live, run `adb shell dumpsys media.camera`. Check "Operation mode: CUSTOM (n)" and each stream's actual Size/Format/Usage; this is how rounding shows up.
- **On every capture**, log:
  - onCaptureStarted timestamp and wall time to onCaptureCompleted;
  - partial results (onCaptureProgressed);
  - result SENSOR_EXPOSURE_TIME / SENSITIVITY / FRAME_DURATION / TIMESTAMP;
  - all vendor keys in `result.getKeys()`, plus explicit reads of `xiaomi.mfnr.enabled`, `hdr.enabled`, `superResolution.enabled`, `supernight.enabled`, `mivi.supernight.mode`, `remosaic.detected`;
  - Image width/height/format and byte length.
- **Once per camera**, dump availableRequestKeys, availableResultKeys and availableSessionKeys.
- **Logcat** (adb or root):

  ```
  logcat -b all -v threadtime | grep -iE 'camx|chiusecase|chifeature|mivi|mialgo|extendhal|micam|remosaic|qcfa|mfnr|mfsr|supernight|superlowlight|arcsoft|ellc|hdr'
  ```

  If CamX is silent, raising its log mask needs root (camxoverridesettings); optional.
- Record free memory (`/proc/meminfo`) around 108MP captures.

### E1. Operating-mode acceptance and 108MP configure probe (cheap; go/no-go)

1. For op ∈ {0, 0x8001, 0x8003, 0x800A, 0x80F3}, each with the matching module id, configure camera 0 with preview PRIVATE 1440x1080 and YUV 4000x3000.
   - Pass: onConfigured fires, and dumpsys shows CUSTOM with the right value.
   - Note which vendor result keys show up on preview.
2. In op 0x80F3, add YUV 12000x9000 with maxImages 1 in two forms:
   - (a) default usage;
   - (b) `USAGE_CPU_READ_OFTEN | USAGE_VIDEO_ENCODE`.

   In dumpsys, look for a stream size of 12000x9000. If (a) shows about 1920 width, the AOSP rounding is confirmed. If (b) shows 12000x9000, the workaround works. If both fail, 108MP is blocked without a cameraserver patch; stop the 108MP work.

### E2. Pro: extended ISO and long exposure (standard plus QTI keys; high value)

Op 0x8003, module 167, one still each.

1. Exposure 0.5 s, 2 s, 10 s, 30 s at ISO auto (SEL=1 path), then at ISO 800 (PRI=5).
   - Log result SENSOR_EXPOSURE_TIME, SENSOR_FRAME_DURATION, capture wall time, and image mean brightness. They should scale with exposure.
2. ISO 3200 (PRI=7), 6400 (PRI=8 + ISOV), 64 (PRI=8) at a fixed exposure. Log result SENSOR_SENSITIVITY and brightness.
3. Alternatives, compared on the same results:
   - (a) AE_MODE=OFF + SENSOR_SENSITIVITY=6400 + SENSOR_EXPOSURE_TIME;
   - (b) a low-minimum aeTargetFpsRange session parameter;
   - (c) `manualExposure.disableFPSLimits`=1 + `overrideSensorFrameDuration`=exp;
   - (d) op 0 instead of 0x8003.
4. Check whether AF and AWB still work with CONTROL_MODE=OFF.
5. Last: 51.7 s.

### E3. RAW

RAW_SENSOR 4000x3000 + JPEG in op 0x8003.

- Pass: DNG opens and is correct, and the result exposure/ISO match the request.

### E4. MFNR

Op 0x8001, module 163. Low-light static scene, zoom 1.0. Stills with `mfnr.enabled`=0 vs 1.

- Log capture latency, the result mfnr key, and logcat MFNR lines. Compare noise (crop at 100%).
- Variants:
  - `mfnr.frameNum`=5;
  - session `org.codeaurora.qcamera3.sessionParameters.enableMFNR`=1 (Integer);
  - op 0 vs 0x8001.

### E5. Night

Op 0x800A, module 173, YUV 4000x3000, still as in 3.5. Dark scene; compare with the E4 MFNR shot and with a `mivi.supernight.mode`=10 / `supernight.enabled`=0 control.

- Log:
  - capture duration against the predicted countdown (SuperNightCaptureExpTime, selected by Ellc.mode);
  - preview blobs (checker, NonSemanticScene, superNightCaptureMode, is_lls_needed);
  - logcat supernight/arcsoft/ellc lines;
  - output brightness and noise.
- Variants:
  - `mfnr.enabled` 0/1;
  - session `enableQLL`=1;
  - op 0 + module 173;
  - photo-mode SE: op 0x8001, module 163, `supernight.enabled`=0, mivi mode 1/2/5/6.

### E6. HDR

Op 0x8001, module 163, high-contrast scene.

1. Preview checker keys in auto mode. Log `hdrDetected` / `hdrmotionDetected` / `hdrMode` / `hdrChecker` blob over time.
2. Still with `hdr.enabled`=1 vs 0. Compare highlight and shadow detail, latency, and logcat hdr lines.
3. If there is no effect: the x4-style bracket (3.3) with EVs from the blob, checking whether the HAL returns N frames or one merged frame.

### E7. 108MP capture (only if E1 passed)

Op 0x80F3, module 175.

- Variant A (no remosaic key) vs variant B (remosaic=1, inputNum=1).
- Log Image size, capture latency, preview frame rate during and after (10 fps sensor mode?), memory, and logcat remosaic/QCFA lines.
- Check detail against an upscaled 4000x3000 shot.
- Then HAL JPEG BLOB 12000x9000: check whether the JPEG is complete and how large it is against 18,167,944 bytes.
- Read preview `remosaic.detected`.

### E8. Super resolution

Op 0x8001, module 163, zoom 2.0 and 4.0. Still SR=1/MFNR=0 vs SR=0.

- Log latency, detail, and logcat mfsr/sr lines.

### E9. SDK route (3.8)

Session `operation`=0xff0a, `clientName`="com.xiaomi.camera.mivi\0" as byte[]; variant `cameraxConnection`=1. Still with `com.xiaomi.algo.mfnrEnable`=1.

- Look in logcat for "whitelist" / "ThirdParty Usecase" / "operationMode: 0x" lines, and for output differences.
- Also try 0xff0c with `nightModeEnable`=1.

---

## 6. Open questions

1. Does vili's CamX accept each vendor op mode under AOSP cameraserver, and does it need `xiaomi.app.module` as a session parameter, per request, or both? (E1)
2. Does this ROM's cameraserver round flexible consumers to the public map, or carry a Lineage size-check bypass? Does a VIDEO_ENCODE-usage ImageReader get 12000x9000 through? (E1)
3. In 0x80F3, does the HAL remosaic without `xiaomi.remosaic.enabled` (MIUI's e5 baseline), or does it need the tag? Is `xiaomi.remosaic.detected` ever published? It is not in availableResultKeys.
4. Is the HAL night YUV final, or did stock MIUI's app-side MIVI pass matter? The session descriptor (32778, `t/a/b.java:59-68`) and the per-shot descriptor (op 0, `w4.java:88`) disagree; both graphs look cosmetic.
5. Does a single still with `xiaomi.hdr.enabled`=1 make CamX bracket and merge internally? (binary claim)
6. What does SR=1 do in a non-parallel session: Qualcomm MFSR, nothing, or something else?
7. Is ISO mode 8 + `use_iso_value` honoured when `iso_available_modes` lists only 0..7? Is exposure above 1 s honoured with CONTROL_MODE=OFF + AE_MODE=ON, and does `aeTargetFpsRange` cap it?
8. What do `xiaomi.mivi.supernight.mode` values 2/5/6 mean, and the HAL-only tags `xiaomi.supernight.mode`, `SnExposure`, `Ellc.EllcExposure`, `arcsoft.supernightraw.*` and `com.xiaomi.algo.nightModeEnable`?
9. What are the value semantics and units of `xiaomi.device.orientation`, `AWBCCT` (Kelvin?), `SuperNightCaptureExpTime` (ms?) and the checker's trailing duration?
10. Which camera does stock vili MIUI use for photo: SAT camera 4 or camera 0? This depends on unresolved device flags `n3.v3` / X5 / r8. It is moot for Lumen without root.
11. Does the 12000x9000 reprocess-input entry in the SR list (dump:2868-2886, 4th element 1) make a 108MP YUV/PRIVATE reprocess route possible? The AOSP Java input-size check uses the public map (AOSP knowledge), so it is probably blocked.
12. Could a vili-era MIUI camera APK with a `com.mi.device.Vili` profile be found? It would settle parallel/MIVI flags, frameNum and the stock shot types. `reference/miui-camera/APK_Leica-5.0_Universal_Beta_8.3.apk` (a custom-ROM port) bundles only `libmialgo_saliency*` among the Xiaomi algorithm libraries (checked with `unzip -l`). It was not analysed further.
13. Third-party SDK route: whether `PlatformInfo+0x30/+0x34` are algoSDKEnabled/algoCameraXEnabled, how clientName is encoded, and what the com.xiaomi.algo.* values mean (binary claims, unverified).

---

## Appendix: corrections applied to the input reports

- **Session path.** The `k6/a/b/a.c()` helper is not the only path. With Common (`F2()`=false) SnapCamera and HFR use legacy session APIs, and VirtualCameraReprocessor has its own copy with op 0 (session verdict 0).
- **Session parameters.** `xiaomi.ai.misd.motionCaptureEnabled` (`ep.g3`) is set as a session parameter and replayed. Neither app.module nor processId is K8-gated (verdicts 8/9).
- **MIUI error handling.** It is not uniformly silent: `hp.o`/`hp.a` rethrow under Common, `hp.p` is silent, `hp.q` logs (session 16, photo 18).
- **Remosaic "established facts".** `q6()` = Pro+108MP+RAW, not Ultra Pixel mode. `applyMultiFrameInputNum(1)` runs only for algoType 14. `applySwMfnrEnable(false)` never runs (the tag is undefined). `applyRemosaicHint` is MTK-only and a no-op on Qcom.
- **108MP recipe.** The ultrapixel report's recipe mixed b5 (parallel) keys into the 0x80F3 path. The faithful baseline has no remosaic key.
- **Watermark.** `xiaomi.watermark.typeApplied` is never sent with Common (photo 17).
- **Metering.** The metering tag is sent in every photo module, and manual ISO/exposure also apply in the pro-video modules (pro 9).
- **Night shot type.** Night on vili is shot type 5 (b5) in op 0x800A, not shot type 0 (native 12).
- **ClearShot.** It is front-camera only (native 11).
- **VT cameras.** They exist as cameras 6/7 (roles 100/101), not 100/101 (native 15).
- **campostproc in the app.** The app does reference campostproc directly (`setMiViInfo`) (native 16).
- **Graph files.** `srfusionsnapshot.json` does not exist on the phone. miviinfo.json has no Hq, SmartEngine, Fast or VideoHdr10 modes.
- **Preview HDR checker.** `hdrChecker.enabled`/`status` are not set by M2/A2, only by c4 updates (session 15).
- **Pro shutter list.** Under Common it is 1/1000 s to 16 s, not 1/4000 s to 30 s (pro 3).
- **Pref defaults.** The defaults previously listed as unresolved are resolved (0.2): dual SAT, MFNR and ASD night are all true.