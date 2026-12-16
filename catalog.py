import hashlib


KNOWN_SHA256 = "c1e17f4c85ab5e1663d5f5c247ca19b489804c204ed06373c8fda01394804a47"
IMAGE_BASE = 0x400000

# VA of the first record, record count, stride, and name offset. For these
# addresses this build's .data raw file offset equals its relative VA.
TABLES = {
    "blocks": (0x5385A5, 52, 0x58, 0),
    "zones": (0x5365D0, 3, 0x2E, 0),
    "styles": (0x53A6B8, 3, 0x54, 0),
    "businesses": (0x53A960, 45, 0x74, 16),
}


def verified_image(path):
    image = path.read_bytes()
    if hashlib.sha256(image).hexdigest() != KNOWN_SHA256:
        raise ValueError(f"{path}: not the Monopoly Tycoon mc.exe build supported by this profile")
    return image


def names(image, table):
    address, count, stride, name_offset = TABLES[table]
    for i in range(count):
        start = address - IMAGE_BASE + i * stride
        end = image.index(0, start + name_offset, start + stride)
        yield image[start + name_offset:end].decode("ascii")


if __name__ == "__main__":
    # Emit layout metadata only. The Linux release reads every retail value
    # from the player's verified mc.exe, not a catalogue baked into the ELF.
    print('static const uint8_t game_hash[] = {', ','.join(map(str, bytes.fromhex(KNOWN_SHA256))), '};')
    for key, (address, count, stride, offset) in TABLES.items():
        print(f'_Static_assert(CITY_{key.upper()} == {count}, "{key} count");')
        print(f'#define {key.upper()}_NAME(i) ({address + offset - IMAGE_BASE:#x} + {stride} * (i))')
    print(f'#define PLAN_OFFSET {0x5366B8 - IMAGE_BASE:#x}')
    print(f'#define CARDS_OFFSET {0x534208 - IMAGE_BASE:#x}')
