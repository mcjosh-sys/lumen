# LBF: Lumen burst format, version 1

One file per burst: the RAW frames exactly as the camera delivered them, plus everything needed to
process them again later (roadmap 3.5). Written by the app (`RawRing`, `NativeCore.poolWriteLbf`),
read by `native/src/lbf.cpp` (`lumen-cli info | render | merge`).

## Layout

All integers little-endian. Offsets are from the start of the file.

| Offset | Type | Field |
|---|---|---|
| 0 | char[8] | magic `LUMENBF1` |
| 8 | u32 | version (1) |
| 12 | u32 | header size (64) |
| 16 | u64 | manifest offset (64) |
| 24 | u64 | manifest size in bytes |
| 32 | u64 | offset of frame 0 (a multiple of 4096) |
| 40 | u64 | frame slot: bytes from one frame to the next (a multiple of 4096) |
| 48 | u64 | frame size: payload bytes per frame |
| 56 | u32 | frame count |
| 60 | u32 | flags (0) |

Frame `i` is `frame size` bytes at `offset of frame 0 + i × frame slot`. The bytes between the
manifest and frame 0, and after each frame up to its slot, are zero. The writer writes to
`<name>.tmp`, fsyncs and renames, so a file with the final name is complete.

## Frames

Each frame is plane 0 of the camera Image, unchanged:

- `RAW10`: Android's packed 10-bit format. Each 5-byte group holds 4 pixels: bytes 0-3 are the
  high 8 bits of pixels 0-3 and byte 4 holds their low 2 bits (pixel 0 in bits 0-1). Rows are
  `row_stride` bytes apart (5008 for 4000 pixels on camera 0).
- `RAW16`: one little-endian u16 per pixel (10 significant bits on camera 0), `row_stride` bytes
  per row.

## Manifest

UTF-8 JSON. Readers must ignore keys they do not know.

```
{
  "format": "lbf", "version": 1,
  "app": "Lumen 0.1.0",
  "created_ms": 1797415237987,            wall clock at the shutter press
  "device": {"manufacturer": ..., "model": ..., "device": ..., "build": ...},
  "camera_id": "0",
  "orientation": 90,                      JPEG orientation of the shot, degrees clockwise
  "raw_format": "RAW10" | "RAW16",
  "width": 4000, "height": 3000, "row_stride": 5008,
  "shutter_ns": ...,                      shutter press on the sensor timestamp clock
  "timestamp_source": "realtime" | "unknown",
  "frames": [
    {"timestamp": ..., "result": {<capture result>}},   in capture order, oldest first
    ...
  ],
  "characteristics": {<camera characteristics>},
  "gyro": {"sensor": "...", "clock": "realtime",
           "samples": [[t_ns, x, y, z], ...]}           rad/s, device axes; absent without a gyro
}
```

`result` and `characteristics` hold every key the camera reports, public and vendor, by its
Camera2 name. Merge mode never saves its manifest: the copy it hands to the merge in memory holds
only the result keys the merge reads (`kMergeResultKeys` in `native/src/lbf.cpp`). Values:

| Java type | JSON |
|---|---|
| number, boolean, String | the same (NaN and infinities become null) |
| primitive or object array | array |
| byte[] | `{"base64": "..."}` (vendor blobs); longer than 64 KiB: `{"bytes": n, "omitted": true}` |
| Rational | `[numerator, denominator]` |
| Size, Point | `[w, h]`, `[x, y]` |
| Rect | `[left, top, right, bottom]` |
| Range, Pair | `[lower, upper]`, `[first, second]` |
| ColorSpaceTransform | 9 rationals, row-major: `[[n, d], ...]` |
| RggbChannelVector | `[r, g_even, g_odd, b]` |
| BlackLevelPattern | `[(0,0), (1,0), (0,1), (1,1)]` offsets (column, row) |
| MeteringRectangle | `[x, y, w, h, weight]` |
| LensShadingMap | `{"columns": c, "rows": r, "gains": [r g_even g_odd b per point, row-major]}` |
| other types | omitted; their names are listed in `"omitted_keys"` of the enclosing object |

Useful keys for processing: `android.sensor.timestamp`, `android.sensor.exposureTime`,
`android.sensor.sensitivity`, `android.control.postRawSensitivityBoost`,
`android.sensor.noiseProfile`, `android.sensor.dynamicBlackLevel`,
`android.sensor.dynamicWhiteLevel`, `android.colorCorrection.gains`,
`android.colorCorrection.transform`, `android.sensor.rollingShutterSkew`,
`android.sensor.info.colorFilterArrangement` (characteristics).

The noise profile is Android's: for each CFA channel `(S, O)` with variance `S·x + O`, where `x` is
the signal after black subtraction divided by `white − black`.
