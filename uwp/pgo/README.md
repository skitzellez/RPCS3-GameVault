# Trained builds (PGO)

- `llvm.profdata.xz`: a recording of LLVM at work on an Xbox Series S (PPU code of one game, SPU code of another), used by
  `uwp/toolchain/build-llvm.sh`. Games compile their code faster at the first start. It belongs to the LLVM version of
  `3rdparty/llvm/llvm` and the clang of the Zig version in use; functions that changed are simply built without it.
- How it was made (12-31): LLVM built with `-fprofile-generate -g0 -mllvm -static-func-strip-dirname-prefix=<n>` (n = number
  of folders before `llvm/`), linked with the profile runtime (see `gen` in `train.sh`, `pgo_dump.c`), a first start of
  the game with an empty cache, a file `pgo_dump` in LocalState = the app writes `rpcs3.profraw`, then
  `llvm-profdata merge --sparse` of the same LLVM version as the compiler (Zig 0.17.1 = 22.1.8), then `xz -9e`.
- `llvm-profdata show` must say "Instrumentation level: IR". "Front-end" = the runtime was linked with `InstrProfilingVersionVar`
  and the profile matches nothing (byte 15 of the .profraw must be 1).
- `train.sh gen|use`: the same for the emulator core. The profile of 12-30 had that fault, so its "no gain" says nothing.
