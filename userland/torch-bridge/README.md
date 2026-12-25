# TorchBridge (Boot 444)

`TorchBridge_wave73.m` is compiled directly into `/usr/lib/UniXNUAppSync.dylib` alongside `AppSync_24B119.m` and `SensorsBridge_wave77.m` via:

```bash
python3 userland/appsync/build_appsync_24b119.py \
    --unixnu /path/to/UniXNU \
    --sdk /path/to/iPhoneOS.sdk \
    --out out-appsync
```

To enable the Control Center / Lock Screen flashlight on iOS 27.2 (`24B119`):
1. Inject `LC_LOAD_DYLIB /usr/lib/UniXNUAppSync.dylib` into your locally extracted 24B119 `/usr/libexec/cameracaptured` and ad-hoc re-sign preserving its Apple identifier & entitlements (`build_appsync_24b119.py --patch-stock <path/to/cameracaptured>`).
2. In your locally extracted `xpc/launchd.plist`, keep `com.apple.cameracaptured` enabled with `RunAtLoad = false` and only its flashlight Mach service active (preventing CAMSS camera startup crashes while serving torch requests to `XuanyuanTorch.cpp`).
