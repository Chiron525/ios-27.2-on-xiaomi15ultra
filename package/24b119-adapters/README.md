# xuanyuan display and HID on iPadOS 27.0.1 (24A446)

The board uses the firmware GOP framebuffer and the xuanyuan PMIC power key. Both drivers reuse the retained 24A446 kext classes. The adapter builder verifies the original kernelcache, the native IOService prefix, the immediately used code targets and the arm64e vtable slots before making the archive. The class initializers run after their original superclasses register.

Run in the project WSL environment with the 24A446 kernelcache and RELEASE fileset reference already built.

```sh
bash sm8750-boot/storage/build-storage-kernel.sh runtime
bash sm8750-boot/storage/build-storage-kernel.sh runtime-adapters
bash sm8750-boot/storage/check-runtime-prelink.sh RUN_NAME runtime-adapters
```

Reuse the existing `runtime` build if its XNU compile recipe and saved native ABI kernel are available. The adapter build writes `kernel.storage-runtime-adapters-native.macho`. The prelink check records the board diagnostic collection and then independently checks the same full set of 39 bundles in strict mode.

The display lifecycle probe uses `offline-mobile-graphics-load=1 offline-legacy-register=1 offline-legacy-phase=4`. The physical key probe uses `xpk=1`. These options apply to a qualified image. The current strict check stops on four Image4 references that require the 24A446 Trusted Execution Monitor (TXM) interface. Display registration, the physical key, APFS mount and launchd still need hardware verification.

AppleARMPlatform uses the generated DriverKit `CallPlatformFunction` RPC. The receiver requires a platform DriverKit server and a registered typed handler for a local service. The sleep entry can reach the ArmCpu timer-backed wake path when explicitly enabled and PSCI advertises CPU_OFF and CPU_ON. System sleep remains guarded by IOPMrootDomain until the hook is installed. The RPC and sleep/wake paths still need device tests.
