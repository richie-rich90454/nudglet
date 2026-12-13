#!/usr/bin/env python3
"""Build the pinned official PDFium source revision into a local SDK artifact."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Sequence


REVISION_FILE = Path(__file__).resolve().parents[2] / "third_party" / "pdfium" / "REVISION.json"
REVISION_DATA = json.loads(REVISION_FILE.read_text(encoding="utf-8"))
PDFIUM_REVISION = REVISION_DATA["pdfium"]["revision"]
DEPOT_TOOLS_REVISION = REVISION_DATA["depot_tools"]["revision"]
PDFIUM_URL = REVISION_DATA["pdfium"]["repository"]
DEPOT_TOOLS_URL = REVISION_DATA["depot_tools"]["repository"]


def run(
    command: Sequence[str],
    *,
    cwd: Path | None = None,
    env: dict[str, str] | None = None,
    capture: bool = False,
) -> str:
    completed = subprocess.run(
        list(command),
        cwd=cwd,
        env=env,
        check=False,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.STDOUT if capture else None,
    )
    if completed.returncode != 0:
        if capture and completed.stdout:
            print(completed.stdout, file=sys.stderr)
        raise RuntimeError(
            f"Command failed ({completed.returncode}): {' '.join(command)}"
        )
    return completed.stdout or "" if capture else ""


def command_output(
    command: Sequence[str], *, cwd: Path | None = None, env: dict[str, str] | None = None
) -> str:
    try:
        return run(command, cwd=cwd, env=env, capture=True).strip()
    except RuntimeError as error:
        return f"unavailable: {error}"


def required_output(
    command: Sequence[str], *, cwd: Path | None = None, env: dict[str, str] | None = None
) -> str:
    output = run(command, cwd=cwd, env=env, capture=True).strip()
    if not output:
        raise RuntimeError(f"Required tool returned no version or metadata output: {' '.join(command)}")
    return output


def host_platform() -> str:
    if sys.platform == "win32":
        return "windows"
    if sys.platform == "darwin":
        return "macos"
    if sys.platform.startswith("linux"):
        return "linux"
    raise RuntimeError(f"Unsupported build host: {sys.platform}")


def validate_target(target_platform: str, target_arch: str) -> None:
    supported = {
        ("windows", "x64"),
        ("macos", "x64"),
        ("macos", "arm64"),
        ("linux", "x64"),
    }
    if (target_platform, target_arch) not in supported:
        raise RuntimeError(f"Unsupported PDFium SDK target: {target_platform}-{target_arch}")

    current_platform = host_platform()
    if target_platform != current_platform:
        raise RuntimeError(
            f"Cross-platform PDFium builds are not configured: host is {current_platform}, "
            f"requested target is {target_platform}-{target_arch}."
        )

    machine = platform.machine().lower()
    host_arch = "arm64" if machine in {"arm64", "aarch64"} else "x64"
    if target_arch != host_arch:
        raise RuntimeError(
            f"Cross-architecture PDFium builds are not configured: host is {host_arch}, "
            f"requested target is {target_platform}-{target_arch}."
        )


def assert_within(path: Path, parent: Path) -> Path:
    resolved_path = path.resolve()
    resolved_parent = parent.resolve()
    if resolved_path == resolved_parent or resolved_parent not in resolved_path.parents:
        raise RuntimeError(f"Refusing to use path outside the expected build area: {path}")
    return resolved_path


def ensure_checkout(
    *,
    checkout: Path,
    url: str,
    revision: str,
    git: str,
    env: dict[str, str],
) -> None:
    if not checkout.exists():
        run([git, "clone", "--no-checkout", url, str(checkout)], env=env)
        run([git, "-C", str(checkout), "checkout", "--detach", revision], env=env)
        return

    if not (checkout / ".git").exists():
        raise RuntimeError(
            f"Refusing to replace existing non-git directory at {checkout}. "
            "Move it aside before retrying."
        )

    current = command_output([git, "-C", str(checkout), "rev-parse", "HEAD"], env=env)
    if current != revision:
        raise RuntimeError(
            f"Pinned tool checkout mismatch at {checkout}: expected {revision}, found {current}. "
            "Remove only this generated build directory before retrying."
        )


def ensure_client_config(
    client: Path, config_command: Sequence[str], env: dict[str, str]
) -> None:
    client.mkdir(parents=True, exist_ok=True)
    config = client / ".gclient"
    if config.exists():
        expected_tokens = ("pdfium.googlesource.com/pdfium.git", '"managed": False')
        content = config.read_text(encoding="utf-8")
        if not all(token in content for token in expected_tokens):
            raise RuntimeError(
                f"Existing gclient configuration at {config} does not match the pinned PDFium source."
            )
        return
    if any(client.iterdir()):
        raise RuntimeError(
            f"Refusing to initialize gclient in a non-empty directory without its own .gclient file: {client}"
        )
    run(config_command, cwd=client, env=env)


def build_args(target_platform: str, target_arch: str) -> str:
    args = [
        'is_debug = false',
        'is_component_build = false',
        'is_clang = true',
        'pdf_enable_v8 = false',
        'pdf_enable_xfa = false',
        'pdf_is_complete_lib = true',
        'pdf_is_standalone = false',
        'pdf_use_skia = false',
        'clang_use_chrome_plugins = false',
        f'target_cpu = "{target_arch}"',
    ]
    if target_platform == "linux":
        args.append("use_sysroot = false")
    return "\n".join(args) + "\n"


def first_existing(paths: Sequence[Path]) -> Path:
    for path in paths:
        if path.is_file():
            return path.resolve()
    raise RuntimeError("PDFium build completed without its expected static library output.")


def locate_library(gn: Sequence[str], out_dir: Path, target_platform: str, env: dict[str, str]) -> Path:
    description = command_output([*gn, "desc", str(out_dir), "//:pdfium", "outputs"], env=env)
    described_paths: list[Path] = []
    for line in description.splitlines():
        value = line.strip().strip('"')
        if not value:
            continue
        candidate = Path(value)
        if not candidate.is_absolute():
            candidate = out_dir / candidate
        if candidate.suffix.lower() in {".lib", ".a"}:
            described_paths.append(candidate)

    expected_suffix = ".lib" if target_platform == "windows" else ".a"
    expected_name = "pdfium.lib" if target_platform == "windows" else "libpdfium.a"
    expected = [path for path in described_paths if path.name.lower() == expected_name]
    if expected:
        return first_existing(expected)

    fallback = sorted(
        path for path in (out_dir / "obj").rglob(f"*{expected_suffix}") if path.name.lower() == expected_name
    )
    return first_existing(fallback)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--platform", required=True, choices=("windows", "macos", "linux"))
    parser.add_argument("--arch", required=True, choices=("x64", "arm64"))
    options = parser.parse_args()

    repo_root = Path(__file__).resolve().parents[2]
    validate_target(options.platform, options.arch)

    repository_build = (repo_root / "build").resolve()
    if repo_root.resolve() not in repository_build.parents:
        raise RuntimeError(f"Refusing to place PDFium build outputs outside the repository: {repository_build}")
    build_base = assert_within(repository_build / "pdfium-sdk", repo_root)
    triplet = f"{options.platform}-{options.arch}"
    workspace_candidate = build_base / "work" / PDFIUM_REVISION[:12] / triplet
    if workspace_candidate.is_symlink():
        raise RuntimeError(f"Refusing to use a symlink as the PDFium build workspace: {workspace_candidate}")
    workspace = assert_within(workspace_candidate, build_base)
    tools_candidate = workspace / "depot_tools"
    client_candidate = workspace / "client"
    if tools_candidate.is_symlink() or client_candidate.is_symlink():
        raise RuntimeError("Refusing symlinks for the local PDFium source or tool checkouts.")
    tools = assert_within(tools_candidate, workspace)
    client = assert_within(client_candidate, workspace)
    source_candidate = client / "pdfium"
    if source_candidate.is_symlink():
        raise RuntimeError(f"Refusing to use a symlink as the pinned PDFium source checkout: {source_candidate}")
    source = source_candidate
    out_candidate = source / "out" / "NudgletRelease"
    if out_candidate.is_symlink():
        raise RuntimeError(f"Refusing to use a symlink as the generated GN output directory: {out_candidate}")
    out_dir = out_candidate

    for path in (workspace, client):
        if " " in str(path.resolve()):
            raise RuntimeError("PDFium's GN/Ninja workflow requires a build path without spaces.")

    workspace.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env["DEPOT_TOOLS_UPDATE"] = "0"
    env["DEPOT_TOOLS_WIN_TOOLCHAIN"] = "0"
    env["PATH"] = str(tools) + os.pathsep + env.get("PATH", "")

    git = shutil.which("git", path=env["PATH"])
    if not git:
        raise RuntimeError("Git is required to fetch the pinned official PDFium source.")
    ensure_checkout(
        checkout=tools,
        url=DEPOT_TOOLS_URL,
        revision=DEPOT_TOOLS_REVISION,
        git=git,
        env=env,
    )

    windows = options.platform == "windows"
    gclient_name = "gclient.bat" if windows else "gclient"
    gn_name = "gn.bat" if windows else "gn"
    ninja_name = "ninja.bat" if windows else "ninja"
    gclient_path = tools / gclient_name
    gn_path = tools / gn_name
    ninja_path = tools / ninja_name

    def invocation(path: Path, args: Sequence[str]) -> list[str]:
        if not windows:
            return [str(path), *args]
        command_line = subprocess.list2cmdline([str(path), *args])
        return [os.environ.get("COMSPEC", "cmd.exe"), "/d", "/s", "/c", command_line]

    ensure_client_config(
        client,
        invocation(gclient_path, ["config", "--unmanaged", PDFIUM_URL]),
        env,
    )
    run(
        invocation(
            gclient_path,
            [
                "sync",
                f"--revision=pdfium@{PDFIUM_REVISION}",
                "--no-history",
            ],
        ),
        cwd=client,
        env=env,
    )

    source_revision = command_output([git, "-C", str(source), "rev-parse", "HEAD"], env=env)
    if source_revision != PDFIUM_REVISION:
        raise RuntimeError(
            f"gclient checked out PDFium {source_revision}, expected pinned revision {PDFIUM_REVISION}."
        )

    generated = assert_within(out_dir, source)
    if generated.exists():
        marker = generated / ".nudglet-pdfium-build.json"
        if not marker.is_file():
            raise RuntimeError(
                f"Refusing to remove an unmarked GN output directory: {generated}"
            )
        marker_data = json.loads(marker.read_text(encoding="utf-8"))
        if marker_data != {
            "pdfium_revision": PDFIUM_REVISION,
            "target": triplet,
        }:
            raise RuntimeError(f"Refusing to remove a build directory for a different target: {generated}")
        shutil.rmtree(generated)

    args_text = build_args(options.platform, options.arch)
    # GN reads args.gn from the output directory. Create it before generation.
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / ".nudglet-pdfium-build.json").write_text(
        json.dumps({"pdfium_revision": PDFIUM_REVISION, "target": triplet}, sort_keys=True) + "\n",
        encoding="utf-8",
        newline="\n",
    )
    (out_dir / "args.gn").write_text(args_text, encoding="utf-8", newline="\n")

    run(invocation(gn_path, ["gen", str(out_dir), f"--args={args_text.strip().replace(chr(10), ' ')}"]), cwd=source, env=env)
    run(invocation(ninja_path, ["-C", str(out_dir), "pdfium"]), cwd=source, env=env)

    library = locate_library(invocation(gn_path, []), out_dir, options.platform, env)
    revisions = required_output(
        invocation(gclient_path, ["revinfo", "--actual"]), cwd=client, env=env
    )

    compiler_candidates = [
        source / "third_party" / "llvm-build" / "Release+Asserts" / "bin" / ("clang-cl.exe" if windows else "clang"),
        source / "third_party" / "llvm-build" / "Release+Asserts" / "bin" / ("clang.exe" if windows else "clang++"),
    ]
    compiler_path = next((path for path in compiler_candidates if path.is_file()), None)
    if compiler_path is None:
        compiler_name = "clang-cl" if windows else "clang"
        resolved_compiler = shutil.which(compiler_name, path=env["PATH"])
        if resolved_compiler:
            compiler_path = Path(resolved_compiler)
    if compiler_path is None:
        raise RuntimeError("Could not locate the compiler used by the pinned PDFium GN build.")
    compiler_version = required_output([str(compiler_path), "--version"], env=env)
    gn_version = required_output(invocation(gn_path, ["--version"]), env=env)
    ninja_version = required_output(invocation(ninja_path, ["--version"]), env=env)
    repo_head = required_output([git, "-C", str(repo_root), "rev-parse", "HEAD"], env=env)

    build_meta = {
        "schema_version": 1,
        "sdk_version": f"pdfium-r{PDFIUM_REVISION[:12]}",
        "pdfium_source": {
            "repository": PDFIUM_URL,
            "revision": PDFIUM_REVISION,
            "revision_metadata": "third_party/pdfium/REVISION.json",
            "deps_sha256": sha256_file(source / "DEPS"),
        },
        "depot_tools": {
            "repository": DEPOT_TOOLS_URL,
            "revision": DEPOT_TOOLS_REVISION,
            "auto_update_disabled": True,
        },
        "target": {"platform": options.platform, "architecture": options.arch},
        "repository": {
            "revision": repo_head,
            "workflow_run_id": os.environ.get("GITHUB_RUN_ID"),
            "workflow_attempt": os.environ.get("GITHUB_RUN_ATTEMPT"),
        },
        "environment": {
            "os": platform.platform(),
            "os_name": os.name,
            "machine": platform.machine(),
            "python": sys.version,
            "runner_os": os.environ.get("RUNNER_OS"),
            "runner_arch": os.environ.get("RUNNER_ARCH"),
            "runner_image_os": os.environ.get("ImageOS"),
            "runner_image_version": os.environ.get("ImageVersion"),
            "visual_studio_tools_version": os.environ.get("VCToolsVersion"),
            "windows_sdk_version": os.environ.get("WindowsSDKVersion"),
            "xcode_version": required_output(["xcodebuild", "-version"], env=env)
            if options.platform == "macos"
            else None,
            "macos_sdk_version": required_output(
                ["xcrun", "--sdk", "macosx", "--show-sdk-version"], env=env
            )
            if options.platform == "macos"
            else None,
            "git_version": required_output([git, "--version"], env=env),
            "compiler_path": str(compiler_path) if compiler_path else None,
            "compiler_version": compiler_version,
            "gn_version": gn_version,
            "ninja_version": ninja_version,
        },
        "build": {
            "configuration": "Release",
            "target": "//:pdfium",
            "library_path_in_build": library.relative_to(source).as_posix(),
            "gn_args": args_text,
            "gclient_actual_revisions": revisions,
            "source_revision_verification": "git rev-parse HEAD matched the pinned PDFium revision",
        },
    }

    metadata_root = assert_within(
        build_base / "metadata" / PDFIUM_REVISION[:12] / triplet,
        build_base,
    )
    metadata_root.mkdir(parents=True, exist_ok=True)
    metadata_path = metadata_root / "build-metadata.json"
    metadata_path.write_text(
        json.dumps(build_meta, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n"
    )
    revisions_path = metadata_root / "dependency-revisions.txt"
    revisions_path.write_text(revisions + "\n", encoding="utf-8", newline="\n")
    args_copy = metadata_root / "args.gn"
    args_copy.write_text(args_text, encoding="utf-8", newline="\n")

    output_candidate = build_base / "artifacts" / triplet
    if output_candidate.is_symlink():
        raise RuntimeError(f"Refusing to write SDK artifacts through a symlink: {output_candidate}")
    output_dir = assert_within(output_candidate, build_base)
    package_script = Path(__file__).resolve().with_name("package_sdk.py")
    run(
        [
            sys.executable,
            str(package_script),
            "--pdfium-source",
            str(source),
            "--library",
            str(library),
            "--metadata",
            str(metadata_path),
            "--dependency-revisions",
            str(revisions_path),
            "--args-file",
            str(args_copy),
            "--output-directory",
            str(output_dir),
            "--platform",
            options.platform,
            "--arch",
            options.arch,
        ],
        cwd=repo_root,
        env=env,
    )
    print(f"Created the PDFium source-built SDK artifact under {output_dir}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError, ValueError) as error:
        print(f"PDFium SDK build failed: {error}", file=sys.stderr)
        raise SystemExit(1) from error
