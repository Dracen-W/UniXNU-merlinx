#!/usr/bin/env python3
"""Build libMt6768Power.a from UniXNU-MT6768-common/power/ and package/MerlinxDvfsBridge.cpp."""
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from dw_config import load_resolved_config, cflags_for
from kernel_target import TRIPLE

DEVICE = Path(os.environ.get("UNIXNU_DEVICE", ROOT))
soc_env = os.environ.get("UNIXNU_SOC", "").strip()
SOC_DIR = Path(soc_env) if soc_env else (ROOT / "soc/mt6768")
SOC_POWER = SOC_DIR / "power"
SOC_INC = SOC_DIR / "include"
OUT = ROOT / "build/mt6768-power"
OUT.mkdir(parents=True, exist_ok=True)

if not SOC_POWER.is_dir():
    raise SystemExit(f"Missing {SOC_POWER}; ensure UniXNU-MT6768-common is synced under soc/mt6768")

cfg = load_resolved_config(ROOT)
dw_flags = (
    cflags_for("DVFS", cfg)
    + cflags_for("CPUFREQ", cfg)
    + cflags_for("GPUFREQ", cfg)
)

sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
objects = []

# 1. Pure OS-agnostic C core from UniXNU-MT6768-common/power/
for src in sorted(SOC_POWER.glob("*.c")):
    obj = OUT / (src.stem + ".o")
    subprocess.run(
        [
            "xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk,
            "-std=c11", "-mgeneral-regs-only", "-O2",
            "-Wall", "-Wextra", "-Werror",
            "-I", str(SOC_INC),
            *dw_flags,
            "-c", str(src), "-o", str(obj),
        ],
        check=True,
    )
    objects.append(obj)

# 2. XNU CLPC perfcontrol bridge (MerlinxDvfsBridge.cpp) using XNU kernel C++ compile flags
recipe = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
record = json.loads(recipe.read_text().strip().rstrip(","))
bridge_src = DEVICE / "package/MerlinxDvfsBridge.cpp"
bridge_obj = OUT / "MerlinxDvfsBridge.o"
cmd = []
args = record["arguments"]
i = 0
while i < len(args):
    v = args[i]
    if v == record["file"]:
        cmd.append(str(bridge_src))
    elif v == "-o":
        cmd += ["-o", str(bridge_obj)]
        i += 1
    elif v in ("-MF", "-MJ"):
        i += 1
    elif v == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
        i += 1
    elif not v.startswith("-W"):
        cmd.append(v)
    i += 1
cmd += [
    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
    "-Wno-c99-designator", "-Wno-reorder-init-list",
    "-Wno-deprecated-enum-enum-conversion", "-Wno-unnecessary-virtual-specifier",
    "-I", str(SOC_INC),
    *dw_flags,
]
subprocess.run(cmd, cwd=record["directory"], check=True)
objects.append(bridge_obj)

archive = OUT / "libMt6768Power.a"
archive.unlink(missing_ok=True)
subprocess.run(["xcrun", "ar", "rcs", str(archive), *[str(o) for o in objects]], check=True)
print(f"PASS: {archive} ({len(objects)} objects)")
