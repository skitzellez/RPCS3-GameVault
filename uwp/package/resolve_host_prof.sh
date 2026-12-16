#!/bin/bash
# Resolves LocalState/host_prof_out.txt (host profiler, uwp_chain.cpp) with the symbols of the build that wrote it.
# usage: uwp/package/resolve_host_prof.sh <host_prof_out.txt> <version e.g. 0.1.35.1748>
# The server keeps ~/rpcs3build/symbols-<version> (local_build.sh). Prints, per thread class, the time by function.
set -e
F=$1; V=$2
SSH="ssh -i $HOME/.ssh/homeserver_ed25519 -o IdentitiesOnly=yes gamerdad@192.168.1.95"
cat "$F" | $SSH "export PATH=\$HOME/mamba/envs/rb/bin:\$PATH; cd ~/rpcs3build/symbols-$V && python3 -c '
import sys, subprocess, collections
blocks = []
for line in sys.stdin:
    p = line.split()
    if line.startswith(\"==\"): blocks.append([line.strip(), []])
    elif p and p[0] == \"rva\" and blocks: blocks[-1][1].append((int(p[1], 16), int(p[2])))
addrs = sorted({r for _, rows in blocks for r, _ in rows})
out = subprocess.run([\"llvm-symbolizer\", \"--obj=rpcs3_uwp.exe\", \"--functions=short\", \"--no-inlines\"], input=\"\".join(\"0x%x\\n\" % (0x140000000 + a) for a in addrs), capture_output=True, text=True).stdout.split(\"\\n\\n\")
names = {a: (o.strip().split(\"\\n\")[0] if o.strip() else \"?\") for a, o in zip(addrs, out)}
for head, rows in blocks:
    total = sum(n for _, n in rows)
    by = collections.Counter()
    for a, n in rows: by[names[a]] += n
    print(head, \"| RPCS3 code samples in this list:\", total)
    for name, n in by.most_common(40): print(\"  %6d  %s\" % (n, name[:150]))
'"
