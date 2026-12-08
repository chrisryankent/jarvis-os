#!/usr/bin/env python3
"""Refuse to build an ISO unless its runtime archive contains Tor Browser."""
import sys
import tarfile


def main(path: str) -> int:
    try:
        with tarfile.open(path, "r:") as archive:
            members = {item.name: item for item in archive.getmembers() if item.isfile()}
            manifest_file = archive.extractfile("manifest")
            manifest = manifest_file.read().decode("utf-8", "replace") if manifest_file else ""
    except (KeyError, OSError, tarfile.TarError) as exc:
        print(f"invalid Kryzen runtime archive: {exc}", file=sys.stderr)
        return 1

    required = ("install-order", "manifest", "tor-browser.tar.xz", "tor-browser.version")
    missing = [name for name in required if name not in members]
    if missing or members.get("tor-browser.tar.xz", None) and members["tor-browser.tar.xz"].size < 32 * 1024 * 1024:
        reason = "missing " + ", ".join(missing) if missing else "Tor Browser archive is unexpectedly small"
        print(f"runtime archive cannot be used for an ISO: {reason}; run `make layers` again", file=sys.stderr)
        return 1
    if not any(name.startswith("debs/") and name.endswith(".deb") for name in members):
        print("runtime archive has no Debian packages; run `make layers` again", file=sys.stderr)
        return 1
    mandatory = ("python3", "git", "build-essential", "default-jdk-headless")
    if "mandatory-packages " + ",".join(mandatory) not in manifest or any(
        not any(name.startswith("debs/" + pkg + "_") and name.endswith(".deb") for name in members)
        for pkg in mandatory
    ):
        print("runtime archive does not contain Python 3, Git, the compiler toolchain and JDK; run `make layers` again", file=sys.stderr)
        return 1
    if "tor-browser-signature verified EF6E286DDA85EA2A4BA7DE684E2C6E8793298290" not in manifest:
        print("runtime manifest does not record a verified Tor Browser signature; run `make layers` again", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1] if len(sys.argv) == 2 else "build/kryzen-layers.tar"))
