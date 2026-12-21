#!/usr/bin/env python3
"""Generate the Xuanyuan Adreno 830 board inputs from the pinned Android capture."""
import argparse
import hashlib
import json
import runpy
from pathlib import Path

HERE = Path(__file__).resolve().parent
PARSER = HERE / "prepare-pagani-gpu-inputs-25b11097.py"
PARSER_SHA = "8adf18e9fd404a6d8a72ef0f23c5b1342ae59e66db65a8109ee95cb52c4e895b"
FIRMWARE = {
    "GMU": "gen80000_gmu.bin",
    "SQE": "gen80000_sqe.fw",
    "AQE": "gen80000_aqe.fw",
    "ZAP": "gen80000_zap.mbn",
}


def digest(data):
    return hashlib.sha256(data).hexdigest()


def read_verified(directory):
    entries = json.loads((HERE / "android-inputs.json").read_text())
    pins = {entry["name"]: entry for entry in entries}
    required = {"runtime.dtb", *FIRMWARE.values()}
    if set(pins) != required or len(entries) != len(required):
        raise ValueError("input manifest must contain one pin per DTB and firmware file")
    payloads = {}
    for name in sorted(required):
        payload = (directory / name).read_bytes()
        if len(payload) != pins[name]["size"] or digest(payload) != pins[name]["sha256"]:
            raise ValueError(f"{name} failed its size or SHA-256 pin")
        payloads[name] = payload
    return pins, payloads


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
        raise ValueError("measured SoC ID missing from the captured DTB")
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--inputs", type=Path, default=HERE)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    try:
        if digest(PARSER.read_bytes()) != PARSER_SHA:
            raise ValueError("pinned Pagani FDT parser changed")
        pins, payloads = read_verified(args.inputs)
        fdt = runpy.run_path(str(PARSER))
        root = fdt["read_fdt"](payloads["runtime.dtb"])
        hardware = extract(fdt, root)
        runtime = fdt["runtime_values"](root)
        rendered = header(fdt, hardware, runtime, pins)
    except (OSError, ValueError) as error:
        parser.exit(1, f"GPU inputs: {error}\n")
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / "XuanyuanGpuInputs.h").write_text(rendered)
    # Emit the bytes that passed the pins, so the assembler consumes the verified snapshot.
    assembly = [".section __DATA_CONST,__const"]
    for kind, name in FIRMWARE.items():
        image = args.out / name
        image.write_bytes(payloads[name])
        assembly += [".p2align 12", f".globl _xuanyuan{kind}Bytes", f"_xuanyuan{kind}Bytes:",
                     f".incbin {json.dumps(str(image.resolve()))}"]
    (args.out / "XuanyuanGpuFirmware.S").write_text("\n".join(assembly) + "\n")
    report = {"hardware": hardware, "runtime": runtime, "pins": pins,
              "header_sha256": digest(rendered.encode()), "soc_id": 618}
    (args.out / "gpu-inputs.json").write_text(json.dumps(report, indent=2) + "\n")
    print("PASS: Xuanyuan DTB and four firmware images verified; six board power bins generated")


if __name__ == "__main__":
    main()
