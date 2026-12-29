#!/bin/sh
# Strip the recorded '-Xassembler' '--noexecstack' from fat-LTO objects in
# .deps/lib/*.a. gcc's lto-wrapper reads these quoted options back from the
# archive members' embedded command line and warns "Extra option to
# '-Xassembler': --noexecstack, dropping all '-Xassembler' and '-Wa' options"
# at link time (Alpine static libs are built with -ffat-lto-objects). The
# replacement is '-Wa,-noexecstack' '-fno-lto' (same 27 bytes), so nothing shifts.
# Idempotent. Called from `make deps`.
set -e
dir="${1:-.deps/lib}"
[ -d "$dir" ] || exit 0
python3 - "$dir" <<'EOF'
import glob, sys

pattern = b"-Xassembler' '--noexecstack"
for path in glob.glob(sys.argv[1] + "/*.a"):
    data = open(path, "rb").read()
    out = bytearray(data)
    i = 0
    hits = 0
    while True:
        i = data.find(pattern, i)
        if i < 0:
            break
        out[i:i + len(pattern)] = b"-Wa,-noexecstack' '-fno-lto"
        i += len(pattern)
        hits += 1
    if hits:
        open(path, "wb").write(bytes(out))
        print(f"{path}: scrubbed {hits} occurrence(s)")
EOF