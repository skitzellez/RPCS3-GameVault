#!/bin/bash
# train.sh gen|use [profile]: remakes only the emulator core (rpcs3_emu) of an existing build-uwp, with counters (gen) or with a
# profile (use), and links it to pgo/<mode>/rpcs3_uwp.exe. Needs pgo/llvm (compiler-rt/lib/profile of the compiler's version).
set -e
B=~/rpcs3build; P=$B/pgo; M=$1; O=$P/$M; export PATH=$HOME/mamba/envs/rb/bin:$PATH; Z="python3 -m ziglang"
# everything in memory: objects + library + symbols are ~1 GB and the disk of the build server is nearly full
R0=/dev/shm/pgo-$M; rm -rf $O $R0; mkdir -p $O $R0; O=$R0; cd $B/build-uwp
ninja -t commands rpcs3_uwp | sed -E 's#-fprofile-use=[^ ]+ -mllvm -static-func[^ ]+ ##' > $P/cmds.txt # without the profile in use now
# file names in the profile start at the repository folder, so it also fits builds made elsewhere
S="-mllvm -static-func-strip-dirname-prefix=$(realpath $B/src/. | sed 's#$#/#' | tr -cd / | wc -c)"
if [ $M = gen ]; then F="-fprofile-generate -g0 $S"; else F="$S -fprofile-use=$(realpath ${2:-$B/src/uwp/pgo/rpcs3.profdata}) -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-backend-plugin"; fi
grep "CMakeFiles/rpcs3_emu.dir/.*-c " $P/cmds.txt | sed -E "s#-o (rpcs3/[^ ]+\.obj)#$F -o $O/\1#; s#-MF ([^ ]+)#-MF /dev/null#" > $O/compile.txt
grep -oE "$O/rpcs3/[^ ]+\.obj" $O/compile.txt | sort -u > $O/objs.rsp
xargs -n1 dirname < $O/objs.rsp | sort -u | xargs mkdir -p
xargs -d '\n' -P 6 -n 1 sh -c 'eval "$0" || { echo "FAILED: $0" | cut -c1-200; exit 255; }' < $O/compile.txt 2>&1 | grep -E "error|FAILED" | head
R=""; rm -f $O/core.a; $B/src/uwp/toolchain/zig-ar qc $O/core.a @$O/objs.rsp; rm -rf $O/rpcs3
if [ $M = gen ]; then
	# without InstrProfilingVersionVar: its version hides the one of the objects ("IR"), and then no function matches the profile
	for f in InstrProfiling InstrProfilingBuffer InstrProfilingInternal InstrProfilingMerge InstrProfilingPlatformWindows InstrProfilingValue InstrProfilingWriter; do
		$Z cc -target x86_64-windows-gnu -mcpu=x86_64_v3 -O2 -I$P/llvm/compiler-rt/include -c $P/llvm/compiler-rt/lib/profile/$f.c -o $O/$f.o; R="$R $O/$f.o"; done
	$Z cc -target x86_64-windows-gnu -mcpu=x86_64_v3 -O2 -I$P/llvm/compiler-rt/include -I$P/llvm/compiler-rt/lib/profile -c $B/src/uwp/pgo/pgo_dump.c -o $O/pgo_dump.o; R="$R $O/pgo_dump.o"
fi
tail -1 $P/cmds.txt | sed -E "s#rpcs3/Emu/librpcs3_emu\.a#$O/core.a#; s#-o bin/rpcs3_uwp\.exe#$R -o $O/rpcs3_uwp.exe#; s#bin/rpcs3_uwp\.pdb#$O/rpcs3_uwp.pdb#g" > $O/link.sh
sh $O/link.sh 2>&1 | grep -vE "^warning" | head -30
[ $M = gen ] && rm -f $O/rpcs3_uwp.pdb
[ -f $O/rpcs3_uwp.exe ] && { cp $O/rpcs3_uwp.exe $P/$M/; rm -rf $R0; }; ls -la $P/$M
