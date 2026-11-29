"""Offline regression for the LF-normalizing install path of the station templates.

Two things are checked without any device or network:

* the real build tree's ``generated/stations`` copy must contain exactly the ``examples/stations/*.json``
  set (no template may be silently dropped) and, byte-for-byte, the source with CRLF rewritten to LF;
* the shared transform (``cmake/normalize_install_text.cmake``) must keep ``@NAME@``, ``${NAME}``,
  ``$<CONFIG>``, ``$ENV{...}`` and UTF-8 text verbatim, keep existing single/double trailing
  newlines, and append exactly one LF to a source that has no final newline.

The configure probe uses the CMake executable path passed by CTest (``${CMAKE_COMMAND}``), so
running ctest.exe directly without cmake on PATH works.
"""
from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

PROJECT = """cmake_minimum_required(VERSION 3.21)
project(station_template_fixture NONE)
include("{helper}")
file(GLOB FIXTURE_FILES RELATIVE "${{CMAKE_CURRENT_SOURCE_DIR}}/stations"
     "${{CMAKE_CURRENT_SOURCE_DIR}}/stations/*.json")
file(MAKE_DIRECTORY "${{CMAKE_CURRENT_BINARY_DIR}}/out")
foreach(_name IN LISTS FIXTURE_FILES)
    ir_install_text_lf("${{CMAKE_CURRENT_SOURCE_DIR}}/stations/${{_name}}"
                       "${{CMAKE_CURRENT_BINARY_DIR}}/out/${{_name}}")
endforeach()
"""

FIXTURES = {
    # Valid JSON carrying every literal the old rule rejected or would have expanded.
    "at.json": (
        '{\r\n'
        '  "email": "ops@example.test",\r\n'
        '  "literal_at": "@NAME@ and @CMAKE_VERSION@",\r\n'
        '  "literal_dollar": "${NAME} and $<CONFIG> and $ENV{HOME}",\r\n'
        '  "utf8": "\u5ba2\u6237 \u6d4b\u8bd5 \u00b0C"\r\n'
        '}\r\n'
    ),
    "double-newline.json": '{"schemav": 1}\n\n',
    "plain.json": '{"schemav": 1}\n',
    # No final newline: the rule appends exactly one LF, nothing else changes.
    "no-final-newline.json": '{"schemav": 1}',
}


def lf(data: bytes) -> bytes:
    return data.replace(b"\r\n", b"\n")


def expect(condition, message):
    if not condition:
        raise AssertionError(message)


def check_real_build(repo_root: Path, generated: Path):
    sources = sorted(p.name for p in (repo_root / "examples/stations").glob("*.json"))
    expect(bool(sources), "no station JSON templates found in the source tree")
    produced = sorted(p.name for p in generated.glob("*.json"))
    expect(produced == sources, f"generated set {produced} != source set {sources}")
    for name in sources:
        source = (repo_root / "examples/stations" / name).read_bytes()
        output = (generated / name).read_bytes()
        expect(b"\r\n" not in output, f"{name}: generated copy still contains CRLF")
        expect(output == lf(source), f"{name}: generated copy is not the source with LF endings")
        expect(output.endswith(b"\n"), f"{name}: generated copy lost its trailing newline")
        output.decode("utf-8")  # UTF-8 must survive unchanged


def write_fixture(root: Path, files: dict[str, bytes]):
    (root / "stations").mkdir(parents=True, exist_ok=True)
    for name, data in files.items():
        (root / "stations" / name).write_bytes(data)


def configure_probe(cmake: Path, repo_root: Path, root: Path) -> subprocess.CompletedProcess:
    (root / "CMakeLists.txt").write_text(
        PROJECT.format(helper=(repo_root / "cmake/normalize_install_text.cmake").as_posix()),
        encoding="utf-8")
    return subprocess.run([str(cmake), "-S", str(root), "-B", str(root / "build")],
                          capture_output=True, text=True)


def check_helper_via_project(cmake: Path, repo_root: Path, parent: Path):
    with tempfile.TemporaryDirectory(prefix="station-template-ok-", dir=parent) as temporary:
        root = Path(temporary)
        write_fixture(root, {name: data.encode("utf-8") for name, data in FIXTURES.items()})
        result = configure_probe(cmake, repo_root, root)
        expect(result.returncode == 0,
               f"configure with @/${'{}'}/$<> literals failed: {result.stderr[-400:]}")
        for name, text in FIXTURES.items():
            output = (root / "build/out" / name).read_bytes()
            expected = lf(text.encode("utf-8"))
            if not expected.endswith(b"\n"):
                expected += b"\n"  # the documented normalization for a missing final newline
            expect(b"\r\n" not in output, f"{name}: output contains CRLF")
            expect(output == expected,
                   f"{name}: output is not the LF-normalized fixture\n{output!r}\n{expected!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cmake", type=Path, required=True,
                        help="CMake executable used for the fixture probe (${CMAKE_COMMAND})")
    parser.add_argument("--repo-root", type=Path, required=True)
    parser.add_argument("--generated-stations", type=Path, required=True)
    parser.add_argument("--fixture-parent", type=Path, required=True)
    args = parser.parse_args()

    repo_root = args.repo_root.resolve()
    args.fixture_parent.mkdir(parents=True, exist_ok=True)
    check_real_build(repo_root, args.generated_stations.resolve())
    check_helper_via_project(args.cmake, repo_root, args.fixture_parent)
    print("station_template_install: generated set, verbatim @/${}/$<> literals, UTF-8, and "
          "CRLF->LF all verified")


if __name__ == "__main__":
    sys.exit(main())
