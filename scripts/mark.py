import argparse
import hashlib
import importlib.util
import json
import struct
import tempfile
from pathlib import Path

from kc_image import Image, scan

parser = argparse.ArgumentParser()
parser.add_argument("source", type=Path)
parser.add_argument("native", type=Path)
parser.add_argument("audit", type=Path)
parser.add_argument("probe_tool", type=Path)
parser.add_argument("output", type=Path)
parser.add_argument("--checkpoint")
parser.add_argument("--before", action="store_true")
parser.add_argument("--caller", default="_kernel_bootstrap_thread")
parser.add_argument("--trap-only", action="store_true")
parser.add_argument("--occurrence", type=int)
parser.add_argument("--raw-patch", action="append", default=[], metavar="NATIVE_ADDR=WORD")
parser.add_argument("--cave-asm", action="append", default=[], metavar="FILE",
                    help="assemble FILE as the probe body; use --cave-at to replace that instruction")
parser.add_argument("--cave-at", action="append", default=[], metavar="NATIVE_ADDR")
parser.add_argument("--cond-goto", metavar="NATIVE_ADDR=WORD",
                    help="when --match holds, branch to --goto-dest instead of replaying WORD")
parser.add_argument("--goto-dest", metavar="0xVA")
parser.add_argument("--cond-reset", action="append", default=[], metavar="NATIVE_ADDR=WORD",
                    help="immediate reset at NATIVE_ADDR only when --match holds; WORD is the displaced instruction")
parser.add_argument("--reset-at", action="append", default=[], metavar="NATIVE_ADDR")
parser.add_argument("--match", metavar="REG=VALUE",
                    help="only fire when REG equals VALUE at the site; otherwise run the call normally")
args = parser.parse_args()

spec = importlib.util.spec_from_file_location("probe", args.probe_tool)
probe = importlib.util.module_from_spec(spec)
spec.loader.exec_module(probe)
raw = args.source.read_bytes()
native = Image(args.native.read_bytes())
report = json.loads(args.source.with_suffix(".json").read_bytes())
assert hashlib.sha256(raw).hexdigest() == report["candidate_sha256"]
assert hashlib.sha256(native.data).hexdigest() == report["inputs"]["native_sha256"]
assert not report["missing"] and len(report["stubbed"]) == 1
collection = Image(raw)
entry = collection.entries["com.apple.kernel"][1]
member = Image(raw, entry)
symbols = {name: va for va, names in native.symbols().items() for name in names}
segment = report["statistics"]["segment_layout"]["__TEXT_EXEC"]
offset = int(segment["new"], 16) - int(segment["old"], 16)
def relocated(address):
    assert native.section(address)["segment"] == "__TEXT_EXEC"
    destination = address + offset
    # The prelink rewrites ADRP page offsets for the collection layout, so the 16 bytes leading
    # into a site may differ in ADRP immediates only. Everything else must still match.
    for index in range(0, 16, 4):
        before = native.read(address + index, 4)
        after = member.read(destination + index, 4)
        if before == after:
            continue
        native_word = struct.unpack("<I", before)[0]
        collection_word = struct.unpack("<I", after)[0]
        assert native_word & 0x9F000000 == 0x90000000 and collection_word & 0x9F000000 == 0x90000000, (
            hex(address + index), before.hex(), after.hex())
    return destination

slide = int(report["collection_slide"], 16)
slots = [int(row["pointer_slot"], 16) + slide for row in json.loads(args.audit.read_bytes())["chained_fixups"]]
stub = relocated(symbols[report["stub_symbol"]])
fixups = collection.fixups()
assert len(slots) == 4 and len(set(slots)) == 4
assert all(fixups[slot][0] == stub and fixups[slot][1] for slot in slots)

entry_va = relocated(probe.unixthread_pc(native.data))
assert probe.unixthread_pc(raw) == entry_va
result = bytearray(raw)
annotations = []
def write_site(site, cave, code, mode, callee=None, occurrence=None, occurrences=None):
    assert len(code) <= 0xc0 and not any(member.read(cave, 0xc0))
    index = member.offset(cave, len(code))
    assert result[index:index + len(code)] == bytes(len(code))
    result[index:index + len(code)] = code
    word = probe.branch(site, cave)
    struct.pack_into("<I", result, member.offset(site, 4), word)
    annotations.append(dict(address=hex(site), cave=hex(cave), bytes=len(code), mode=mode,
                          callee=callee, occurrence=occurrence, occurrences=occurrences))


