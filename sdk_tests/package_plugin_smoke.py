"""Packaged standalone-plugin smoke test (Windows package content, Recipe-free).

Drives a real ``IR_MetricHostOpen`` / ``IR_MetricHostRun`` / ``IR_MetricHostClose`` cycle using
only what the shipped package contains plus one client-built plugin:

* ``bindings/python/irsdk`` from the package (the official binding owns every ctypes mirror);
* ``windows-x64/bin`` of the package for both ``IR_station`` / ``IR_analysis`` (fixed path, no
  environment-variable or ``bin`` fallback discovery);
* the v2 ``mean_dn`` example plugin built from the unpacked ``examples`` sources (client build);
* a deterministic RAW16 batch (0..7, 2x2x2) so ``.mean_dn`` is exactly 3.5.

It also asserts that each loaded artefact comes from its expected root, and that the failure
paths stay loud: a missing plugin under a CJK path component must fail ``IR_MetricHostOpen``
with a non-zero status and non-empty diagnostic text that round-trips that component, while
leaving the out handle NULL, and an unknown method must fail ``IR_MetricHostRun`` without
publishing anything (all four result counters zero, caller scalars untouched).

Usage:
  python package_plugin_smoke.py --package-root <pkg> --bindings <pkg>/bindings/python
      --plugin <mean_dn.dll> [--plugin-root <client-build>]
"""

import argparse
import ctypes
import math
import sys
from pathlib import Path

LIBRARY_SUBDIR = Path("windows-x64") / "bin"
LIBRARY_NAMES = ("IR_station.dll", "IR_analysis.dll")
SENTINEL_SCALAR = 12345.0
SENTINEL_COUNTER = 0xFFFFFFFF
SENTINEL_BYTES = 0xFFFFFFFFFFFFFFFF


def fail(message: str):
    raise SystemExit(message)


