#!/usr/bin/env python3
"""DMC5 static-recompilation census (M1).

Run on YOUR OWN copy of DevilMayCry5.exe, on your phone (Termux) or PC.
Output is metadata only: hashes, section/import/API names, counts and
statistics. No code bytes, no strings from the game, no assets are
printed, so the JSON/Markdown report is safe to share.

What it censuses:
  * PE header, sections (size/entropy/flags), data directories
  * imports + delay imports, categorised by API surface (DX11, DXGI,
    XAudio2, Win32 threads/files/memory, Steam, ...)
  * exports, TLS callbacks, relocations, load config (Guard CF),
    debug/CodeView identity (PDB basename only)
  * .pdata function boundaries: count, size distribution, coverage,
    unwind/EH handler surface
  * instruction census of the executable `.text` section only (needs
    `capstone`; other executable sections such as `.bind` are excluded;
    without it a clearly-labelled degraded byte-pattern scan runs):
    VEX/EVEX (AVX/AVX2/AVX-512), FMA, BMI, SSE, lock-prefixed atomics,
    GS-segment (TLS/TEB) accesses, cpuid/rdtsc/syscall sites,
    indirect branches, direct-call target coverage of .pdata

Usage:
  python3 tools/census.py DevilMayCry5.exe                 # JSON to stdout
  python3 tools/census.py DevilMayCry5.exe --md report.md  # + Markdown
  python3 tools/census.py DevilMayCry5.exe --no-insns      # PE/API only
"""
import argparse, bisect, collections, hashlib, json, math, re, struct, subprocess, sys

DIR_NAMES = ["export", "import", "resource", "exception", "certificate",
             "reloc", "debug", "architecture", "globalptr", "tls",
             "load_config", "bound_import", "iat", "delay_import", "clr"]
SECTION_FLAGS = [(0x20000000, "execute"), (0x40000000, "read"),
                 (0x80000000, "write"), (0x00000020, "code"),
                 (0x00000040, "initialized_data"),
                 (0x00000080, "uninitialized_data")]

API_CATEGORIES = {
    "d3d11.dll": "dx11", "d3d12.dll": "dx12", "dxgi.dll": "dxgi",
    "d3dcompiler_47.dll": "d3dcompiler", "d3dcompiler_43.dll": "d3dcompiler",
    "xaudio2_9.dll": "xaudio2", "xaudio2_8.dll": "xaudio2",
    "xaudio2_7.dll": "xaudio2", "xinput1_4.dll": "xinput",
    "xinput1_3.dll": "xinput", "xinput9_1_0.dll": "xinput",
    "steam_api64.dll": "steam", "steam_api.dll": "steam",
    "ws2_32.dll": "network", "wininet.dll": "network",
    "winhttp.dll": "network", "bcrypt.dll": "crypto",
    "crypt32.dll": "crypto", "advapi32.dll": "win32_registry_security",
    "shell32.dll": "win32_shell", "ole32.dll": "com",
    "oleaut32.dll": "com", "rpcrt4.dll": "com",
    "setupapi.dll": "win32_devices", "hid.dll": "input_hid",
    "dinput8.dll": "input_dinput", "winmm.dll": "winmm",
    "dsound.dll": "dsound", "mfplat.dll": "media_foundation",
    "mf.dll": "media_foundation", "mfreadwrite.dll": "media_foundation",
    "dwrite.dll": "text_dwrite", "d2d1.dll": "direct2d",
    "vcruntime140.dll": "crt", "vcruntime140_1.dll": "crt",
    "msvcp140.dll": "crt_cpp", "ucrtbase.dll": "crt",
    "api-ms-win-crt-runtime-l1-1-0.dll": "crt",
}
KERNEL_HINTS = [
    ("thread", ("thread", "fiber", "tls", "fls")),
    ("sync", ("mutex", "semaphore", "event", "criticalsection",
              "srwlock", "conditionvariable", "waitfor", "interlocked")),
    ("memory", ("virtualalloc", "virtualfree", "virtualprotect",
                "heap", "globalalloc", "localalloc", "mapview",
                "createfilemapping")),
    ("file_io", ("createfile", "readfile", "writefile", "findfirst",
                 "findnext", "getfile", "setfile", "deletefile",
                 "createdirectory", "getcurrentdirectory")),
    ("timing", ("queryperformance", "gettickcount", "sleep",
                "getsystemtime", "queryunbiased")),
    ("module_loader", ("loadlibrary", "getprocaddress", "freelibrary",
                       "getmodulehandle")),
    ("exceptions", ("raiseexception", "rtlunwind", "rtlvirtualunwind",
                    "setunhandledexceptionfilter", "addvectored")),
    ("process", ("createprocess", "exitprocess", "terminateprocess",
                 "getcurrentprocess", "openprocess")),
]


