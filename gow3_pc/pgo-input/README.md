Profile recordings from the instrumented build (CI variant `pgo-generate`): the
`pgo\tlou-*.profraw` files it writes beside `gow3-probe.exe`. CI merges every `*.profraw` and
`*.profdata` here into `gow3_pc/pgo/tlou.profdata` and builds the generic variants with it
(GOW3_PGO=use). A `.profraw` must come from a build made with the same LLVM version as the build
that uses it; if MSYS2's clang moves on, record again with a fresh `pgo-generate` build.
