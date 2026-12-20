#!/usr/bin/env python3
"""Build the public API measurement harness with Release dependencies."""
import argparse
import os
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--build", type=Path, default=Path("build-release"))
parser.add_argument("--dependency-build", default="build-release")
args = parser.parse_args()
repo = Path(__file__).resolve().parents[1]
flags = ["-DCMAKE_BUILD_TYPE=Release", "-DFILE_TRANS_BUILD_TRANSFER_BENCHMARKS=ON",
         "-DFILE_TRANS_BUILD_BENCHMARKS=OFF", "-DFILE_TRANS_BUILD_TESTS=OFF",
         "-DFILE_TRANS_BUILD_EXAMPLES=OFF", "-DFILE_TRANS_ENABLE_QUIC=OFF",
         "-DFILE_TRANS_ENABLE_LZ4=ON", "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"]
for name, variable, libraries in (
    ("thread_system", "THREAD_SYSTEM_LIBRARY", ("lib/libthread_system.a", "lib/libThreadSystem.a")),
    ("logger_system", "LOGGER_SYSTEM_LIBRARY", ("lib/liblogger_system.a", "lib/libLoggerSystem.a")),
):
    path = next((repo.parent / name / args.dependency_build / lib for lib in libraries
                 if (repo.parent / name / args.dependency_build / lib).exists()), None)
    if path is None:
        raise SystemExit(f"Missing {repo.parent / name / args.dependency_build / libraries[0]}; run bootstrap_dependencies.py --build-directory {args.dependency_build} --build-type Release")
    flags.append("-D" + variable + "=" + str(path))
network_prefix = repo.parent / "network_system" / args.dependency_build / "install"
if not network_prefix.exists():
    raise SystemExit(f"Missing {network_prefix}; run bootstrap_dependencies.py --build-directory {args.dependency_build} --build-type Release")
existing_prefix = os.getenv("CMAKE_PREFIX_PATH", "")
prefix_val = f"{network_prefix};{existing_prefix}" if existing_prefix else str(network_prefix)
flags.append("-DCMAKE_PREFIX_PATH=" + prefix_val)
subprocess.run(["cmake", "-S", str(repo), "-B", str(args.build), "-G", "Ninja", *flags], check=True)
subprocess.run(["cmake", "--build", str(args.build), "--target", "file_trans_api_benchmark", "--parallel", "6"], check=True)