with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    if not args.checkpoint or args.trap_only:
        cave = entry_va + 0xd8
        body = probe.assemble(probe.RESET_BEFORE, cave, {}, work)
        assert member.read(stub, 4) == struct.pack("<I", 0xd503237f)
        write_site(stub + 4, cave, body, "authenticated Image4 unresolved trap, immediate non-returning reset")
    if args.cave_asm:
        assert len(args.cave_at) == len(args.cave_asm), "--cave-asm needs a matching --cave-at"
        for index, (asm_path, at) in enumerate(zip(args.cave_asm, args.cave_at)):
            address = int(at, 16)
            assert native.section(address)["segment"] == "__TEXT_EXEC"
            site = address + offset
            cave = entry_va + 0x198 + 0x168 * index
            source = Path(asm_path).read_text()
            body = probe.assemble(source, cave, {"target": site + 4}, work)
            write_site(site, cave, body, "cave %s at %s" % (asm_path, at))
    if args.cond_goto:
        assert args.match and args.goto_dest, "--cond-goto needs --match and --goto-dest"
        address_text, word_text = args.cond_goto.split("=", 1)
        address = int(address_text, 16)
        assert native.section(address)["segment"] == "__TEXT_EXEC"
        site = address + offset
        assert native.read(address, 4) == member.read(site, 4), (hex(address),)
        reg, value = args.match.split("=", 1)
        assert reg[0] in "xwm" and reg[1:].isdigit(), reg
        if reg.startswith("m"):
            load, cmp_left, dst = f"ldr x9, [sp, #{int(reg[1:])}]\n  ldr x10, ={value}", "x9", "x10"
        elif reg.startswith("w"):
            load, cmp_left, dst = f"ldr w9, ={value}", reg, "w9"
        else:
            load, cmp_left, dst = f"ldr x9, ={value}", reg, "x9"
        cave = entry_va + 0x198
        source = """
.text
.global _start
_start:
  {load}
  cmp {cmp_left}, {dst}
  b.ne 1f
  .word {word}
  b dest
1:
  .word {word}
  b target
.ltorg
""".format(value=value, load=load, dst=dst, cmp_left=cmp_left, word=word_text)
        body = probe.assemble(source, cave, {"target": site + 4, "dest": int(args.goto_dest, 16)}, work)
        write_site(site, cave, body, "cond goto %s (%s=%s) -> %s" % (args.cond_goto, reg, value, args.goto_dest))
    for spec in args.cond_reset:
        assert args.match, "--cond-reset needs --match"
        address_text, word_text = spec.split("=", 1)
        address = int(address_text, 16)
        assert native.section(address)["segment"] == "__TEXT_EXEC"
        site = address + offset
        assert native.read(address, 4) == member.read(site, 4), (hex(address),)
        reg, value = args.match.split("=", 1)
        assert reg[0] in "xwm" and reg[1:].isdigit() and 0 <= int(reg[1:]) <= 255, reg
        if reg.startswith("m"):
            assert reg[1:].isdigit(), reg
            load, cmp_left, dst = f"ldr x9, [sp, #{int(reg[1:])}]\n  ldr x10, ={value}", "x9", "x10"
        elif reg.startswith("w"):
            load, cmp_left, dst = f"ldr w9, ={value}", reg, "w9"
        else:
            load, cmp_left, dst = f"ldr x9, ={value}", reg, "x9"
        cave = entry_va + 0x198
        source = """
.text
.global _start
_start:
  {load}
  cmp {cmp_left}, {dst}
  b.ne 1f
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
2:
  b 2b
1:
  .word {word}
  b target
.ltorg
""".format(value=value, reg=reg, word=word_text, load=load, dst=dst, cmp_left=cmp_left)
        body = probe.assemble(source, cave, {"target": site + 4}, work)
        write_site(site, cave, body, "cond reset (%s=%s) at %s" % (reg, value, spec))
    for spec in args.reset_at:
        address = int(spec, 16)
        assert native.section(address)["segment"] == "__TEXT_EXEC"
        site = address + offset
        cave = entry_va + 0x258
        body = probe.assemble(probe.RESET_BEFORE, cave, {}, work)
        write_site(site, cave, body, "immediate reset at " + spec)
    for spec in args.raw_patch:
        address_text, word_text = spec.split("=", 1)
        # Same __TEXT_EXEC shift as relocated(), but without the 16-byte equality check:
        # the prelink rewrites adrp page offsets next to these sites.
        address = int(address_text, 16)
        assert native.section(address)["segment"] == "__TEXT_EXEC"
        site = address + offset
        assert native.read(address, 4) == member.read(site, 4), (hex(address), native.read(address, 4).hex(), member.read(site, 4).hex())
        struct.pack_into("<I", result, member.offset(site, 4), int(word_text, 16))
        annotations.append(dict(address=hex(site), cave=None, bytes=4, mode="raw patch " + spec,
                              callee=None, occurrence=None, occurrences=None))
    if args.checkpoint:
        caller = symbols[args.caller]
        next_symbol = min(address for address in symbols.values() if address > caller)
        caller_va, callee = relocated(caller), relocated(symbols[args.checkpoint])
        candidates = [(site, dest) for site, dest, link in scan(member.read(caller_va, next_symbol - caller), caller_va)[0] if dest == callee and link]
        if args.occurrence is None:
            assert len(candidates) == 1, candidates
            occurrence_hit = 1
            site, dest = candidates[0]
        else:
            assert 1 <= args.occurrence <= len(candidates), (len(candidates), args.occurrence)
            occurrence_hit = args.occurrence
            site, dest = candidates[args.occurrence - 1]
        cave = entry_va + 0x198
        if args.match:
            reg, value = args.match.split("=", 1)
            assert reg[0] in "xwm" and reg[1:].isdigit() and 0 <= int(reg[1:]) <= 255, reg
            if reg.startswith("m"):
                assert reg[1:].isdigit(), reg
                load, cmp_left, dst = f"ldr x9, [sp, #{int(reg[1:])}]\n  ldr x10, ={value}", "x9", "x10"
            elif reg.startswith("w"):
                load, cmp_left, dst = f"ldr w9, ={value}", reg, "w9"
            else:
                load, cmp_left, dst = f"ldr x9, ={value}", reg, "x9"
            if args.before:
                source = """
.text
.global _start
_start:
  {load}
  cmp {cmp_left}, {dst}
  b.ne 1f
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
2:
  b 2b
1:
  bl callee
  b target
.ltorg
""".format(value=value, reg=reg, load=load, dst=dst, cmp_left=cmp_left)
            else:
                source = """
.text
.global _start
_start:
  {load}
  cmp {cmp_left}, {dst}
  b.ne 1f
  bl callee
  mrs x1, cntpct_el0
  ldr x2, ={ticks}
  add x2, x1, x2
2:
  mrs x1, cntpct_el0
  cmp x1, x2
  b.lo 2b
  movz w0, #0x0009
  movk w0, #0x8400, lsl #16
  mov x1, xzr
  mov x2, xzr
  mov x3, xzr
  smc #0
3:
  b 3b
1:
  bl callee
  b target
.ltorg
""".format(value=value, reg=reg, ticks=9 * probe.TIMEBASE, load=load, dst=dst, cmp_left=cmp_left)
        else:
            source = probe.RESET_BEFORE if args.before else probe.SOURCES[4].format(ticks=9 * probe.TIMEBASE)
        body = probe.assemble(source, cave, {"callee": callee, "target": site + 4}, work)
        mode = (("match %s " % args.match) if args.match else ("before " if args.before else "after (9 sec) ")) + args.checkpoint
        write_site(site, cave, body, mode, args.checkpoint, occurrence_hit, len(candidates))

updated = Image(bytes(result))
assert all(updated.fixups()[slot] == fixups[slot] for slot in slots)
assert updated.entries == collection.entries
assert len(result) == len(raw)
args.output.write_bytes(result)
report["diagnostic_probe"] = dict(archived_uninstrumented_kernel_sha256=report["candidate_sha256"],
                                  sites=annotations, image4_authenticated_slots=[hex(v) for v in slots])
report["candidate_sha256"] = hashlib.sha256(result).hexdigest()
args.output.with_suffix(".json").write_text(json.dumps(report, indent=2) + "\n")
for row in annotations:
    print(row)
