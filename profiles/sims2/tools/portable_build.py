"""Build The Sims 2 PSP locally from your supported ISO without Visual Studio or CMake.

Downloads the pinned official llvm-mingw toolchain once into %LOCALAPPDATA%,
generates native C++ from the player's own verified ISO using the bundled
psp_recomp.exe, compiles only the generated units in parallel, and links both
D3D11 and Vulkan runtimes against the clean prebuilt host libraries.
"""
import argparse
import concurrent.futures
from contextlib import contextmanager
import ctypes
import errno
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import zipfile

from prepare import prepare
from setup_process import external_dll_search, own_process_job

FROZEN = getattr(sys, "frozen", False)
INSTALL_DEFAULT = Path(sys.executable).parent if FROZEN else Path(__file__).resolve().parents[1]
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
MAX_PATH = 260
RUNTIME_DLLS = ("SDL3.dll", "avcodec-61.dll", "avutil-59.dll")

DEFAULT_TOOLCHAIN = {
    "name": "llvm-mingw 20261006 (Clang, lld, mingw-w64)",
    "dir": "llvm-mingw",
    "url": "https://github.com/mstorsjo/llvm-mingw/releases/download/20261006/llvm-mingw-20261006-ucrt-x86_64.zip",
    "sha256": "317492c456aa27ee607a5919f1d2d38dcdc1112516a24d0bf4b00d078f52d17a",
    "size": 190836485,
    "skip": ["aarch64-w64-mingw32/", "armv7-w64-mingw32/", "i686-w64-mingw32/", "python/"],
    "longest": 112,
}


def report_progress(fraction, message):
    message = str(message).replace("\r", " ").replace("\n", " ")
    print(f"progress {max(0.0, min(1.0, fraction)):.4f} {message}", flush=True)


def local_appdata_root():
    if os.name == "nt":
        base = os.environ.get("LOCALAPPDATA")
        if base:
            return Path(base) / "Sims2PSPRecomp"
    return Path.home() / ".local" / "share" / "Sims2PSPRecomp"


def long_paths_enabled():
    if os.name != "nt":
        return True
    try:
        return bool(ctypes.WinDLL("ntdll").RtlAreLongPathsEnabled())
    except (OSError, AttributeError):
        return False


def check_unpack_path_length(dest, longest):
    need = len(os.path.abspath(str(dest))) + 1 + int(longest or 0)
    if not longest or need < MAX_PATH or long_paths_enabled():
        return
    raise RuntimeError(
        f"Toolchain path is too deep ({need} characters; Windows MAX_PATH is {MAX_PATH - 1}). "
        f"Set SIMS2_TOOLCHAIN_DIR to a short path such as C:\\Sims2Toolchain and run setup again."
    )


def explain_os_error(error):
    win = getattr(error, "winerror", None)
    if win == 206 or error.errno == errno.ENAMETOOLONG:
        return f"{error}. Path exceeds Windows MAX_PATH; set SIMS2_TOOLCHAIN_DIR to a shorter folder (e.g. C:\\Sims2Toolchain)."
    if win in (225, 226):
        return f"{error}. Antivirus quarantined a compiler binary (false positive). Allow the Sims2PSPRecomp toolchain folder and retry."
    if win in (1260, 4551):
        return f"{error}. Windows application control (Smart App Control / AppLocker) blocked execution."
    if win in (112, 39) or error.errno == errno.ENOSPC:
        return f"{error}. Disk is full; free at least 2 GB and retry."
    if isinstance(error, PermissionError) or win in (5, 32, 33):
        return f"{error}. File access was blocked (often antivirus or Controlled Folder Access). Move the game out of OneDrive/Desktop or allow the folder and retry."
    return str(error)


def one_subdir(directory):
    if not directory.is_dir():
        return directory
    entries = list(directory.iterdir())
    subs = [p for p in entries if p.is_dir()]
    files = [p for p in entries if p.is_file() and not p.name.startswith(".")]
    return subs[0] if len(subs) == 1 and not files else directory


def find_clang(toolchain_root, spec):
    dest = Path(toolchain_root) / spec["dir"]
    marker = dest / ".complete"
    if not marker.is_file() or marker.read_text(encoding="utf-8", errors="replace").strip() != spec["sha256"]:
        return None
    llvm_dir = one_subdir(dest)
    clang = llvm_dir / "bin" / "clang++.exe"
    return clang if clang.is_file() else None


