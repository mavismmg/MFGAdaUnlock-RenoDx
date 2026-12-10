# SPDX-License-Identifier: MIT
# 1.12.2 (item 4, stage 2): renames the standalone's ReShade API exports in the built file, "ReShade..." to
# "ReShadf...", after linking.
#
# Another ReShade that starts in the same process before the standalone's DllMain runs (the loader runs
# DllMains of static imports in its own order) looks for "ReShadeVersion" in every loaded module and gives
# up when it finds one; a ReShade that fails that way, loaded as a static import, takes the game down. So
# the names are hidden in the file, and standalone_main.cpp gives them back in memory only when the core
# starts. Nothing sorts between "ReShade~" and "ReShadf", so the name table stays sorted.
import struct
import sys


def main(path):
    data = bytearray(open(path, "rb").read())
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe:pe + 4] != b"PE\0\0":
        sys.exit(f"hide_exports: {path} is not a PE file")
    sections = struct.unpack_from("<H", data, pe + 6)[0]
    optional_size = struct.unpack_from("<H", data, pe + 20)[0]
    optional = pe + 24
    if struct.unpack_from("<H", data, optional)[0] != 0x20B:
        sys.exit("hide_exports: not a 64-bit image")
    export_rva = struct.unpack_from("<I", data, optional + 112)[0]
    table = optional + optional_size

    def offset(rva):
        for i in range(sections):
            s = table + i * 40
            size, va, raw_size, raw = struct.unpack_from("<IIII", data, s + 8)
            if va <= rva < va + max(size, raw_size):
                return rva - va + raw
        sys.exit(f"hide_exports: RVA {rva:#x} is in no section")

    exports = offset(export_rva)
    count, names_rva = struct.unpack_from("<I", data, exports + 24)[0], struct.unpack_from("<I", data, exports + 32)[0]
    names = offset(names_rva)
    renamed = 0
    for i in range(count):
        name = offset(struct.unpack_from("<I", data, names + i * 4)[0])
        if data[name:name + 7] == b"ReShade":
            data[name + 6] = ord("f")
            renamed += 1
        elif data[name:name + 7] == b"ReShadf":
            renamed += 1  # already hidden (a build that did not relink)
    if renamed == 0:
        sys.exit("hide_exports: no ReShade API export found")
    open(path, "wb").write(data)
    print(f"hide_exports: {renamed} ReShade API exports hidden in {path}")


if __name__ == "__main__":
    main(sys.argv[1])
