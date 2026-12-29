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

# Binary-safe find/replace of "-Xassembler' '--noexecstack" ->
# "-Wa,-noexecstack' '-fno-lto" in every *.a under $dir, via perl (part of
# build-base-adjacent toolchains and present wherever fetch-deps.sh runs; no
# python3 needed). Reads whole file, s///g, writes back only when changed.
found=0
for f in "$dir"/*.a; do
	[ -f "$f" ] || continue
	hits=$(perl -e '
		my $path = $ARGV[0];
		open(my $fh, "<:raw", $path) or die "open $path: $!";
		local $/; my $data = <$fh>; close($fh);
		my $hits = ($data =~ s/-Xassembler\x27 --noexecstack/-Wa,-noexecstack\x27 -fno-lto/g);
		$hits ||= 0;
		if ($hits) {
			open(my $out, ">:raw", $path) or die "write $path: $!";
			print $out $data; close($out);
		}
		print $hits;
	' "$f")
	if [ "$hits" -gt 0 ]; then
		echo "$f: scrubbed $hits occurrence(s)"
		found=1
	fi
done
exit 0