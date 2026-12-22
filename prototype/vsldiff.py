#!/usr/bin/env python3
"""L0 Merkle Structural Hash & Identity-Aligned Diff/Patch prototype (NON-NORMATIVE).

Validates VSL-D045 and docs/architecture.md (L0 Core Model & Diff):
  * deterministic 64-bit Merkle structural hashes (span-free, order-stable);
  * O(changed) subtree-pruning diff aligned by logical identity (ident / #ord);
  * Profile-free structural Patch with lossless round-trip:
        apply_patch(A, diff_documents(A, B)) == B
"""

from __future__ import annotations

import copy
import hashlib
import struct
from dataclasses import dataclass, field
from typing import Any, Optional

import vsl

# ---------------------------------------------------------------------------
# Deterministic 64-bit Merkle Structural Hash
# ---------------------------------------------------------------------------


def _h64(tag: bytes, *chunks: bytes) -> int:
    h = hashlib.blake2b(digest_size=8)
    h.update(tag)
    for c in chunks:
        h.update(struct.pack("<I", len(c)))
        h.update(c)
    return struct.unpack("<Q", h.digest())[0]


def _u64(x: int) -> bytes:
    return struct.pack("<Q", x & 0xFFFFFFFFFFFFFFFF)


def _i64(x: int) -> bytes:
    return struct.pack("<q", x)


def _u32(x: int) -> bytes:
    return struct.pack("<I", x & 0xFFFFFFFF)


def hash_ref(r: Optional[vsl.Ref]) -> int:
    if r is None:
        return _h64(b"REF0")
    buf = bytearray()
    buf += (r.scope or "").encode("utf-8") + b"\x00"
    buf += _u32(r.up_levels)
    for p in r.parts:
        buf += (p.sep or "").encode("utf-8") + b"\x00"
        buf += p.name.encode("utf-8") + b"\x00"
        buf += b"\x01" if p.quoted else b"\x00"
        buf += _u32(0xFFFFFFFF if p.ordinal is None else p.ordinal)
    return _h64(b"REF1", bytes(buf))


def hash_type(t: Optional[vsl.Type]) -> int:
    if t is None:
        return _h64(b"TYP0")
    if isinstance(t, vsl.TNamed):
        return _h64(b"TYPN", _u64(hash_ref(t.ref)))
    if isinstance(t, vsl.TSeq):
        return _h64(b"TYPS", _u64(hash_type(t.elem)), _u32(0xFFFFFFFF if t.length is None else t.length))
    if isinstance(t, vsl.TApply):
        return _h64(b"TYPA", _u64(hash_type(t.base)), *(_u64(hash_type(a)) for a in t.args))
    if isinstance(t, vsl.TColumns):
        return _h64(b"TYPC", _u64(hash_type(t.elem)), *(n.encode("utf-8") for n in t.names))
    if isinstance(t, vsl.TFunc):
        return _h64(b"TYPF", _u64(hash_type(t.ret)), *(_u64(hash_type(p)) for p in t.params))
    raise TypeError(t)


def hash_value(v: Any) -> int:
    if v is None:
        return _h64(b"VAL0")
    if isinstance(v, vsl.Scalar):
        if v.kind == "int":
            return _h64(b"VALI", _i64(int(v.value)))
        if v.kind == "float":
            val = float(v.value)
            if val == 0.0:
                val = 0.0  # normalize -0.0
            return _h64(b"VALF", struct.pack("<d", val))
        if v.kind == "string":
            return _h64(b"VALS", v.value.encode("utf-8"))
        return _h64(b"VALK", v.kind.encode("utf-8"))
    if isinstance(v, vsl.Ref):
        return _h64(b"VALR", _u64(hash_ref(v)))
    if isinstance(v, vsl.Container):
        return _h64(b"VALC", _u64(hash_container(v)))
    if isinstance(v, vsl.EntryValue):
        return _h64(b"VALE", _u64(hash_entry(v.entry)))
    raise TypeError(v)