def entropy(buf):
    if not buf:
        return 0.0
    counts = collections.Counter(buf)
    n = len(buf)
    return -sum((c / n) * math.log2(c / n) for c in counts.values())


class PE:
    def __init__(self, data):
        self.data = data
        if data[:2] != b"MZ":
            raise ValueError("not a PE file (no MZ)")
        self.pe_off = self.u32(0x3C)
        if data[self.pe_off:self.pe_off + 4] != b"PE\0\0":
            raise ValueError("not a PE file (no PE signature)")
        (self.machine, self.nsec, self.timestamp, _, _,
         self.opt_size, self.characteristics) = struct.unpack_from(
            "<HHIIIHH", data, self.pe_off + 4)
        self.opt = self.pe_off + 24
        self.magic = self.u16(self.opt)
        self.is64 = self.magic == 0x20B
        if self.is64:
            self.image_base = self.u64(self.opt + 24)
            self.entry_rva = self.u32(self.opt + 16)
            self.size_of_image = self.u32(self.opt + 56)
            self.subsystem = self.u16(self.opt + 68)
            self.dll_characteristics = self.u16(self.opt + 70)
            dd = self.opt + 112
        else:
            self.image_base = self.u32(self.opt + 28)
            self.entry_rva = self.u32(self.opt + 16)
            self.size_of_image = self.u32(self.opt + 56)
            self.subsystem = self.u16(self.opt + 68)
            self.dll_characteristics = self.u16(self.opt + 70)
            dd = self.opt + 96
        self.dirs = {}
        for i, name in enumerate(DIR_NAMES):
            rva, size = struct.unpack_from("<II", data, dd + i * 8)
            if rva or size:
                self.dirs[name] = (rva, size)
        self.sections = []
        for i in range(self.nsec):
            off = self.opt + self.opt_size + i * 40
            name = data[off:off + 8].split(b"\0")[0].decode(errors="replace")
            vsize, vaddr, raw_size, raw_ptr = struct.unpack_from(
                "<IIII", data, off + 8)
            chars = self.u32(off + 36)
            raw = data[raw_ptr:raw_ptr + raw_size]
            self.sections.append(dict(
                name=name, vaddr=vaddr, vsize=vsize, raw_size=raw_size,
                raw_ptr=raw_ptr, characteristics=chars,
                flags=[f for bit, f in SECTION_FLAGS if chars & bit],
                entropy=round(entropy(raw), 3) + 0.0))

    def u16(self, off):
        return struct.unpack_from("<H", self.data, off)[0]

    def u32(self, off):
        return struct.unpack_from("<I", self.data, off)[0]

    def u64(self, off):
        return struct.unpack_from("<Q", self.data, off)[0]

    def rva2off(self, rva):
        for s in self.sections:
            span = max(s["vsize"], s["raw_size"])
            if s["vaddr"] <= rva < s["vaddr"] + span:
                return s["raw_ptr"] + (rva - s["vaddr"])
        return None

    def cstr(self, off, limit=512):
        end = self.data.find(b"\0", off, off + limit)
        if end < 0:
            end = off + limit
        return self.data[off:end].decode(errors="replace")


def parse_thunks(pe, thunk_rva):
    fns = []
    off = pe.rva2off(thunk_rva)
    if off is None:
        return fns
    step = 8 if pe.is64 else 4
    fmt = "<Q" if pe.is64 else "<I"
    ordinal_bit = 1 << (63 if pe.is64 else 31)
    for _ in range(200000):
        if off + step > len(pe.data):
            break
        val = struct.unpack_from(fmt, pe.data, off)[0]
        if not val:
            break
        if val & ordinal_bit:
            fns.append("ordinal:%d" % (val & 0xFFFF))
        else:
            name_off = pe.rva2off(val & 0x7FFFFFFF)
            fns.append(pe.cstr(name_off + 2) if name_off is not None else "?")
        off += step
    return fns


