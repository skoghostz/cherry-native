"""Read SARC archives and the Zstandard dictionaries shipped in their members."""
import struct

from romfs import os, open


def members(data, label):
    """Yield the name and bytes of each SARC member."""
    if len(data) < 0x14 or data[:4] != b'SARC':
        raise ValueError(f'{label}: invalid SARC header')
    order = {bytes.fromhex('fffe'): '<', bytes.fromhex('feff'): '>'}.get(data[6:8])
    if order is None:
        raise ValueError(f'{label}: invalid SARC byte order')
    header, _, _, data_offset = struct.unpack_from(order + 'HHII', data, 4)
    if header < 0x14 or header + 12 > len(data) or data[header:header + 4] != b'SFAT':
        raise ValueError(f'{label}: invalid SFAT header')
    count = struct.unpack_from(order + 'H', data, header + 6)[0]
    names = header + 12 + 16 * count + 8
    if not names <= data_offset <= len(data):
        raise ValueError(f'{label}: SARC data at {data_offset:#x}, its {count} entries and the names end at {names:#x}, the archive at {len(data):#x}')
    for i, (_, attr, start, end) in enumerate(struct.iter_unpack(order + '4I', data[header + 12:names - 8])):
        if not start <= end <= len(data) - data_offset:
            raise ValueError(f'{label}: SARC member {i} at {start:#x}..{end:#x} lies outside the data')
        if attr >> 24:
            name_start = names + (attr & 0xFFFFFF) * 4
            name_end = data.find(bytes(1), name_start, data_offset)
            if name_end < 0:
                raise ValueError(f'{label}: SARC member {i} has no terminated name')
            name = data[name_start:name_end].decode('utf-8', 'replace')
        else:
            name = f'#{i}'
        yield name, data[data_offset + start:data_offset + end]


def zs_dicts(romfs, zstd_module):
    """Load the dictionary table from the RomFS, when present."""
    path = os.path.join(romfs, 'Pack/ZsDic.pack.zs')
    if not os.path.isfile(path):
        return {}
    with open(path, 'rb') as f:
        data = zstd_module().decompress(f.read())
    magic = bytes.fromhex('37a430ec')
    return {struct.unpack_from('<I', member, 4)[0]: member for _, member in members(data, 'Pack/ZsDic.pack.zs')
            if len(member) >= 8 and member[:4] == magic}


def zs_dict_id(data):
    """Return the ID named by the frame header, or zero when absent."""
    if len(data) <= 5 or data[:4] != bytes.fromhex('28b52ffd'):
        return 0
    descriptor = data[4]
    size = (0, 1, 2, 4)[descriptor & 3]
    offset = 6 - (descriptor >> 5 & 1)
    return int.from_bytes(data[offset:offset + size], 'little') if offset + size <= len(data) else 0
