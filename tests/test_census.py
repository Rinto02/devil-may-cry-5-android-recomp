#!/usr/bin/env python3
"""Census test on a synthetic PE built here — no game files involved.
Run: python3 tests/test_census.py   (capstone optional but preferred)"""
import os, struct, sys, tempfile
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "tools"))
import census as census_mod

# .text: func1 @0x1000, func2 right after.
FUNC1 = bytes.fromhex(
    "55"                # push rbp
    "4889e5"            # mov rbp, rsp
    "0fa2"              # cpuid
    "c5f92800"          # vmovapd xmm0, [rax]        (VEX/AVX)
    "f00fc101"          # lock xadd [rcx], eax       (atomic)
    "65488b042530000000"  # mov rax, gs:[0x30]       (TEB access)
    "e801000000"        # call func2 (next+1: skip the ret below? no:)
    "ffd0"              # call rax                   (indirect)
    "c3"                # ret
    "cccc")             # int3 padding
# Fix call target: call is at offset 23, next insn 28, func2 at len(FUNC1).
FUNC1 = bytearray(FUNC1)
struct.pack_into("<i", FUNC1, 24, len(FUNC1) - 28)
FUNC1 = bytes(FUNC1)
FUNC2 = bytes.fromhex("31c0c3")  # xor eax,eax; ret
TEXT = FUNC1 + FUNC2
TEXT = TEXT + b"\xcc" * (0x200 - len(TEXT))


