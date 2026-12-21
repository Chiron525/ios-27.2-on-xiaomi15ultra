#!/usr/bin/env python3
"""Generate the Xuanyuan Adreno 830 board inputs from stock firmware + DT metadata (or live runtime.dtb).

Supports three modes:
  1. Default with runtime.dtb present in --inputs: verifies runtime.dtb + 4 GPU firmware files
     against android-inputs.json and extracts DT tables live.
  2. Automatic metadata mode (no runtime.dtb in --inputs, or --from-metadata): verifies the 4
     user-extracted Xiaomi 15 Ultra GPU firmware files (gen80000_gmu.bin, gen80000_sqe.fw,
     gen80000_aqe.fw, gen80000_zap.mbn) and renders XuanyuanGpuInputs.h from committed open-source
     xuanyuan-gpu-dt-metadata.json (zero dependency on a live Android /sys/firmware/fdt capture).
  3. --header-only: renders & verifies XuanyuanGpuInputs.h from xuanyuan-gpu-dt-metadata.json
     without requiring firmware binaries (useful for CI/header verification).
"""
import argparse
import hashlib
import json
import runpy
from pathlib import Path

HERE = Path(__file__).resolve().parent
PARSER = HERE / "prepare-pagani-gpu-inputs-25b11097.py"
PARSER_SHA = "8adf18e9fd404a6d8a72ef0f23c5b1342ae59e66db65a8109ee95cb52c4e895b"
METADATA_PATH = HERE / "xuanyuan-gpu-dt-metadata.json"
FIRMWARE = {
    "GMU": "gen80000_gmu.bin",
    "SQE": "gen80000_sqe.fw",
    "AQE": "gen80000_aqe.fw",
    "ZAP": "gen80000_zap.mbn",
}


def digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def load_pins() -> dict:
    entries = json.loads((HERE / "android-inputs.json").read_text(encoding="utf-8"))
    pins = {entry["name"]: entry for entry in entries}
    required = {"runtime.dtb", *FIRMWARE.values()}
    if set(pins) != required or len(entries) != len(required):
        raise ValueError("input manifest must contain one pin per DTB and firmware file")
    return pins


def read_firmware_payloads(directory: Path, pins: dict, allow_unpinned_fw: bool) -> tuple[dict, dict]:
    effective_pins = {k: dict(v) for k, v in pins.items()}
    payloads = {}
    for name in sorted(FIRMWARE.values()):
        path = directory / name
        if not path.is_file():
            raise ValueError(f"missing stock GPU firmware file: {path}")
        payload = path.read_bytes()
        actual_sha = digest(payload)
        if not allow_unpinned_fw and (
            len(payload) != pins[name]["size"] or actual_sha != pins[name]["sha256"]
        ):
            raise ValueError(
                f"{name} failed its size or SHA-256 pin "
                f"(got {len(payload)} bytes / {actual_sha}; pass --allow-unpinned-fw for other HyperOS builds)"
            )
        effective_pins[name]["size"] = len(payload)
        effective_pins[name]["sha256"] = actual_sha
        payloads[name] = payload
    return effective_pins, payloads


def read_dtb_payload(directory: Path, pins: dict, allow_unpinned_dtb: bool) -> tuple[bytes, dict]:
    path = directory / "runtime.dtb"
    payload = path.read_bytes()
    actual_sha = digest(payload)
    if not allow_unpinned_dtb and (
        len(payload) != pins["runtime.dtb"]["size"] or actual_sha != pins["runtime.dtb"]["sha256"]
    ):
        raise ValueError(
            f"runtime.dtb failed its size or SHA-256 pin "
            f"(pass --allow-unpinned-dtb or --from-metadata)"
        )
    pin = dict(pins["runtime.dtb"], size=len(payload), sha256=actual_sha)
    return payload, pin