def hash_mount(m: vsl.Mount) -> int:
    flag = b"\x01" if m.ref else b"\x00"
    ph = hash_value(m.payload) if m.payload is not None else 0
    return _h64(b"MNT1", flag, _u64(hash_ref(m.path)), _u64(ph))


def hash_mounts(mounts: list[vsl.Mount]) -> int:
    return _h64(b"MNTS", *(_u64(hash_mount(m)) for m in mounts))


def hash_tail(t: Optional[vsl.Tail]) -> int:
    if t is None:
        return _h64(b"TAL0")
    chunks = [
        t.kind.encode("utf-8"),
        _u64(hash_type(t.type)),
        _u64(hash_tail(t.init)),
        _u64(hash_value(t.value)),
        _u64(hash_container(t.block)) if t.block is not None else _u64(0),
    ]
    if t.targets is not None:
        chunks.append(_u32(len(t.targets)))
        for r in t.targets:
            chunks.append(_u64(hash_ref(r)))
    else:
        chunks.append(_u32(0xFFFFFFFF))
    return _h64(b"TAL1", *chunks)


def hash_container(c: Optional[vsl.Container]) -> int:
    if c is None:
        return _h64(b"CNT0")
    return _h64(
        b"CNT1",
        c.kind.encode("utf-8"),
        c.role.encode("utf-8"),
        *(_u64(hash_entry(e)) for e in c.entries),
    )


def hash_entry(e: vsl.Entry) -> int:
    return _h64(
        b"ENT1",
        _u64(hash_ref(e.head)),
        _u32(len(e.typeargs)),
        *(_u64(hash_type(t)) for t in e.typeargs),
        _u64(hash_container(e.params)),
        _u64(hash_tail(e.tail)),
        _u64(hash_mounts(e.mounts)),
    )


def hash_document(doc: vsl.Document) -> int:
    chunks = [
        _u64(hash_ref(doc.package)),
        _u64(hash_mounts(doc.package_mounts)),
        _u32(len(doc.usings)),
    ]
    for i, u in enumerate(doc.usings):
        um = doc.using_mounts[i] if i < len(doc.using_mounts) else []
        chunks.append(_u64(hash_ref(u)))
        chunks.append(_u64(hash_mounts(um)))
    chunks.append(_u32(len(doc.entries)))
    for e in doc.entries:
        chunks.append(_u64(hash_entry(e)))
    if doc.metadata_decls:
        chunks.extend([b"META", _u32(len(doc.metadata_decls))])
        chunks.extend(_u64(hash_entry(e)) for e in doc.metadata_decls)
    return _h64(b"DOC1", *chunks)


# ---------------------------------------------------------------------------
# Identity-Aligned Structural Diff & Patch
# ---------------------------------------------------------------------------


@dataclass
class PatchOp:
    op: str                     # set_package | set_usings | insert_entry | delete_entry
                                # | replace_entry | set_mounts | set_tail | reorder
    path: str                   # canonical container path, e.g. "" or "/Panel"
    key: str = ""               # logical entry key inside container
    index: int = -1             # insertion / target index
    payload: Any = None         # Entry | Tail | list[Mount] | list[str] | tuple


@dataclass
class DiffStats:
    skipped_subtrees: int = 0
    compared_entries: int = 0


@dataclass
class Patch:
    base_hash: int
    target_hash: int
    ops: list[PatchOp] = field(default_factory=list)
    stats: DiffStats = field(default_factory=DiffStats)


def _child_block(e: vsl.Entry) -> Optional[vsl.Container]:
    """Return the primary child container of an entry if it can be diffed in-place."""
    if e.tail is None:
        return None
    if e.tail.kind == "typed" and e.tail.init is not None:
        if e.tail.init.kind in ("bare", "bind") and isinstance(e.tail.init.value, vsl.Container):
            return e.tail.init.value
        if e.tail.init.kind == "body" and e.tail.init.block is not None:
            return e.tail.init.block
    if e.tail.kind == "body" and e.tail.block is not None:
        return e.tail.block
    if e.tail.kind in ("bare", "bind", "in") and isinstance(e.tail.value, vsl.Container):
        return e.tail.value
    if e.tail.kind == "out" and e.tail.block is not None:
        return e.tail.block
    return None


