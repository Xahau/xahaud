#!/usr/bin/env python3
"""
hpbuild: build and inspect xahaud hot patch blobs (featureHotPatch).

  hpbuild.py image-id  XAHAUD
      Print the ImageID of a xahaud binary built with -Dhotpatch=ON.

  hpbuild.py build --image XAHAUD --out FIX.xhp [options] OBJECT...
      Prelink the relocatable OBJECTs against XAHAUD and write a blob that
      redirects the image's functions to the ones the OBJECTs define.

      --replace SYM[,SYM...]  functions to redirect, by linker (mangled)
                              name. Default: every function the OBJECTs
                              define strongly that the image also defines.
      --after PREV.xhp        place the payload directly after PREV's. A
                              process keeps every payload it has mapped, so
                              each generation needs fresh addresses.
      --arena-offset N        place the payload at image relative address N.
                              Default: the start of the arena.
      --immediate             flag the blob as safe to apply without the
                              stack check.

  hpbuild.py patch-id [--amendment HEX] [--carries HEX[,HEX...]] BLOB...
      Print the PatchID committing to the BLOBs (one per image), and the
      fields of the HotPatchPropose transaction. --amendment is the
      amendment the patch enables; --carries lists amendments enabled by
      earlier patches whose code the BLOBs still contain.

  hpbuild.py show BLOB
      Print a blob's header and sites.

The OBJECTs must be compiled exactly as the image was (same compiler, same
flags, -fPIE). Everything they reference and do not define is resolved
against the image: its global symbols, its local symbols where the name is
unique, and its PLT for functions it imports from shared libraries.

Not supported: thread-local storage, static constructors (.init_array) in
the OBJECTs, and references that need a 32 bit absolute address. hpbuild
stops with an error rather than emit a blob that uses them.

Needs binutils (ld) and Python 3.8+. No third party modules.
"""

import argparse
import hashlib
import os
import struct
import subprocess
import sys
import tempfile

MAGIC = b"XHP1"
HEADER_SIZE = 80
PAGE = 4096
MAX_BLOB = 16384 * 32
MAX_IMAGE_SPAN = 0x7FFF0000
NO_EH_FRAME = 0xFFFFFFFF
FLAG_IMMEDIATE = 1
PAD = b"\x90" * 5
ENDBR64 = b"\xf3\x0f\x1e\xfa"

PT_LOAD = 1
PF_W = 2
SHT_SYMTAB, SHT_RELA, SHT_NOBITS, SHT_DYNSYM = 2, 4, 8, 11
SHF_ALLOC = 2
SHN_UNDEF = 0
STT_OBJECT, STT_FUNC, STT_SECTION, STT_FILE, STT_TLS, STT_GNU_IFUNC = (
    1, 2, 3, 4, 6, 10)
STB_LOCAL, STB_GLOBAL = 0, 1

# x86-64 relocations
R_NONE, R_64, R_PC32, R_GOT32, R_PLT32 = 0, 1, 2, 3, 4
R_GOTPCREL, R_32, R_32S, R_16, R_PC16, R_8, R_PC8 = 9, 10, 11, 12, 13, 14, 15
R_PC64, R_GOTOFF64, R_GOTPC32 = 24, 25, 26
R_SIZE32, R_SIZE64 = 32, 33
R_GOTPCRELX, R_REX_GOTPCRELX = 41, 42
RELOCS_RELATIVE = {
    R_NONE, R_PC32, R_PLT32, R_GOTPCREL, R_PC64, R_GOTOFF64, R_GOTPC32,
    R_SIZE32, R_SIZE64, R_GOTPCRELX, R_REX_GOTPCRELX, R_PC16, R_PC8}
RELOC_NAMES = {
    R_32: "R_X86_64_32", R_32S: "R_X86_64_32S", R_16: "R_X86_64_16",
    R_8: "R_X86_64_8", R_GOT32: "R_X86_64_GOT32", 16: "R_X86_64_DTPMOD64",
    17: "R_X86_64_DTPOFF64", 18: "R_X86_64_TPOFF64", 19: "R_X86_64_TLSGD",
    20: "R_X86_64_TLSLD", 21: "R_X86_64_DTPOFF32", 22: "R_X86_64_GOTTPOFF",
    23: "R_X86_64_TPOFF32"}


