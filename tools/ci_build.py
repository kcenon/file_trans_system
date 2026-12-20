#!/usr/bin/env python3
"""Configure/build with the compatible sibling dependencies; used by every CI job."""
import argparse
import os
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--build", default="build")
parser.add_argument("--sanitizer", choices=("", "ASAN", "TSAN", "UBSAN"), default="")
parser.add_argument("--coverage", action="store_true")
parser.add_argument("--examples", action="store_true")
parser.add_argument("--encryption", choices=("ON", "OFF"), default="ON")
parser.add_argument("--dependency-build")
args = parser.parse_args()
repo = Path(__file__).resolve().parents[1]
dependency_build = args.dependency_build or ("build-instrumented" if args.sanitizer else "build")
network_prefix = repo.parent / "network_system" / dependency_build / "install"
flags = ["-DCMAKE_BUILD_TYPE=Debug", "-DFILE_TRANS_BUILD_TESTS=ON",
         "-DFILE_TRANS_BUILD_INTEGRATION_TESTS=ON", "-DFILE_TRANS_BUILD_EXAMPLES=" + ("ON" if args.examples else "OFF"),
         "-DFILE_TRANS_ENABLE_QUIC=OFF", "-DFILE_TRANS_ENABLE_LZ4=ON",
         "-DFILE_TRANS_ENABLE_ENCRYPTION=" + args.encryption,
         "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"]
for name, variable, libraries in (
    ("thread_system", "THREAD_SYSTEM_LIBRARY", ("lib/libthread_system.a", "lib/libThreadSystem.a")),
    ("logger_system", "LOGGER_SYSTEM_LIBRARY", ("lib/liblogger_system.a", "lib/libLoggerSystem.a")),
):
    resolved = next((repo.parent / name / dependency_build / lib for lib in libraries
                     if (repo.parent / name / dependency_build / lib).exists()),
                    repo.parent / name / dependency_build / libraries[0])
    flags.append("-D" + variable + "=" + str(resolved))
if network_prefix.exists():
    existing_prefix = os.getenv("CMAKE_PREFIX_PATH", "")
    prefix_val = f"{network_prefix};{existing_prefix}" if existing_prefix else str(network_prefix)
    flags.append("-DCMAKE_PREFIX_PATH=" + prefix_val)
if args.sanitizer:
    flags.append("-DFILE_TRANS_ENABLE_" + args.sanitizer + "=ON")
if args.coverage:
    flags.append("-DFILE_TRANS_ENABLE_COVERAGE=ON")
subprocess.run(["cmake", "-S", str(repo), "-B", args.build, "-G", "Ninja", *flags], check=True)
subprocess.run(["cmake", "--build", args.build, "--parallel", os.getenv("FTS_BUILD_JOBS", "4")], check=True)
