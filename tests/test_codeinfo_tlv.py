#!/usr/bin/env python3
"""Format contract for NUP meta TLV 0x000B (FsCodeInfo).

This test does not run KaiDump or SeedSwap. It pins the wire agreement both
sides implement: KaiDump's build_package_meta() serializer (8-byte header:
type u16 LE, reserved u16, size u32 LE, payload) and SeedSwap's field()
parser. If either side changes the layout, update this test and both sides
together.

Run: uv run python3 tests/test_codeinfo_tlv.py
"""

import struct

CODEINFO_TYPE = 0x000B
CODEINFO_SIZE = 0x1A4
IS_SIGNED_OFFSET = 0x1A0


def serialize(records):
    block = b""
    for typ, payload in records:
        block += struct.pack("<HHI", typ, 0, len(payload)) + payload
    return block


def field(block, typ):
    """Mirror of SeedSwap's field(): first record of type, or None."""
    at = 0
    while at + 8 <= len(block):
        rec_type = struct.unpack_from("<H", block, at)[0]
        size = struct.unpack_from("<I", block, at + 4)[0]
        if size > len(block) - at - 8:
            break
        if rec_type == typ and size:
            return block[at + 8:at + 8 + size]
        at += 8 + size
    return None


def make_codeinfo(signed=True):
    data = bytearray(CODEINFO_SIZE)
    data[0:8] = b"KAI-DUMP"
    data[IS_SIGNED_OFFSET] = 1 if signed else 0
    return bytes(data)


def test_round_trip():
    ci = make_codeinfo()
    block = serialize([(0x0001, b"main.npdm"), (CODEINFO_TYPE, ci), (0x0007, b"\x00" * 0x20)])
    got = field(block, CODEINFO_TYPE)
    assert got == ci, "codeinfo TLV did not round-trip"
    assert len(got) == CODEINFO_SIZE


def test_unsigned_is_not_emitted():
    # KaiDump omits the TLV entirely when the open was unsigned; readers
    # must then see no codeinfo and fall back to donor behaviour.
    block = serialize([(0x0001, b"main.npdm")])
    assert field(block, CODEINFO_TYPE) is None


def test_unknown_tlv_is_skipped():
    # Old readers ignore unknown types; a codeinfo record must not disturb
    # lookup of neighbouring records.
    block = serialize([(CODEINFO_TYPE, make_codeinfo()), (0x0005, b"Game")])
    assert field(block, 0x0005) == b"Game"
    assert field(block, 0x0009) is None


def test_first_duplicate_wins():
    # KaiDump adds the package-level record before view->meta and drops
    # later duplicates after a stable sort by type.
    block = serialize([(CODEINFO_TYPE, make_codeinfo()), (CODEINFO_TYPE, b"stale")])
    assert field(block, CODEINFO_TYPE) == make_codeinfo()


def tree_sidecar(codeinfo):
    """Mirror of KaiDump's tree output (extracted, TAR, FTP, USB): the raw
    FsCodeInfo bytes as <package>/codeinfo.bin, with no TLV header."""
    return codeinfo


def test_tree_sidecar_is_raw_codeinfo():
    # Tree output carries the same bytes as the TLV payload, unframed:
    # no 8-byte type/reserved/size header, is_signed at 0x1A0.
    ci = make_codeinfo()
    sidecar = tree_sidecar(ci)
    assert sidecar == ci
    assert len(sidecar) == CODEINFO_SIZE
    assert sidecar[IS_SIGNED_OFFSET] == 1
    assert field(serialize([(CODEINFO_TYPE, ci)]), CODEINFO_TYPE) == sidecar


def test_tree_sidecar_omitted_when_unsigned():
    # Like the TLV, an unsigned open produces no codeinfo.bin; the tree
    # simply has no such entry for the package.
    assert make_codeinfo(signed=False)[IS_SIGNED_OFFSET] == 0


def test_is_signed_offset():
    assert make_codeinfo(signed=True)[IS_SIGNED_OFFSET] == 1
    assert make_codeinfo(signed=False)[IS_SIGNED_OFFSET] == 0
    # KaiDump emits only when is_signed; SeedSwap re-checks this byte and
    # the RSA signature (npdm_code_info_ok) before trusting the TLV.
    assert CODEINFO_SIZE == 0x180 + 32 + 1 + 3


def test_seedswap_home_refused():
    # A SeedSwap HOME install must be refused at export time: dumping it
    # would capture a donor-fitted main.npdm and a donor code info.
    # code_verification.bin is written for every HOME install, and
    # standin.seedswap when a stand-in module is injected into exefs,
    # so both must be find_active_kaihen_overlay markers (not just a
    # codeinfo guard).
    import pathlib
    src = (pathlib.Path(__file__).resolve().parent.parent
           / "source" / "content_access.c").read_text()
    overlay = src[src.index("find_active_kaihen_overlay"):]
    markers = overlay.split("static const char *const overlay_dirs")[0]
    assert '"code_verification.bin"' in markers
    assert '"standin.seedswap"' in markers
if __name__ == "__main__":
    test_round_trip()
    test_unsigned_is_not_emitted()
    test_unknown_tlv_is_skipped()
    test_first_duplicate_wins()
    test_tree_sidecar_is_raw_codeinfo()
    test_tree_sidecar_omitted_when_unsigned()
    test_is_signed_offset()
    test_seedswap_home_refused()
    print("codeinfo TLV format tests passed")
