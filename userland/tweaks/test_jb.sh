#!/bin/bash
# poplar-jb's unpacking, tried on the Mac that builds it: a made-up pack comes out as it went in, and damaged
# ones are refused.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
T="$(mktemp -d)"
trap 'rm -rf "${T}"' EXIT
python3 "${HERE}/../../tools/mk-jb.py" --selftest "${T}"
clang -O1 -g -fsanitize=address,undefined -fno-sanitize=alignment -Wall -Wextra -Werror -o "${T}/poplar-jb" "${HERE}/poplar_jb.c" -lcompression
"${T}/poplar-jb" unpack "${T}/good.pack" "${T}/good"
python3 - "${T}" <<'EOF'
import hashlib, os, sys
root = sys.argv[1]
want = [line.split(' ', 3) for line in open(root + '/expect.txt', encoding='utf8').read().splitlines()]
for mode, digest, link, path in want:
    at = os.path.join(root, 'good', path)
    if mode == '-':
        assert os.readlink(at) == link, path
        continue
    assert oct(os.lstat(at).st_mode & 0o7777) == mode, (path, oct(os.lstat(at).st_mode), mode)
    if os.path.isfile(at):
        assert hashlib.sha256(open(at, 'rb').read()).hexdigest() == digest, path
found = sum(len(d) + len(f) for _, d, f in os.walk(root + '/good'))
assert found == len(want), (found, len(want))
print('unpacked right:', found, 'entries')
EOF
for bad in short sum path; do
	if "${T}/poplar-jb" unpack "${T}/${bad}.pack" "${T}/${bad}"; then
		echo "${bad}.pack was taken" >&2
		exit 1
	fi
done
test ! -e "${T}/out"
echo "damaged packs are refused"