def extract(fdt, root):
    def find(path):
        return fdt["find"](root, path)

    def referenced(handle):
        return fdt["by_phandle"](root, handle)

    gpu = find("/soc/qcom,kgsl-3d0@3d00000")
    gmu = find("/soc/qcom,gmu@3d37000")
    smmu = find("/soc/kgsl-smmu@3da0000")
    llcc = find("/soc/cache-controller@24800000")
    qfprom = find("/soc/qfprom@221c8000")
    fuse = referenced(gpu.u32("nvmem-cells"))
    zap = referenced(gpu.children["zap-shader"].u32("memory-region"))
    if fuse.parent is not qfprom or gpu.strings("nvmem-cell-names") != ["speed_bin"]:
        raise ValueError("GPU fuse phandle is outside QFPROM or has the wrong name")
    shift, bits = fuse.u32s("bits")
    if shift != 0 or bits != 9:
        raise ValueError("the Adreno830 board ABI expects a nine-bit fuse at bit zero")
    if smmu.u32("#global-interrupts") != 1 or len(smmu.interrupts()) < 5:
        raise ValueError("GPU SMMU needs a global interrupt and at least four context interrupts")

    def stream(node):
        provider, sid, mask = node.u32s("iommus")
        if provider != smmu.u32("phandle") or mask != 0:
            raise ValueError(f"{node.path()}: expected one exact GPU SMMU stream")
        return sid

    iommu = find("/soc/qcom,kgsl-iommu@3da0000")
    return {
        "WINDOW_GPU": gpu.named_reg("kgsl_3d0_reg_memory"),
        "WINDOW_RSCC": gpu.named_reg("rscc"),
        "WINDOW_CX_DBGC": gpu.named_reg("cx_dbgc"),
        "WINDOW_CX_MISC": gpu.named_reg("cx_misc"),
        "WINDOW_GMU": gmu.named_reg("gmu"),
        "WINDOW_GMU_AO": gmu.named_reg("gmu_ao_blk_dec0"),
        "WINDOW_GPUCC": find("/soc/clock-controller@3d90000").reg()[0],
        "WINDOW_GCC": find("/soc/clock-controller@100000").reg()[0],
        "WINDOW_SMMU": smmu.reg()[0],
        "WINDOW_CMD_DB": find("/reserved-memory/aop_cmd_db_region@81c60000").reg()[0],
        "WINDOW_SMEM": find("/reserved-memory/smem_region@81d00000").reg()[0],
        "WINDOW_ZAP": zap.reg()[0],
        "WINDOW_QFPROM": qfprom.reg()[0],
        "WINDOW_LLCC": [llcc.named_reg(name) for name in fdt["LLCC_NAMES"]],
        "CHIP_ID": gpu.u32("qcom,chipid"),
        "IRQ_GPU": gpu.named_interrupt("kgsl_3d0_irq"),
        "IRQ_CX_HOST": gpu.named_interrupt("cx_host_irq"),
        "IRQ_HFI": gmu.named_interrupt("hfi"),
        "IRQ_GMU": gmu.named_interrupt("gmu"),
        "IRQ_SMMU_GLOBAL": smmu.interrupts()[0][0],
        "IRQ_SMMU_CB": [irq for irq, _ in smmu.interrupts()[1:5]],
        "SID_GPU": stream(iommu.children["gfx3d_user"]),
        "SID_LPAC": stream(iommu.children["gfx3d_lpac"]),
        "SID_GMU": stream(gmu),
        "QFPROM_SPEEDBIN_OFFSET": fuse.reg()[0][0],
        "SPEEDBIN_BITS": bits,
    }


def header(fdt, hardware, runtime, pins):
    # Use the same table representation as Pagani. Replace its board identity and provenance.
    soc_id = 618  # /sys/devices/soc0/soc_id on this Xuanyuan
    if soc_id not in runtime["SOC_IDS"]:
        raise ValueError("measured SoC ID missing from the DT metadata")
    normalized = fdt["digest_of"](runtime)
    combined = fdt["digest_of"]({"hardware": hardware, "runtime": runtime})
    source = fdt["render"](
        {name: (value, "Xuanyuan Android DT") for name, value in hardware.items()},
        runtime, combined, normalized,
    )
    declarations = []
    for line in source.splitlines():
        if line.startswith("#define PAGANI_GPU_SOC_ID "):
            declarations.append(f"#define XUANYUAN_GPU_SOC_ID {soc_id}u  // Android soc0")
        elif line.startswith("#define "):
            declarations.append(line.replace("PAGANI_GPU_", "XUANYUAN_GPU_")
                                .replace("; PKX110 keeps only 0x303", ""))
    for kind, name in FIRMWARE.items():
        pin = pins[name]
        data = ", ".join(f"0x{byte:02x}" for byte in bytes.fromhex(pin["sha256"]))
        declarations += [
            f"inline constexpr uint64_t xuanyuan{kind}Length = {pin['size']};",
            f"inline constexpr uint8_t xuanyuan{kind}Sha[32] = {{{data}}};",
        ]
    preamble = [
        "// Generated by prepare-xuanyuan-gpu-inputs.py from the Xuanyuan Android FDT.",
        f"// FDT SHA-256 {pins['runtime.dtb']['sha256']}.",
        "// Interrupts are GIC INTIDs. Power levels ascend from the slowest.",
        "#pragma once",
        "#include <stdint.h>",
    ]
    return "\n".join(preamble + declarations) + "\n"


