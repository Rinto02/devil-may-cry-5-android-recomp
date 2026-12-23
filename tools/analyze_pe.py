#!/usr/bin/env python3
"""Metadata-only PE analyzer. Run on YOUR OWN copy; prints JSON with
architecture, sections and import names. No code bytes are output."""
import json, struct, sys

def main(path):
    data = open(path, "rb").read()
    if data[:2] != b"MZ":
        sys.exit("not a PE file")
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    assert data[pe:pe+4] == b"PE\0\0"
    machine, nsec, tstamp, _, _, opt_size, chars = struct.unpack_from(
        "<HHIIIHH", data, pe + 4)
    opt = pe + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    is64 = magic == 0x20B
    dd = opt + (112 if is64 else 96)  # data directories
    imp_rva, imp_size = struct.unpack_from("<II", data, dd + 8)
    sections = []
    for i in range(nsec):
        off = opt + opt_size + i * 40
        name = data[off:off+8].split(b"\0")[0].decode(errors="replace")
        vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, off + 8)
        sections.append(dict(name=name, vaddr=vaddr, vsize=vsize,
                             raw_size=raw_size, raw_ptr=raw_ptr))
    def rva2off(rva):
        for s in sections:
            if s["vaddr"] <= rva < s["vaddr"] + max(s["vsize"], s["raw_size"]):
                return s["raw_ptr"] + (rva - s["vaddr"])
        return None
    def cstr(off):
        end = data.index(b"\0", off)
        return data[off:end].decode(errors="replace")
    imports = {}
    if imp_rva:
        off = rva2off(imp_rva)
        while True:
            oft, _, _, name_rva, ft = struct.unpack_from("<IIIII", data, off)
            if not (oft or name_rva or ft):
                break
            dll = cstr(rva2off(name_rva))
            fns, thunk = [], rva2off(oft or ft)
            step = 8 if is64 else 4
            fmt = "<Q" if is64 else "<I"
            while True:
                val = struct.unpack_from(fmt, data, thunk)[0]
                if not val:
                    break
                if val >> (63 if is64 else 31):
                    fns.append(f"ordinal:{val & 0xFFFF}")
                else:
                    fns.append(cstr(rva2off(val & 0x7FFFFFFF) + 2))
                thunk += step
            imports[dll] = sorted(fns)
            off += 20
    print(json.dumps(dict(
        file=path.split("/")[-1].split("\\")[-1],
        machine=hex(machine), x86_64=machine == 0x8664,
        timestamp=tstamp, characteristics=hex(chars),
        sections=[{k: s[k] for k in ("name", "vsize", "raw_size")}
                  for s in sections],
        imports=imports,
    ), indent=2))

if __name__ == "__main__":
    main(sys.argv[1])