def parse_imports(pe):
    imports = {}
    if "import" in pe.dirs:
        off = pe.rva2off(pe.dirs["import"][0])
        while off is not None and off + 20 <= len(pe.data):
            oft, _, _, name_rva, ft = struct.unpack_from(
                "<IIIII", pe.data, off)
            if not (oft or name_rva or ft):
                break
            dll = pe.cstr(pe.rva2off(name_rva))
            imports[dll] = sorted(parse_thunks(pe, oft or ft))
            off += 20
    delay = {}
    if "delay_import" in pe.dirs:
        off = pe.rva2off(pe.dirs["delay_import"][0])
        while off is not None and off + 32 <= len(pe.data):
            attrs, name_rva, _, iat_rva, int_rva = struct.unpack_from(
                "<IIIII", pe.data, off)
            if not (name_rva or iat_rva):
                break
            dll = pe.cstr(pe.rva2off(name_rva))
            # attrs bit0: RVAs already; else VAs needing image_base strip
            thunk = int_rva or iat_rva
            if not (attrs & 1) and thunk >= pe.image_base:
                thunk -= pe.image_base
            delay[dll] = sorted(parse_thunks(pe, thunk))
            off += 32
    return imports, delay



def parse_import_slots(pe):
    """Return ordered import names and their IAT slot RVAs."""
    rows = []
    step = 8 if pe.is64 else 4
    fmt = "<Q" if pe.is64 else "<I"
    ordinal_bit = 1 << (step * 8 - 1)

    def as_rva(value, is_rva):
        if not is_rva and value >= pe.image_base:
            return value - pe.image_base
        return value

    def read_thunks(lookup_rva, iat_rva, source, is_rva=True):
        lookup_rva = as_rva(lookup_rva, is_rva)
        iat_rva = as_rva(iat_rva, is_rva)
        off = pe.rva2off(lookup_rva)
        if off is None or iat_rva is None:
            return
        for index in range(200000):
            pos = off + index * step
            if pos + step > len(pe.data):
                break
            value = struct.unpack_from(fmt, pe.data, pos)[0]
            if value == 0:
                break
            if value & ordinal_bit:
                name = "ordinal:%d" % (value & 0xFFFF)
            else:
                name_rva = as_rva(value & (ordinal_bit - 1), is_rva)
                name_off = pe.rva2off(name_rva)
                name = pe.cstr(name_off + 2) if name_off is not None else "?"
            rows.append(dict(
                source=source,
                name=name,
                iat_rva=iat_rva + index * step,
            ))

    if "import" in pe.dirs:
        off = pe.rva2off(pe.dirs["import"][0])
        while off is not None and off + 20 <= len(pe.data):
            oft, _, _, name_rva, ft = struct.unpack_from("<IIIII", pe.data, off)
            if not (oft or name_rva or ft):
                break
            dll_off = pe.rva2off(name_rva)
            dll = pe.cstr(dll_off) if dll_off is not None else "?"
            before = len(rows)
            read_thunks(oft or ft, ft, "import", True)
            for row in rows[before:]:
                row["dll"] = dll
            off += 20

    if "delay_import" in pe.dirs:
        off = pe.rva2off(pe.dirs["delay_import"][0])
        while off is not None and off + 32 <= len(pe.data):
            attrs, name_value, _, iat_value, int_value = struct.unpack_from(
                "<IIIII", pe.data, off)
            if not (name_value or iat_value):
                break
            is_rva = bool(attrs & 1)
            name_rva = as_rva(name_value, is_rva)
            dll_off = pe.rva2off(name_rva)
            dll = pe.cstr(dll_off) if dll_off is not None else "?"
            before = len(rows)
            read_thunks(int_value or iat_value, iat_value, "delay_import", is_rva)
            for row in rows[before:]:
                row["dll"] = dll
            off += 32

    return rows

def categorise(imports, delay):
    cats = collections.Counter()
    per_dll = {}
    unknown = []
    for source, table in (("import", imports), ("delay_import", delay)):
        for dll, fns in table.items():
            key = dll.lower()
            cat = API_CATEGORIES.get(key)
            if cat is None and key.startswith("api-ms-win-"):
                cat = "api_set"
            if cat is None and key in ("kernel32.dll", "kernelbase.dll",
                                       "ntdll.dll", "user32.dll",
                                       "gdi32.dll"):
                cat = key[:-4]
                for fn in fns:
                    low = fn.lower()
                    for sub, hints in KERNEL_HINTS:
                        if any(h in low for h in hints):
                            cats["%s.%s" % (cat, sub)] += 1
                            break
                    else:
                        cats[cat + ".other"] += 1
                per_dll[dll] = dict(source=source, functions=len(fns),
                                    category=cat)
                continue
            if cat is None:
                cat = "unknown"
                unknown.append(dll)
            cats[cat] += len(fns)
            per_dll[dll] = dict(source=source, functions=len(fns),
                                category=cat)
    return dict(categories=dict(cats.most_common()), per_dll=per_dll,
                unknown_dlls=sorted(set(unknown)),
                total_functions=sum(len(v) for v in imports.values())
                + sum(len(v) for v in delay.values()),
                dll_count=len(set(imports) | set(delay)))


