"""Emit only the supported build's ABI layout, not executable bytes or resources."""
import sys
from pathlib import Path

import pefile

from catalog import IMAGE_BASE, KNOWN_SHA256, verified_image


def generate(path):
    image = verified_image(path)
    pe = pefile.PE(data=image, fast_load=True)
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_IMPORT']])
    info = pe.OPTIONAL_HEADER
    if info.ImageBase != IMAGE_BASE or info.AddressOfEntryPoint != 0x110a88:
        raise ValueError('unsupported release layout')
    print(f'enum {{ BASE = {IMAGE_BASE}, IMAGE_SIZE = {info.SizeOfImage}, SOURCE_SIZE = {len(image)},')
    print(f'       ENTRY = {IMAGE_BASE + info.AddressOfEntryPoint}, HEADER_SIZE = {info.SizeOfHeaders} }};')
    print('static const unsigned char digest[] = {', ','.join(map(str, bytes.fromhex(KNOWN_SHA256))), '};')
    print('static const struct Section sections[] = {')
    for section in pe.sections:
        if section.Name.rstrip(b'\0') == b'.reloc':
            continue  # This release is always linked at its preferred addresses.
        flags = 'PROT_READ'
        if section.IMAGE_SCN_MEM_EXECUTE:
            flags += ' | PROT_EXEC'
        elif section.IMAGE_SCN_MEM_WRITE:
            flags += ' | PROT_WRITE'
        print(f'    {{{IMAGE_BASE + section.VirtualAddress:#x}, {section.PointerToRawData:#x}, '
              f'{section.SizeOfRawData:#x}, {section.Misc_VirtualSize:#x}, {flags}}},')
    print('};')
    entries = []
    for dll in pe.DIRECTORY_ENTRY_IMPORT:
        for entry in dll.imports:
            name = entry.name.decode() if entry.name else f'{dll.dll.decode().split(".")[0]}_{entry.ordinal}'
            entries.append((name, entry.address))
            print(f'static void missing_{name}(void) {{ host_fail("Unsupported service: {name} at %p", '
                  '__builtin_return_address(0)); }')
    print('static const struct Binding bindings[] = {')
    for name, addr in entries:
        print(f'    {{"{name}", {addr:#x}, missing_{name}}},')
    print('};')


if __name__ == '__main__':
    try:
        generate(Path(sys.argv[1]))
    except (OSError, ValueError) as exc:
        sys.exit(str(exc))