def _same_entry_shell(a: vsl.Entry, b: vsl.Entry) -> bool:
    """True when two entries have identical head/typeargs/params and compatible container tails."""
    if a.head != b.head or a.typeargs != b.typeargs or a.params != b.params:
        return False
    ca, cb = _child_block(a), _child_block(b)
    if ca is None or cb is None:
        return False
    if ca.kind != cb.kind or ca.role != cb.role:
        return False
    if a.tail.kind != b.tail.kind:
        return False
    if a.tail.kind == "typed":
        if a.tail.type != b.tail.type:
            return False
        if a.tail.init.kind != b.tail.init.kind:
            return False
    if a.tail.kind == "out" and a.tail.targets != b.tail.targets:
        return False
    return True


def _diff_entry_list(
    old_entries: list[vsl.Entry],
    new_entries: list[vsl.Entry],
    path: str,
    ops: list[PatchOp],
    stats: DiffStats,
    positional: bool = False,
) -> None:
    if positional and len(old_entries) != len(new_entries):
        short, long = sorted((old_entries, new_entries), key=len)
        offset = next((i for i, (a, b) in enumerate(zip(short, long)) if a != b), len(short))
        delta = len(long) - len(short)
        if short[offset:] == long[offset + delta:]:
            stats.skipped_subtrees += len(short)
            if short is old_entries:
                for i in range(offset, offset + delta):
                    ops.append(PatchOp("insert_entry", path, key=f"#{i}", index=i, payload=copy.deepcopy(long[i])))
            else:
                for i in reversed(range(offset, offset + delta)):
                    ops.append(PatchOp("delete_entry", path, key=f"#{i}"))
            return
    old_keys = vsl.address_segments(old_entries, positional)
    new_keys = vsl.address_segments(new_entries, positional)
    old_map = {k: e for k, e in zip(old_keys, old_entries)}
    new_map = {k: e for k, e in zip(new_keys, new_entries)}

    # 1. Deletions
    for k in reversed(old_keys):
        if k not in new_map:
            ops.append(PatchOp("delete_entry", path, key=k))

    # 2. Insertions & updates
    for idx, (k, ne) in enumerate(zip(new_keys, new_entries)):
        if k not in old_map:
            ops.append(PatchOp("insert_entry", path, key=k, index=idx, payload=copy.deepcopy(ne)))
            continue
        oe = old_map[k]
        stats.compared_entries += 1
        if hash_entry(oe) == hash_entry(ne) and oe == ne:
            stats.skipped_subtrees += 1
            continue

        # Same shell with child container -> diff mounts + recurse into child container
        if _same_entry_shell(oe, ne):
            if hash_mounts(oe.mounts) != hash_mounts(ne.mounts) or oe.mounts != ne.mounts:
                ops.append(PatchOp("set_mounts", path, key=k, payload=copy.deepcopy(ne.mounts)))
            ca, cb = _child_block(oe), _child_block(ne)
            if hash_container(ca) == hash_container(cb) and ca == cb:
                stats.skipped_subtrees += 1
            else:
                segment = k.replace("~", "~0").replace("/", "~1")
                child_path = f"{path}/{segment}"
                _diff_entry_list(ca.entries, cb.entries, child_path, ops, stats, ca.kind == "bracket")
        elif oe.head == ne.head and oe.typeargs == ne.typeargs and oe.params == ne.params:
            if hash_mounts(oe.mounts) != hash_mounts(ne.mounts) or oe.mounts != ne.mounts:
                ops.append(PatchOp("set_mounts", path, key=k, payload=copy.deepcopy(ne.mounts)))
            if hash_tail(oe.tail) != hash_tail(ne.tail) or oe.tail != ne.tail:
                ops.append(PatchOp("set_tail", path, key=k, payload=copy.deepcopy(ne.tail)))
        else:
            ops.append(PatchOp("replace_entry", path, key=k, payload=copy.deepcopy(ne)))

    # 3. Order normalization if surviving keys changed relative order
    surviving_old = [k for k in old_keys if k in new_map]
    surviving_new = [k for k in new_keys if k in old_map]
    if surviving_old != surviving_new:
        ops.append(PatchOp("reorder", path, payload=list(new_keys)))


