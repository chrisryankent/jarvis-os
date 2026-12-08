#!/usr/bin/env python3
"""Stages the runtime layers that ship inside Kryzen OS.

Kryzen OS runs Debian programs (the Linux layer), Windows programs through
Wine (the Windows layer) and the real Tor Browser. Downloading those on the
target PC takes hours on a slow connection, so they are built into the
installation media instead: this script collects them on the build machine
into one archive, which the ISO carries as the Multiboot2 module
"kryzen-layers" and the kernel unpacks on first boot (kernel/layers.c).

    make layers          # collect everything (about 500 MB)
    make layers LAYERS_FLAGS=--no-tor
    make iso             # the archive is included when it exists

The archive is a ustar file:

    debs/<name>.deb      Debian packages, installed offline by the OS's own
                         dpkg in the order listed in install-order
    install-order        one package file name per line, dependencies first
    tor-browser.tar.xz   the Tor Browser release from torproject.org
    tor-browser.version  its file name
    manifest             what is inside, for the About window

Packages are fetched from Debian's archive through a private apt state
directory, so the build machine's own distribution (this is usually Kali)
does not change what is collected and nothing on it is touched.
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUITE = "bookworm"
MIRROR = "http://deb.debian.org/debian"

# What the layers are made of. Each group is a reason, not a wish list: the
# dependencies of these packages come along on their own, which is most of a
# standard Debian command line.
#
# Not everything Debian ships can work here. Kryzen OS has no systemd, so
# systemctl and journalctl have nothing to talk to; mount, fdisk and fsck act
# on devices the Linux layer does not hand out. Those tools are still
# installed (scripts look for them) but they report that there is no service
# manager rather than doing anything.

# The core command line: coreutils, util-linux, procps, findutils and the
# text tools, as listed by Debian's own "standard" task.
BASE_PACKAGES = [
    "libc6", "dash", "bash", "coreutils", "util-linux", "procps", "psmisc",
    "findutils", "grep", "sed", "gawk", "mawk", "diffutils", "patch",
    "less", "nano", "vim-tiny", "file", "bsdutils", "bsdextrautils",
    "debianutils", "hostname", "ncurses-bin", "ncurses-term", "readline-common",
    "login", "passwd", "adduser", "sudo", "cron", "logrotate",
    "dpkg", "apt", "apt-utils", "perl-base", "perl",
    "ca-certificates", "openssl", "gpgv", "gnupg",
    "time", "bc", "lsof", "strace", "tree", "pv", "rsync",
]

# Archives, compression and checksums.
ARCHIVE_PACKAGES = [
    "tar", "gzip", "bzip2", "xz-utils", "zip", "unzip", "p7zip-full",
    "zstd", "cpio", "lzop", "unrar-free",
]

# Networking and remote access.
NET_PACKAGES = [
    "iproute2", "iputils-ping", "iputils-tracepath", "traceroute", "net-tools",
    "dnsutils", "curl", "wget", "openssh-client", "telnet", "netcat-openbsd",
    "socat", "nmap", "whois", "ftp", "rsyslog",
]

# Hardware and disk tools.
HARDWARE_PACKAGES = [
    "pciutils", "usbutils", "hdparm", "smartmontools", "parted", "fdisk",
    "dosfstools", "e2fsprogs", "ntfs-3g", "exfatprogs", "lshw",
]

# Programming languages and compilers.
DEV_PACKAGES = [
    "build-essential", "gcc", "g++", "make", "cmake", "pkg-config",
    "gdb", "binutils", "autoconf", "automake", "libtool",
    "python3", "python3-pip", "python3-venv", "python3-dev",
    "git", "git-man", "subversion",
    "php-cli", "php-mbstring", "php-xml", "php-curl",
    "default-jdk-headless", "nodejs", "npm",
    "ruby", "lua5.4", "tcl", "golang-go",
    "sqlite3", "jq", "xmlstarlet",
]

# The X server Linux and Windows program windows are drawn on.
DISPLAY_PACKAGES = [
    "tigervnc-standalone-server", "xauth", "x11-utils", "x11-xserver-utils",
    "fonts-dejavu-core", "fonts-liberation", "xterm",
]

# The desktop programs a standard Debian install comes with. They open in
# Linux display (the X server), next to Kryzen OS's own windows. This group
# is most of the size of a full build: LibreOffice and GIMP alone are about
# a gigabyte unpacked.
DESKTOP_APPS = [
    # web and mail
    "firefox-esr", "thunderbird", "transmission-gtk",
    # office and documents
    "libreoffice-writer", "libreoffice-calc", "libreoffice-impress",
    "libreoffice-draw", "libreoffice-math", "libreoffice-base",
    "libreoffice-gtk3", "evince",
    # media and graphics
    "vlc", "rhythmbox", "shotwell", "eog", "cheese", "gimp", "inkscape",
    # accessories
    "file-roller", "gedit", "gnome-calculator", "gnome-system-monitor",
    "gnome-disk-utility", "baobab", "gnome-text-editor", "synaptic",
]

# The Windows layer: 64-bit Wine. Debian's "wine" metapackage wants 32-bit
# packages this system has no place for, so wine64 is taken on its own.
WINE_PACKAGES = ["wine64", "fonts-wine", "libwine", "winbind"]

GROUPS = {
    "base": BASE_PACKAGES,
    "archive": ARCHIVE_PACKAGES,
    "net": NET_PACKAGES,
    "hardware": HARDWARE_PACKAGES,
    "dev": DEV_PACKAGES,
    "display": DISPLAY_PACKAGES,
    "apps": DESKTOP_APPS,
    "wine": WINE_PACKAGES,
}

TOR_FPR = "EF6E286DDA85EA2A4BA7DE684E2C6E8793298290"
TOR_INDEX = "https://aus1.torproject.org/torbrowser/update_3/release/downloads.json"


def run(cmd, **kw):
    kw.setdefault("check", True)
    return subprocess.run(cmd, **kw)


def apt_root(work):
    """A private apt state directory that believes nothing is installed."""
    root = os.path.join(work, "aptroot")
    for d in ("etc/apt/apt.conf.d", "etc/apt/preferences.d", "etc/apt/sources.list.d",
              "etc/apt/trusted.gpg.d", "var/lib/apt/lists/partial", "var/lib/dpkg",
              "var/cache/apt/archives/partial"):
        os.makedirs(os.path.join(root, d), exist_ok=True)
    open(os.path.join(root, "var/lib/dpkg/status"), "w").close()
    # Debian's own signing keys when the build machine has them (this is
    # usually Kali, which ships them); without them the archive is taken
    # unsigned and only the checksums in the index are relied on
    keyring = "/usr/share/keyrings/debian-archive-keyring.gpg"
    trust = ("[signed-by=%s] " % keyring) if os.path.exists(keyring) else "[trusted=yes] "
    with open(os.path.join(root, "etc/apt/sources.list"), "w") as f:
        f.write("deb %s%s %s main contrib non-free non-free-firmware\n" % (trust, MIRROR, SUITE))
    return root


def apt_opts(root):
    return [
        "-o", "Dir=" + root,
        "-o", "Dir::State=" + os.path.join(root, "var/lib/apt"),
        "-o", "Dir::State::status=" + os.path.join(root, "var/lib/dpkg/status"),
        "-o", "Dir::Cache=" + os.path.join(root, "var/cache/apt"),
        "-o", "Dir::Etc=" + os.path.join(root, "etc/apt"),
        "-o", "Dir::Etc::sourceparts=" + os.path.join(root, "etc/apt/sources.list.d"),
        "-o", "Dir::Etc::preferencesparts=" + os.path.join(root, "etc/apt/preferences.d"),
        "-o", "APT::Architecture=amd64",
        "-o", "APT::Architectures=amd64",
        "-o", "APT::Install-Recommends=false",
        "-o", "APT::Get::AllowUnauthenticated=true",
        "-o", "Acquire::AllowInsecureRepositories=true",
        "-o", "Acquire::Languages=none",
    ]


def collect_debs(packages, work, out_dir):
    """Downloads `packages` and everything they need into out_dir."""
    root = apt_root(work)
    print("Reading Debian's package lists (%s %s)" % (MIRROR, SUITE))
    run(["apt-get"] + apt_opts(root) + ["update"], stdout=subprocess.DEVNULL)
    lists = os.path.join(root, "var/lib/apt/lists")
    if not [f for f in os.listdir(lists) if f.endswith("_Packages")]:
        sys.exit("apt fetched no package list from %s: check the build machine's network" % MIRROR)
    print("Working out what %d packages need" % len(packages))
    res = run(["apt-get"] + apt_opts(root) + ["install", "--print-uris", "-y"] + packages,
              stdout=subprocess.PIPE, text=True)
    uris = []
    for line in res.stdout.splitlines():
        m = re.match(r"'([^']+)'\s+(\S+)\s+(\d+)\s+(\S*)", line)
        if m:
            uris.append((m.group(1), m.group(2), int(m.group(3)), m.group(4)))
    if not uris:
        sys.exit("apt listed nothing to download: check the build machine's network")
    total = sum(u[2] for u in uris)
    print("%d packages, %.0f MB" % (len(uris), total / 1e6))
    os.makedirs(out_dir, exist_ok=True)
    order = []
    for i, (url, name, size, digest) in enumerate(uris, 1):
        dest = os.path.join(out_dir, name)
        order.append(name)
        if os.path.exists(dest) and os.path.getsize(dest) == size:
            continue
        print("  [%d/%d] %s (%.1f MB)" % (i, len(uris), name, size / 1e6))
        fetch(url, dest)
        if digest.startswith("SHA256:"):
            got = sha256(dest)
            if got != digest.split(":", 1)[1]:
                os.remove(dest)
                sys.exit("%s: the download does not match the checksum Debian published" % name)
    return order


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def fetch(url, dest, tries=5):
    last = None
    for attempt in range(tries):
        try:
            with urllib.request.urlopen(url, timeout=60) as r, open(dest + ".part", "wb") as f:
                shutil.copyfileobj(r, f, 1 << 20)
            os.replace(dest + ".part", dest)
            return
        except Exception as e:                                  # noqa: BLE001 - any network error retries
            last = e
            print("    retrying (%s)" % e)
    sys.exit("could not download %s: %s" % (url, last))


def collect_tor(work):
    """The Tor Browser release, with the Tor Project's signature checked."""
    print("Finding the newest Tor Browser at torproject.org")
    with urllib.request.urlopen(TOR_INDEX, timeout=60) as r:
        index = r.read().decode("utf-8", "replace")
    m = re.search(r'https://[^"]*/tor-browser-linux-x86_64-[0-9.]+\.tar\.xz', index)
    if not m:
        sys.exit("torproject.org lists no Linux download")
    url = m.group(0)
    name = url.rsplit("/", 1)[-1]
    dest = os.path.join(work, name)
    if not os.path.exists(dest):
        print("Downloading %s (about 150 MB)" % name)
        fetch(url, dest)
    sig = dest + ".asc"
    if not os.path.exists(sig):
        fetch(url + ".asc", sig)
    if shutil.which("gpgv") and shutil.which("gpg"):
        key = os.path.join(work, "tor-key.gpg")
        if not os.path.exists(key):
            fetch("https://keys.openpgp.org/vks/v1/by-fingerprint/" + TOR_FPR, key + ".asc")
            with open(key, "wb") as f:
                run(["gpg", "--dearmor", "-o", "-", key + ".asc"], stdout=f)
        res = subprocess.run(["gpgv", "--keyring", key, sig, dest],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if res.returncode != 0:
            sys.exit("Tor Browser's signature does not check out:\n" + res.stdout)
        print("Signature good (Tor Browser Developers, %s)" % TOR_FPR)
    else:
        print("WARNING: gpgv/gpg are not installed here, so the signature was not checked")
    return dest, name


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("-o", "--out", default=os.path.join(HERE, "build", "kryzen-layers.tar"))
    ap.add_argument("--work", default=os.path.join(HERE, "build", "layers"))
    ap.add_argument("--no-wine", action="store_true", help="leave the Windows layer out")
    ap.add_argument("--no-tor", action="store_true", help="leave Tor Browser out")
    ap.add_argument("--no-display", action="store_true", help="leave the X server out")
    ap.add_argument("--no-dev", action="store_true", help="leave the compilers and languages out")
    ap.add_argument("--no-hardware", action="store_true", help="leave the disk and hardware tools out")
    ap.add_argument("--no-apps", action="store_true",
                    help="leave the Debian desktop programs out (LibreOffice, Firefox, GIMP ...)")
    ap.add_argument("--only", help="only these groups, comma separated "
                                   "(base, archive, net, hardware, dev, display, apps, wine)")
    a = ap.parse_args()

    os.makedirs(a.work, exist_ok=True)
    debs_dir = os.path.join(a.work, "debs")

    groups = ["base", "archive", "net", "hardware", "dev", "display", "apps", "wine"]
    if a.only:
        groups = [g.strip() for g in a.only.split(",") if g.strip()]
    for name, flag in (("wine", a.no_wine), ("display", a.no_display), ("dev", a.no_dev),
                       ("hardware", a.no_hardware), ("apps", a.no_apps)):
        if flag and name in groups:
            groups.remove(name)
    for g in groups:
        if g not in GROUPS:
            sys.exit("unknown group %r (have: %s)" % (g, ", ".join(GROUPS)))
    packages = []
    for g in groups:
        for pkg in GROUPS[g]:
            if pkg not in packages:
                packages.append(pkg)
    print("Groups: %s" % ", ".join(groups))
    order = collect_debs(packages, a.work, debs_dir)

    tor_path = tor_name = None
    if not a.no_tor:
        tor_path, tor_name = collect_tor(a.work)

    manifest = ["Kryzen OS built-in layers",
                "debian-suite %s" % SUITE,
                "groups %s" % ",".join(groups),
                "packages %d" % len(order)]
    if tor_name:
        manifest.append("tor-browser %s" % tor_name)

    print("Writing %s" % a.out)
    os.makedirs(os.path.dirname(a.out), exist_ok=True)
    tmp = a.out + ".part"
    with tarfile.open(tmp, "w", format=tarfile.USTAR_FORMAT) as tf:
        def add_text(name, text):
            data = text.encode()
            info = tarfile.TarInfo(name)
            info.size = len(data)
            info.mode = 0o644
            import io
            tf.addfile(info, io.BytesIO(data))

        for name in order:
            tf.add(os.path.join(debs_dir, name), arcname="debs/" + name)
        add_text("install-order", "\n".join(order) + "\n")
        if tor_path:
            tf.add(tor_path, arcname="tor-browser.tar.xz")
            add_text("tor-browser.version", tor_name + "\n")
        add_text("manifest", "\n".join(manifest) + "\n")
    os.replace(tmp, a.out)
    size = os.path.getsize(a.out)
    print("Built %s (%.0f MB). `make iso` now includes it." % (a.out, size / 1e6))


if __name__ == "__main__":
    main()
