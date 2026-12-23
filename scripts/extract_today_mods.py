"""Extract ZIP and RAR files modified today into one mods folder."""

import argparse
import os
from datetime import date, datetime
from pathlib import Path
import shutil
import stat
import subprocess
from tempfile import TemporaryDirectory


def find_archives(root: Path, output: Path, today: date) -> list[Path]:
    archives = []
    for directory, subdirectories, filenames in os.walk(root):
        base = Path(directory)
        subdirectories[:] = [
            name for name in subdirectories
            if name.casefold() != ".git" and base / name != output
        ]
        for name in filenames:
            archive = base / name
            if archive.suffix.lower() not in {".zip", ".rar"}:
                continue
            info = archive.lstat()
            if stat.S_ISREG(info.st_mode) and datetime.fromtimestamp(info.st_mtime).date() == today:
                archives.append(archive)
    return sorted(archives, key=lambda path: (str(path).casefold(), str(path)))


def extract_archive(extractor: str, archive: Path, destination: Path) -> None:
    with TemporaryDirectory(prefix=".extract-", dir=destination.parent) as temporary:
        staging = Path(temporary)
        result = subprocess.run(
            [extractor, "-xf", str(archive), "-C", str(staging)],
            stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace",
        )
        if result.returncode:
            raise ValueError(result.stderr.strip() or f"Extractor exited with status {result.returncode}")

        has_files = False
        for entry in staging.rglob("*"):
            info = entry.lstat()
            reparse_point = getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT
            if reparse_point or not (stat.S_ISREG(info.st_mode) or stat.S_ISDIR(info.st_mode)):
                raise ValueError(f"Unsupported archive entry: {entry.relative_to(staging)}")
            has_files |= stat.S_ISREG(info.st_mode)
        if not has_files:
            raise ValueError("Archive contains no files")

        entries = list(staging.iterdir())
        source = entries[0] if len(entries) == 1 and entries[0].is_dir() else staging
        source.rename(destination)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "folder", nargs="?", type=Path, default=Path(__file__).resolve().parents[1],
        help="folder to scan recursively (defaults to the repository root)",
    )
    root = parser.parse_args().folder.resolve()
    if not root.is_dir():
        parser.error(f"Folder does not exist: {root}")

    today = date.today()
    output = root / "mods"
    archives = find_archives(root, output, today)
    if not archives:
        print(f"No ZIP or RAR files modified on {today} in {root}")
        return 0

    extractor = shutil.which("bsdtar")
    if extractor is None and os.name == "nt":
        windows_tar = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "tar.exe"
        if windows_tar.is_file():
            extractor = str(windows_tar)
    if extractor is None:
        parser.exit(1, "BSD tar is required to extract ZIP and RAR files.\n")

    output.mkdir(exist_ok=True)
    reserved_names = {archive.stem.casefold() for archive in archives}
    used_names = set()
    failures = 0
    for archive in archives:
        name = archive.stem
        if name.casefold() in used_names:
            number = 2
            name = f"{archive.stem} ({number})"
            while name.casefold() in reserved_names or name.casefold() in used_names:
                number += 1
                name = f"{archive.stem} ({number})"
        used_names.add(name.casefold())
        destination = output / name
        if destination.exists() or destination.is_symlink():
            print(f"Skipped {archive.relative_to(root)} because {destination.relative_to(root)} already exists")
            continue
        try:
            extract_archive(extractor, archive, destination)
        except (OSError, ValueError) as error:
            failures += 1
            print(f"Could not extract {archive.relative_to(root)}: {error}")
        else:
            print(f"Extracted {archive.relative_to(root)} -> {destination.relative_to(root)}")
    return int(failures > 0)


if __name__ == "__main__":
    raise SystemExit(main())
