#!/usr/bin/env python3
"""Name the COM GUIDs at the CoCreateInstance sites of YOUR OWN exe.

Prints GUIDs only (no game code).
Usage: python3 tools/wwise_guids.py <DevilMayCry5.exe> [hex address ...]
"""
import struct, sys, uuid

ADDRS = [0x1445aa8c0, 0x1445aa8d0, 0x144b91298, 0x144b912a8,
         0x144b901e0, 0x144b901b0, 0x144b99210, 0x144b99220, 0x144b99230]
KNOWN = {
    'bcde0395-e52f-467c-8e3d-c4579291692e': 'CLSID MMDeviceEnumerator (audio)',
    'a95664d2-9614-4f35-a746-de8db63617e6': 'IID IMMDeviceEnumerator (audio)',
    '5a508685-a254-4fba-9b82-9a24b00306af': 'CLSID XAudio2.7 (audio)',
    'db05ea35-0329-4d4b-a53a-6dead03d3852': 'CLSID XAudio2.7 debug (audio)',
    '8bcf1f58-9fe7-4583-8ac6-e2adc465c8bb': 'IID IXAudio2 2.7 (audio)',
    '3901cc3f-84b5-4fa4-ba35-aa8172b8a09b': 'CLSID DirectSound8 (audio)',
    'c50a7e93-f395-4834-9ef6-7fa99de50966': 'IID IDirectSound8 (audio)',
    '4590f811-1d3a-11d0-891f-00aa004b2e24': 'CLSID WbemLocator (system info)',
    'dc12a687-737f-11cf-884d-00aa004b2e24': 'IID IWbemLocator (system info)',
}

with open(sys.argv[1], 'rb') as f:
    def at(off, n):
        f.seek(off)
        return f.read(n)
    pe = struct.unpack('<I', at(0x3c, 4))[0]
    nsec = struct.unpack('<H', at(pe + 6, 2))[0]
    optsz = struct.unpack('<H', at(pe + 20, 2))[0]
    base = struct.unpack('<Q', at(pe + 48, 8))[0]
    secs = [struct.unpack('<IIII', at(pe + 24 + optsz + 40 * i + 8, 16))
            for i in range(nsec)]
    for a in [int(x, 16) for x in sys.argv[2:]] or ADDRS:
        rva = a - base
        for vsize, va, rsize, raw in secs:
            if va <= rva and rva + 16 <= va + rsize:
                g = str(uuid.UUID(bytes_le=at(raw + rva - va, 16)))
                print('%x %s %s' % (a, g, KNOWN.get(g, 'unknown')))
                break
        else:
            print('%x not in file' % a)
