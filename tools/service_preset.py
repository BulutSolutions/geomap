"""Make an optional private service partition image outside the source tree."""
from getpass import getpass
from pathlib import Path
import os
import re
import sys

def encode(address):
    host = r"[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?"
    url = address if address.endswith("/") else address + "/"
    if len(url) >= 192 or not re.fullmatch(rf"https://{host}(?:\.{host})+/", url):
        raise ValueError("Use an HTTPS origin without credentials, path, port or query.")
    return (b"GM01" + url.encode("ascii") + b"\0").ljust(4096, b"\xff")

def main():
    if len(sys.argv) != 2:
        raise SystemExit("Pass a new output path outside the project.")
    dst = Path(sys.argv[1]).expanduser().resolve()
    if Path(__file__).resolve().parents[1] in dst.parents:
        raise SystemExit("Keep service presets outside the project.")
    data = encode(getpass("HTTPS service origin (hidden) ").strip())
    fd = os.open(dst, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as out:
        out.write(data)

if __name__ == "__main__":
    main()
