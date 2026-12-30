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
parser.add_argument("--quic", action="store_true")
parser.add_argument("--dependency-build")
parser.add_argument("--workspace", type=Path, default=None)
parser.add_argument("--openssl-root", type=Path, default=None)
args = parser.parse_args()
repo = Path(__file__).resolve().parents[1]
workspace = (args.workspace or repo.parent).resolve()
openssl_root = args.openssl_root or (Path(os.environ["OPENSSL_ROOT_DIR"]) if os.environ.get("OPENSSL_ROOT_DIR") else None)
dependency_build = args.dependency_build or ("build-instrumented" if args.sanitizer else "build")
network_prefix = workspace / "network_system" / dependency_build / "install"
flags = ["-DCMAKE_BUILD_TYPE=Debug", "-DFILE_TRANS_BUILD_TESTS=ON",
         "-DFILE_TRANS_BUILD_INTEGRATION_TESTS=ON", "-DFILE_TRANS_BUILD_EXAMPLES=" + ("ON" if args.examples else "OFF"),
         "-DFILE_TRANS_ENABLE_QUIC=" + ("ON" if args.quic else "OFF"), "-DFILE_TRANS_ENABLE_LZ4=ON",
         "-DFILE_TRANS_ENABLE_ENCRYPTION=" + args.encryption,
         "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"]
if args.workspace:
    flags.extend([
        "-DCOMMON_SYSTEM_INCLUDE_DIR=" + str(workspace / "common_system" / "include"),
        "-DTHREAD_SYSTEM_INCLUDE_DIR=" + str(workspace / "thread_system" / "include"),
        "-DCONTAINER_SYSTEM_INCLUDE_DIR=" + str(workspace / "container_system" / "include"),
        "-DLOGGER_SYSTEM_INCLUDE_DIR=" + str(workspace / "logger_system" / "include"),
    ])
for name, variable, libraries in (
    ("thread_system", "THREAD_SYSTEM_LIBRARY", ("lib/libthread_system.a", "lib/libThreadSystem.a")),
    ("logger_system", "LOGGER_SYSTEM_LIBRARY", ("lib/liblogger_system.a", "lib/libLoggerSystem.a")),
):
    resolved = next((workspace / name / dependency_build / lib for lib in libraries
                     if (workspace / name / dependency_build / lib).exists()),
                    workspace / name / dependency_build / libraries[0])
    flags.append("-D" + variable + "=" + str(resolved))
prefix_parts = []
if network_prefix.exists():
    prefix_parts.append(str(network_prefix))
if openssl_root:
    resolved_ssl = str(openssl_root.resolve())
    prefix_parts.append(resolved_ssl)
    flags.append("-DOPENSSL_ROOT_DIR=" + resolved_ssl)
    ssl_lib = openssl_root.resolve() / "lib"
    if args.quic and ssl_lib.is_dir():
        flags.append("-DCMAKE_BUILD_RPATH=" + str(ssl_lib))
existing_prefix = os.getenv("CMAKE_PREFIX_PATH", "")
if existing_prefix:
    prefix_parts.append(existing_prefix)
if prefix_parts:
    flags.append("-DCMAKE_PREFIX_PATH=" + ";".join(prefix_parts))
if args.sanitizer:
    flags.append("-DFILE_TRANS_ENABLE_" + args.sanitizer + "=ON")
if args.coverage:
    flags.append("-DFILE_TRANS_ENABLE_COVERAGE=ON")
subprocess.run(["cmake", "-S", str(repo), "-B", args.build, "-G", "Ninja", *flags], check=True)
subprocess.run(["cmake", "--build", args.build, "--parallel", os.getenv("FTS_BUILD_JOBS", "4")], check=True)