def load_metadata(metadata_path: Path):
    meta = json.loads(metadata_path.read_text(encoding="utf-8"))
    if meta.get("board") != "xuanyuan" or meta.get("soc_id") != 618:
        raise ValueError(f"unexpected GPU DT metadata in {metadata_path}")
    return meta


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--inputs", type=Path, default=HERE,
                        help="Directory with gen80000_{gmu.bin,sqe.fw,aqe.fw,zap.mbn} (and optional runtime.dtb)")
    parser.add_argument("--metadata", type=Path, default=METADATA_PATH,
                        help="Open-source extracted SM8750/Xuanyuan DT metadata JSON")
    parser.add_argument("--from-metadata", action="store_true",
                        help="Use xuanyuan-gpu-dt-metadata.json instead of parsing runtime.dtb")
    parser.add_argument("--header-only", action="store_true",
                        help="Emit only XuanyuanGpuInputs.h from metadata without firmware files")
    parser.add_argument("--allow-unpinned-dtb", action="store_true",
                        help="Allow parsing a live Xiaomi 15 Ultra runtime.dtb with a different SHA-256")
    parser.add_argument("--allow-unpinned-fw", action="store_true",
                        help="Allow stock GPU firmware files from a different HyperOS revision")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    try:
        if digest(PARSER.read_bytes()) != PARSER_SHA:
            raise ValueError("pinned Pagani FDT parser changed")
        pins = load_pins()
        fdt = runpy.run_path(str(PARSER))
        use_metadata = args.header_only or args.from_metadata or not (args.inputs / "runtime.dtb").is_file()
        payloads = {}
        if args.header_only:
            effective_pins = pins
        else:
            effective_pins, payloads = read_firmware_payloads(args.inputs, pins, args.allow_unpinned_fw)

        if use_metadata:
            meta = load_metadata(args.metadata)
            hardware = meta["hardware"]
            runtime = meta["runtime"]
            effective_pins["runtime.dtb"] = {
                "name": "runtime.dtb",
                "android_path": "/sys/firmware/fdt",
                "size": meta["source_fdt_size"],
                "sha256": meta["source_fdt_sha256"],
            }
            source_mode = "metadata"
        else:
            dtb_bytes, dtb_pin = read_dtb_payload(args.inputs, pins, args.allow_unpinned_dtb)
            effective_pins["runtime.dtb"] = dtb_pin
            root = fdt["read_fdt"](dtb_bytes)
            hardware = extract(fdt, root)
            runtime = fdt["runtime_values"](root)
            source_mode = "runtime.dtb"

        rendered = header(fdt, hardware, runtime, effective_pins)
        if use_metadata and not args.allow_unpinned_fw:
            expected_hdr_sha = meta.get("header_sha256")
            actual_hdr_sha = digest(rendered.encode("utf-8"))
            if expected_hdr_sha and actual_hdr_sha != expected_hdr_sha:
                raise ValueError(f"rendered XuanyuanGpuInputs.h digest mismatch: {actual_hdr_sha} != {expected_hdr_sha}")
    except (OSError, ValueError) as error:
        parser.exit(1, f"GPU inputs: {error}\n")

    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / "XuanyuanGpuInputs.h").write_text(rendered, encoding="utf-8", newline="\n")
    if not args.header_only:
        assembly = [".section __DATA_CONST,__const"]
        for kind, name in FIRMWARE.items():
            image = args.out / name
            image.write_bytes(payloads[name])
            assembly += [".p2align 12", f".globl _xuanyuan{kind}Bytes", f"_xuanyuan{kind}Bytes:",
                         f".incbin {json.dumps(str(image.resolve()))}"]
        (args.out / "XuanyuanGpuFirmware.S").write_text("\n".join(assembly) + "\n", encoding="utf-8", newline="\n")
    report = {
        "source_mode": source_mode,
        "hardware": hardware,
        "runtime": runtime,
        "pins": effective_pins,
        "header_sha256": digest(rendered.encode("utf-8")),
        "soc_id": 618,
    }
    (args.out / "gpu-inputs.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8", newline="\n")
    if args.header_only:
        print("PASS: XuanyuanGpuInputs.h verified from open-source DT metadata (no runtime.dtb required)")
    elif use_metadata:
        print("PASS: Xuanyuan DT metadata and four stock GPU firmware images verified; six board power bins generated")
    else:
        print("PASS: Xuanyuan DTB and four firmware images verified; six board power bins generated")


if __name__ == "__main__":
    main()
