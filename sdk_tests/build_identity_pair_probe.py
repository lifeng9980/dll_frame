"""Prove that two real SDK builds are told apart by the ABI/build-identity handshake.

Modes (both run inside a fresh process, so no resident module state leaks between checks):

  identity <library_dir> <station|analysis|both> <bindings_dir>
      Print one JSON line with the version, C ABI version and build identity a build tree reports.

  mixed <mixed_dir> <bindings_dir>
      Load a directory composed of a station library from one build and an analysis library from
      another; the loader must reject it on the build identity (the version string is identical by
      construction). Prints ``rejected=build-identity`` on the expected rejection.

Exit code is 0 for the expected outcome in both modes, so callers assert on the printed marker.
"""
from __future__ import annotations

import json
import sys
from pathlib import Path


def _import_binding(bindings_dir):
    sys.path.insert(0, str(Path(bindings_dir)))
    import irsdk  # noqa: PLC0415 - the path insert has to happen first

    return irsdk


def identity(library_dir, which, bindings_dir):
    irsdk = _import_binding(bindings_dir)
    if which == "both":
        libraries = irsdk.load_sdk(library_dir)
        print(json.dumps({
            "station_version": libraries.station_version,
            "analysis_version": libraries.analysis_version,
            "station_abi": libraries.station.IR_StationAbiVersion(),
            "analysis_abi": libraries.analysis.IR_AnalysisAbiVersion(),
            "station_build": libraries.station.IR_StationBuildId().decode(),
            "analysis_build": libraries.analysis.IR_AnalysisBuildId().decode(),
        }))
        return 0
    if which == "analysis":
        library = irsdk.load_analysis(library_dir)
        prefix = "IR_Analysis"
    else:
        library = irsdk.load_station(library_dir)
        prefix = "IR_Station"
    print(json.dumps({
        "which": which,
        "version": getattr(library, prefix + "Version")().decode(),
        "abi": getattr(library, prefix + "AbiVersion")(),
        "build": getattr(library, prefix + "BuildId")().decode(),
    }))
    return 0


def mixed(mixed_dir, bindings_dir):
    irsdk = _import_binding(bindings_dir)
    try:
        libraries = irsdk.load_sdk(mixed_dir)
    except RuntimeError as error:
        message = str(error)
        markers = ("one build", "build identity", "mixed SDK pair")
        print("rejected=" + ("build-identity" if any(m in message for m in markers) else "other"))
        print(message)
        return 0
    print("rejected=no")
    print(f"loaded station={libraries.station_version} build={libraries.build_id}")
    return 1


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    mode = argv[1]
    if mode == "identity" and len(argv) == 5:
        return identity(argv[2], argv[3], argv[4])
    if mode == "mixed" and len(argv) == 4:
        return mixed(argv[2], argv[3])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
