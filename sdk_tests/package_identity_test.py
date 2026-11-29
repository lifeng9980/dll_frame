"""Offline checks for the package identity gate (tools/package_sdk.py).

No device, no network: the gate only reads bytes. Covers the record parser edge cases (missing,
malformed, truncated, unterminated, repeated-identical, ambiguous, valid+malformed), the real
build outputs against the string the query functions report, and the mixed-build rejection with a
byte-patched copy of a real library.
"""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import importlib.util
import os
from pathlib import Path
import sys
import tempfile

RECORD_PREFIX = b"IRSDK-ID/"
PAYLOAD = "abi1|deadbeefcafe|Release|GCC-13.3.0|x86_64|0123456789abcdef"


def load_package_sdk(script: Path):
    spec = importlib.util.spec_from_file_location("package_sdk_under_test", script)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def record(payload: str = PAYLOAD, *, terminator: bool = True) -> bytes:
    return RECORD_PREFIX + payload.encode() + (b"\x00" if terminator else b"")


def expect_error(call, needle: str, label: str):
    try:
        call()
    except (ValueError, FileNotFoundError) as error:
        assert needle in str(error), (label, str(error))
    else:
        raise AssertionError(f"{label}: expected a failure containing {needle!r}")


def check_parser(package_sdk, root: Path):
    parser = package_sdk.read_embedded_build_identity

    def blob(name: str, data: bytes) -> Path:
        path = root / name
        path.write_bytes(data)
        return path

    expect_error(lambda: parser(blob("empty.bin", b"no identity here")), "no embedded",
                 "payload without a marker")
    expect_error(lambda: parser(blob("junk-prefix.bin", b"X" + PAYLOAD.encode() + b"\x00")),
                 "no embedded", "unmarked payload")
    expect_error(lambda: parser(blob("unterminated.bin", record(terminator=False))), "damaged",
                 "unterminated record")
    expect_error(lambda: parser(blob("long-token.bin", record(PAYLOAD + "0"))), "malformed",
                 "17-hex token must not truncate to 16")
    expect_error(lambda: parser(blob("five-fields.bin", record("abi1|unknown|Release|GCC|x86_64"))),
                 "malformed", "legacy five-field payload")
    expect_error(lambda: parser(blob("zero-abi.bin", record("abi0|deadbeefcafe|Release|GCC|x86_64|0123456789abcdef"))),
                 "invalid ABI", "abi0 payload")
    expect_error(
        lambda: parser(blob("valid-and-malformed.bin", record() + record("abi1|broken"))),
        "malformed", "valid + malformed records must not silently succeed")
    expect_error(
        lambda: parser(blob("ambiguous.bin", record() + record(PAYLOAD.replace("|GCC", "|CLANG")))),
        "ambiguous", "two distinct records")

    repeated = blob("repeated.bin", record() + b"padding" + record())
    assert parser(repeated) == (1, PAYLOAD), "identical duplicates must be accepted"
    anchored = blob("anchored.bin", b"\x01\x02junk" + record() + b"trailing")
    assert parser(anchored) == (1, PAYLOAD), "the prefix anchors the record"
    expect_error(lambda: parser(root / "absent.bin"), "missing", "absent file")


def query_identity(library: Path):
    """What IR_*BuildId()/IR_*AbiVersion() report for the current platform's library."""
    prefix = "IR_Station" if "IR_station" in library.name else "IR_Analysis"
    loaded = ctypes.CDLL(str(library))
    abi = getattr(loaded, prefix + "AbiVersion")
    abi.argtypes, abi.restype = (), ctypes.c_uint32
    build = getattr(loaded, prefix + "BuildId")
    build.argtypes, build.restype = (), ctypes.c_char_p
    return abi(), build().decode()


def fabricate_install(root: Path, station: Path, analysis: Path) -> Path:
    subdir = "bin" if os.name == "nt" else "lib"
    install = root / f"install-{subdir}"
    (install / subdir).mkdir(parents=True, exist_ok=True)
    (install / subdir / station.name).write_bytes(station.read_bytes())
    (install / subdir / analysis.name).write_bytes(analysis.read_bytes())
    return install


def check_gate(package_sdk, station: Path, analysis: Path, root: Path):
    gate = package_sdk.verify_platform_identity
    read = package_sdk.read_embedded_build_identity
    platform = "windows-x64" if os.name == "nt" else "linux-x86_64"
    other = "linux-x86_64" if os.name == "nt" else "windows-x64"

    # The scanned record must be exactly the string the query functions return (single source).
    for library in (station, analysis):
        assert read(library) == query_identity(library), library.name
    assert read(station)[1] == read(analysis)[1], "one build must report one identity"

    real = fabricate_install(root / "real", station, analysis)
    identity = gate(real, platform)
    assert identity["abi"] >= 1 and identity["build_id"].count("|") == 5, identity
    assert ".." not in identity["build_id"]

    expect_error(lambda: gate(real, other), "missing", "foreign platform layout")

    # A differently-built analysis (same version/config, different per-build token) is the exact
    # mixed-build case the gate exists for.
    payload = identity["build_id"].encode()
    replacement = b"0" if payload[-1:] != b"0" else b"1"
    patched_analysis = root / "patched-token" / analysis.name
    patched_analysis.parent.mkdir(parents=True, exist_ok=True)
    data = analysis.read_bytes()
    assert data.count(payload) == 1, "the identity payload must be unique in the library"
    patched_analysis.write_bytes(data.replace(payload, payload[:-1] + replacement))
    expect_error(lambda: gate(fabricate_install(root / "mixed-token", station, patched_analysis),
                              platform), "one build", "different per-build token")

    patched_abi = root / "patched-abi" / analysis.name
    patched_abi.parent.mkdir(parents=True, exist_ok=True)
    abi_prefix = b"abi" + str(identity["abi"]).encode() + b"|"
    bumped = b"abi" + str(identity["abi"] + 1).encode() + b"|"
    assert data.count(abi_prefix) == 1
    patched_abi.write_bytes(data.replace(abi_prefix, bumped))
    expect_error(lambda: gate(fabricate_install(root / "mixed-abi", station, patched_abi),
                              platform), "ABI", "different ABI number")

    # A record whose payload is damaged must fail even though another library is intact.
    damaged = root / "damaged" / analysis.name
    damaged.parent.mkdir(parents=True, exist_ok=True)
    damaged.write_bytes(data.replace(payload + b"\x00", payload + b"0\x00"))
    expect_error(lambda: gate(fabricate_install(root / "damaged-install", station, damaged),
                              platform), "malformed", "damaged payload")

    missing = fabricate_install(root / "missing", station, analysis)
    (missing / ("bin" if os.name == "nt" else "lib") / analysis.name).unlink()
    expect_error(lambda: gate(missing, platform), "missing", "absent analysis library")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package-script", type=Path, required=True)
    parser.add_argument("--station", type=Path, required=True)
    parser.add_argument("--analysis", type=Path, required=True)
    parser.add_argument("--fixture-parent", type=Path, required=True)
    args = parser.parse_args()

    package_sdk = load_package_sdk(args.package_script.resolve())
    args.fixture_parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="irsdk-package-identity-",
                                     dir=args.fixture_parent) as temporary:
        root = Path(temporary)
        check_parser(package_sdk, root)
        check_gate(package_sdk, args.station.resolve(), args.analysis.resolve(), root)

    digest = hashlib.sha256(args.analysis.read_bytes()).hexdigest()[:16]
    print(f"package_identity: record parser + per-platform pair gate ok "
          f"(analysis sha256 {digest})")


if __name__ == "__main__":
    sys.exit(main())
