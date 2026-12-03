# Face HAL

AIDL implementation of `android.hardware.biometrics.face` (version 3, `IFace/default`) for devices with a single 2D RGB front camera and the SenseTime face matcher (`libstfaceunlockppl.so`) of the stock firmware. The HAL owns the camera and streams the enrollment preview into the surface provided by the framework, so no companion application is required.

The sensor strength is `SensorStrength.WEAK`. The hardware has no depth or infrared sensor and no secure-world matcher. The HAL adds a kernel-backed security layer and a presentation-attack layer on top of the matcher.

## Components

| Component | Function |
|-----------|----------|
| Matcher | SenseTime `libstfaceunlockppl.so`, taken from the stock vendor partition together with `/vendor/media/license.lic` |
| HAL | Camera ownership, enrollment, authentication, lockout, template storage |
| Kernel module | `tran_faceguard` (`/dev/tran_faceguard`): liveness attestation, lockout, sealed storage |
| Presentation-attack layer | `pad/` and `Antispoof.*`: liveness and second recognizer on the matcher result |

## Interface

| | |
|-|-|
| HAL | `android.hardware.biometrics.face` (AIDL, version 3), instance `default` |
| Binary | `/vendor/bin/hw/android.hardware.biometrics.face-service.X6837` |
| Init service | `vendor.face-hal-X6837`, class `late_start`, user `system`, groups `system camera` |
| Stock path | `/vendor/bin/hw/android.hardware.biometrics.face@1.0-service.example` (symlink to the binary) |
| Camera | `ro.vendor.face.camera_id`, default `1` |
| Models | `/vendor/etc/face/models/*.nn` |
| SELinux domain | `hal_face_default` |

The SenseTime license is bound to the `argv[0]` seen by the matcher. `face-service.rc` therefore starts the binary through the stock path, which `Android.bp` installs as a symlink.

The framework passes the preview as a `NativeHandle`, which is the interface of version 3. The sensor must not be listed in `config_biometric_sensors`, and `config_face_enroll_hal_owns_camera` must be `true`.

## Repository layout

```
Android.bp             Service binary and symlink
face-service.rc        init service definition
face-service.xml       VINTF fragment
main.cpp               Service entry point
Face.{h,cpp}           IFace implementation and sensor properties
Session.{h,cpp}        Enrollment, authentication and cancellation sessions
FaceCamera.{h,cpp}     Camera2 NDK capture
StEngine.{h,cpp}       Interface to the SenseTime matcher
FaceGuard.{h,cpp}      Client of /dev/tran_faceguard
Lockout.{h,cpp}        Failed attempt counter
TemplateStore.{h,cpp}  Sealed template storage
Antispoof.{h,cpp}      Presentation-attack policy
LightProbe.{h,cpp}     Screen light response check
tran_faceguard_uapi.h  Kernel interface
pad/                   Inference engine, face detector, models, conversion tool
```

## Integration

1. Clone the repository into the source tree:

```
git clone https://github.com/mmetem55/android_vendor_face vendor/face
```

2. Extract `libstfaceunlockppl.so` and `/vendor/media/license.lic` from the stock vendor partition and provide `libstfaceunlockppl` as a vendor prebuilt module.

3. Add the HAL and the models to the device makefile:

```
PRODUCT_PACKAGES += android.hardware.biometrics.face-service.X6837

PRODUCT_COPY_FILES += \
    vendor/face/pad/models/fas_v2.nn:$(TARGET_COPY_OUT_VENDOR)/etc/face/models/fas_v2.nn \
    vendor/face/pad/models/fas_v1se.nn:$(TARGET_COPY_OUT_VENDOR)/etc/face/models/fas_v1se.nn \
    vendor/face/pad/models/mbf.nn:$(TARGET_COPY_OUT_VENDOR)/etc/face/models/mbf.nn
```

4. Build and load the kernel module `tran_faceguard`. It depends on the front camera sensor driver (`imgsensor_hw_power`) and must be loaded after it. Without the module the HAL uses in-process lockout and an unsealed template.

5. Add the SELinux policy for `hal_face_default`: camera access through `cameraserver`, gralloc, the `tran_faceguard` device node and read access to the model files.

## Security

### Kernel (`tran_faceguard`)

The device node accepts only the HAL: user `system`, a verified executable path on a read-only filesystem, and SELinux.

* **Liveness attestation**: A session is opened before the camera. The kernel issues an HMAC-SHA256 over the operation id and the sensor counters only if the front sensor was powered up after the session began and is still streaming. A match without attestation is discarded as a spoof. The MAC is used as the authentication token MAC.
* **Lockout**: Failures are counted in the kernel and survive HAL restarts. Five failures lock the sensor for 30 seconds, repeating. Twenty failures lock it until the credential is reset. No session is granted while locked out.
* **Sealed templates**: The matcher template exists in plain form only in tmpfs (`/mnt/vendor/face_ram`). Flash holds `template.sealed`, encrypted with AES-256-GCM using a key derived with HKDF-SHA256 from SoC eFuse data. The key does not leave the kernel; the template is bound to the device and the user.
* **Sensor audit**: Front sensor power events under `/sys/kernel/tran_faceguard/` (`front_in_use`, `front_stats`, `camera_stats`).

