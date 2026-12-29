"""Package a clean Windows release containing ZERO derivative game code.

Ships only the MIT-licensed recompiler (psp_recomp.exe), standalone/RecompLauncher
frontend (sims2.exe), frozen local-build setup tool (sims2_setup.exe), clean
llvm-mingw host static libraries (D3D11 + Vulkan, USA + Europe), and pinned
third-party runtime DLLs. Players supply their own ISO; sims2_setup.exe compiles
and links the game locally using a pinned portable llvm-mingw toolchain (no
Visual Studio, CMake, or Python installation required).
"""
import argparse
import hashlib
import importlib.metadata
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import zipfile

from launcher_manifest import add_europe_settings
from portable_build import DEFAULT_TOOLCHAIN

PROFILE = Path(__file__).resolve().parents[1]
ROOT = PROFILE.parents[1]
FORBIDDEN_SUFFIXES = {".iso", ".cso", ".bin", ".elf", ".pdb", ".cpp", ".hpp"}
FORBIDDEN_NAMES = {"sims2_probe.exe", "libsims2_aot.a", "sims2_aot.lib", "BOOT.BIN", "EBOOT.BIN"}
FORBIDDEN_BINARY_MARKERS = (b"register_generated_unit_", b"recomp_unit_0000", b"Host-test build has no game corpus")


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def run_cmake_build(llvm_bin, ninja, build_dir, backend, region, glslang=None):
    env = dict(os.environ)
    env["PATH"] = str(llvm_bin) + os.pathsep + str(ninja.parent) + os.pathsep + env.get("PATH", "")
    for var in ("INCLUDE", "LIB", "LIBPATH", "VCINSTALLDIR", "CC", "CXX"):
        env.pop(var, None)
    configure = [
        "cmake", "-S", str(ROOT), "-B", str(build_dir), "-G", "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_MAKE_PROGRAM={ninja}",
        f"-DCMAKE_C_COMPILER={llvm_bin / 'clang.exe'}",
        f"-DCMAKE_CXX_COMPILER={llvm_bin / 'clang++.exe'}",
        "-DPSPRECOMP_PROFILE=sims2",
        "-DPSPRECOMP_BUILD_TESTS=OFF",
        "-DPSPRECOMP_BUILD_PROFILE_TESTS=OFF",
        "-DSIMS2_HOST_TESTS_ONLY=ON",
        "-DSIMS2_TIMING_RESEARCH=OFF",
        f"-DSIMS2_GRAPHICS_BACKEND={backend}",
        f"-DSIMS2_REGION={region}",
    ]
    if glslang is not None:
        configure.append(f"-DSIMS2_GLSLANG={glslang}")
    subprocess.run(configure, env=env, check=True)
    targets = ["sims2_probe"]
    if backend == "D3D11" and region == "USA":
        targets = ["psp_recomp", "sims2", "sims2_probe"]
    subprocess.run(
        ["cmake", "--build", str(build_dir), "--target", *targets, "--parallel", str(max(1, min(os.cpu_count() or 4, 8)))],
        env=env, check=True,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", default="0.5.0")
    parser.add_argument("--llvm-mingw", type=Path, required=True,
                        help="Extracted llvm-mingw root containing bin/clang++.exe and LICENSE.TXT")
    parser.add_argument("--work-dir", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()

    llvm_root = args.llvm_mingw.resolve()
    llvm_bin = llvm_root / "bin"
    if not (llvm_bin / "clang++.exe").is_file():
        parser.error(f"Missing clang++.exe under {llvm_bin}")
    ninja_path = shutil.which("ninja")
    if not ninja_path:
        parser.error("ninja must be available on PATH to build clean host libraries")
    ninja = Path(ninja_path).resolve()

    work, output = args.work_dir.resolve(), args.output.resolve()
    for path in (work, output):
        if path == ROOT or ROOT.is_relative_to(path) or (
                path.is_relative_to(ROOT) and not path.is_relative_to(ROOT / "out")):
            parser.error("Use output/work paths under out/ or outside the checkout")
    work.mkdir(parents=True, exist_ok=True)
    output.parent.mkdir(parents=True, exist_ok=True)

    # Verify pinned upstream dependencies + shader compiler.
    import fetch_dependencies
    fetch_dependencies.ROOT, fetch_dependencies.PROFILE = ROOT, PROFILE
    fetch_dependencies.ensure_dependencies()
    glslang = fetch_dependencies.ensure_shader_tools()

    dependencies = json.loads((PROFILE / "config/dependencies.json").read_text(encoding="utf-8"))
    codec_hashes = {
        Path(entry["path"]).name: entry["sha256"]
        for entry in dependencies["ffmpeg"]["files"]
        if entry["path"].startswith("bin/")
    }

    # Build clean host static libraries (NO generated game code!) for all 4 combinations.
    builds = {
        ("d3d11", "usa"): work / "host-d3d11-usa",
        ("d3d11", "europe"): work / "host-d3d11-europe",
        ("vulkan", "usa"): work / "host-vulkan-usa",
        ("vulkan", "europe"): work / "host-vulkan-europe",
    }
    for (backend, region), bdir in builds.items():
        print(f"Building clean {backend.upper()} {region.upper()} host libraries...", flush=True)
        run_cmake_build(llvm_bin, ninja, bdir, backend.upper(), region.upper(),
                        glslang=glslang if backend == "vulkan" else None)

    # Freeze portable_build.py into sims2_setup.exe.
    subprocess.run([
        sys.executable, "-m", "PyInstaller", "--noconfirm", "--onedir", "--console",
        "--name", "sims2_setup",
        "--distpath", str(work / "frozen"),
        "--workpath", str(work / "pyinstaller"),
        "--specpath", str(work),
        "--paths", str(PROFILE / "tools"),
        "--add-data", str(PROFILE / "config/identity.json") + ";config",
        str(PROFILE / "tools/portable_build.py"),
    ], check=True)

    payload = {}

    def put(name, data):
        if name in payload:
            raise RuntimeError(f"Duplicate release file: {name}")
        payload[name] = data

    d3d_usa = builds[("d3d11", "usa")]
    d3d_eu = builds[("d3d11", "europe")]
    vk_usa = builds[("vulkan", "usa")]
    vk_eu = builds[("vulkan", "europe")]

    # Top-level clean executables + runtime DLLs.
    put("sims2.exe", (d3d_usa / "profiles/sims2/sims2.exe").read_bytes())
    put("psp_recomp.exe", (d3d_usa / "psp_recomp.exe").read_bytes())

    ffmpeg_bin = PROFILE / "third_party/ffmpeg/bin"
    for dll in ("avcodec-61.dll", "avutil-59.dll"):
        data = (ffmpeg_bin / dll).read_bytes()
        if sha256_bytes(data) != codec_hashes[dll]:
            raise RuntimeError(f"Codec DLL differs from pinned hash: {dll}")
        put(dll, data)
    put("SDL3.dll", (PROFILE / "third_party/SDL3/lib/x64/SDL3.dll").read_bytes())

    # Clean host SDK (headers + static archives + region main.obj — ZERO game code!).
    for header in sorted((ROOT / "include/psprecomp").glob("*.hpp")):
        put("host/include/psprecomp/" + header.name, header.read_bytes())

    put("host/common/libpsprecomp_core.a", (d3d_usa / "libpsprecomp_core.a").read_bytes())
    put("host/common/libsims2_kernel.a", (d3d_usa / "profiles/sims2/libsims2_kernel.a").read_bytes())
    put("host/common/avcodec.lib", (PROFILE / "third_party/ffmpeg/lib/avcodec.lib").read_bytes())
    put("host/common/avutil.lib", (PROFILE / "third_party/ffmpeg/lib/avutil.lib").read_bytes())
    put("host/common/SDL3.lib", (PROFILE / "third_party/SDL3/lib/x64/SDL3.lib").read_bytes())

    for backend, usa_b, eu_b in (("d3d11", d3d_usa, d3d_eu), ("vulkan", vk_usa, vk_eu)):
        put(f"host/{backend}/libsims2_renderer.a", (usa_b / "profiles/sims2/libsims2_renderer.a").read_bytes())
        put(f"host/{backend}/libsims2_imgui.a", (usa_b / "profiles/sims2/libsims2_imgui.a").read_bytes())
        for region, rdir in (("usa", usa_b), ("europe", eu_b)):
            put(f"host/{backend}/{region}/main.obj",
                (rdir / "profiles/sims2/CMakeFiles/sims2_probe.dir/host/main.cpp.obj").read_bytes())
            put(f"host/{backend}/{region}/libsims2_shell.a",
                (rdir / "profiles/sims2/libsims2_shell.a").read_bytes())
            put(f"host/{backend}/{region}/libsims2_host_settings.a",
                (rdir / "profiles/sims2/libsims2_host_settings.a").read_bytes())

    # Compute deterministic fingerprints for cache reuse and upgrade detection.
    codegen_hash = hashlib.sha256()
    codegen_hash.update(payload["psp_recomp.exe"])
    for key in sorted(k for k in payload if k.startswith("host/include/")):
        codegen_hash.update(key.encode("utf-8"))
        codegen_hash.update(payload[key])
    codegen_fingerprint = codegen_hash.hexdigest()

    host_hash = hashlib.sha256()
    host_hash.update(codegen_fingerprint.encode("utf-8"))
    for key in sorted(k for k in payload if k.startswith("host/")):
        host_hash.update(key.encode("utf-8"))
        host_hash.update(payload[key])
    host_fingerprint = host_hash.hexdigest()

    host_manifest = {
        "format": 1,
        "kind": "clean-portable-host",
        "version": args.version,
        "host_fingerprint": host_fingerprint,
        "codegen_fingerprint": codegen_fingerprint,
        "toolchain": DEFAULT_TOOLCHAIN,
    }
    put("host/host-manifest.json", (json.dumps(host_manifest, indent=2) + "\n").encode("utf-8"))

    # Frozen sims2_setup.exe + _internal/.
    frozen = work / "frozen/sims2_setup"
    for path in frozen.rglob("*"):
        if path.is_file():
            put(path.relative_to(frozen).as_posix(), path.read_bytes())

    # RecompLauncher manifest.
    manifest = json.loads((PROFILE / "launcher/recomplauncher.json").read_text(encoding="utf-8"))
    manifest["game"]["label"] = (
        "USA ULUS-10031 or Europe ULES-00211 ISO. EU languages: F1 > Display. "
        "Builds locally with a portable compiler (no Visual Studio or CMake required)."
    )
    manifest["prepare"] = {
        "program": ["sims2_setup.exe"],
        "args": ["{game}", "--install-dir", "{install}"],
        "label": "Build the game locally from your supported ISO (first run downloads portable compiler, ~1-2 min)",
        "timeout": 3600,
    }
    manifest["exit_codes"]["1"] = (
        "Setup or runtime failed. Setup log: %LOCALAPPDATA%/Sims2PSPRecomp/logs/setup.log. "
        "Game log: %LOCALAPPDATA%/Sims2PSPRecomp/logs/latest.log."
    )
    add_europe_settings(manifest)
    put("recomplauncher.json", (json.dumps(manifest, indent=2) + "\n").encode("utf-8"))

    # Licenses and notices.
    put("LICENSE.txt", (ROOT / "LICENSE").read_bytes())
    put("THIRD_PARTY.md", (PROFILE / "THIRD_PARTY.md").read_bytes())
    put("notices/dependencies.json", (PROFILE / "config/dependencies.json").read_bytes())
    put("notices/Python-LICENSE.txt", (Path(sys.base_prefix) / "LICENSE.txt").read_bytes())
    put("notices/llvm-mingw/LICENSE.TXT", (llvm_root / "LICENSE.TXT").read_bytes())
    notices = {
        "imgui": "LICENSE.txt", "SDL3": "LICENSE.txt", "tiny_aes": "UNLICENSE",
        "bigmission": "LICENSE", "yakumo": "LICENSE", "ffmpeg": "COPYING.LGPLv2.1",
    }
    for component, name in notices.items():
        put(f"notices/{component}/{name}", (PROFILE / "third_party" / component / name).read_bytes())
    distribution = importlib.metadata.distribution("PyInstaller")
    license_path = next(p for p in distribution.files if str(p).endswith("licenses/COPYING.txt"))
    put("notices/PyInstaller-COPYING.txt", Path(distribution.locate_file(license_path)).read_bytes())

    put("README.txt", (
        f"THE SIMS 2 PSP - v{args.version} CLEAN WINDOWS RELEASE (STANDALONE + RECOMPLAUNCHER)\n"
        "This download contains ZERO copyrighted game assets, ZERO disc files, and ZERO precompiled game code.\n"
        "Your PC generates and compiles the game code locally from your own USA ULUS-10031 or Europe ULES-00211 ISO.\n"
        "No Visual Studio, CMake, or Python installation is required: first setup automatically downloads a pinned\n"
        "portable llvm-mingw compiler (~191 MB, SHA-256 verified) into %LOCALAPPDATA%/Sims2PSPRecomp/toolchain\n"
        "and builds both Direct3D 11 and Vulkan runtimes locally in ~1-2 minutes.\n\n"
        "STANDALONE (no RecompLauncher required):\n"
        "  1. Extract this whole ZIP to a writable folder (e.g. C:\\Games\\Sims2PSP).\n"
        "  2. Double-click sims2.exe and select your USA ULUS-10031 or Europe ULES-00211 ISO\n"
        "     (or drop a single supported ISO next to sims2.exe, or drag-and-drop it onto sims2.exe).\n"
        "  3. Wait for the one-time local build to finish; the game launches automatically.\n"
        "  4. Future launches start immediately. Hold Shift while opening sims2.exe (or run\n"
        "     sims2.exe --select-iso) to switch ISOs.\n\n"
        "RECOMPLAUNCHER (optional):\n"
        "  Import this folder into RecompLauncher and select your supported ISO. Both standalone\n"
        "  and RecompLauncher share the same settings, saves, and portable compiler cache.\n\n"
        "CONTROLS & SETTINGS:\n"
        "  Press F1 (or L3+R3 on a controller) for display, audio, language (EU), and full\n"
        "  keyboard/controller key mapping (F1 > Controls). Press F2 for performance stats.\n"
        "  Settings and saves stay under %LOCALAPPDATA%/Sims2PSPRecomp.\n"
        "  Setup log: %LOCALAPPDATA%/Sims2PSPRecomp/logs/setup.log\n"
        "  Game log:  %LOCALAPPDATA%/Sims2PSPRecomp/logs/latest.log\n\n"
        "Keep your ISO available during play: game assets are read directly from it.\n"
        "Source: https://github.com/tokenbroker/sims2-psp-recomp\n"
        "Not affiliated with EA, Maxis or Sony.\n"
    ).encode("utf-8"))

    # Hard safety audit: guarantee ZERO game-derived files or AOT symbols enter the ZIP.
    for name, data in payload.items():
        p = Path(name)
        if p.name in FORBIDDEN_NAMES or "generated_unit_" in name:
            raise RuntimeError(f"Forbidden game-derived payload: {name}")
        if not name.startswith("host/include/") and not name.startswith("host/") and p.suffix.lower() in FORBIDDEN_SUFFIXES:
            raise RuntimeError(f"Unexpected source/disc payload: {name}")
        if p.suffix.lower() in {".exe", ".dll", ".a", ".lib", ".obj"}:
            for marker in FORBIDDEN_BINARY_MARKERS:
                if marker == b"register_generated_unit_" and name == "psp_recomp.exe":
                    continue  # psp_recomp.exe emits this template string during local codegen.
                if marker in data:
                    raise RuntimeError(f"Forbidden AOT/test marker {marker!r} found in {name}")

    identity = json.loads((PROFILE / "config/identity.json").read_text(encoding="utf-8"))
    receipt = {
        "format": 1,
        "kind": "clean-portable-windows-release",
        "version": args.version,
        "host_fingerprint": host_fingerprint,
        "codegen_fingerprint": codegen_fingerprint,
        "supported_discs": [
            {"disc_id": item["disc_id"], "boot_sha256": item["boot_sha256"]}
            for item in [identity, *identity.get("variants", [])]
        ],
        "files": [
            {"path": name, "bytes": len(data), "sha256": sha256_bytes(data)}
            for name, data in sorted(payload.items())
        ],
    }
    put("release-files.json", (json.dumps(receipt, indent=2) + "\n").encode("utf-8"))

    temporary = output.with_suffix(output.suffix + ".partial")
    with zipfile.ZipFile(temporary, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
        for name, data in sorted(payload.items()):
            archive.writestr(name, data)
    temporary.replace(output)
    print(f"Clean Windows release: {output.name}; {len(payload)} files ({output.stat().st_size / 1e6:.1f} MB)")
    print(f"  host_fingerprint:    {host_fingerprint[:16]}...")
    print(f"  codegen_fingerprint: {codegen_fingerprint[:16]}...")


if __name__ == "__main__":
    main()