def parse_exports(pe):
    if "export" not in pe.dirs:
        return dict(count=0, names=[])
    off = pe.rva2off(pe.dirs["export"][0])
    if off is None:
        return dict(count=0, names=[])
    _, _, _, _, _, base, nfunc, nname, _, names_rva = struct.unpack_from(
        "<IIHHIIIII I".replace(" ", ""), pe.data, off)
    names = []
    noff = pe.rva2off(names_rva)
    if noff is not None:
        for i in range(min(nname, 10000)):
            names.append(pe.cstr(pe.rva2off(pe.u32(noff + i * 4))))
    return dict(count=nfunc, named=nname, base=base, names=sorted(names))


def parse_tls(pe):
    if "tls" not in pe.dirs:
        return dict(present=False, callbacks=0)
    off = pe.rva2off(pe.dirs["tls"][0])
    if off is None:
        return dict(present=True, callbacks=None)
    if pe.is64:
        start, end, _index, callbacks_va = struct.unpack_from(
            "<QQQQ", pe.data, off)
        step, fmt = 8, "<Q"
    else:
        start, end, _index, callbacks_va = struct.unpack_from(
            "<IIII", pe.data, off)
        step, fmt = 4, "<I"
    count = 0
    if callbacks_va:
        coff = pe.rva2off(callbacks_va - pe.image_base)
        while coff is not None and coff + step <= len(pe.data):
            if struct.unpack_from(fmt, pe.data, coff)[0] == 0:
                break
            count += 1
            coff += step
            if count > 10000:
                break
    return dict(present=True, callbacks=count,
                template_size=int(end - start) if end >= start else None)


