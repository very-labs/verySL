#!/usr/bin/env python3
"""VSLB reference encoder/decoder for verySL v0.7 (NON-NORMATIVE).

Correctness reference for docs/wire-format.md + v0.7 L0 Core Model:
  * text -> model -> VSLB -> model -> text is lossless;
  * encoding is deterministic (same model -> same bytes & same model_hash);
  * optional HASH section stores 64-bit Merkle hashes for O(1) subtree pruning;
  * supports v0.7 unified addressing (up_levels, ./, ../, #N) and frame mounts.
"""

from __future__ import annotations

import struct
from typing import Any, Optional

import vsl
import vsldiff

MAGIC = b"VSLB"
VERSION = 0
HEADER_SIZE = 32
SECTION_HEADER_SIZE = 16

FLAG_HAS_HASHES = 1 << 4


# ---------------------------------------------------------------------------
# Strings
# ---------------------------------------------------------------------------


def _collect_ref(r: Optional[vsl.Ref], out: set[str]) -> None:
    if r is None:
        return
    for p in r.parts:
        out.add(p.name)


def _collect_type(t: Optional[vsl.Type], out: set[str]) -> None:
    if t is None:
        return
    if isinstance(t, vsl.TNamed):
        _collect_ref(t.ref, out)
    elif isinstance(t, vsl.TSeq):
        _collect_type(t.elem, out)
    elif isinstance(t, vsl.TApply):
        _collect_type(t.base, out)
        for a in t.args:
            _collect_type(a, out)
    elif isinstance(t, vsl.TColumns):
        _collect_type(t.elem, out)
        out.update(t.names)
    elif isinstance(t, vsl.TFunc):
        for p in t.params:
            _collect_type(p, out)
        _collect_type(t.ret, out)


def _collect_value(v: Any, out: set[str]) -> None:
    if isinstance(v, vsl.Scalar):
        if v.kind == "string":
            out.add(v.value)
    elif isinstance(v, vsl.Ref):
        _collect_ref(v, out)
    elif isinstance(v, vsl.Container):
        _collect_container(v, out)
    elif isinstance(v, vsl.Mount):
        _collect_mount(v, out)
    elif isinstance(v, vsl.EntryValue):
        _collect_entry(v.entry, out)


def _collect_tail(t: Optional[vsl.Tail], out: set[str]) -> None:
    if t is None:
        return
    _collect_type(t.type, out)
    _collect_tail(t.init, out)
    _collect_value(t.value, out)
    if t.targets:
        for r in t.targets:
            _collect_ref(r, out)
    _collect_container(t.block, out)


def _collect_container(c: Optional[vsl.Container], out: set[str]) -> None:
    if c is None:
        return
    for e in c.entries:
        _collect_entry(e, out)


def _collect_mount(m: Optional[vsl.Mount], out: set[str]) -> None:
    if m is None:
        return
    _collect_ref(m.path, out)
    p = m.payload
    if isinstance(p, vsl.Container):
        _collect_container(p, out)
    elif isinstance(p, vsl.Mount):
        _collect_mount(p, out)
    elif isinstance(p, (vsl.Scalar, vsl.Ref, vsl.EntryValue)):
        _collect_value(p, out)


def _collect_entry(e: Optional[vsl.Entry], out: set[str]) -> None:
    if e is None:
        return
    _collect_ref(e.head, out)
    for t in e.typeargs:
        _collect_type(t, out)
    _collect_container(e.params, out)
    _collect_tail(e.tail, out)
    for m in e.mounts:
        _collect_mount(m, out)


def _collect_document(doc: vsl.Document) -> list[str]:
    out: set[str] = {""}
    _collect_ref(doc.package, out)
    for m in doc.package_mounts:
        _collect_mount(m, out)
    for u in doc.usings:
        _collect_ref(u, out)
    for um in doc.using_mounts:
        for m in um:
            _collect_mount(m, out)
    for e in doc.entries:
        _collect_entry(e, out)
    for e in doc.metadata_decls:
        _collect_entry(e, out)
    return sorted(out, key=lambda s: s.encode("utf-8"))


