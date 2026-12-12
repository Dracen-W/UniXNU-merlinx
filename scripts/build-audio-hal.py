#!/usr/bin/env python3
"""Build and ad-hoc codesign the CoreAudio AudioServerPlugIn bundle (MerlinxAudio.driver).

Shared by both local `./unixnu build payload` and GitHub Actions CI so local builds
produce the exact same signed Audio HAL driver and CDHash.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def find_plist(device_dir: Path) -> Path | None:
    for candidate in (
        device_dir / "package/MerlinxAudioDriver-Info.plist",
        ROOT / "package/MerlinxAudioDriver-Info.plist",
        ROOT / "device/package/MerlinxAudioDriver-Info.plist",
    ):
        if candidate.is_file():
            return candidate
    return None


def find_plugin_source(soc_dir: Path | None, device_dir: Path) -> tuple[Path | None, Path | None]:
    if soc_dir:
        src = soc_dir / "audio/hal/mt6768_audio_plugin.c"
        inc = soc_dir / "include"
        if src.is_file():
            return src, inc
    for base in (device_dir / "package", ROOT / "package", ROOT / "device/package"):
        src = base / "MerlinxAudioPlugin.c"
        if src.is_file():
            return src, base
    return None, None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--soc-dir", default=os.environ.get("UNIXNU_SOC", "").strip(),
                    help="Path to SoC common repository (e.g. UniXNU-MT6768-common)")
    ap.add_argument("--device-dir", default=os.environ.get("UNIXNU_DEVICE", "").strip() or str(ROOT),
                    help="Path to device repository")
    ap.add_argument("--out-dir", default=str(ROOT / "out/merlinx/audio_hal"),
                    help="Output directory where MerlinxAudio.driver will be created")
    ap.add_argument("--cdhash-out", default="",
                    help="Optional file path to write the 40-hex CDHash")
    ap.add_argument("--optional", action="store_true",
                    help="Exit 0 silently if this board has no audio HAL sources")
    args = ap.parse_args()

    device_dir = Path(args.device_dir).resolve()
    soc_dir = Path(args.soc_dir).resolve() if args.soc_dir else (ROOT / "soc/mt6768")
    if not soc_dir.is_dir():
        soc_dir = None

    plist = find_plist(device_dir)
    src, inc = find_plugin_source(soc_dir, device_dir)
    if not plist or not src or not inc:
        if args.optional:
            print("build-audio-hal: no audio HAL source/plist found; skipping")
            return 0
        sys.exit(f"build-audio-hal: missing audio HAL inputs (src={src}, plist={plist})")

    out_dir = Path(args.out_dir).resolve()
    bundle_dir = out_dir / "MerlinxAudio.driver"
    bundle_dir.mkdir(parents=True, exist_ok=True)
    binary = bundle_dir / "MerlinxAudio"

    subprocess.run(
        [
            "xcrun", "--sdk", "iphoneos", "clang",
            "-arch", "arm64", "-miphoneos-version-min=16.0",
            "-bundle", "-O2", "-Wall", "-Wextra", "-Werror",
            "-I", str(inc), str(src),
            "-framework", "CoreFoundation", "-framework", "IOKit",
            "-o", str(binary),
        ],
        check=True,
    )
    shutil.copyfile(plist, bundle_dir / "Info.plist")
    subprocess.run(
        [
            "codesign", "--force", "--sign", "-", "--pagesize", "4096",
            "--identifier", "org.dracen.MerlinxAudioDriver",
            str(binary),
        ],
        check=True,
    )
    info = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(binary)],
        capture_output=True, text=True, check=True,
    )
    m = re.search(r"^CDHash=([a-f0-9]{40})$", info.stderr, re.M)
    if not m:
        sys.exit(f"build-audio-hal: failed to parse CDHash from codesign output:\n{info.stderr}")
    cdhash = m.group(1)
    if args.cdhash_out:
        cdhash_path = Path(args.cdhash_out)
        cdhash_path.parent.mkdir(parents=True, exist_ok=True)
        cdhash_path.write_text(cdhash + "\n")
    print(f"MerlinxAudio.driver CDHash: {cdhash}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