class Error(Exception):
    pass


class Elf:
    """Just enough of an ELF64 little endian reader."""

    def __init__(self, path):
        self.path = path
        with open(path, "rb") as f:
            self.data = f.read()
        d = self.data
        if d[:4] != b"\x7fELF" or d[4] != 2 or d[5] != 1:
            raise Error(f"{path}: not a 64 bit little endian ELF file")
        (self.type, self.machine) = struct.unpack_from("<HH", d, 16)
        if self.machine != 62:
            raise Error(f"{path}: not x86-64")
        (phoff, shoff) = struct.unpack_from("<QQ", d, 32)
        (phentsize, phnum, shentsize, shnum, shstrndx) = struct.unpack_from(
            "<HHHHH", d, 54)

        self.segments = []
        for i in range(phnum):
            (p_type, p_flags, p_offset, p_vaddr, _, p_filesz,
             p_memsz, _) = struct.unpack_from("<IIQQQQQQ", d,
                                              phoff + i * phentsize)
            self.segments.append(
                dict(type=p_type, flags=p_flags, offset=p_offset,
                     vaddr=p_vaddr, filesz=p_filesz, memsz=p_memsz))

        self.sections = []
        for i in range(shnum):
            (name, typ, flags, addr, offset, size, link, info, _,
             entsize) = struct.unpack_from("<IIQQQQIIQQ", d,
                                           shoff + i * shentsize)
            self.sections.append(
                dict(name_off=name, type=typ, flags=flags, addr=addr,
                     offset=offset, size=size, link=link, info=info,
                     entsize=entsize, index=i))
        if shnum:
            strtab = self.sections[shstrndx]
            for s in self.sections:
                s["name"] = self._str(strtab, s["name_off"])

    def _str(self, strtab, off):
        start = strtab["offset"] + off
        end = self.data.index(b"\0", start)
        return self.data[start:end].decode("utf-8", "replace")

    def section(self, name):
        for s in self.sections:
            if s["name"] == name:
                return s
        return None

    def contents(self, s):
        if s["type"] == SHT_NOBITS:
            return bytes(s["size"])
        return self.data[s["offset"]:s["offset"] + s["size"]]

    def symbols(self, table_type=SHT_SYMTAB):
        """Every entry of the symbol table, in order."""
        out = []
        for s in self.sections:
            if s["type"] != table_type:
                continue
            strtab = self.sections[s["link"]]
            for i in range(s["size"] // 24):
                (name, info, other, shndx, value, size) = struct.unpack_from(
                    "<IBBHQQ", self.data, s["offset"] + i * 24)
                out.append(
                    dict(name=self._str(strtab, name), bind=info >> 4,
                         type=info & 15, shndx=shndx, value=value, size=size,
                         other=other))
        return out

    def relocations(self):
        """(section the relocations apply to, offset, type, symbol index)."""
        for s in self.sections:
            if s["type"] != SHT_RELA:
                continue
            target = self.sections[s["info"]]
            for i in range(s["size"] // 24):
                (r_offset, r_info, _) = struct.unpack_from(
                    "<QQq", self.data, s["offset"] + i * 24)
                yield (target, r_offset, r_info & 0xFFFFFFFF, r_info >> 32,
                       s)

    def read(self, addr, size):
        """Bytes at a virtual address."""
        for s in self.sections:
            if (s["flags"] & SHF_ALLOC and s["type"] != SHT_NOBITS and
                    s["addr"] <= addr and
                    addr + size <= s["addr"] + s["size"]):
                off = s["offset"] + addr - s["addr"]
                return self.data[off:off + size]
        raise Error(f"{self.path}: nothing at address {addr:#x}")


def sha512_half(data):
    return hashlib.sha512(data).digest()[:32]


def image_id(elf):
    """SHA512-half over the image's read-only load segments.

    Matches computeImageID() in HotPatchManager.cpp, which hashes the same
    bytes out of the running process.
    """
    h = hashlib.sha512()
    h.update(b"XHPI")
    for seg in elf.segments:
        if seg["type"] != PT_LOAD or seg["flags"] & PF_W:
            continue
        h.update(struct.pack("<QQ", seg["vaddr"], seg["filesz"]))
        h.update(elf.data[seg["offset"]:seg["offset"] + seg["filesz"]])
    return h.digest()[:32]


def parse_blob(blob):
    if len(blob) < HEADER_SIZE or blob[:4] != MAGIC:
        raise Error("not a hot patch blob")
    (flags,) = struct.unpack_from("<I", blob, 4)
    image = blob[8:40]
    (arena, code, data, bss, nsites, nfixups, eh, text) = struct.unpack_from(
        "<QIIIIIII", blob, 40)
    sites = [struct.unpack_from("<QII", blob, HEADER_SIZE + 16 * i)
             for i in range(nsites)]
    return dict(flags=flags, image=image, arena=arena, code=code, data=data,
                bss=bss, sites=sites, nfixups=nfixups, eh=eh, text=text,
                mem=((code + PAGE - 1) & ~(PAGE - 1)) + data + bss)


class Image:
    """The xahaud binary a blob is built against."""

    def __init__(self, path):
        self.elf = Elf(path)
        # Symbol values are only offsets from the image base in a PIE.
        loads = [s["vaddr"] for s in self.elf.segments if s["type"] == PT_LOAD]
        if self.elf.type != 3 or not loads or min(loads) != 0:
            raise Error(f"{path}: not a position independent executable")
        self.globals = {}
        self.locals = {}
        self.tls = set()
        for sym in self.elf.symbols():
            if sym["shndx"] == SHN_UNDEF or not sym["name"]:
                continue
            if sym["type"] in (STT_SECTION, STT_FILE):
                continue
            if sym["type"] == STT_TLS:
                self.tls.add(sym["name"])
                continue
            if sym["bind"] == STB_LOCAL:
                self.locals.setdefault(sym["name"], []).append(sym)
            else:
                self.globals[sym["name"]] = sym
        if not self.globals and not self.locals:
            raise Error(f"{path}: has no symbol table (stripped?)")
        for needed in ("__hp_arena_start", "__hp_arena_end",
                       "__hp_text_start", "__hp_text_end"):
            if self.find(needed) is None:
                raise Error(f"{path}: not built with -Dhotpatch=ON "
                            f"({needed} is missing)")
        self.arena_start = self.find("__hp_arena_start")["value"]
        self.arena_end = self.find("__hp_arena_end")["value"]
        self.plt = self._plt()

    def find(self, name):
        """The image's definition of `name`: global first, else a local if
        exactly one local has that name."""
        sym = self.globals.get(name)
        if sym is not None:
            return sym
        cands = self.locals.get(name, [])
        if len(cands) == 1:
            return cands[0]
        if len(cands) > 1:
            raise Error(f"{name}: {len(cands)} local symbols of the image "
                        "have this name, cannot tell which is meant")
        return None

    def _plt(self):
        """Imported function name -> address of the image's PLT stub."""
        elf = self.elf
        rela = elf.section(".rela.plt")
        if rela is None:
            return {}
        dynsyms = elf.symbols(SHT_DYNSYM)
        sec = elf.section(".plt.sec")
        first = 0
        if sec is None:
            sec = elf.section(".plt")
            first = 1
        if sec is None:
            return {}
        out = {}
        for i in range(rela["size"] // 24):
            (_, r_info, _) = struct.unpack_from(
                "<QQq", elf.data, rela["offset"] + i * 24)
            idx = r_info >> 32
            if 0 < idx < len(dynsyms):
                out[dynsyms[idx]["name"]] = sec["addr"] + 16 * (i + first)
        return out

    def site(self, name):
        """(pad address, bytes from the pad to the function's end)."""
        sym = self.find(name)
        if sym is None or sym["type"] not in (STT_FUNC, STT_GNU_IFUNC):
            raise Error(f"{name}: the image has no such function")
        addr, size = sym["value"], sym["size"]
        head = self.elf.read(addr, min(size, 9))
        if head[:5] == PAD:
            pad = addr
        elif head[:4] == ENDBR64 and head[4:9] == PAD:
            pad = addr + 4
        else:
            raise Error(f"{name}: has no patch pad. It was not compiled "
                        "with -fpatchable-function-entry=5")
        return pad, size - (pad - addr)


def run(cmd):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                       universal_newlines=True)
    if r.returncode != 0:
        raise Error(f"{' '.join(cmd)}\n{r.stderr.strip()}")
    return r.stdout


def build(args):
    image = Image(args.image)

    # What the objects define and what they need.
    defined, undefined, functions, strong = set(), set(), set(), set()
    for path in args.objects:
        obj = Elf(path)
        if obj.type != 1:
            raise Error(f"{path}: not a relocatable object")
        for s in obj.sections:
            n = s["name"]
            if s["size"] and (n.startswith((".init_array", ".ctors",
                                            ".preinit_array", ".tdata",
                                            ".tbss"))):
                raise Error(f"{path}: has a {n} section. Static "
                            "constructors and thread-local storage are not "
                            "supported in a blob")
        for sym in obj.symbols():
            if not sym["name"] or sym["bind"] == STB_LOCAL:
                continue
            if sym["shndx"] == SHN_UNDEF:
                undefined.add(sym["name"])
            else:
                defined.add(sym["name"])
                if sym["type"] == STT_FUNC:
                    functions.add(sym["name"])
                    if sym["bind"] == STB_GLOBAL:
                        strong.add(sym["name"])
    undefined -= defined

    # Which functions of the image the blob takes over.
    if args.replace:
        replace = [n for part in args.replace for n in part.split(",") if n]
        for name in replace:
            if name not in functions:
                raise Error(f"{name}: the objects define no such function")
    else:
        # Weak definitions are inline functions and template instantiations
        # that came along with the objects. The blob uses its own copy of
        # those, and the image keeps its own.
        replace = sorted(
            n for n in strong
            if (image.globals.get(n) or {}).get("type") == STT_FUNC)
    if not replace:
        raise Error("the objects define no function that the image has")

    # Resolve everything else against the image.
    assigns = []
    for name in sorted(undefined):
        if name in image.tls:
            raise Error(f"{name}: is thread-local in the image. "
                        "Thread-local storage is not supported in a blob")
        sym = image.find(name)
        if sym is not None:
            assigns.append((name, sym["value"]))
        elif name in image.plt:
            assigns.append((name, image.plt[name]))
        elif name == "_GLOBAL_OFFSET_TABLE_":
            continue
        else:
            raise Error(f"{name}: undefined, and the image neither defines "
                        "it nor imports it through its PLT")

    # Where the payload goes.
    if args.after:
        with open(args.after, "rb") as f:
            prev = parse_blob(f.read())
        arena = (prev["arena"] + prev["mem"] + PAGE - 1) & ~(PAGE - 1)
    elif args.arena_offset is not None:
        arena = int(args.arena_offset, 0)
    else:
        arena = image.arena_start
    if arena % PAGE:
        raise Error("the arena offset must be a multiple of 4096")

    with tempfile.TemporaryDirectory() as tmp:
        script = os.path.join(tmp, "blob.lds")
        linked = os.path.join(tmp, "blob.elf")
        with open(script, "w") as f:
            for name, value in assigns:
                f.write(f'"{name}" = {value:#x};\n')
            f.write(f"""
SECTIONS
{{
  . = {arena:#x};
  __hp_code_start = .;
  .text : {{ *(.text .text.*) }}
  __hp_text_end = .;
  .rodata : {{ *(.rodata .rodata.*) *(.gcc_except_table .gcc_except_table.*) }}
  .eh_frame : ALIGN(8) {{ KEEP(*(.eh_frame)) LONG(0) }}
  __hp_code_end = .;
  . = ALIGN({PAGE});
  __hp_data_start = .;
  .data : {{ *(.data.rel.ro .data.rel.ro.*) *(.data .data.*) }}
  .got : {{ *(.got) *(.got.plt) }}
  __hp_data_end = .;
  .bss : {{ *(.bss .bss.*) *(COMMON) }}
  __hp_bss_end = .;
  /DISCARD/ : {{ *(.comment) *(.note .note.*) *(__patchable_function_entries) }}
}}
""")
        run([args.ld, "-m", "elf_x86_64", "-static", "--no-dynamic-linker",
             "-z", "norelro", "-z", "noseparate-code", "--build-id=none",
             "--no-relax", "--emit-relocs", "-e", "0", "-T", script,
             "-o", linked] + args.objects)
        blob_elf = Elf(linked)

    syms = {s["name"]: s for s in blob_elf.symbols() if s["name"]}
    code_end = syms["__hp_code_end"]["value"]
    text_end = syms["__hp_text_end"]["value"]
    data_start = syms["__hp_data_start"]["value"]
    data_end = syms["__hp_data_end"]["value"]
    bss_end = syms["__hp_bss_end"]["value"]

    code = bytearray(code_end - arena)
    data = bytearray(data_end - data_start)
    for s in blob_elf.sections:
        if not (s["flags"] & SHF_ALLOC) or s["type"] == SHT_NOBITS:
            continue
        if not s["size"]:
            continue
        body = blob_elf.contents(s)
        if arena <= s["addr"] and s["addr"] + s["size"] <= code_end:
            code[s["addr"] - arena:s["addr"] - arena + s["size"]] = body
        elif data_start <= s["addr"] and s["addr"] + s["size"] <= data_end:
            off = s["addr"] - data_start
            data[off:off + s["size"]] = body
        else:
            raise Error(f"section {s['name']} is in neither the blob's code "
                        "nor its data")

    # Slots that hold an absolute address get the image base added at load.
    fixups = set()
    symtab = blob_elf.symbols()
    for (target, offset, rtype, symidx, _) in blob_elf.relocations():
        if not target["flags"] & SHF_ALLOC:
            continue
        if rtype == R_64:
            fixups.add(offset)
        elif rtype not in RELOCS_RELATIVE:
            name = symtab[symidx]["name"] if symidx < len(symtab) else "?"
            raise Error(
                f"{RELOC_NAMES.get(rtype, 'relocation %d' % rtype)} against "
                f"'{name}' in {target['name']}: a blob can hold only "
                "position independent references. Compile with -fPIE")
    got = blob_elf.section(".got")
    if got is not None and got["size"]:
        body = blob_elf.contents(got)
        for i in range(0, got["size"], 8):
            if struct.unpack_from("<Q", body, i)[0]:
                fixups.add(got["addr"] + i)

    def payload_offset(addr):
        if arena <= addr and addr + 8 <= code_end:
            return addr - arena
        if data_start <= addr and addr + 8 <= data_end:
            return addr - arena
        raise Error(f"fixup at {addr:#x} is outside the payload")

    fixups = sorted(payload_offset(a) for a in fixups)

    eh = blob_elf.section(".eh_frame")
    eh_offset = NO_EH_FRAME
    if eh is not None and eh["size"] > 4:
        eh_offset = eh["addr"] - arena

    sites = []
    for name in replace:
        pad, func_size = image.site(name)
        new = syms.get(name)
        if new is None or not (arena <= new["value"] < text_end):
            raise Error(f"{name}: not in the linked blob")
        sites.append((pad, func_size, new["value"] - arena))
    sites.sort()
    for a, b in zip(sites, sites[1:]):
        if b[0] < a[0] + 5:
            raise Error("two replaced functions share a patch pad")

    mem = (data_start - arena) + len(data) + (bss_end - data_end)
    if arena < image.arena_start or arena + mem > image.arena_end:
        raise Error("the payload does not fit in the image's arena")
    if arena + mem > MAX_IMAGE_SPAN:
        raise Error("the payload is beyond the 2 GiB image span")

    flags = FLAG_IMMEDIATE if args.immediate else 0
    blob = bytearray()
    blob += MAGIC
    blob += struct.pack("<I", flags)
    blob += image_id(image.elf)
    blob += struct.pack("<QIIIIIIII", arena, len(code), len(data),
                        bss_end - data_end, len(sites), len(fixups),
                        eh_offset, text_end - arena, 0)
    assert len(blob) == HEADER_SIZE
    for (pad, func_size, target) in sites:
        blob += struct.pack("<QII", pad, func_size, target)
    for f in fixups:
        blob += struct.pack("<I", f)
    blob += code
    blob += data

    if len(blob) > MAX_BLOB:
        raise Error(f"the blob is {len(blob)} bytes, the limit is {MAX_BLOB}")

    with open(args.out, "wb") as f:
        f.write(blob)

    print(f"{args.out}: {len(blob)} bytes, {len(sites)} sites, "
          f"{len(fixups)} fixups, payload at {arena:#x}+{mem:#x}")
    print(f"  image  {image_id(image.elf).hex().upper()}")
    print(f"  digest {sha512_half(bytes(blob)).hex().upper()}")
    for name in replace:
        print(f"  replaces {name}")


def cmd_image_id(args):
    print(image_id(Elf(args.image)).hex().upper())


def cmd_patch_id(args):
    images = []
    for path in args.blobs:
        with open(path, "rb") as f:
            blob = f.read()
        b = parse_blob(blob)
        images.append((b["image"], sha512_half(blob), len(blob)))
    images.sort()
    if len({i[0] for i in images}) != len(images):
        raise Error("two blobs are for the same image")

    amendment = bytes(32)
    if args.amendment:
        amendment = bytes.fromhex(args.amendment)
        if len(amendment) != 32:
            raise Error("the amendment must be 64 hex digits")

    # HashPrefix::hotPatch, then the fields big endian as hash_append
    # writes them. See hotpatch::patchID().
    carried = []
    for part in args.carries or []:
        for a in part.split(","):
            if a:
                carried.append(bytes.fromhex(a))
    carried.sort()
    if any(len(a) != 32 for a in carried) or len(set(carried)) != len(carried):
        raise Error("--carries takes distinct amendments of 64 hex digits")

    h = hashlib.sha512()
    h.update(b"HPT\0")
    h.update(amendment)
    h.update(struct.pack(">I", len(carried)))
    for a in carried:
        h.update(a)
    h.update(struct.pack(">I", len(images)))
    for (image, digest, size) in images:
        h.update(image)
        h.update(digest)
        h.update(struct.pack(">I", size))
    print(f"PatchID {h.digest()[:32].hex().upper()}")
    if args.amendment:
        print(f'"Amendment": "{amendment.hex().upper()}",')
    if carried:
        print('"Amendments": [%s],' %
              ", ".join('"%s"' % a.hex().upper() for a in carried))
    print('"HotPatchImages": [')
    for n, (image, digest, size) in enumerate(images):
        comma = "," if n + 1 < len(images) else ""
        print('  {"HotPatchImage": {"ImageID": "%s", "Digest": "%s", '
              '"HotPatchSize": %d}}%s' %
              (image.hex().upper(), digest.hex().upper(), size, comma))
    print("]")


def cmd_show(args):
    with open(args.blob, "rb") as f:
        blob = f.read()
    b = parse_blob(blob)
    print(f"image   {b['image'].hex().upper()}")
    print(f"digest  {sha512_half(blob).hex().upper()}")
    print(f"flags   {b['flags']:#x}"
          f"{' immediate' if b['flags'] & FLAG_IMMEDIATE else ''}")
    print(f"payload {b['arena']:#x}+{b['mem']:#x} (code {b['code']} of which "
          f"text {b['text']}, data {b['data']}, bss {b['bss']})")
    print(f"fixups  {b['nfixups']}")
    for (pad, size, target) in b["sites"]:
        print(f"site    {pad:#x} +{size} -> payload+{target:#x}")


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    sub = ap.add_subparsers(dest="cmd")
    sub.required = True

    p = sub.add_parser("image-id")
    p.add_argument("image")
    p.set_defaults(fn=cmd_image_id)

    p = sub.add_parser("build")
    p.add_argument("--image", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--replace", action="append")
    p.add_argument("--after")
    p.add_argument("--arena-offset")
    p.add_argument("--immediate", action="store_true")
    p.add_argument("--ld", default="ld")
    p.add_argument("objects", nargs="+")
    p.set_defaults(fn=build)

    p = sub.add_parser("patch-id")
    p.add_argument("--amendment")
    p.add_argument("--carries", action="append")
    p.add_argument("blobs", nargs="+")
    p.set_defaults(fn=cmd_patch_id)

    p = sub.add_parser("show")
    p.add_argument("blob")
    p.set_defaults(fn=cmd_show)

    args = ap.parse_args()
    try:
        args.fn(args)
    except Error as e:
        print(f"hpbuild: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