# ---------------------------------------------------------------------------
# Encoder
# ---------------------------------------------------------------------------

SCOPE = {None: 0, "/": 1, ".": 2, "..": 3, "./": 4, "../": 5}
SCOPE_R = {v: k for k, v in SCOPE.items()}
SEP = {None: 0, "/": 1, ".": 2}
SEP_R = {v: k for v, k in [(v, k) for k, v in SEP.items()]}
KIND = {"brace": 0, "bracket": 1, "paren": 2}
KIND_R = {v: k for k, v in KIND.items()}
ROLE = {"block": 0, "object": 1, "list": 2, "params": 3, "bag": 4}
ROLE_R = {v: k for k, v in ROLE.items()}
TAILK = {"typed": 0, "bind": 1, "in": 2, "out": 3, "inout": 4, "body": 5, "bare": 6}
TAILK_R = {v: k for k, v in TAILK.items()}
TYPEK = {"named": 0, "seq": 1, "apply": 2, "columns": 3, "function": 4}
TYPEK_R = {v: k for k, v in TYPEK.items()}
VALK = {"int": 1, "float": 2, "string": 3, "nan": 4, "inf": 5, "neginf": 6,
        "ref": 7, "container": 8, "mount": 9, "entry": 10}
VALK_R = {v: k for k, v in VALK.items()}


