#!/usr/bin/env python3
"""Package a locally built PDFium library, public API headers, notices, and hashes."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import stat
import sys
import zipfile
from pathlib import Path
from typing import Iterable


NOTICE_PREFIXES = (
    "license",
    "copying",
    "notice",
    "patents",
    "authors",
    "copyright",
)
PUBLIC_HEADER_SUFFIXES = {".h", ".hpp", ".hxx", ".inc"}
ARCHIVE_TIME = (1980, 1, 1, 0, 0, 0)


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def copy_regular_file(source: Path, destination: Path) -> None:
    if source.is_symlink() or not source.is_file():
        return
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, destination)


def notice_files(source: Path) -> Iterable[Path]:
    ignored_dirs = {".git", "out", "obj", "gen", "node_modules"}
    for current_root, directories, files in os.walk(source, followlinks=False):
        current = Path(current_root)
        directories[:] = sorted(
            name
            for name in directories
            if name not in ignored_dirs and not (current / name).is_symlink()
        )
        for name in sorted(files):
            candidate = current / name
            if candidate.is_symlink() or not candidate.is_file():
                continue
            if name.lower().startswith(NOTICE_PREFIXES):
                yield candidate


def write_package_readme(
    path: Path, *, revision: str, platform_name: str, architecture: str, library_name: str
) -> None:
    content = f"""# PDFium source-built SDK

This package contains PDFium built from official source revision `{revision}` for
`{platform_name}-{architecture}`. It contains the public embedding API headers,
the complete static library `{library_name}`, build metadata, source dependency
revisions, and the license and notice files collected from the pinned source
checkout.

The build disables V8 and XFA and does not download a prebuilt PDFium library.
The GN arguments and the exact resolved source, tool, compiler, and runner
versions are recorded under `metadata/`. `SHA256SUMS` covers every package file
except itself. A separate `.sha256` file next to this archive covers the archive.

PDFium is Apache-2.0-licensed. The collected upstream third-party notices are
preserved under `licenses/`; `licenses/pdfium/LICENSES.chromium.html` is the
upstream license index when present. Review those notices when redistributing
the library.