def diff_documents(old: vsl.Document, new: vsl.Document) -> Patch:
    bh = hash_document(old)
    th = hash_document(new)
    stats = DiffStats()
    if bh == th and old == new:
        stats.skipped_subtrees += 1
        return Patch(base_hash=bh, target_hash=th, ops=[], stats=stats)

    ops: list[PatchOp] = []
    if old.metadata_decls != new.metadata_decls:
        ops.append(PatchOp("set_metadata", "", payload=copy.deepcopy(new.metadata_decls)))
    if old.package != new.package or old.package_mounts != new.package_mounts:
        ops.append(PatchOp(
            "set_package", "",
            payload=(copy.deepcopy(new.package), copy.deepcopy(new.package_mounts)),
        ))
    if old.usings != new.usings or old.using_mounts != new.using_mounts:
        ops.append(PatchOp(
            "set_usings", "",
            payload=(copy.deepcopy(new.usings), copy.deepcopy(new.using_mounts)),
        ))
    _diff_entry_list(old.entries, new.entries, "", ops, stats)
    return Patch(base_hash=bh, target_hash=th, ops=ops, stats=stats)


def _locate_entries(doc: vsl.Document, path: str) -> tuple[list[vsl.Entry], bool]:
    positional = False
    segs = [s for s in path.split("/") if s]
    cur = doc.entries
    for seg in segs:
        seg = seg.replace("~1", "/").replace("~0", "~")
        keys = vsl.address_segments(cur, positional)
        try:
            idx = keys.index(seg)
        except ValueError as exc:
            raise KeyError(f"patch path segment {seg!r} not found in {path!r}") from exc
        child = _child_block(cur[idx])
        if child is None:
            raise KeyError(f"entry {seg!r} at {path!r} has no child container")
        cur = child.entries
        positional = child.kind == "bracket"
    return cur, positional


def apply_patch(base: vsl.Document, patch: Patch) -> vsl.Document:
    if hash_document(base) != patch.base_hash:
        raise ValueError("patch base_hash mismatch")
    doc = copy.deepcopy(base)
    for op in patch.ops:
        if op.op == "set_metadata":
            doc.metadata_decls = copy.deepcopy(op.payload)
            continue
        if op.op == "set_package":
            doc.package, doc.package_mounts = copy.deepcopy(op.payload)
            continue
        if op.op == "set_usings":
            doc.usings, doc.using_mounts = copy.deepcopy(op.payload)
            continue
        entries, positional = _locate_entries(doc, op.path)
        keys = vsl.address_segments(entries, positional)
        if op.op == "delete_entry":
            del entries[keys.index(op.key)]
        elif op.op == "insert_entry":
            idx = max(0, min(op.index, len(entries)))
            entries.insert(idx, copy.deepcopy(op.payload))
        elif op.op == "replace_entry":
            entries[keys.index(op.key)] = copy.deepcopy(op.payload)
        elif op.op == "set_mounts":
            entries[keys.index(op.key)].mounts = copy.deepcopy(op.payload)
        elif op.op == "set_tail":
            entries[keys.index(op.key)].tail = copy.deepcopy(op.payload)
        elif op.op == "reorder":
            by_key = {k: e for k, e in zip(keys, entries)}
            entries[:] = [by_key[k] for k in op.payload]
        else:
            raise ValueError(f"unknown patch op {op.op!r}")
    if hash_document(doc) != patch.target_hash:
        raise ValueError("patched document hash does not match target_hash")
    return doc


def format_patch(patch: Patch) -> str:
    lines = [
        f"base:   {patch.base_hash:016x}",
        f"target: {patch.target_hash:016x}",
        f"ops:    {len(patch.ops)} (skipped_subtrees={patch.stats.skipped_subtrees})",
    ]
    for op in patch.ops:
        loc = f"{op.path}/{op.key}" if op.key else (op.path or "/")
        lines.append(f"  {op.op:<14} {loc}")
    return "\n".join(lines)