class Encoder:
    def __init__(self, strings: list[str]) -> None:
        self.strmap = {s: i for i, s in enumerate(strings)}
        self.entries: list[Any] = [None]
        self.entry_hashes: list[int] = [0]
        self.containers: list[Any] = [None]
        self.container_hashes: list[int] = [0]
        self.tails: list[Any] = [None]
        self.mounts: list[Any] = [None]
        self.types: list[Any] = [None]
        self.values: list[Any] = [None]
        self.refs: list[Any] = [None]
        self.parts: list[Any] = [None]
        self.chld: list[int] = []
        self.root = (0, 0, 0, 0, 0, 0, 0, 0)

    def seq(self, ids: list[int]) -> tuple[int, int]:
        if not ids:
            return 0, 0
        off = len(self.chld)
        self.chld.extend(ids)
        return off, len(ids)

    def s(self, text: str) -> int:
        return self.strmap[text]

    def add_ref(self, r: Optional[vsl.Ref]) -> int:
        if r is None:
            return 0
        rid = len(self.refs)
        self.refs.append(None)
        parts = []
        for p in r.parts:
            pid = len(self.parts)
            if p.ordinal is not None and (p.name or p.quoted or not 0 <= p.ordinal < 0xFFFFFFFF):
                raise ValueError("invalid list index")
            sepq = SEP[p.sep] | ((1 if p.quoted else 0) << 8)
            ordinal = 0xFFFFFFFF if p.ordinal is None else p.ordinal
            self.parts.append((sepq, self.s(p.name), ordinal, 0))
            parts.append(pid)
        off, cnt = self.seq(parts)
        self.refs[rid] = (SCOPE[r.scope], off, cnt, r.up_levels)
        return rid

    def add_type(self, t: vsl.Type) -> int:
        tid = len(self.types)
        self.types.append(None)
        if isinstance(t, vsl.TNamed):
            rec = (TYPEK["named"], self.add_ref(t.ref), 0, 0, 0, 0, 0, 0)
        elif isinstance(t, vsl.TSeq):
            rec = (TYPEK["seq"], self.add_type(t.elem), t.length or 0, 0, 0, 0, 0, 0)
        elif isinstance(t, vsl.TApply):
            base = self.add_type(t.base)
            off, cnt = self.seq([self.add_type(a) for a in t.args])
            rec = (TYPEK["apply"], base, off, cnt, 0, 0, 0, 0)
        elif isinstance(t, vsl.TColumns):
            off, cnt = self.seq([self.s(n) for n in t.names])
            rec = (TYPEK["columns"], self.add_type(t.elem), off, cnt, 0, 0, 0, 0)
        elif isinstance(t, vsl.TFunc):
            off, cnt = self.seq([self.add_type(p) for p in t.params])
            rec = (TYPEK["function"], off, cnt, self.add_type(t.ret) if t.ret else 0,
                   0, 0, 0, 0)
        else:
            raise TypeError(t)
        self.types[tid] = rec
        return tid

    def add_value(self, v: Any) -> int:
        vid = len(self.values)
        self.values.append(None)
        if isinstance(v, vsl.Scalar):
            if v.kind == "int":
                x = int(v.value)
                rec = (VALK["int"], x & 0xFFFFFFFF, (x >> 32) & 0xFFFFFFFF, 0)
            elif v.kind == "float":
                val = float(v.value)
                if val == 0.0:
                    val = 0.0
                bits = struct.unpack("<Q", struct.pack("<d", val))[0]
                rec = (VALK["float"], bits & 0xFFFFFFFF, (bits >> 32) & 0xFFFFFFFF, 0)
            else:
                rec = (VALK[v.kind], self.s(v.value) if v.kind == "string" else 0, 0, 0)
        elif isinstance(v, vsl.Ref):
            rec = (VALK["ref"], self.add_ref(v), 0, 0)
        elif isinstance(v, vsl.Container):
            rec = (VALK["container"], self.add_container(v), 0, 0)
        elif isinstance(v, vsl.Mount):
            rec = (VALK["mount"], self.add_mount(v), 0, 0)
        elif isinstance(v, vsl.EntryValue):
            rec = (VALK["entry"], self.add_entry(v.entry), 0, 0)
        else:
            raise TypeError(v)
        self.values[vid] = rec
        return vid

    def add_tail(self, t: vsl.Tail) -> int:
        tid = len(self.tails)
        self.tails.append(None)
        k = TAILK[t.kind]
        if t.kind == "typed":
            rec = (k, self.add_type(t.type), self.add_tail(t.init) if t.init else 0,
                   0, 0, 0, 0, 0)
        elif t.kind in ("bind", "in", "bare"):
            rec = (k, self.add_value(t.value), 0, 0, 0, 0, 0, 0)
        elif t.kind == "out":
            off, cnt = self.seq([self.add_ref(r) for r in (t.targets or [])])
            rec = (k, off, cnt, self.add_container(t.block) if t.block else 0,
                   0, 0, 0, 0)
        elif t.kind == "inout":
            rid = self.add_ref(t.targets[0]) if t.targets else 0
            rec = (k, rid, 0, 0, 0, 0, 0, 0)
        elif t.kind == "body":
            rec = (k, self.add_container(t.block), 0, 0, 0, 0, 0, 0)
        else:
            raise TypeError(t.kind)
        self.tails[tid] = rec
        return tid

    def add_mount(self, m: vsl.Mount) -> int:
        mid = len(self.mounts)
        self.mounts.append(None)
        p = m.payload
        if p is None:
            pk, pid = 0, 0
        elif isinstance(p, vsl.Container):
            pk, pid = 2, self.add_container(p)
        elif isinstance(p, vsl.Mount):
            pk, pid = 3, self.add_mount(p)
        else:
            pk, pid = 1, self.add_value(p)
        flags = (1 if m.ref else 0) | (pk << 1)
        self.mounts[mid] = (self.add_ref(m.path), flags, pid, 0)
        return mid

    def add_container(self, c: vsl.Container) -> int:
        if c.kind == "brace":
            vsl.address_segments(c.entries, False)
        cid = len(self.containers)
        self.containers.append(None)
        self.container_hashes.append(0)
        ids = [self.add_entry(e) for e in c.entries]
        off, cnt = self.seq(ids)
        self.containers[cid] = (KIND[c.kind] | (ROLE[c.role] << 8), off, cnt, 0)
        self.container_hashes[cid] = vsldiff.hash_container(c)
        return cid

    def add_entry(self, e: vsl.Entry) -> int:
        eid = len(self.entries)
        self.entries.append(None)
        self.entry_hashes.append(0)
        head = self.add_ref(e.head)
        toff, tcnt = self.seq([self.add_type(t) for t in e.typeargs])
        params = self.add_container(e.params) if e.params else 0
        tail = self.add_tail(e.tail) if e.tail else 0
        moff, mcnt = self.seq([self.add_mount(m) for m in e.mounts])
        self.entries[eid] = (head, toff, tcnt, params, tail, moff, mcnt, 0)
        self.entry_hashes[eid] = vsldiff.hash_entry(e)
        return eid

    def add_document(self, doc: vsl.Document) -> None:
        vsl.address_segments(doc.entries, False)
        pkg = self.add_ref(doc.package)
        pm_off, pm_cnt = self.seq([self.add_mount(m) for m in doc.package_mounts])
        u_pairs: list[int] = []
        for i, u in enumerate(doc.usings):
            um = doc.using_mounts[i] if i < len(doc.using_mounts) else []
            um_off, um_cnt = self.seq([self.add_mount(m) for m in um])
            u_pairs.extend([self.add_ref(u), um_off, um_cnt])
        uoff, _ = self.seq(u_pairs)
        ucnt = len(doc.usings)
        eoff, ecnt = self.seq([self.add_entry(e) for e in doc.entries])
        self.metadata_decls = [self.add_entry(e) for e in doc.metadata_decls]
        self.root = (pkg, uoff, ucnt, eoff, ecnt, pm_off, pm_cnt, 0)


