# SQLite for Hirsel

`hirsel.ai/sqlite` provides SQLite bindings for Hirsel. It uses a
`Foreign[Sqlite]` capability for calls into the bundled archive and
requires a granted `Dir` for persistent databases.

```sh
hirsel add github:hirsel-lang/sqlite
```

[example.hirsel](example.hirsel) shows an in-memory query with a bound
parameter. See the [package specification](SPEC.md) and
[verification notes](VERIFICATION.md).

The checked-in archives target Linux x86_64, Linux aarch64 and macOS arm64.
[build.sh](build.sh) regenerates them using SQLite 3.54.1, the pinned LLVM
toolchain, pinned Linux sysroots and the Zig Darwin headers. The manifest
pins each archive by SHA-256.

To rebuild only the Linux x86_64 archive, set `HIRSEL_X86_64_SYSROOT` to the
`//tools/buck2/native-toolchain:glibc-x86_64-sysroot` build output from a
prepared Hirsel checkout, set `LLVM_SYS_231_PREFIX` to the pinned LLVM tree,
and run `sh build.sh --x86-64`. This uses Debian's glibc 2.28 headers.

```sh
hirsel test . --locked --backend cranelift -j 2 \
  --grant Foreign=hirsel.ai/sqlite@1/sqlite/Sqlite
hirsel test . --locked --backend llvm -j 2 \
  --grant Foreign=hirsel.ai/sqlite@1/sqlite/Sqlite
python3 tests/recovery.py
```

On Linux x86_64, run the C adapter laws with `sh build.sh --test PATH`,
where `PATH` is a writable 64 KiB tmpfs mount. The laws use it to test WAL
index allocation under disk pressure. Set `LLVM_SYS_231_PREFIX` to an LLVM
installation with clang and llvm-objcopy.