def ensure_toolchain(toolchain_root, spec, log):
    toolchain_root = Path(toolchain_root)
    existing = find_clang(toolchain_root, spec)
    if existing:
        log.write(f"[toolchain] Reusing verified {spec['name']} at {existing}\n")
        return existing

    dest = toolchain_root / spec["dir"]
    check_unpack_path_length(dest, spec.get("longest", 0))
    toolchain_root.mkdir(parents=True, exist_ok=True)
    archive = toolchain_root / f"{spec['dir']}.zip.part"
    size = max(1, int(spec.get("size", 1)))
    report_progress(0.04, f"Downloading portable compiler ({size / 1e6:.0f} MB, one-time download)")
    log.write(f"[toolchain] Downloading {spec['url']}\n")
    log.flush()

    hasher = hashlib.sha256()
    done = 0
    last_pct = -1
    try:
        req = urllib.request.Request(spec["url"], headers={"User-Agent": "Sims2PSPRecomp-Setup"})
        with urllib.request.urlopen(req, timeout=120) as response, archive.open("wb") as output:
            while True:
                chunk = response.read(1 << 20)
                if not chunk:
                    break
                output.write(chunk)
                hasher.update(chunk)
                done += len(chunk)
                pct = min(100, done * 100 // size)
                if pct // 5 != last_pct:
                    last_pct = pct // 5
                    report_progress(0.04 + 0.12 * (pct / 100.0),
                                    f"Downloading portable compiler ({pct}%, {done / 1e6:.0f} / {size / 1e6:.0f} MB)")
    except OSError as error:
        raise RuntimeError(f"Failed to download {spec['name']}: {explain_os_error(error)}") from error

    digest = hasher.hexdigest()
    if digest != spec["sha256"]:
        archive.unlink(missing_ok=True)
        raise RuntimeError(
            f"SHA-256 mismatch for {spec['name']} (got {digest}, expected {spec['sha256']}). "
            "The download was corrupted; please try again."
        )

    report_progress(0.17, "Extracting portable compiler")
    log.write(f"[toolchain] Verified SHA-256 {digest}; extracting into {dest}\n")
    log.flush()
    skip = tuple(spec.get("skip", ()))
    try:
        shutil.rmtree(dest, ignore_errors=True)
        dest.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(archive) as zf:
            for member in zf.infolist():
                rel = member.filename.split("/", 1)[1] if "/" in member.filename.rstrip("/") else ""
                if rel and skip and rel.startswith(skip):
                    continue
                zf.extract(member, dest)
        (dest / ".complete").write_text(spec["sha256"] + "\n", encoding="utf-8")
    except (OSError, zipfile.BadZipFile) as error:
        detail = explain_os_error(error) if isinstance(error, OSError) else str(error)
        raise RuntimeError(f"Failed to extract {spec['name']}: {detail}") from error
    finally:
        try:
            archive.unlink(missing_ok=True)
        except OSError:
            pass

    clang = find_clang(toolchain_root, spec)
    if not clang:
        (dest / ".complete").unlink(missing_ok=True)
        raise RuntimeError(
            "Portable compiler extracted, but clang++.exe is missing immediately afterward. "
            "Antivirus software likely quarantined it; allow the Sims2PSPRecomp toolchain folder and retry."
        )
    return clang


@contextmanager
def directory_lock(lock_path):
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    if os.name == "nt":
        import msvcrt
        with lock_path.open("a+b") as lock:
            lock.seek(0, 2)
            if lock.tell() == 0:
                lock.write(b"\0")
                lock.flush()
            lock.seek(0)
            try:
                msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
            except OSError as error:
                raise RuntimeError("Another Sims 2 setup process is already running.") from error
            try:
                yield
            finally:
                lock.seek(0)
                msvcrt.locking(lock.fileno(), msvcrt.LK_UNLCK, 1)
    else:
        import fcntl
        with lock_path.open("a+b") as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError as error:
                raise RuntimeError("Another Sims 2 setup process is already running.") from error
            yield


def promote_generated(staging, generated):
    """Keep unchanged generated source timestamps so retries reuse compiled objects."""
    generated.mkdir(parents=True, exist_ok=True)
    incoming = {path.name for path in staging.iterdir() if path.is_file()}
    for path in staging.iterdir():
        if path.is_file():
            target = generated / path.name
            if not target.is_file() or target.read_bytes() != path.read_bytes():
                shutil.copy2(path, target)
    for path in generated.glob("generated_*"):
        if path.is_file() and path.name not in incoming:
            path.unlink()


def write_json_atomic(path, payload):
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(f"{path.name}.{os.getpid()}.tmp")
    tmp.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    tmp.replace(path)


def runtime_is_current(runtime_root, host_fingerprint, boot_sha256):
    stamp_path = runtime_root / "runtime-build.json"
    if not stamp_path.is_file():
        return False
    try:
        stamp = json.loads(stamp_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return False
    if stamp.get("host_fingerprint") != host_fingerprint or stamp.get("boot_sha256") != boot_sha256:
        return False
    for sub in ("", "vulkan"):
        folder = runtime_root / sub
        if not (folder / "sims2_probe.exe").is_file():
            return False
        for dll in RUNTIME_DLLS:
            if not (folder / dll).is_file():
                return False
    return True


def compiler_env(clang_path):
    env = dict(os.environ)
    env["PATH"] = str(clang_path.parent) + os.pathsep + env.get("PATH", "")
    for var in ("INCLUDE", "LIB", "LIBPATH", "VCINSTALLDIR", "CC", "CXX"):
        env.pop(var, None)
    return env


def link_backend(clang, env, host_dir, backend, region, rsp_path, out_exe, log):
    common = host_dir / "common"
    bdir = host_dir / backend
    rdir = bdir / region
    extra_libs = ["-ld3d11", "-ld3dcompiler", "-ldwmapi", "-ldxgi"] if backend == "d3d11" else []
    out_exe.parent.mkdir(parents=True, exist_ok=True)
    partial = out_exe.with_name(out_exe.name + ".partial")
    cmd = [
        str(clang), "-O3", "-DNDEBUG",
        "-static-libgcc", "-static-libstdc++", "-Wl,-Bstatic", "-lwinpthread", "-Wl,-Bdynamic",
        str(rdir / "main.obj"),
        f"@{rsp_path}",
        str(common / "libsims2_kernel.a"),
        str(bdir / "libsims2_renderer.a"),
        str(rdir / "libsims2_shell.a"),
        str(bdir / "libsims2_imgui.a"),
        str(rdir / "libsims2_host_settings.a"),
        str(bdir / "libsims2_renderer.a"),
        str(common / "libsims2_kernel.a"),
        str(common / "libpsprecomp_core.a"),
        str(common / "avcodec.lib"),
        str(common / "avutil.lib"),
        str(common / "SDL3.lib"),
        *extra_libs,
        "-luser32", "-lgdi32", "-lwinmm", "-lshell32", "-lole32", "-loleaut32", "-luuid", "-lcomdlg32", "-ladvapi32",
        "-o", str(partial),
    ]
    log.write(f"[link:{backend}:{region}] {subprocess.list2cmdline(cmd)}\n")
    log.flush()
    with external_dll_search():
        res = subprocess.run(cmd, env=env, capture_output=True, text=True, errors="replace",
                             creationflags=NO_WINDOW)
    if res.stdout:
        log.write(res.stdout)
    if res.stderr:
        log.write(res.stderr)
    log.flush()
    if res.returncode != 0:
        partial.unlink(missing_ok=True)
        raise RuntimeError(f"Linking {backend} runtime failed (exit {res.returncode}). See {log.name}.")
    partial.replace(out_exe)


def copy_runtime_dlls(install_dir, target_dir):
    target_dir.mkdir(parents=True, exist_ok=True)
    for dll in RUNTIME_DLLS:
        src = install_dir / dll
        dst = target_dir / dll
        if src.resolve() == dst.resolve():
            continue
        if not dst.is_file() or dst.stat().st_size != src.stat().st_size:
            shutil.copy2(src, dst)


def build_local_runtime(iso, install_dir, toolchain_dir, cache_dir, jobs, force, log):
    iso = Path(iso).resolve()
    install_dir = Path(install_dir).resolve()
    host_dir = install_dir / "host"
    manifest_path = host_dir / "host-manifest.json"
    if not manifest_path.is_file():
        raise RuntimeError(f"Missing clean host manifest: {manifest_path}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    host_fingerprint = manifest["host_fingerprint"]
    codegen_fingerprint = manifest["codegen_fingerprint"]
    toolchain_spec = manifest.get("toolchain", DEFAULT_TOOLCHAIN)

    recompiler = install_dir / "psp_recomp.exe"
    if not recompiler.is_file():
        raise RuntimeError(f"Missing bundled recompiler: {recompiler}")

    report_progress(0.01, "Verifying your supported disc")
    identity = prepare(iso, False, output_dir=install_dir / "game")
    region = "europe" if identity["disc_id"] == "ULES-00211" else "usa"
    runtime_root = install_dir / "europe" if region == "europe" else install_dir
    log.write(f"[setup] Verified {identity['disc_id']} ({region}) boot={identity['boot_sha256']}\n")
    log.flush()

    if not force and runtime_is_current(runtime_root, host_fingerprint, identity["boot_sha256"]):
        log.write("[setup] Local runtime is already up to date.\n")
        report_progress(1.0, "The Sims 2 PSP is ready")
        return runtime_root

    clang = ensure_toolchain(toolchain_dir, toolchain_spec, log)
    env = compiler_env(clang)

    region_cache = Path(cache_dir) / region
    generated_dir = region_cache / "generated"
    obj_dir = region_cache / "obj"
    meta_path = region_cache / "cache-meta.json"
    region_cache.mkdir(parents=True, exist_ok=True)
    obj_dir.mkdir(parents=True, exist_ok=True)

    previous_meta = {}
    if meta_path.is_file():
        try:
            previous_meta = json.loads(meta_path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            previous_meta = {}

    cache_matches = (
        not force
        and previous_meta.get("codegen_fingerprint") == codegen_fingerprint
        and previous_meta.get("boot_sha256") == identity["boot_sha256"]
        and previous_meta.get("toolchain_sha256") == toolchain_spec["sha256"]
    )

    boot_bin = install_dir / "game" / "PSP_GAME" / "SYSDIR" / "BOOT.BIN"
    sources = sorted(generated_dir.glob("generated_*.cpp")) if generated_dir.is_dir() else []
    if not (cache_matches and sources and (generated_dir / "generated_registry.cpp").is_file()
            and all((obj_dir / (s.stem + ".obj")).is_file() for s in sources)):
        report_progress(0.20, f"Generating game code from your {region.upper()} ISO")
        if previous_meta.get("codegen_fingerprint") != codegen_fingerprint or \
           previous_meta.get("toolchain_sha256") != toolchain_spec["sha256"] or \
           previous_meta.get("boot_sha256") != identity["boot_sha256"]:
            for stale in obj_dir.glob("*.obj"):
                stale.unlink(missing_ok=True)
        with tempfile.TemporaryDirectory(prefix="gen-", dir=region_cache) as temp_gen:
            staging = Path(temp_gen)
            cmd = [
                str(recompiler), str(boot_bin), "--auto", str(staging),
                identity["load_base"], str(identity["unit_span_bytes"]),
            ]
            log.write(f"[codegen] {subprocess.list2cmdline(cmd)}\n")
            log.flush()
            with external_dll_search():
                res = subprocess.run(cmd, capture_output=True, text=True, errors="replace",
                                     creationflags=NO_WINDOW)
            if res.stdout:
                log.write(res.stdout)
            if res.stderr:
                log.write(res.stderr)
            log.flush()
            if res.returncode != 0:
                raise RuntimeError(f"Code generation failed (exit {res.returncode}). See {log.name}.")
            if not list(staging.glob("generated_unit_*.cpp")) or not (staging / "generated_registry.cpp").is_file():
                raise RuntimeError("Recompiler did not produce a complete game corpus.")
            promote_generated(staging, generated_dir)

        sources = sorted(generated_dir.glob("generated_*.cpp"))
        expected_objs = {s.stem + ".obj" for s in sources}
        for stale in obj_dir.glob("*.obj"):
            if stale.name not in expected_objs:
                stale.unlink(missing_ok=True)
        for stale in obj_dir.glob("*.partial"):
            stale.unlink(missing_ok=True)

        include_dir = host_dir / "include"
        to_build = []
        for src in sources:
            obj = obj_dir / (src.stem + ".obj")
            if force or not obj.is_file() or obj.stat().st_mtime < src.stat().st_mtime:
                to_build.append((src, obj))

        total = len(sources)
        already_done = total - len(to_build)
        log.write(f"[compile] {len(to_build)} of {total} units need compilation (jobs={jobs})\n")
        log.flush()

        if to_build:
            completed = already_done
            lock = threading.Lock()
            cancel = threading.Event()
            started = time.monotonic()
            report_progress(0.22 + 0.68 * (completed / max(1, total)),
                            f"Compiling game code locally ({completed} of {total})")

            def compile_one(item):
                src, obj = item
                if cancel.is_set():
                    return
                partial = obj.with_name(obj.name + ".partial")
                cmd = [
                    str(clang), "-std=c++20", "-O1", "-DNDEBUG",
                    "-I", str(include_dir), "-I", str(generated_dir),
                    "-c", str(src), "-o", str(partial),
                ]
                with external_dll_search():
                    res = subprocess.run(cmd, env=env, capture_output=True, text=True,
                                         errors="replace", creationflags=NO_WINDOW)
                if res.returncode != 0:
                    cancel.set()
                    partial.unlink(missing_ok=True)
                    raise RuntimeError(f"Failed compiling {src.name}:\n{res.stderr}")
                partial.replace(obj)

            with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
                futures = [pool.submit(compile_one, item) for item in to_build]
                for future in concurrent.futures.as_completed(futures):
                    future.result()
                    with lock:
                        completed += 1
                        if completed % 8 == 0 or completed == total:
                            report_progress(0.22 + 0.68 * (completed / max(1, total)),
                                            f"Compiling game code locally (unit {completed} of {total})")
            log.write(f"[compile] Compiled {len(to_build)} units in {time.monotonic() - started:.1f}s\n")
            log.flush()

        write_json_atomic(meta_path, {
            "format": 1,
            "region": region,
            "disc_id": identity["disc_id"],
            "boot_sha256": identity["boot_sha256"],
            "codegen_fingerprint": codegen_fingerprint,
            "toolchain_sha256": toolchain_spec["sha256"],
            "unit_count": total,
        })
    else:
        log.write(f"[compile] Reusing {len(sources)} cached AOT objects (host-only update fast path).\n")
        report_progress(0.90, "Reusing cached game objects")

    objs = [obj_dir / (src.stem + ".obj") for src in sources]
    rsp_path = obj_dir / "link.rsp"
    rsp_path.write_text("\n".join('"' + p.as_posix() + '"' for p in objs) + "\n", encoding="utf-8")

    report_progress(0.92, f"Linking {region.upper()} Direct3D 11 runtime")
    link_backend(clang, env, host_dir, "d3d11", region, rsp_path, runtime_root / "sims2_probe.exe", log)
    copy_runtime_dlls(install_dir, runtime_root)

    report_progress(0.96, f"Linking {region.upper()} Vulkan runtime")
    link_backend(clang, env, host_dir, "vulkan", region, rsp_path, runtime_root / "vulkan" / "sims2_probe.exe", log)
    copy_runtime_dlls(install_dir, runtime_root / "vulkan")

    write_json_atomic(runtime_root / "runtime-build.json", {
        "format": 1,
        "version": manifest.get("version", ""),
        "region": region,
        "disc_id": identity["disc_id"],
        "boot_sha256": identity["boot_sha256"],
        "host_fingerprint": host_fingerprint,
        "codegen_fingerprint": codegen_fingerprint,
    })
    report_progress(1.0, "The Sims 2 PSP is ready")
    return runtime_root


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--version", action="version", version="sims2-setup 0.5.0")
    parser.add_argument("iso", type=Path)
    parser.add_argument("--install-dir", type=Path, default=None,
                        help="Game installation folder containing host/ and psp_recomp.exe")
    parser.add_argument("--output-dir", type=Path, default=None,
                        help="Legacy alias for <install-dir>/game")
    parser.add_argument("--toolchain-dir", type=Path, default=None)
    parser.add_argument("--cache-dir", type=Path, default=None)
    parser.add_argument("--jobs", type=int, default=max(1, min(os.cpu_count() or 4, 8)))
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args()

    if not 1 <= args.jobs <= 32:
        parser.error("--jobs must be 1..32")

    install_dir = args.install_dir
    if install_dir is None:
        if args.output_dir is not None and args.output_dir.name.lower() == "game":
            install_dir = args.output_dir.parent
        else:
            install_dir = INSTALL_DEFAULT

    data_root = local_appdata_root()
    toolchain_dir = args.toolchain_dir or (
        Path(os.environ["SIMS2_TOOLCHAIN_DIR"]) if os.environ.get("SIMS2_TOOLCHAIN_DIR") else data_root / "toolchain"
    )
    cache_dir = args.cache_dir or (
        Path(os.environ["SIMS2_AOT_CACHE_DIR"]) if os.environ.get("SIMS2_AOT_CACHE_DIR") else data_root / "aot-cache"
    )
    log_path = data_root / "logs" / "setup.log"
    log_path.parent.mkdir(parents=True, exist_ok=True)

    with own_process_job(), directory_lock(data_root / "setup.lock"), log_path.open("w", encoding="utf-8") as log:
        build_local_runtime(args.iso, install_dir, toolchain_dir, cache_dir, args.jobs, args.force, log)


if __name__ == "__main__":
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    try:
        main()
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.CalledProcessError) as error:
        report_progress(0.0, f"Setup failed: {error}")
        print(f"Setup failed: {error}", file=sys.stderr, flush=True)
        sys.exit(1)
    except KeyboardInterrupt:
        print("Setup interrupted. Run setup again to resume from cached objects.", file=sys.stderr, flush=True)
        sys.exit(130)
