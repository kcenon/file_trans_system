#!/usr/bin/env python3
"""Build the compatible ecosystem revisions without replacing existing work.

Usage: python3 tools/bootstrap_dependencies.py [--workspace PATH] [--jobs N]
Requires Git, CMake, Ninja, a C++20 compiler, and development OpenSSL/LZ4/libcurl.
The pinned network client requires the checked-in native socket close patch.
"""
import argparse
import json
import os
import shutil
import subprocess
from pathlib import Path


def run(args):
    print("+ " + " ".join(map(str, args)), flush=True)
    subprocess.run(list(map(str, args)), check=True)


def main():
    repo = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workspace", type=Path, default=repo.parent)
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--build-type", choices=("Debug", "Release"), default="Debug")
    parser.add_argument("--build-directory", default="build", help="Separate dependency build directory name")
    parser.add_argument("--sanitizer", choices=("", "address", "thread", "undefined"), default="")
    parser.add_argument("--enable-quic", action="store_true", help="Enable TLS/QUIC in network_system (requires OpenSSL 3.5+)")
    parser.add_argument("--openssl-root", type=Path, default=None, help="Optional OpenSSL 3.5+ root directory")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    openssl_root = args.openssl_root or (Path(os.environ["OPENSSL_ROOT_DIR"]) if os.environ.get("OPENSSL_ROOT_DIR") else None)
    workspace = args.workspace.resolve()
    workspace.mkdir(parents=True, exist_ok=True)
    revisions = json.loads((repo / "cmake/dependency-revisions.json").read_text())
    for name, revision in revisions.items():
        destination = workspace / name
        if not destination.exists():
            run(["git", "init", "-q", destination])
            run(["git", "-C", destination, "remote", "add", "origin", f"https://github.com/kcenon/{name}.git"])
            run(["git", "-C", destination, "fetch", "--depth=1", "origin", revision])
            run(["git", "-C", destination, "checkout", "--detach", revision])
        current = subprocess.check_output(["git", "-C", str(destination), "rev-parse", "HEAD"], text=True).strip()
        if current != revision:
            raise SystemExit(f"{destination} has another revision; use a separate --workspace")
        if name in ("network_system", "thread_system", "logger_system"):
            for patch in sorted((repo / "cmake/patches").glob(name.replace("_", "-") + "-*.patch")):
                applied = subprocess.run(["git", "-C", str(destination), "apply", "--reverse", "--check", str(patch)], capture_output=True)
                if applied.returncode:
                    run(["git", "-C", destination, "apply", "--check", patch])
                    run(["git", "-C", destination, "apply", patch])


    definitions = {
        "thread_system": ["-DBUILD_TESTING=OFF", "-DTHREAD_BUILD_INTEGRATION_TESTS=OFF", "-DBUILD_DOCUMENTATION=OFF", "-DBUILD_WITH_LOGGER_SYSTEM=OFF"],
        "logger_system": [
            "-DBUILD_TESTS=OFF",
            "-DBUILD_SAMPLES=OFF",
            "-DLOGGER_BUILD_INTEGRATION_TESTS=OFF",
            "-DNO_VCPKG=ON",
            "-DUNIFIED_USE_LOCAL=ON",
            "-DUNIFIED_ALLOW_FETCHCONTENT_FALLBACK=OFF",
            "-DCOMMON_BUILD_TESTS=OFF",
            "-DCOMMON_BUILD_INTEGRATION_TESTS=OFF",
            "-DCOMMON_BUILD_EXAMPLES=OFF",
        ],
        "network_system": [
            "-DKCENON_NETWORK_ENABLE_TLS=" + ("ON" if args.enable_quic else "OFF"),
            "-DKCENON_NETWORK_STRICT_DEPS=OFF",
            "-DKCENON_NETWORK_BUILD_TESTS=OFF",
            "-DKCENON_NETWORK_BUILD_EXAMPLES=OFF",
            "-DKCENON_NETWORK_BUILD_BENCHMARKS=OFF",
        ],
    }
    for name, flags in definitions.items():
        source = workspace / name
        extra = []
        cxx_flags = []
        c_flags = []
        if args.sanitizer:
            instrumentation = f"-fsanitize={args.sanitizer} -fno-omit-frame-pointer -g"
            cxx_flags.append(instrumentation)
            c_flags.append(instrumentation)
        if name in ("thread_system", "logger_system"):
            extra.append("-DCOMMON_SYSTEM_INCLUDE_DIR=" + str(workspace / "common_system" / "include"))
        if name == "logger_system":
            extra.append("-DFETCHCONTENT_SOURCE_DIR_COMMONSYSTEM=" + str(workspace / "common_system"))
        if name == "network_system":
            # Ensure network_system compiles with the same common_system Result<T> ABI as file_trans_system.
            cxx_flags.append(f"-I{workspace / 'common_system' / 'include'}")
            if args.enable_quic and openssl_root:
                resolved_ssl = str(openssl_root.resolve())
                extra.append("-DOPENSSL_ROOT_DIR=" + resolved_ssl)
                extra.append("-DCMAKE_PREFIX_PATH=" + resolved_ssl)
        if cxx_flags:
            extra.append("-DCMAKE_CXX_FLAGS=" + " ".join(cxx_flags))
        if c_flags:
            extra.append("-DCMAKE_C_FLAGS=" + " ".join(c_flags))
        if name != "thread_system" and name != "network_system":
            extra.append("-DTHREAD_SYSTEM_LIBRARY=" + str(workspace / "thread_system" / args.build_directory / "lib/libthread_system.a"))
        run(["cmake", "-S", source, "-B", source / args.build_directory, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=" + args.build_type, *flags, *extra])
        if name == "network_system":
            run(["cmake", "--build", source / args.build_directory, "--parallel", args.jobs])
            run(["cmake", "--install", source / args.build_directory, "--prefix", source / args.build_directory / "install"])
        else:
            run(["cmake", "--build", source / args.build_directory, "--target", name, "--parallel", args.jobs])
            lib_dir = source / args.build_directory / "lib"
            legacy = {"thread_system": "libThreadSystem.a", "logger_system": "libLoggerSystem.a"}[name]
            built = lib_dir / f"lib{name}.a"
            alias = lib_dir / legacy
            if built.exists() and not alias.exists():
                shutil.copy2(built, alias)
    print("Dependencies built. Configure the project using their include and library paths.")
    print("When they are siblings of this checkout, FileTransDependencies.cmake finds them automatically.")


if __name__ == "__main__":
    main()
