"""Build a Mono-only URP extension against local signatures, without a Unity install."""
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

src = Path(__file__).resolve().parent
csc, output = map(Path, sys.argv[1:3])
output.mkdir(parents=True, exist_ok=True)
refs = output / 'references'
refs.mkdir(exist_ok=True)
base = csc.with_name('mscorlib.dll')


def compile_cs(source, out, deps):
    kind = 'library' if out.suffix == '.dll' else 'exe'
    command = [csc, '/nologo', '/noconfig', '/nostdlib+', '/optimize+', '/platform:anycpu',
               '/warnaserror+', '/target:' + kind, '/out:' + str(out)]
    command += ['/reference:' + str(ref) for ref in [base, *deps]]
    # MSBuild's C++ LIB can include optional SDK folders that aren't installed.
    # The managed compiler needs only the explicit absolute references above.
    env = os.environ.copy()
    env.pop('LIB', None)
    subprocess.run([*command, source], check=True, env=env)



def reproducible(image):
    """The .NET Framework csc (C# 5) has no /deterministic: each compile stamps the COFF TimeDateStamp and a random
    module MVID. Derive both from the rest of the image instead, as Roslyn's /deterministic does, so the embedded
    payload and the DLL reproduce byte for byte across build trees. The IL is untouched. Refuse any other layout."""
    data = bytearray(image)
    if data[:2] != b'MZ':
        raise ValueError('not a PE image')
    pe = struct.unpack_from('<I', data, 0x3C)[0]
    if data[pe:pe + 4] != b'PE\0\0':
        raise ValueError('no PE signature')
    sections = struct.unpack_from('<H', data, pe + 6)[0]
    optional_size = struct.unpack_from('<H', data, pe + 20)[0]
    optional = pe + 24
    magic = struct.unpack_from('<H', data, optional)[0]
    directories = optional + (96 if magic == 0x10B else 112 if magic == 0x20B else -1)
    if directories < optional:
        raise ValueError('unknown optional header')
    table = optional + optional_size

    def offset(rva):
        for i in range(sections):
            entry = table + 40 * i
            size, address, raw_size, raw = struct.unpack_from('<IIII', data, entry + 8)
            if address <= rva < address + max(size, raw_size):
                return raw + rva - address
        raise ValueError('RVA outside the sections')

    for index in (4, 6):  # no certificate and no debug directory to carry a second stamp
        if struct.unpack_from('<II', data, directories + 8 * index) != (0, 0):
            raise ValueError('unexpected data directory %d' % index)
    cli_rva, cli_size = struct.unpack_from('<II', data, directories + 8 * 14)
    if not cli_rva or cli_size < 72:
        raise ValueError('not a managed image')
    cli = offset(cli_rva)
    metadata = offset(struct.unpack_from('<I', data, cli + 8)[0])
    if struct.unpack_from('<I', data, metadata)[0] != 0x424A5342:
        raise ValueError('no metadata root')
    length = struct.unpack_from('<I', data, metadata + 12)[0]
    at = metadata + 16 + length
    count = struct.unpack_from('<H', data, at + 2)[0]
    at += 4
    guid = None
    for _ in range(count):
        stream_offset, stream_size = struct.unpack_from('<II', data, at)
        end = data.index(b'\0', at + 8)
        name = bytes(data[at + 8:end])
        at = (end + 4) & ~3
        if name == b'#GUID':
            guid = (metadata + stream_offset, stream_size)
    # The module's MVID is the heap's only GUID for this assembly. Anything else is not this compiler's output.
    if guid is None or guid[1] != 16:
        raise ValueError('expected exactly one GUID (the MVID)')
    stamp = pe + 8
    data[stamp:stamp + 4] = bytes(4)
    data[guid[0]:guid[0] + 16] = bytes(16)
    digest = hashlib.sha256(data).digest()
    data[guid[0]:guid[0] + 16] = digest[:16]
    struct.pack_into('<I', data, stamp, struct.unpack_from('<I', digest, 16)[0] | 0x80000000)
    return bytes(data)


core = refs / 'UnityEngine.CoreModule.dll'
ui = refs / 'UnityEngine.UIModule.dll'
pipelines = refs / 'Unity.RenderPipelines.Core.Runtime.dll'
urp = refs / 'Unity.RenderPipelines.Universal.Runtime.dll'
compile_cs(src / 'CoreContract.cs', core, [])
compile_cs(src / 'CanvasContract.cs', ui, [core])
compile_cs(src / 'RenderCoreContract.cs', pipelines, [core])
compile_cs(src / 'UniversalContract.cs', urp, [core, pipelines])
payload = output / 'SceneFeed.Urp.dll'
fixture = len(sys.argv) > 3
if fixture and len(sys.argv) > 4 and sys.argv[4]:
    shutil.copyfile(sys.argv[4], payload)
else:
    compile_cs(src / 'UrpEvents.cs', payload, [core, ui, pipelines, urp])
    payload.write_bytes(reproducible(payload.read_bytes()))
data = payload.read_bytes()
print('SceneFeed.Urp.dll', len(data), hashlib.sha256(data).hexdigest())
if fixture:
    shutil.copyfile(payload, refs / payload.name)
    compile_cs(Path(sys.argv[3]), refs / 'UrpTests.exe', [core, ui, pipelines, urp, payload])
else:
    header = output / 'urp_payload.h'
    with header.open('w', encoding='ascii', newline='\n') as stream:
        stream.write('#pragma once\nnamespace scene_feed::unity_screen {\n')
        stream.write('inline constexpr unsigned char kUrpAssembly[] = {\n')
        for pos in range(0, len(data), 24):
            stream.write(','.join(map(str, data[pos:pos + 24])) + ',\n')
        stream.write('};\n}\n')
