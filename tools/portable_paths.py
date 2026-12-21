"""Keep machine-specific paths out of assertions and diagnostic strings."""
import os
Import("env")
for root in sorted({os.path.expanduser("~"), env.subst("$PROJECT_DIR"),
             env.subst("$PROJECT_LIBDEPS_DIR"), env.subst("$PROJECT_PACKAGES_DIR"), env.subst("$BUILD_DIR")}, key=lambda item: (len(item), item)):
    if root and root != "/" and not root.startswith("$"):
        env.Append(CCFLAGS=["-ffile-prefix-map=" + root + "=."])

# The precompiled newlib archive can include its builder's absolute source
# path in assertion messages. Keep the filenames and offsets intact.
# Only edit our linked ELF before esptool generates the image and checksum.
def normalize_newlib(source, target, env):
    from pathlib import Path
    import re
    elf = Path(str(target[0]))
    original = elf.read_bytes()
    path = rb"/(?:Users|home)/[ -~]{1,384}?/libc/(?:stdlib/(?:mprec|dtoa|gdtoa-gethex)|time/gmtime)\.c(?=\x00)"
    def portable(match):
        raw = match.group()
        if b"newlib" not in raw:
            return raw
        return (b"newlib/libc/" + raw.rsplit(b"/libc/", 1)[1]).ljust(len(raw), b"\x00")
    result = re.sub(path, portable, original)
    # Some dependencies retain a diagnostic source name from the Linux
    # build host even after prefix mapping. Limit cleanup to build roots
    # and NUL-terminated C/C++ source paths, preserving all ELF offsets.
    if os.getenv("GITHUB_ACTIONS") == "true":
        for base in (os.getenv("GITHUB_WORKSPACE"), os.getenv("PLATFORMIO_CORE_DIR"),
                     os.path.expanduser("~/.platformio")):
            if not base or not os.path.isabs(base) or base == "/":
                continue
            prefix = os.fsencode(base.rstrip("/") + "/")
            pattern = re.escape(prefix) + rb"[ -~]{1,512}?\.(?:c|cc|cpp|h|hpp|S)(?=\x00)"
            def relative(match):
                raw = match.group()
                return (b"./" + raw[len(prefix):]).ljust(len(raw), b"\x00")
            result = re.sub(pattern, relative, result)
    if result != original:
        assert len(result) == len(original)
        elf.write_bytes(result)

env.AddPostAction("$BUILD_DIR/${PROGNAME}.elf", normalize_newlib)