def expect_diagnostic(call, label: str, error_type):
    """Run ``call`` and require a non-zero status with non-empty diagnostic text."""
    try:
        call()
    except error_type as error:
        if not error.status or not str(error.text).strip():
            fail(f"{label} diagnostic is incomplete: status={error.status!r} "
                 f"text={str(error.text)!r}")
        return error
    fail(f"{label} must fail loudly")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package-root", type=Path, required=True)
    parser.add_argument("--bindings", type=Path, required=True,
                        help="the package's own bindings/python directory")
    parser.add_argument("--plugin", type=Path, required=True)
    parser.add_argument("--plugin-root", type=Path, default=None,
                        help="root the plugin must live under (defaults to --package-root); "
                             "package examples are built into a separate client build dir")
    args = parser.parse_args()

    package_root = args.package_root.resolve()
    if not package_root.is_dir():
        fail(f"package root missing: {package_root}")

    # 1) Binding isolation: the imported module must be the package's own bindings/python,
    #    reached through the expected <package-root>/bindings/python path (no sibling copies).
    expected_bindings = (package_root / "bindings" / "python").resolve()
    bindings = args.bindings.resolve()
    if bindings != expected_bindings:
        fail(f"binding isolation broken: {bindings} is not {expected_bindings}")
    sys.path.insert(0, str(bindings))
    import irsdk  # noqa: E402  (the package's official binding owns every ctypes mirror)

    binding_file = Path(irsdk.__file__).resolve()
    if not binding_file.is_relative_to(bindings):
        fail(f"binding isolation broken: {binding_file} not under {bindings}")

    # 2) Library isolation: both shipped libraries load from the package's windows-x64/bin.
    library_dir = package_root / LIBRARY_SUBDIR
    for name in LIBRARY_NAMES:
        if not (library_dir / name).is_file():
            fail(f"package library missing: {library_dir / name}")
    libs = irsdk.load_sdk(str(library_dir))
    loaded = Path(libs.library_dir).resolve()
    if loaded != library_dir.resolve():
        fail(f"library isolation broken: {loaded} is not {library_dir.resolve()}")

    # 3) Plugin isolation: the mean_dn plugin must come from the client build of examples/.
    plugin = args.plugin.resolve()
    plugin_root = (args.plugin_root or package_root).resolve()
    if not plugin.is_file():
        fail(f"plugin missing: {plugin}")
    if not plugin.is_relative_to(plugin_root):
        fail(f"plugin isolation broken: {plugin} not under {plugin_root}")

    station = libs.station

    def host_options(path: Path):
        return irsdk.IRMetricHostOptions(ctypes.sizeof(irsdk.IRMetricHostOptions),
                                         str(path).encode("utf-8"))

    # 4) Diagnostics: a missing plugin (behind a CJK path component) fails the open, keeps the
    #    out handle NULL and reports non-empty text. The loader echoes the requested UTF-8 path,
    #    so the CJK component must survive the round trip. The binding decodes err buffers as
    #    UTF-8 with errors='replace'; only non-empty text, the round-tripped component and the
    #    absence of U+FFFD are asserted, never the exact wording.
    missing_component = "\u7f3a\u5931\u63d2\u4ef6\u76ee\u5f55"
    missing = package_root / "does-not-exist" / missing_component / plugin.name
    host = ctypes.c_void_p()
    options = host_options(missing)
    missing_error = expect_diagnostic(
        lambda: irsdk.call_sdk(station, "IR_MetricHostOpen", ctypes.byref(options),
                               ctypes.byref(host)),
        "missing plugin", irsdk.SdkCallError)
    if host.value:
        fail(f"missing plugin must not publish a handle: {host.value!r}")
    if missing_component not in missing_error.text:
        fail(f"missing plugin diagnostic lost the UTF-8 path component "
             f"{missing_component!r}: {missing_error.text!r}")
    if "\ufffd" in missing_error.text:
        fail(f"missing plugin diagnostic is not valid UTF-8: {missing_error.text!r}")

    # 5) Real Open/Run/Close over the packaged pair: mean of 0..7 is exactly 3.5.
    host = ctypes.c_void_p()
    options = host_options(plugin)
    irsdk.call_sdk(station, "IR_MetricHostOpen", ctypes.byref(options), ctypes.byref(host))
    if not host.value:
        fail("IR_MetricHostOpen returned no handle")
    try:
        pixels = (ctypes.c_uint16 * 8)(0, 1, 2, 3, 4, 5, 6, 7)
        stamps = (irsdk.IRFrameStamp * 2)()
        stamps[1].sequence = 2
        view = irsdk.IRSlotView()
        view.slot_kind = irsdk.IR_PLUGIN_SLOT_BATCH
        view.array = irsdk.array_view(pixels, irsdk.IR_TYPE_U16, 2, 2, frames=2)
        view.valid_bits = 16
        view.stamps = ctypes.cast(stamps, ctypes.POINTER(irsdk.IRFrameStamp))
        inputs = (irsdk.IRMetricHostInput * 1)()
        inputs[0].struct_size = ctypes.sizeof(irsdk.IRMetricHostInput)
        inputs[0].io_key = b"frames"
        inputs[0].view = view
        inputs[0].stamp_capacity = 2
        scalars = (irsdk.IRMetricHostScalar * 1)()
        scalars[0].io_key = b".mean_dn"
        scalars[0].value = SENTINEL_SCALAR
        run = irsdk.IRMetricHostRunOptions()
        run.struct_size = ctypes.sizeof(irsdk.IRMetricHostRunOptions)
        run.method_name = b"plugin:example.mean_dn"
        run.params_json = b"{}"
        run.geometry = irsdk.IRGeometry(2, 2, 16)
        run.inputs = ctypes.cast(inputs, ctypes.POINTER(irsdk.IRMetricHostInput))
        run.input_count = 1
        run.scalars = ctypes.cast(scalars, ctypes.POINTER(irsdk.IRMetricHostScalar))
        run.scalar_capacity = 1
        result = irsdk.IRMetricHostRunResult()
        result.struct_size = ctypes.sizeof(irsdk.IRMetricHostRunResult)

        irsdk.call_sdk(station, "IR_MetricHostRun", host, ctypes.byref(run),
                       ctypes.byref(result))
        if result.scalars_written != 1 or not math.isfinite(scalars[0].value) or \
                abs(scalars[0].value - 3.5) > 1e-12:
            fail(f"unexpected mean_dn: {scalars[0].value!r} "
                 f"(written={result.scalars_written})")

        # 6) Unknown method: non-zero status with diagnostics and no partial publish. Every
        #    result counter starts at a non-zero sentinel, so a stray write would be visible.
        scalars[0].value = SENTINEL_SCALAR
        result.maps_written = SENTINEL_COUNTER
        result.masks_written = SENTINEL_COUNTER
        result.scalars_written = SENTINEL_COUNTER
        result.bytes_used = SENTINEL_BYTES
        run.method_name = b"plugin:example.absent"
        expect_diagnostic(
            lambda: irsdk.call_sdk(station, "IR_MetricHostRun", host, ctypes.byref(run),
                                   ctypes.byref(result)),
            "unknown method", irsdk.SdkCallError)
        published = (result.maps_written, result.masks_written, result.scalars_written,
                     result.bytes_used)
        if published != (0, 0, 0, 0):
            fail(f"failed run must not publish counters: {published}")
        if scalars[0].value != SENTINEL_SCALAR:
            fail(f"failed run must not publish scalars: {scalars[0].value!r}")
    finally:
        station.IR_MetricHostClose(host)

    print(f"metric_host plugin smoke: mean_dn=3.5 plugin={plugin.name} libs={loaded}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