def build_pe():
    """Minimal PE32+ with .text/.rdata/.data, imports, delay imports,
    .pdata with one EH handler. Returns bytes."""
    rdata = bytearray(0x400)
    # Layout inside .rdata (RVA 0x2000):
    #  0x000 import descriptors (4 x 20 + null)
    #  0x064 delay descriptor (32 + null)
    #  0x0A8 ILTs/IATs, names after 0x180
    #  0x300 .pdata entries, 0x330 unwind info
    names = {}
    cursor = [0x180]
    def put_name(s):
        if s in names:
            return names[s]
        off = cursor[0]
        blob = s.encode() + b"\0"
        rdata[off:off + len(blob)] = blob
        cursor[0] += len(blob)
        if cursor[0] % 2:
            cursor[0] += 1
        names[s] = 0x2000 + off
        return names[s]
    def put_hint_name(s):
        off = cursor[0]
        blob = struct.pack("<H", 0) + s.encode() + b"\0"
        rdata[off:off + len(blob)] = blob
        cursor[0] += len(blob)
        if cursor[0] % 2:
            cursor[0] += 1
        return 0x2000 + off
    def put_thunks(fns):
        off = cursor[0]
        cursor[0] += 8 * (len(fns) + 1)
        for i, fn in enumerate(fns):
            struct.pack_into("<Q", rdata, off + i * 8, put_hint_name(fn))
        return 0x2000 + off

    def put_thunk_tables(fns):
        ilt = put_thunks(fns)
        size = 8 * (len(fns) + 1)
        iat_off = cursor[0]
        cursor[0] += size
        ilt_off = ilt - 0x2000
        rdata[iat_off:iat_off + size] = rdata[ilt_off:ilt_off + size]
        return ilt, 0x2000 + iat_off

    dlls = [("KERNEL32.dll", ["CreateThread", "VirtualAlloc",
                              "QueryPerformanceCounter"]),
            ("d3d11.dll", ["D3D11CreateDevice"]),
            ("steam_api64.dll", ["SteamAPI_Init"]),
            ("mystery.dll", ["DoThing"])]
    for i, (dll, fns) in enumerate(dlls):
        ilt, iat = put_thunk_tables(fns)
        struct.pack_into("<IIIII", rdata, i * 20,
                         ilt, 0, 0, put_name(dll), iat)
    # Delay import: xaudio2_9.dll / XAudio2Create (RVA form, attrs=1)
    ilt, iat = put_thunk_tables(["XAudio2Create"])
    struct.pack_into("<IIIII", rdata, 0x64, 1, put_name("xaudio2_9.dll"),
                     0, iat, ilt)
    # .pdata: func1 (EH handler), func2 (plain)
    f1_end = 0x1000 + len(FUNC1)
    f2_begin, f2_end = f1_end, f1_end + len(FUNC2)
    struct.pack_into("<III", rdata, 0x300, 0x1000, f1_end, 0x2000 + 0x330)
    struct.pack_into("<III", rdata, 0x30C, f2_begin, f2_end, 0x2000 + 0x340)
    # Unwind info 1: version 1, flags EHANDLER(1), handler RVA 0x1000
    rdata[0x330] = 1 | (1 << 3)
    struct.pack_into("<I", rdata, 0x334, 0x1000)
    rdata[0x340] = 1  # version 1, no flags

    headers = bytearray(0x200)
    headers[0:2] = b"MZ"
    struct.pack_into("<I", headers, 0x3C, 0x80)
    headers[0x80:0x84] = b"PE\0\0"
    struct.pack_into("<HHIIIHH", headers, 0x84,
                     0x8664, 3, 0x65F00000, 0, 0, 240, 0x0022)
    opt = 0x98
    struct.pack_into("<H", headers, opt, 0x20B)
    struct.pack_into("<I", headers, opt + 16, 0x1000)          # entry
    struct.pack_into("<Q", headers, opt + 24, 0x140000000)     # image base
    struct.pack_into("<I", headers, opt + 56, 0x4000)          # size image
    struct.pack_into("<H", headers, opt + 68, 3)               # subsystem
    struct.pack_into("<I", headers, opt + 108, 16)             # num dirs
    dd = opt + 112
    struct.pack_into("<II", headers, dd + 1 * 8, 0x2000, 100)  # import
    struct.pack_into("<II", headers, dd + 3 * 8, 0x2300, 24)   # exception
    struct.pack_into("<II", headers, dd + 13 * 8, 0x2064, 64)  # delay import
    secs = [(b".text", 0x1000, 0x200, 0x200, 0x60000020),
             (b".rdata", 0x2000, 0x400, 0x400, 0x40000040),
             (b".data", 0x3000, 0x200, 0x800, 0xC0000040)]
    for i, (name, vaddr, raw_size, raw_ptr, chars) in enumerate(secs):
        off = opt + 240 + i * 40
        headers[off:off + len(name)] = name
        struct.pack_into("<IIII", headers, off + 8,
                         raw_size, vaddr, raw_size, raw_ptr)
        struct.pack_into("<I", headers, off + 36, chars)
    data = bytes(headers) + TEXT + bytes(rdata) + bytes(0x200)
    return data


def test_instruction_census_excludes_bind():
    pe = census_mod.PE(build_pe())
    text_sec = next(s for s in pe.sections if s["name"] == ".text")
    bind_code = bytes.fromhex("9090c3")
    bind_offset = len(pe.data)
    pe.data += bind_code
    pe.sections.append(dict(
        name=".bind", vaddr=0x4000, vsize=len(bind_code),
        raw_size=len(bind_code), raw_ptr=bind_offset,
        flags=["execute"]))

    instructions = census_mod.instruction_census(pe, [])
    assert instructions["executable_bytes"] == text_sec["raw_size"], instructions


def test_import_slots_use_iat_not_ilt():
    pe = census_mod.PE(build_pe())
    desc_off = pe.rva2off(pe.dirs["import"][0])
    oft, _, _, _, ft = struct.unpack_from("<IIIII", pe.data, desc_off)

    assert oft != ft, (hex(oft), hex(ft))
    slots = census_mod.parse_import_slots(pe)
    assert slots[0]["name"] == "CreateThread", slots[0]
    assert slots[0]["iat_rva"] == ft, (slots[0], hex(ft))
    assert slots[1]["iat_rva"] == ft + 8, slots[1]
    print("separate ILT/IAT parser test OK")