# ---------------------------------------------------------------------------
# Section packing
# ---------------------------------------------------------------------------


def _pack_records(records: list[Any], width: int) -> bytes:
    body = bytearray()
    body += struct.pack("<I", len(records) - 1)
    for rec in records[1:]:
        body += struct.pack("<" + "I" * width, *rec)
    return bytes(body)


def _pack_chld(chld: list[int]) -> bytes:
    return struct.pack("<I", len(chld)) + b"".join(struct.pack("<I", x) for x in chld)


def _pack_strt(strings: list[str]) -> bytes:
    blobs = [s.encode("utf-8") for s in strings]
    blob = b"".join(blobs)
    offsets = []
    cur = 0
    for b in blobs:
        offsets.append(cur)
        cur += len(b)
    return (struct.pack("<II", len(strings), len(blob))
            + b"".join(struct.pack("<I", o) for o in offsets)
            + blob)


def _pack_hash(entry_hashes: list[int], container_hashes: list[int]) -> bytes:
    ec = len(entry_hashes) - 1
    cc = len(container_hashes) - 1
    body = bytearray(struct.pack("<4sIII", b"HSH1", ec, cc, 0))
    for h in entry_hashes[1:]:
        body += struct.pack("<Q", h)
    for h in container_hashes[1:]:
        body += struct.pack("<Q", h)
    return bytes(body)


def encode(doc: vsl.Document, include_hashes: bool = True) -> bytes:
    strings = _collect_document(doc)
    enc = Encoder(strings)
    enc.add_document(doc)
    model_hash = vsldiff.hash_document(doc)

    sections: list[tuple[bytes, bytes]] = [
        (b"STRT", _pack_strt(strings)),
        (b"REFS", _pack_records(enc.refs, 4) + _pack_records(enc.parts, 4)),
        (b"TYPE", _pack_records(enc.types, 8)),
        (b"VALU", _pack_records(enc.values, 4)),
        (b"TAIL", _pack_records(enc.tails, 8)),
        (b"MOUN", _pack_records(enc.mounts, 4)),
        (b"CONT", _pack_records(enc.containers, 4)),
        (b"ENTR", _pack_records(enc.entries, 8)),
        (b"CHLD", _pack_chld(enc.chld)),
        (b"ROOT", struct.pack("<8I", *enc.root)),
    ]
    flags = 0
    if enc.metadata_decls:
        sections.append((b"META", _pack_chld(enc.metadata_decls)))
    if include_hashes:
        flags |= FLAG_HAS_HASHES
        sections.append((b"HASH", _pack_hash(enc.entry_hashes, enc.container_hashes)))

    header_len = HEADER_SIZE + SECTION_HEADER_SIZE * len(sections)
    offset = (header_len + 7) & ~7
    placed = []
    for tag, data in sections:
        placed.append((tag, offset, len(data)))
        offset = (offset + len(data) + 7) & ~7
    total = offset

    out = bytearray(total)
    struct.pack_into("<4sHHIHHQQ", out, 0, MAGIC, VERSION, HEADER_SIZE,
                     flags, len(sections), 0, total, model_hash)
    for i, (tag, off, ln) in enumerate(placed):
        struct.pack_into("<4sIII", out, HEADER_SIZE + i * SECTION_HEADER_SIZE,
                         tag, 0, off, ln)
        data = sections[i][1]
        out[off:off + ln] = data
    return bytes(out)


