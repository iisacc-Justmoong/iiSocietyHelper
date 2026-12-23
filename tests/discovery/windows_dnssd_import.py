#!/usr/bin/env python3
"""Reject eager Bonjour imports in a built Windows Helper PE image.

The test reads PE import descriptors itself so it can run on a cross-build
host without executing the Windows library or depending on a PE utility.
It does not establish whether a dynamically loaded DLL works at runtime.
"""
import struct
import sys
from pathlib import Path


def imports(path):
    data = path.read_bytes()

    def unpack(fmt, offset):
        size = struct.calcsize(fmt)
        if offset < 0 or offset + size > len(data):
            raise ValueError('truncated PE image')
        return struct.unpack_from(fmt, data, offset)

    if data[:2] != b'MZ':
        raise ValueError('missing DOS header')
    pe, = unpack('<I', 0x3c)
    if data[pe:pe + 4] != b'PE\0\0':
        raise ValueError('missing PE signature')
    sections, = unpack('<H', pe + 6)
    optional_size, = unpack('<H', pe + 20)
    optional = pe + 24
    magic, = unpack('<H', optional)
    directories = {0x10b: 96, 0x20b: 112}.get(magic)
    if directories is None or optional_size < directories + 16:
        raise ValueError('unsupported optional header')
    rva, size = unpack('<II', optional + directories + 8)
    if not rva or not size:
        return set()
    table = optional + optional_size
    mapping = []
    for index in range(sections):
        position = table + index * 40
        virtual_size, address, raw_size, raw = unpack('<IIII', position + 8)
        mapping.append((address, max(virtual_size, raw_size), raw, raw_size))

    def offset(address, needed=1):
        for base, length, raw, raw_length in mapping:
            relative = address - base
            if 0 <= relative and relative + needed <= min(length, raw_length):
                result = raw + relative
                if result + needed <= len(data):
                    return result
        raise ValueError('import RVA is outside file-backed sections')

    names = set()
    for index in range(size // 20):
        descriptor = unpack('<IIIII', offset(rva + index * 20, 20))
        if not any(descriptor):
            return names
        name_offset = offset(descriptor[3])
        end = data.find(b'\0', name_offset, min(len(data), name_offset + 256))
        if end < 0:
            raise ValueError('unterminated import name')
        names.add(data[name_offset:end].decode('ascii').lower())
    raise ValueError('unterminated import descriptors')


def main():
    if len(sys.argv) != 2:
        raise SystemExit('usage: windows_dnssd_import.py <helper.dll>')
    names = imports(Path(sys.argv[1]))
    forbidden = names & {'dnssd.dll', 'dns_sd.dll'}
    if forbidden:
        raise SystemExit('Bonjour must be optional at process load: ' + ', '.join(sorted(forbidden)))
    print('No eager Bonjour DLL imports; runtime discovery remains a separate test.')


if __name__ == '__main__':
    main()