def test_objdump_iat_reference_parser():
    slots = [
        dict(source="import", name="CreateThread",
             dll="KERNEL32.dll", iat_rva=0x2180),
        dict(source="delay_import", name="XAudio2Create",
             dll="xaudio2_9.dll", iat_rva=0x226c),
    ]
    lines = [
        "140001043: ff 15 37 11 00 00 call qword ptr [rip + 0x1137] # 0x140002180",
        "140001050: 48 8b 05 15 12 00 00 mov rax, qword ptr [rip + 0x1215] # 0x14000226c",
        "140001060: 48 8d 05 19 00 00 00 lea rax, [rip + 0x19] # 0x140001080",
        "140001070: e8 00 00 00 00 call 0x140001075",
    ]
    result = census_mod.parse_objdump_iat_refs(
        lines, slots, 0x140000000,
        [(0x1000, 0x1060, 0), (0x1060, 0x1080, 0)])
    assert result["slots_scanned"] == 2, result
    assert result["referenced_slots"] == 2, result
    assert result["total_references"] == 2, result
    assert result["references"][0]["name"] == "CreateThread", result
    assert result["references"][0]["instruction_rvas"] == ["0x1043"], result
    assert result["references"][0]["function_rvas"] == ["0x1000"], result
    assert result["references"][0]["unique_function_count"] == 1, result
    assert result["references"][0]["callers"] == [
        dict(instruction_rva="0x1043", function_begin_rva="0x1000",
             function_end_rva="0x1060", function_size=0x60)
    ], result
    assert result["references"][1]["name"] == "XAudio2Create", result
    assert result["references"][1]["callers"][0]["function_begin_rva"] == "0x1000", result
    assert result["references"][1]["instruction_rvas"] == ["0x1050"], result
    assert result["references"][1]["function_rvas"] == ["0x1000"], result
    print("objdump IAT reference parser test OK")

def main():
    test_import_slots_use_iat_not_ilt()
    test_objdump_iat_reference_parser()
    with tempfile.NamedTemporaryFile(suffix=".exe", delete=False) as fh:
        fh.write(build_pe())
        path = fh.name
    try:
        r = census_mod.census(path)
    finally:
        os.unlink(path)
    assert r["pe"]["x86_64"] and r["file"]["size"] == 0xA00, r["file"]
    cats = r["api_surface"]["categories"]
    assert cats["dx11"] == 1 and cats["steam"] == 1, cats
    assert cats["xaudio2"] == 1, cats            # delay import found
    assert cats["kernel32.thread"] == 1, cats
    assert cats["kernel32.memory"] == 1, cats
    assert r["api_surface"]["unknown_dlls"] == ["mystery.dll"]
    assert r["imports"]["d3d11.dll"] == ["D3D11CreateDevice"]
    p = r["pdata"]
    assert p["entries"] == 2 and p["eh_handler_functions"] == 1, p
    assert p["distinct_eh_handlers"] == 1, p
    assert r["writable_executable_sections"] == []
    ins = r["instructions"]
    if ins["engine"] == "capstone":
        c = ins["counts"]
        assert c["cpuid_sites"] == 1, c
        assert c["vex_avx"] >= 1, c
        assert c["lock_prefixed"] == 1, c
        assert c["segment_mem_access"] >= 1, c
        assert c["indirect_calls"] == 1, c
        assert c["direct_calls_to_pdata_start"] == 1, c
        print("capstone instruction census OK:", c)
    else:
        print("capstone missing, degraded scan:", ins["counts"])
    md = census_mod.to_markdown(r)
    assert "## API surface" in md and "dx11: 1" in md
    # Degraded mode must label itself, never pose as a real census.
    saved = sys.modules.get("capstone")
    sys.modules["capstone"] = None
    try:
        pe = census_mod.PE(build_pe())
        deg = census_mod.instruction_census(pe, [])
        assert deg["engine"].startswith("degraded"), deg
    finally:
        if saved is not None:
            sys.modules["capstone"] = saved
        else:
            del sys.modules["capstone"]
    test_instruction_census_excludes_bind()
    print("census test OK")


if __name__ == "__main__":
    main()