# ---------------------------------------------------------------------------
# Decoder
# ---------------------------------------------------------------------------


class Decoder:
    def __init__(self, data: bytes) -> None:
        if len(data) < HEADER_SIZE:
            raise ValueError("VSLB: truncated header")
        magic, version, hlen, flags, nsec, reserved, total, mhash = struct.unpack_from(
            "<4sHHIHHQQ", data, 0)
        if magic != MAGIC:
            raise ValueError("VSLB: bad magic")
        if version != VERSION:
            raise ValueError(f"VSLB: unsupported version {version}")
        self.data = data
        self.flags = flags
        self.model_hash = mhash
        self.sections: dict[bytes, tuple[int, int]] = {}
        for i in range(nsec):
            tag, sflags, off, ln = struct.unpack_from(
                "<4sIII", data, HEADER_SIZE + i * SECTION_HEADER_SIZE)
            self.sections[tag] = (off, ln)
        self.strings = self._read_strt()
        self.chld = self._read_chld()
        self.refs = self._read_records(b"REFS", 4, 0)
        self.parts = self._read_parts()
        self.types = self._read_records(b"TYPE", 8)
        self.values = self._read_records(b"VALU", 4)
        self.tails = self._read_records(b"TAIL", 8)
        self.mounts = self._read_records(b"MOUN", 4)
        self.containers = self._read_records(b"CONT", 4)
        self.entries = self._read_records(b"ENTR", 8)
        self.root = struct.unpack("<8I", self._section_data(b"ROOT")[:32])
        self._cache: dict[tuple[str, int], Any] = {}

    def _section_data(self, tag: bytes) -> bytes:
        off, ln = self.sections[tag]
        return self.data[off:off + ln]

    def _read_strt(self) -> list[str]:
        raw = self._section_data(b"STRT")
        count, blob_len = struct.unpack_from("<II", raw, 0)
        offsets = list(struct.unpack_from("<" + "I" * count, raw, 8))
        blob = raw[8 + 4 * count:8 + 4 * count + blob_len]
        out = []
        for i, o in enumerate(offsets):
            end = offsets[i + 1] if i + 1 < count else blob_len
            out.append(blob[o:end].decode("utf-8"))
        return out

    def _read_chld(self) -> list[int]:
        raw = self._section_data(b"CHLD")
        count = struct.unpack_from("<I", raw, 0)[0]
        return list(struct.unpack_from("<" + "I" * count, raw, 4)) if count else []

    def _read_records(self, tag: bytes, width: int, base: int = 0) -> list[Any]:
        raw = self._section_data(tag)[base:]
        count = struct.unpack_from("<I", raw, 0)[0]
        out: list[Any] = [None]
        off = 4
        for _ in range(count):
            out.append(struct.unpack_from("<" + "I" * width, raw, off))
            off += 4 * width
        return out

    def _read_parts(self) -> list[Any]:
        raw = self._section_data(b"REFS")
        ref_count = struct.unpack_from("<I", raw, 0)[0]
        pbase = 4 + ref_count * 4 * 4
        return self._read_records(b"REFS", 4, pbase)

    def read_hashes(self) -> tuple[list[int], list[int]]:
        if b"HASH" not in self.sections:
            return [], []
        raw = self._section_data(b"HASH")
        magic, ec, cc, _ = struct.unpack_from("<4sIII", raw, 0)
        if magic != b"HSH1":
            raise ValueError("VSLB: bad HASH magic")
        eh = list(struct.unpack_from("<" + "Q" * ec, raw, 16)) if ec else []
        ch = list(struct.unpack_from("<" + "Q" * cc, raw, 16 + 8 * ec)) if cc else []
        return eh, ch

    def chld_slice(self, off: int, cnt: int) -> list[int]:
        return self.chld[off:off + cnt] if cnt else []

    def ref(self, rid: int) -> Optional[vsl.Ref]:
        if rid == 0:
            return None
        key = ("ref", rid)
        if key in self._cache:
            return self._cache[key]
        scope_i, off, cnt, up_levels = self.refs[rid]
        parts = []
        for pid in self.chld_slice(off, cnt):
            sepq, name, ordinal, _ = self.parts[pid]
            if ordinal != 0xFFFFFFFF and (self.strings[name] or sepq & 0x100):
                raise ValueError("invalid list index")
            parts.append(vsl.Part(SEP_R[sepq & 0xFF], self.strings[name],
                                  bool((sepq >> 8) & 1),
                                  None if ordinal == 0xFFFFFFFF else ordinal))
        r = vsl.Ref(SCOPE_R[scope_i], parts, up_levels)
        self._cache[key] = r
        return r

    def type(self, tid: int) -> vsl.Type:
        key = ("type", tid)
        if key in self._cache:
            return self._cache[key]
        rec = self.types[tid]
        k = TYPEK_R[rec[0]]
        if k == "named":
            t = vsl.TNamed(self.ref(rec[1]))
        elif k == "seq":
            t = vsl.TSeq(self.type(rec[1]), rec[2] or None)
        elif k == "apply":
            t = vsl.TApply(self.type(rec[1]),
                           [self.type(x) for x in self.chld_slice(rec[2], rec[3])])
        elif k == "columns":
            t = vsl.TColumns(self.type(rec[1]),
                             [self.strings[x] for x in self.chld_slice(rec[2], rec[3])])
        elif k == "function":
            t = vsl.TFunc([self.type(x) for x in self.chld_slice(rec[1], rec[2])],
                          self.type(rec[3]) if rec[3] else None)
        else:
            raise ValueError(k)
        self._cache[key] = t
        return t

    def value(self, vid: int) -> Any:
        key = ("value", vid)
        if key in self._cache:
            return self._cache[key]
        rec = self.values[vid]
        k = VALK_R[rec[0]]
        if k == "int":
            v = rec[1] | (rec[2] << 32)
            if v >= 1 << 63:
                v -= 1 << 64
            out = vsl.Scalar("int", v)
        elif k == "float":
            bits = rec[1] | (rec[2] << 32)
            out = vsl.Scalar("float", struct.unpack("<d", struct.pack("<Q", bits))[0])
        elif k == "string":
            out = vsl.Scalar("string", self.strings[rec[1]])
        elif k in ("nan", "inf", "neginf"):
            out = vsl.Scalar(k)
        elif k == "ref":
            out = self.ref(rec[1])
        elif k == "container":
            out = self.container(rec[1])
        elif k == "mount":
            out = self.mount(rec[1])
        elif k == "entry":
            out = vsl.EntryValue(self.entry(rec[1]))
        else:
            raise ValueError(k)
        self._cache[key] = out
        return out

    def tail(self, tid: int) -> Optional[vsl.Tail]:
        if tid == 0:
            return None
        key = ("tail", tid)
        if key in self._cache:
            return self._cache[key]
        rec = self.tails[tid]
        k = TAILK_R[rec[0]]
        if k == "typed":
            t = vsl.Tail("typed", type=self.type(rec[1]), init=self.tail(rec[2]))
        elif k in ("bind", "in", "bare"):
            t = vsl.Tail(k, value=self.value(rec[1]))
        elif k == "out":
            tgts = [self.ref(x) for x in self.chld_slice(rec[1], rec[2])] if rec[2] else None
            blk = self.container(rec[3]) if rec[3] else None
            t = vsl.Tail("out", targets=tgts, block=blk)
        elif k == "inout":
            t = vsl.Tail("inout", targets=[self.ref(rec[1])])
        elif k == "body":
            t = vsl.Tail("body", block=self.container(rec[1]))
        else:
            raise ValueError(k)
        self._cache[key] = t
        return t

    def mount(self, mid: int) -> vsl.Mount:
        key = ("mount", mid)
        if key in self._cache:
            return self._cache[key]
        path_id, flags, pid, _ = self.mounts[mid]
        is_ref = bool(flags & 1)
        pk = (flags >> 1) & 3
        if pk == 0:
            payload = None
        elif pk == 1:
            payload = self.value(pid)
        elif pk == 2:
            payload = self.container(pid)
        elif pk == 3:
            payload = self.mount(pid)
        else:
            raise ValueError(pk)
        m = vsl.Mount(path=self.ref(path_id), ref=is_ref, payload=payload)
        self._cache[key] = m
        return m

    def container(self, cid: int) -> vsl.Container:
        key = ("container", cid)
        if key in self._cache:
            return self._cache[key]
        kr, off, cnt, _ = self.containers[cid]
        c = vsl.Container(
            kind=KIND_R[kr & 0xFF],
            role=ROLE_R[(kr >> 8) & 0xFF],
            entries=[self.entry(x) for x in self.chld_slice(off, cnt)],
        )
        if c.kind == "brace":
            vsl.address_segments(c.entries, False)
        self._cache[key] = c
        return c

    def entry(self, eid: int) -> vsl.Entry:
        key = ("entry", eid)
        if key in self._cache:
            return self._cache[key]
        head, toff, tcnt, params, tail, moff, mcnt, _ = self.entries[eid]
        e = vsl.Entry(
            head=self.ref(head),
            typeargs=[self.type(x) for x in self.chld_slice(toff, tcnt)],
            params=self.container(params) if params else None,
            tail=self.tail(tail),
            mounts=[self.mount(x) for x in self.chld_slice(moff, mcnt)],
        )
        self._cache[key] = e
        return e

    def document(self) -> vsl.Document:
        pkg, uoff, ucnt, eoff, ecnt, pm_off, pm_cnt, _ = self.root
        u_raw = self.chld_slice(uoff, ucnt * 3)
        usings: list[vsl.Ref] = []
        using_mounts: list[list[vsl.Mount]] = []
        for i in range(ucnt):
            uid = u_raw[i * 3]
            um_off = u_raw[i * 3 + 1]
            um_cnt = u_raw[i * 3 + 2]
            usings.append(self.ref(uid))
            using_mounts.append([self.mount(x) for x in self.chld_slice(um_off, um_cnt)])
        metadata = []
        if b"META" in self.sections:
            raw = self._section_data(b"META")
            if len(raw) < 4 or len(raw) != 4 + 4 * struct.unpack_from("<I", raw)[0]:
                raise ValueError("VSLB: invalid META section size")
            for eid, in struct.iter_unpack("<I", raw[4:]):
                if not 0 < eid < len(self.entries):
                    raise ValueError("VSLB: invalid metadata entry id")
                decl = self.entry(eid)
                if (
                    not decl.head
                    or decl.head.scope is not None
                    or len(decl.head.parts) != 1
                    or decl.head.parts[0].ordinal is not None
                    or not decl.mounts
                    or decl.tail
                    or decl.params
                    or decl.typeargs
                ):
                    raise ValueError("VSLB: invalid metadata declaration")
                metadata.append(decl)
        entries = [self.entry(x) for x in self.chld_slice(eoff, ecnt)]
        vsl.address_segments(entries, False)
        return vsl.Document(
            package=self.ref(pkg),
            usings=usings,
            entries=entries,
            package_mounts=[self.mount(x) for x in self.chld_slice(pm_off, pm_cnt)],
            using_mounts=using_mounts,
            metadata_decls=metadata,
        )


def is_vslb(data: bytes) -> bool:
    return len(data) >= 4 and data[:4] == MAGIC


def decode(data: bytes) -> vsl.Document:
    return Decoder(data).document()


def decode_hashes(data: bytes) -> tuple[int, list[int], list[int]]:
    """Read header model_hash and HASH section without full AST reconstruction."""
    dec = Decoder(data)
    eh, ch = dec.read_hashes()
    return dec.model_hash, eh, ch
