"""Read and bump the app version, and validate release changelogs."""

import argparse
import tarfile
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
VERSION_FILE = ROOT / "VERSION"


def version_parts(version, label):
    parts = version.split(".")
    if len(parts) != 3 or any(
        not part.isascii() or not part.isdecimal() or (len(part) > 1 and part.startswith("0"))
        for part in parts
    ):
        raise ValueError(f"{label} must use x.y.z without a v prefix or leading zeros (got {version!r}).")
    return [int(part) for part in parts]


def has_changelog_entry(changelog, version):
    text, comment, remainder = changelog.partition("<!--")
    visible = [text]
    while comment:
        _, _, remainder = remainder.partition("-->")
        text, comment, remainder = remainder.partition("<!--")
        visible.append(text)

    in_version = False
    for line in "".join(visible).splitlines():
        words = line.split(maxsplit=2)
        if words and words[0] in ("#", "##"):
            in_version = (
                words[0] == "##" and len(words) > 1
                and words[1].split("(", 1)[0] in (version, f"v{version}")
            )
        elif in_version and not line.lstrip().startswith("#") and any(ch.isalnum() for ch in line):
            return True
    return False


def check_changelog(version, archive):
    if archive is None:
        changelog = (ROOT / "CHANGELOG.md").read_text(encoding="utf-8")
    else:
        with tarfile.open(archive, "r:gz") as package:
            try:
                entry = package.getmember("frame-mic-tuner/CHANGELOG.md")
            except KeyError:
                raise ValueError(f"Write the changelog first. {archive} is missing CHANGELOG.md.") from None
            if not entry.isfile():
                raise ValueError("Packaged CHANGELOG.md must be a regular file.")
            with package.extractfile(entry) as source:
                changelog = source.read().decode("utf-8")

    if not has_changelog_entry(changelog, version):
        where = f" in {archive}" if archive else ""
        raise ValueError(f"Write the changelog first. CHANGELOG.md{where} needs an entry for {version}.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("show")
    bump = commands.add_parser("bump")
    parts = ("major", "minor", "patch")
    bump.add_argument("part", choices=parts)
    check = commands.add_parser("check")
    check.add_argument("version")
    check.add_argument("--archive", type=Path)
    args = parser.parse_args()

    try:
        version = VERSION_FILE.read_text(encoding="utf-8").strip()
        numbers = version_parts(version, "VERSION")

        if args.command == "show":
            print(version)
        elif args.command == "bump":
            index = parts.index(args.part)
            numbers[index] += 1
            numbers[index + 1:] = [0] * (2 - index)
            new_version = ".".join(map(str, numbers))
            VERSION_FILE.write_text(f"{new_version}\n", encoding="utf-8")
            print(f"{version} -> {new_version}")
        else:
            version_parts(args.version, "Release version")
            if args.version != version:
                raise ValueError(f"Release version {args.version} does not match VERSION ({version}).")
            check_changelog(version, args.archive)
            print(version)
    except (OSError, ValueError, tarfile.TarError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