Only public API headers from the upstream `public/` directory are installed in
`include/`. The library is static. System frameworks, operating-system libraries,
and the platform C++ runtime required by the selected target are not bundled;
the build metadata records the exact toolchain and GN settings.
"""
    path.write_text(content, encoding="utf-8", newline="\n")


def make_checksum_manifest(root: Path) -> None:
    checksum_path = root / "SHA256SUMS"
    rows = []
    for path in sorted(item for item in root.rglob("*") if item.is_file() and item != checksum_path):
        rows.append(f"{sha256_file(path)}  {path.relative_to(root).as_posix()}")
    checksum_path.write_text("\n".join(rows) + "\n", encoding="utf-8", newline="\n")


def write_reproducible_zip(root: Path, destination: Path) -> None:
    destination.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(destination, "w", compression=zipfile.ZIP_STORED, allowZip64=True) as archive:
        for path in sorted(item for item in root.rglob("*") if item.is_file()):
            relative = path.relative_to(root).as_posix()
            entry = zipfile.ZipInfo(relative, date_time=ARCHIVE_TIME)
            entry.compress_type = zipfile.ZIP_STORED
            entry.create_system = 3
            entry.external_attr = (stat.S_IFREG | 0o644) << 16
            entry.flag_bits = 0
            archive.writestr(entry, path.read_bytes())


def ensure_inside(path: Path, parent: Path) -> Path:
    resolved = path.resolve()
    resolved_parent = parent.resolve()
    if resolved == resolved_parent or resolved_parent not in resolved.parents:
        raise RuntimeError(f"Refusing to write outside the repository-local PDFium build tree: {path}")
    return resolved


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pdfium-source", type=Path, required=True)
    parser.add_argument("--library", type=Path, required=True)
    parser.add_argument("--metadata", type=Path, required=True)
    parser.add_argument("--dependency-revisions", type=Path, required=True)
    parser.add_argument("--args-file", type=Path, required=True)
    parser.add_argument("--output-directory", type=Path, required=True)
    parser.add_argument("--platform", required=True, choices=("windows", "macos", "linux"))
    parser.add_argument("--arch", required=True, choices=("x64", "arm64"))
    options = parser.parse_args()

    source = options.pdfium_source.resolve(strict=True)
    library = options.library.resolve(strict=True)
    metadata = options.metadata.resolve(strict=True)
    revisions = options.dependency_revisions.resolve(strict=True)
    args_file = options.args_file.resolve(strict=True)
    repository_root = Path(__file__).resolve().parents[2]
    if options.output_directory.is_symlink():
        raise RuntimeError(f"Refusing to write SDK artifacts through a symlink: {options.output_directory}")
    repository_build = (repository_root / "build").resolve()
    if repository_root.resolve() not in repository_build.parents:
        raise RuntimeError(f"Refusing to write PDFium outputs outside the repository: {repository_build}")
    build_root = ensure_inside(repository_build / "pdfium-sdk", repository_root)
    output = ensure_inside(options.output_directory, build_root)

    if not library.is_file():
        raise RuntimeError(f"Expected PDFium static library was not produced: {library}")
    if library.suffix.lower() != (".lib" if options.platform == "windows" else ".a"):
        raise RuntimeError(f"Unexpected library format for {options.platform}: {library.name}")

    public_dir = source / "public"
    if not public_dir.is_dir():
        raise RuntimeError(f"The pinned PDFium source has no public API directory: {public_dir}")
    headers = sorted(
        path
        for path in public_dir.rglob("*")
        if path.is_file() and not path.is_symlink() and path.suffix.lower() in PUBLIC_HEADER_SUFFIXES
    )
    if not headers:
        raise RuntimeError("No public PDFium API headers were found in the pinned source checkout.")

    revision = json.loads(metadata.read_text(encoding="utf-8"))["pdfium_source"]["revision"]
    triplet = f"{options.platform}-{options.arch}"
    stage_parent = build_root / "packages" / revision[:12]
    stage_candidate = stage_parent / triplet
    if stage_candidate.is_symlink():
        raise RuntimeError(f"Refusing to replace an SDK staging symlink: {stage_candidate}")
    stage = ensure_inside(stage_candidate, build_root)
    archive_name = f"pdfium-r{revision[:12]}-{triplet}.zip"
    archive_path = output / archive_name
    checksum_path = output / f"{archive_name}.sha256"

    if archive_path.exists() or checksum_path.exists():
        raise RuntimeError(
            f"Refusing to overwrite a prior PDFium artifact at {output}. "
            "Remove that generated artifact explicitly before rebuilding."
        )

    stage_marker = stage_parent / f"{triplet}.staging.json"
    if stage.exists():
        if not stage.is_dir() or stage.is_symlink():
            raise RuntimeError(f"Refusing to replace a non-directory package staging path: {stage}")
        if not stage_marker.is_file():
            raise RuntimeError(f"Refusing to remove an unmarked SDK staging directory: {stage}")
        marker_data = json.loads(stage_marker.read_text(encoding="utf-8"))
        if marker_data != {"pdfium_revision": revision, "target": triplet}:
            raise RuntimeError(f"Refusing to remove staging files for a different target: {stage}")
        shutil.rmtree(stage)
    stage.mkdir(parents=True)
    stage_marker.write_text(
        json.dumps({"pdfium_revision": revision, "target": triplet}, sort_keys=True) + "\n",
        encoding="utf-8",
        newline="\n",
    )

    include_root = stage / "include"
    for header in headers:
        copy_regular_file(header, include_root / header.relative_to(public_dir))
    copy_regular_file(library, stage / "lib" / library.name)

    copied_notices = 0
    for notice in notice_files(source):
        relative = notice.relative_to(source)
        if relative.parent == Path("."):
            destination = stage / "licenses" / "pdfium" / relative
        else:
            destination = stage / "licenses" / "third_party" / relative
        copy_regular_file(notice, destination)
        copied_notices += 1
    if copied_notices == 0:
        raise RuntimeError("No upstream license or notice files were found in the PDFium checkout.")

    metadata_dir = stage / "metadata"
    metadata_dir.mkdir(parents=True, exist_ok=True)
    copy_regular_file(metadata, metadata_dir / "build-metadata.json")
    copy_regular_file(revisions, metadata_dir / "dependency-revisions.txt")
    copy_regular_file(args_file, metadata_dir / "args.gn")
    write_package_readme(
        stage / "README.md",
        revision=revision,
        platform_name=options.platform,
        architecture=options.arch,
        library_name=library.name,
    )
    make_checksum_manifest(stage)

    output.mkdir(parents=True, exist_ok=True)
    write_reproducible_zip(stage, archive_path)
    checksum_path.write_text(
        f"{sha256_file(archive_path)}  {archive_name}\n", encoding="utf-8", newline="\n"
    )
    print(f"Packaged {len(headers)} public headers and {copied_notices} upstream notice files.")
    print(f"SDK archive: {archive_path}")
    print(f"SHA-256: {checksum_path}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError, ValueError, KeyError, json.JSONDecodeError) as error:
        print(f"PDFium SDK packaging failed: {error}", file=sys.stderr)
        raise SystemExit(1) from error