### HAL

* Matcher mode is "attention required" (`Feature.REQUIRE_ATTENTION`); the matcher anti-spoof stage is enabled.
* A match must be confirmed by a second matching frame from a different capture at least 120 ms later. Bit-identical consecutive frames abort the attempt as a spoof.
* No image is written to storage and frame buffers are wiped after use.
* Enrollment requires a credential HAT with the challenge of the session, is attested like an authentication, and leaves no template when it fails or is cancelled.

## Presentation-attack layer

Every attempt accepted by the matcher must also pass:

| Check | Description | Default |
|-------|-------------|---------|
| Liveness | MiniFASNetV2 and MiniFASNetV1SE (Apache-2.0, Silent-Face-Anti-Spoofing), mean real-face probability of the two confirm frames | `>= 0.30`, no single frame `< 0.15` |
| Second recognizer | MobileFaceNet embedding compared by cosine similarity with the sealed enrollment embeddings (`embed.sealed`) | `>= 0.28` |
| Enrollment | Enrollment is refused when the frames do not pass the liveness check | |

The face box and landmarks come from libfacedetection (BSD-3-Clause). The frame is rotated upright first (`pad_rot`, default 3 quarter turns). Faces enrolled before the layer was added have no embeddings and must be enrolled again.

If the models are missing the HAL runs with the matcher only and logs an error.

### Light probe

`LightProbe` raises the backlight for about one second while the face is matched, with the exposure locked, and compares the luminance of the face region before and at the top of the ramp. A real face receives the screen light in proportion to the luminance step and the inverse square of the distance; a face shown on a screen does not. The probe is off by default and requires the `sysfs_leds` rule of `hal_face_default`.

### Properties

| Property | Values | Default |
|----------|--------|---------|
| `persist.vendor.face.pad` | `enforce`, `log`, `off` | `enforce` |
| `persist.vendor.face.pad_live_min` | liveness threshold | `0.30` |
| `persist.vendor.face.pad_emb_min` | cosine threshold | `0.28` |
| `persist.vendor.face.pad_rot` | quarter turns of the camera frame | `3` |
| `persist.vendor.face.pad_models` | model directory override | `/vendor/etc/face/models` |
| `persist.vendor.face.pad_light` | `off`, `log`, `enforce` | `off` |
| `persist.vendor.face.pad_light_k`, `pad_light_ratio`, `pad_light_gap` | light probe model parameters | `1.95e-3`, `0.5`, `0.05` |
| `persist.vendor.face.pad_calib`, `pad_label` | write scores only to `facedata/pad_calib.csv` | off |
| `ro.vendor.face.camera_id` | camera id of the front sensor | `1` |

## Third-party components

| Component | Use | Source | License |
|-----------|-----|--------|---------|
| Silent-Face-Anti-Spoofing (MiniFASNetV2, MiniFASNetV1SE) | Liveness models `fas_v2.nn`, `fas_v1se.nn` | [minivision-ai/Silent-Face-Anti-Spoofing](https://github.com/minivision-ai/Silent-Face-Anti-Spoofing) | Apache-2.0 (`pad/third_party/LICENSE.Silent-Face-Anti-Spoofing`) |
| libfacedetection | Face box and landmarks, `pad/third_party/libfacedetection` | [ShiqiYu/libfacedetection](https://github.com/ShiqiYu/libfacedetection), Copyright (c) 2015-2019 Shiqi Yu | BSD-3-Clause (`pad/third_party/libfacedetection/LICENSE`) |
| InsightFace `w600k_mbf` (MobileFaceNet) | Second recognizer `mbf.nn` | [deepinsight/insightface](https://github.com/deepinsight/insightface) | Pre-trained weights for non-commercial research use only |
| SenseTime face matcher | `libstfaceunlockppl.so`, `license.lic` | Stock vendor partition of the device | Proprietary, not part of this repository |

The ONNX models are converted to the `.nn` format of the inference engine in `pad/Nn.*` by `pad/tools/onnx2nn.py`. The InsightFace weights must be replaced before a build is distributed.

## Tested device

| | |
|-|-|
| Device | Infinix Hot 40 Pro (X6837) |
| Chipset | Mediatek Helio G99 (mt6789) |
| Front camera | Galaxycore GC32E1 |
| Android | LineageOS 24.0 Android 17 |
| Kernel | 6.12.92-android16-6-4k |

## License

Licensed under the Apache License, Version 2.0. See [LICENSE](LICENSE). Third-party components keep their own licenses, listed above.
