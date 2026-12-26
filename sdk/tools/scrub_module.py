#!/usr/bin/env python3
"""Remove non-runtime fingerprints from a relocatable kernel module.

Usage: scrub_module.py dfm-<kmi>.ko [more.ko ...]

The module stays fully loadable: undefined symbol names and relocation
indices are preserved, module metadata required by finit_module is kept, and
section offsets never move.  Only information that is never needed after
loading is erased:

  * defined symbol names (the kernel never resolves or records them once
    st_name is zero, so they cannot reach /proc/kallsyms or crash traces);
  * compiler/BTF/build-id section contents and their section names;
  * non-essential MODULE_AUTHOR/DESCRIPTION/VERSION metadata.
"""

import struct
import sys

ELF_HEADER = struct.Struct("<16sHHIQQQIHHHHHH")
SECTION_HEADER = struct.Struct("<IIQQQQIIQQ")
SYMBOL = struct.Struct("<IBBHQQ")

SHT_NULL = 0
SHT_SYMTAB = 2
SHT_STRTAB = 3
SHT_NOBITS = 8
SHN_UNDEF = 0
SHN_COMMON = 0xFFF2
EM_AARCH64 = 183

DROP_SECTIONS = {
    b".BTF",
    b".BTF.base",
    b".BTF.ext",
    b".comment",
    b".GCC.command.line",
    b".llvm_addrsig",
    b".note.gnu.build-id",
}
MODINFO_DROP = {b"author", b"description", b"srcversion", b"version"}


def cstring(data, offset):
    if offset >= len(data):
        raise ValueError("string offset outside string table")
    end = data.find(b"\0", offset)
    if end < 0:
        raise ValueError("unterminated string table entry")
    return data[offset:end]