def parse_relocs(pe):
    if "reloc" not in pe.dirs:
        return dict(blocks=0, entries=0, by_type={})
    rva, size = pe.dirs["reloc"]
    off = pe.rva2off(rva)
    end = off + size if off is not None else 0
    blocks = entries = 0
    by_type = collections.Counter()
    while off is not None and off + 8 <= end:
        _page, block_size = struct.unpack_from("<II", pe.data, off)
        if block_size < 8:
            break
        blocks += 1
        for i in range((block_size - 8) // 2):
            entry = pe.u16(off + 8 + i * 2)
            by_type[str(entry >> 12)] += 1
            entries += 1
        off += block_size
    return dict(blocks=blocks, entries=entries, by_type=dict(by_type))


def parse_debug(pe):
    out = []
    if "debug" not in pe.dirs:
        return out
    rva, size = pe.dirs["debug"]
    off = pe.rva2off(rva)
    if off is None:
        return out
    for i in range(size // 28):
        _chars, _ts, _maj, _min, dtype, dsize, _addr, ptr = \
            struct.unpack_from("<IIHHIIII", pe.data, off + i * 28)
        entry = dict(type=dtype, size=dsize)
        if dtype == 2 and ptr and pe.data[ptr:ptr + 4] == b"RSDS":
            guid = pe.data[ptr + 4:ptr + 20]
            age = pe.u32(ptr + 20)
            pdb = pe.cstr(ptr + 24)
            entry["codeview"] = dict(
                guid=guid.hex(), age=age,
                pdb_basename=pdb.replace("\\", "/").split("/")[-1])
        out.append(entry)
    return out


def parse_load_config(pe):
    if "load_config" not in pe.dirs or not pe.is64:
        return dict(present="load_config" in pe.dirs)
    off = pe.rva2off(pe.dirs["load_config"][0])
    if off is None:
        return dict(present=True)
    size = pe.u32(off)
    def q(rel):
        return pe.u64(off + rel) if size >= rel + 8 else None
    return dict(
        present=True, size=size,
        security_cookie=bool(q(88)),
        seh_table_entries=q(104),
        guard_cf_check=bool(q(112)), guard_cf_dispatch=bool(q(120)),
        guard_cf_function_count=q(136),
        guard_flags=hex(pe.u32(off + 144)) if size >= 148 else None)


def parse_pdata(pe):
    """Function boundaries from the exception directory (.pdata)."""
    if "exception" not in pe.dirs:
        return dict(present=False), []
    rva, size = pe.dirs["exception"]
    off = pe.rva2off(rva)
    if off is None:
        return dict(present=True, entries=0), []
    funcs = []
    for i in range(size // 12):
        begin, end, unwind = struct.unpack_from(
            "<III", pe.data, off + i * 12)
        if begin == 0 and end == 0:
            continue
        funcs.append((begin, end, unwind))
    funcs.sort()
    sizes = sorted(e - b for b, e, _ in funcs if e > b)
    buckets = collections.Counter()
    for s in sizes:
        for limit in (16, 64, 256, 1024, 4096, 16384):
            if s <= limit:
                buckets["<=%d" % limit] += 1
                break
        else:
            buckets[">16384"] += 1
    coverage = sum(sizes)
    overlaps = sum(1 for i in range(1, len(funcs))
                   if funcs[i][0] < funcs[i - 1][1])
    gaps = [funcs[i][0] - funcs[i - 1][1] for i in range(1, len(funcs))
            if funcs[i][0] > funcs[i - 1][1]]
    # Unwind info: version/flags, EH handler surface.
    flags_count = collections.Counter()
    handlers = set()
    chained = 0
    for _b, _e, unwind in funcs:
        uoff = pe.rva2off(unwind)
        if uoff is None or uoff + 4 > len(pe.data):
            continue
        ver_flags = pe.data[uoff]
        flags = ver_flags >> 3
        flags_count[str(flags)] += 1
        count_codes = pe.data[uoff + 2]
        tail = uoff + 4 + ((count_codes + 1) & ~1) * 2
        if flags & 0x3:  # EHANDLER | UHANDLER
            if tail + 4 <= len(pe.data):
                handlers.add(pe.u32(tail))
        if flags & 0x4:  # CHAININFO
            chained += 1
    stats = dict(
        present=True, entries=len(funcs),
        total_code_bytes_covered=coverage,
        size_min=sizes[0] if sizes else None,
        size_median=sizes[len(sizes) // 2] if sizes else None,
        size_p95=sizes[int(len(sizes) * 0.95)] if sizes else None,
        size_max=sizes[-1] if sizes else None,
        size_buckets=dict(buckets), overlaps=overlaps,
        gaps_over_64=sum(1 for g in gaps if g > 64),
        largest_gap=max(gaps) if gaps else 0,
        unwind_flags=dict(flags_count),
        eh_handler_functions=sum(
            v for k, v in flags_count.items() if int(k) & 0x3),
        distinct_eh_handlers=len(handlers),
        chained_unwind=chained)
    return stats, funcs


BMI_MNEMONICS = {"andn", "bextr", "blsi", "blsmsk", "blsr", "bzhi",
                 "pdep", "pext", "rorx", "sarx", "shlx", "shrx", "mulx",
                 "adox", "adcx", "lzcnt", "tzcnt", "popcnt", "rdrand",
                 "rdseed", "crc32"}
X87_PREFIXES = ("fadd", "fmul", "fcom", "fsub", "fdiv", "fld", "fst",
                "fxch", "fild", "fist", "fucom", "fcmov")


def instruction_census(pe, funcs, max_insns=None):
    # Only scan the main code section. Other executable sections (notably
    # DMC5's high-entropy .bind) are intentionally excluded.
    exec_secs = [s for s in pe.sections
                 if s["name"] == ".text" and "execute" in s["flags"]]
    try:
        from capstone import Cs, CS_ARCH_X86, CS_MODE_64, CS_MODE_32
    except ImportError:
        return degraded_byte_scan(pe, exec_secs)
    md = Cs(CS_ARCH_X86, CS_MODE_64 if pe.is64 else CS_MODE_32)
    md.detail = True
    md.skipdata = True
    func_starts = {b for b, _e, _u in funcs}
    counts = collections.Counter()
    mnemonics = collections.Counter()
    call_targets = collections.Counter()
    total = decoded_bytes = skipped_bytes = 0
    for sec in exec_secs:
        code = pe.data[sec["raw_ptr"]:sec["raw_ptr"] + sec["raw_size"]]
        base = pe.image_base + sec["vaddr"]
        for insn in md.disasm(code, base):
            if insn.id == 0:  # skipdata byte
                skipped_bytes += insn.size
                continue
            total += 1
            decoded_bytes += insn.size
            m = insn.mnemonic
            mnemonics[m] += 1
            raw0 = insn.bytes[0]
            if raw0 in (0xC4, 0xC5):
                counts["vex_avx"] += 1
            if raw0 == 0x62:
                counts["evex_avx512"] += 1
            if m.startswith("vfm") or m.startswith("vfnm"):
                counts["fma"] += 1
            if m in BMI_MNEMONICS:
                counts["bmi_misc"] += 1
            if m.startswith("v") and raw0 not in (0xC4, 0xC5, 0x62):
                counts["vex_other"] += 1
            if any(m.startswith(p) for p in X87_PREFIXES):
                counts["x87"] += 1
            if 0xF0 in insn.prefix:
                counts["lock_prefixed"] += 1
            if m == "cpuid":
                counts["cpuid_sites"] += 1
            if m in ("rdtsc", "rdtscp"):
                counts["rdtsc_sites"] += 1
            if m in ("syscall", "sysenter"):
                counts["syscall_sites"] += 1
            if m == "int3":
                counts["int3_padding"] += 1
            # GS segment operand => TLS/TEB access surface.
            try:
                for op in insn.operands:
                    if op.type == 3 and op.mem.segment != 0:
                        counts["segment_mem_access"] += 1
                        break
            except Exception:
                pass
            if m == "call":
                counts["calls"] += 1
                try:
                    op = insn.operands[0]
                    if op.type == 2:  # immediate target
                        target_rva = op.imm - pe.image_base
                        counts["direct_calls"] += 1
                        if target_rva in func_starts:
                            counts["direct_calls_to_pdata_start"] += 1
                        call_targets[target_rva] += 1
                    else:
                        counts["indirect_calls"] += 1
                except Exception:
                    counts["indirect_calls"] += 1
            if m.startswith("j") and m != "jmp":
                counts["conditional_jumps"] += 1
            elif m == "jmp":
                try:
                    if insn.operands and insn.operands[0].type != 2:
                        counts["indirect_jumps"] += 1
                    else:
                        counts["direct_jumps"] += 1
                except Exception:
                    counts["indirect_jumps"] += 1
            if m in ("ret", "retf"):
                counts["returns"] += 1
            if max_insns and total >= max_insns:
                break
        if max_insns and total >= max_insns:
            counts["truncated_at_max_insns"] = 1
            break
    return dict(
        engine="capstone", total_instructions=total,
        decoded_bytes=decoded_bytes, undecodable_bytes=skipped_bytes,
        executable_bytes=sum(s["raw_size"] for s in exec_secs),
        counts=dict(counts), distinct_mnemonics=len(mnemonics),
        top_mnemonics=mnemonics.most_common(40),
        distinct_direct_call_targets=len(call_targets),
        note="Linear sweep: embedded data/padding can decode as "
             "instructions; treat counts as census-grade, not exact.")


def degraded_byte_scan(pe, exec_secs):
    """No capstone: raw byte-pattern counts. False positives expected;
    labelled degraded so nobody mistakes it for a real census."""
    pats = {"vex_c4_bytes": b"\xc4", "vex_c5_bytes": b"\xc5",
            "evex_62_bytes": b"\x62", "lock_f0_bytes": b"\xf0",
            "gs_65_bytes": b"\x65", "cpuid_0fa2": b"\x0f\xa2",
            "rdtsc_0f31": b"\x0f\x31", "syscall_0f05": b"\x0f\x05",
            "int3_cc_bytes": b"\xcc"}
    counts = {}
    total = 0
    for sec in exec_secs:
        code = pe.data[sec["raw_ptr"]:sec["raw_ptr"] + sec["raw_size"]]
        total += len(code)
        for name, pat in pats.items():
            counts[name] = counts.get(name, 0) + code.count(pat)
    return dict(engine="degraded-byte-scan (install capstone for a real "
                       "instruction census: pip install capstone)",
                executable_bytes=total, counts=counts,
                note="Byte patterns also occur inside immediates/data; "
                     "upper bounds only.")



def parse_objdump_iat_refs(lines, slots, image_base, funcs=()):
    """Match IAT references and attribute them to .pdata functions."""
    slot_map = {row["iat_rva"]: row for row in slots}
    found = collections.defaultdict(list)
    function_starts = [func[0] for func in funcs]

    def containing_function(instruction_rva):
        index = bisect.bisect_right(function_starts, instruction_rva) - 1
        while index >= 0:
            begin, end, _unwind = funcs[index]
            if begin <= instruction_rva < end:
                return begin
            index -= 1
        return None

    found_functions = collections.defaultdict(set)
    found_callers = collections.defaultdict(set)
    function_ends = {begin: end for begin, end, _unwind in funcs}
    line_re = re.compile(r"^\s*([0-9a-fA-F]+):")
    target_re = re.compile(
        r"\[\s*rip\s*[+-]\s*0x[0-9a-fA-F]+\s*\].*?#\s*0x([0-9a-fA-F]+)",
        re.IGNORECASE)

    for line in lines:
        address_match = line_re.search(line)
        target_match = target_re.search(line)
        if not address_match or not target_match:
            continue
        instruction_va = int(address_match.group(1), 16)
        target_va = int(target_match.group(1), 16)
        target_rva = target_va - image_base
        row = slot_map.get(target_rva)
        if row is not None:
            instruction_rva = instruction_va - image_base
            found[target_rva].append(instruction_rva)
            function_rva = containing_function(instruction_rva)
            if function_rva is not None:
                found_functions[target_rva].add(function_rva)
                found_callers[target_rva].add((instruction_rva, function_rva))

    results = []
    for rva in sorted(found):
        row = slot_map[rva]
        instructions = sorted(set(found[rva]))
        functions = sorted(found_functions[rva])
        results.append(dict(
            dll=row.get("dll", "?"),
            name=row["name"],
            source=row["source"],
            iat_rva=hex(rva),
            reference_count=len(found[rva]),
            unique_instruction_count=len(instructions),
            instruction_rvas=[hex(value) for value in instructions],
            unique_function_count=len(functions),
            function_rvas=[hex(value) for value in functions],
            callers=[
                dict(instruction_rva=hex(instruction),
                     function_begin_rva=hex(begin),
                     function_end_rva=hex(function_ends[begin]),
                     function_size=function_ends[begin] - begin)
                for instruction, begin in sorted(found_callers[rva])
            ],
        ))

    return dict(
        slots_scanned=len(slots),
        referenced_slots=len(results),
        total_references=sum(row["reference_count"] for row in results),
        references=results,
    )


def scan_iat_references(path, pe, slots, funcs):
    """Disassemble only .text with LLVM/GNU objdump and match IAT references."""
    command = [
        "objdump", "-d", "--section=.text",
        "--x86-asm-syntax=intel", path,
    ]
    process = subprocess.Popen(
        command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, errors="replace")
    result = parse_objdump_iat_refs(
        process.stdout, slots, pe.image_base, funcs)
    stderr = process.stderr.read()
    returncode = process.wait()
    if returncode:
        raise RuntimeError(
            "objdump failed with exit status %d: %s"
            % (returncode, stderr.strip()))
    result["engine"] = "objdump"
    result["section"] = ".text"
    return result

def census(path, do_insns=True, max_insns=None, do_iat_refs=False):
    data = open(path, "rb").read()
    pe = PE(data)
    imports, delay = parse_imports(pe)
    pdata_stats, funcs = parse_pdata(pe)
    writable_exec = [s["name"] for s in pe.sections
                     if "execute" in s["flags"] and "write" in s["flags"]]
    report = dict(
        schema="dmc5-recomp-census/1",
        file=dict(name=path.replace("\\", "/").split("/")[-1],
                  size=len(data),
                  sha256=hashlib.sha256(data).hexdigest()),
        pe=dict(machine=hex(pe.machine), x86_64=pe.machine == 0x8664,
                is64=pe.is64, timestamp=pe.timestamp,
                characteristics=hex(pe.characteristics),
                image_base=hex(pe.image_base),
                entry_rva=hex(pe.entry_rva),
                size_of_image=pe.size_of_image,
                subsystem=pe.subsystem,
                dll_characteristics=hex(pe.dll_characteristics),
                directories={k: dict(rva=hex(v[0]), size=v[1])
                             for k, v in pe.dirs.items()}),
        sections=[{k: s[k] for k in ("name", "vaddr", "vsize", "raw_size",
                                     "flags", "entropy")}
                  for s in pe.sections],
        writable_executable_sections=writable_exec,
        imports=imports, delay_imports=delay,
        api_surface=categorise(imports, delay),
        exports=parse_exports(pe),
        tls=parse_tls(pe),
        relocations=parse_relocs(pe),
        debug=parse_debug(pe),
        load_config=parse_load_config(pe),
        pdata=pdata_stats,
    )
    if do_insns:
        report["instructions"] = instruction_census(pe, funcs, max_insns)
    if do_iat_refs:
        report["iat_references"] = scan_iat_references(
            path, pe, parse_import_slots(pe), funcs)
    report["gates"] = gate_notes(report)
    return report


def gate_notes(r):
    """Plain-language readings for the M1 go/no-go gates. Counts only;
    'mandatory AVX' etc. still need the cpuid-site follow-up."""
    notes = []
    if r["writable_executable_sections"]:
        notes.append("Writable+executable section(s) %s: possible "
                     "packing/self-modifying code — kill-criterion check."
                     % r["writable_executable_sections"])
    else:
        notes.append("No writable+executable sections: no obvious packing.")
    if r["tls"]["callbacks"]:
        notes.append("TLS callbacks present (%d): runtime must run them "
                     "before entry." % r["tls"]["callbacks"])
    cats = r["api_surface"]["categories"]
    for cat in ("dx11", "dx12", "dxgi", "xaudio2", "steam"):
        if cats.get(cat):
            notes.append("API surface includes %s (%d functions)."
                         % (cat, cats[cat]))
    if r["api_surface"]["unknown_dlls"]:
        notes.append("Unknown DLLs to identify: %s"
                     % ", ".join(r["api_surface"]["unknown_dlls"]))
    ins = r.get("instructions", {})
    c = ins.get("counts", {})
    if ins.get("engine") == "capstone":
        if c.get("evex_avx512"):
            notes.append("EVEX/AVX-512 instructions present (%d): lifter "
                         "gap, check cpuid gating." % c["evex_avx512"])
        if c.get("vex_avx"):
            notes.append("VEX/AVX instructions present (%d): lifter must "
                         "cover AVX or an SSE fallback path must exist; "
                         "count alone does not prove mandatory."
                         % c["vex_avx"])
        if c.get("cpuid_sites"):
            notes.append("cpuid sites: %d (CPU-feature dispatch points)."
                         % c["cpuid_sites"])
        if c.get("lock_prefixed"):
            notes.append("Lock-prefixed atomics: %d (TSO/ordering "
                         "surface on ARM64)." % c["lock_prefixed"])
        if c.get("segment_mem_access"):
            notes.append("Segment (GS/TLS-TEB) memory accesses: %d."
                         % c["segment_mem_access"])
    p = r["pdata"]
    if p.get("present"):
        notes.append(".pdata functions: %d, EH-handler functions: %d, "
                     "distinct handlers: %d."
                     % (p["entries"], p["eh_handler_functions"],
                        p["distinct_eh_handlers"]))
    return notes


def to_markdown(r):
    lines = ["# Census — %s" % r["file"]["name"], "",
             "- size: %d bytes" % r["file"]["size"],
             "- sha256: `%s`" % r["file"]["sha256"],
             "- x86_64: %s, entry RVA %s, image size %d"
             % (r["pe"]["x86_64"], r["pe"]["entry_rva"],
                r["pe"]["size_of_image"]), "",
             "## Sections", "",
             "| name | vsize | raw | entropy | flags |",
             "|---|---|---|---|---|"]
    for s in r["sections"]:
        lines.append("| %s | %d | %d | %.3f | %s |"
                     % (s["name"], s["vsize"], s["raw_size"], s["entropy"],
                        ",".join(s["flags"])))
    lines += ["", "## API surface", "",
              "- DLLs: %d, imported functions: %d"
              % (r["api_surface"]["dll_count"],
                 r["api_surface"]["total_functions"])]
    for cat, n in r["api_surface"]["categories"].items():
        lines.append("- %s: %d" % (cat, n))
    p = r["pdata"]
    lines += ["", "## Functions (.pdata)", ""]
    if p.get("present"):
        lines += ["- entries: %d" % p["entries"],
                  "- covered code bytes: %d" % p["total_code_bytes_covered"],
                  "- size median/p95/max: %s/%s/%s"
                  % (p["size_median"], p["size_p95"], p["size_max"]),
                  "- EH-handler functions: %d (distinct handlers %d)"
                  % (p["eh_handler_functions"], p["distinct_eh_handlers"])]
    ins = r.get("instructions")
    if ins:
        lines += ["", "## Instructions (%s)" % ins["engine"], ""]
        if "total_instructions" in ins:
            lines.append("- total decoded: %d (undecodable bytes %d)"
                         % (ins["total_instructions"],
                            ins["undecodable_bytes"]))
        for k, v in sorted(ins["counts"].items()):
            lines.append("- %s: %d" % (k, v))
    lines += ["", "## Gate notes", ""] + ["- " + n for n in r["gates"]]
    return "\n".join(lines) + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("exe")
    ap.add_argument("--md", help="also write a Markdown report here")
    ap.add_argument("--no-insns", action="store_true",
                    help="PE/API census only, skip instruction scan")
    ap.add_argument("--max-insns", type=int, default=None,
                    help="stop instruction census after N instructions")
    ap.add_argument("--iat-refs", action="store_true",
                    help="scan .text RIP-relative references to import IAT slots (requires objdump)")
    args = ap.parse_args(argv)
    report = census(args.exe, do_insns=not args.no_insns,
                    max_insns=args.max_insns,
                    do_iat_refs=args.iat_refs)
    print(json.dumps(report, indent=2))
    if args.md:
        with open(args.md, "w") as fh:
            fh.write(to_markdown(report))
    return 0


if __name__ == "__main__":
    sys.exit(main())