def scrub(path):
    with open(path, "rb") as handle:
        original = handle.read()
    if len(original) < ELF_HEADER.size:
        raise ValueError("%s: truncated ELF file" % path)
    header = list(ELF_HEADER.unpack_from(original, 0))
    ident = header[0]
    if ident[:4] != b"\x7fELF" or ident[4] != 2 or ident[5] != 1:
        raise ValueError("%s: expected ELF64 little-endian" % path)
    if header[1] != 1 or header[2] != EM_AARCH64:
        raise ValueError("%s: expected relocatable AArch64 module" % path)
    shoff = header[6]
    shentsize = header[11]
    shnum = header[12]
    shstrndx = header[13]
    if shentsize != SECTION_HEADER.size or shnum == 0 or shstrndx >= shnum:
        raise ValueError("%s: unsupported section table" % path)
    if shoff + shentsize * shnum > len(original):
        raise ValueError("%s: section table outside file" % path)

    buf = bytearray(original)
    sections = []
    for i in range(shnum):
        fields = SECTION_HEADER.unpack_from(buf, shoff + i * shentsize)
        sections.append({
            "name_off": fields[0], "type": fields[1], "flags": fields[2],
            "addr": fields[3], "offset": fields[4], "size": fields[5],
            "link": fields[6], "info": fields[7], "align": fields[8],
            "entsize": fields[9],
        })
    shstr = sections[shstrndx]
    shstr_old = bytes(buf[shstr["offset"]:shstr["offset"] + shstr["size"]])
    names = []
    for section in sections:
        try:
            names.append(cstring(shstr_old, section["name_off"]) if section["name_off"] else b"")
        except ValueError:
            # A previously scrubbed section may have its name cleared.
            names.append(b"")

    def active_range(index, minimum=1):
        section = sections[index]
        start = section["offset"]
        end = start + section["size"]
        if start < minimum or end > len(buf) or end < start:
            raise ValueError("%s: section %r lies outside file" % (path, names[index]))
        return start, end

    # 1. Keep undefined/common symbol names; remove all defined symbol names.
    defined_cleared = 0
    imports_kept = 0
    symtabs = [i for i, s in enumerate(sections) if s["type"] == SHT_SYMTAB]
    if len(symtabs) != 1:
        raise ValueError("%s: expected exactly one .symtab" % path)
    for symtab_index in symtabs:
        symtab = sections[symtab_index]
        strtab_index = symtab["link"]
        if strtab_index >= shnum or sections[strtab_index]["type"] != SHT_STRTAB:
            raise ValueError("%s: .symtab does not link to a string table" % path)
        sym_start, sym_end = active_range(symtab_index)
        str_start, str_end = active_range(strtab_index)
        old_str = bytes(buf[str_start:str_end])
        entries = symtab["entsize"] or SYMBOL.size
        if entries != SYMBOL.size or symtab["size"] % entries:
            raise ValueError("%s: unexpected symbol entry size" % path)
        new_str = bytearray(b"\0")
        name_offsets = {b"": 0}
        for offset in range(sym_start, sym_end, entries):
            st_name, st_info, st_other, st_shndx, st_value, st_size = SYMBOL.unpack_from(buf, offset)
            keep_name = st_shndx in (SHN_UNDEF, SHN_COMMON)
            if offset == sym_start:
                continue
            if keep_name:
                if st_name:
                    old_name = cstring(old_str, st_name)
                    new_off = name_offsets.get(old_name)
                    if new_off is None:
                        new_off = len(new_str)
                        name_offsets[old_name] = new_off
                        new_str.extend(old_name + b"\0")
                    SYMBOL.pack_into(buf, offset, new_off, st_info, st_other, st_shndx, st_value, st_size)
                if st_name:
                    imports_kept += 1
            else:
                if st_name:
                    defined_cleared += 1
                    SYMBOL.pack_into(buf, offset, 0, st_info, st_other, st_shndx, st_value, st_size)
        if len(new_str) > len(old_str):
            raise ValueError("%s: rebuilt string table grew" % path)
        buf[str_start:str_end] = bytes(new_str).ljust(len(old_str), b"\0")
        sections[strtab_index]["size"] = len(new_str)

    # 2. Keep only loader-relevant module metadata.
    modinfo_count = 0
    for index, name in enumerate(names):
        if name != b".modinfo":
            continue
        section = sections[index]
        start, end = active_range(index)
        kept = []
        for item in bytes(buf[start:end]).split(b"\0"):
            if not item:
                continue
            key = item.split(b"=", 1)[0]
            if key not in MODINFO_DROP:
                kept.append(item)
        packed = b"".join(item + b"\0" for item in kept)
        buf[start:end] = packed.ljust(end - start, b"\0")
        section["size"] = len(packed)
        modinfo_count += 1
    if modinfo_count != 1:
        raise ValueError("%s: expected exactly one .modinfo" % path)

    # 3. Erase non-allocated toolchain/BTF sections in place.  Keeping section
    # indices and offsets stable avoids disturbing any relocation reference.
    dropped = set()
    for index, name in enumerate(names):
        if name in DROP_SECTIONS:
            section = sections[index]
            if section["type"] != SHT_NOBITS:
                start, end = active_range(index)
                buf[start:end] = b"\0" * (end - start)
            section.update(type=SHT_NULL, flags=0, offset=0, size=0, link=0,
                           info=0, align=0, entsize=0, name_off=0)
            dropped.add(index)

    # 4. Rebuild the section-name table so erased section names disappear too.
    if shstrndx == 0 or sections[shstrndx]["type"] != SHT_STRTAB:
        raise ValueError("%s: missing section-name string table" % path)
    shstr_start, shstr_end = active_range(shstrndx)
    new_shstr = bytearray(b"\0")
    offsets = {b"": 0}
    new_name_offsets = {}
    shstr_final = len(shstr_old)
    for index, section in enumerate(sections):
        if index == 0 or index in dropped:
            new_name_offsets[index] = 0
            continue
        name = names[index]
        offset = offsets.get(name)
        if offset is None:
            offset = len(new_shstr)
            offsets[name] = offset
            new_shstr.extend(name + b"\0")
        new_name_offsets[index] = offset
    if len(new_shstr) <= shstr_end - shstr_start:
        for index, offset in new_name_offsets.items():
            sections[index]["name_off"] = offset
        buf[shstr_start:shstr_end] = bytes(new_shstr).ljust(shstr_end - shstr_start, b"\0")
        sections[shstrndx]["size"] = len(new_shstr)
        shstr_final = len(new_shstr)
    else:
        # LLVM's linker shares suffixes between section names; without that
        # layout the table would grow.  Keep the original table and only
        # detach dropped names from their section headers.
        for index in dropped:
            sections[index]["name_off"] = 0

    for index, section in enumerate(sections):
        SECTION_HEADER.pack_into(
            buf, shoff + index * shentsize, section["name_off"], section["type"],
            section["flags"], section["addr"], section["offset"], section["size"],
            section["link"], section["info"], section["align"], section["entsize"])

    if bytes(buf) != original:
        with open(path, "wb") as handle:
            handle.write(buf)
    return defined_cleared, imports_kept, len(shstr_old), shstr_final


def main(argv):
    if len(argv) < 2:
        print("usage: scrub_module.py <module.ko> [...]", file=sys.stderr)
        return 2
    for path in argv[1:]:
        cleared, imports, old_names, new_names = scrub(path)
        print("%s: removed %d defined symbol names; kept %d imports; shstrtab %d -> %d bytes"
              % (path, cleared, imports, old_names, new_names))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
