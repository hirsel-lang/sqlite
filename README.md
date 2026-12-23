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

`step` reads one row at a time. When a result is small and wanted whole, `collect` reads it in
one call, which is much cheaper in a program with several tasks:

```hirsel unbuilt
let mut rows = sqlite.rows()
sqlite.bind_i64(mut statement, 1, customer)?
sqlite.collect(mut statement, mut rows, 65536)?     // an error if the rows need more
for row in 0u64 .. sqlite.row_count(rows) {
    let total = option.unwrap(sqlite.row_i64(rows, row, 0))
}
```

The checked-in archives target Linux x86_64, Linux aarch64 and macOS arm64.
[build.sh](build.sh) regenerates them using SQLite 3.54.1, the pinned LLVM
toolchain, Linux sysroots for both architectures with the headers of Debian's
glibc 2.28 (`libc6-dev` 2.28-10+deb10u1 and `linux-libc-dev` 4.19.249-2) and the
Zig Darwin headers. The manifest pins each archive by SHA-256.

To rebuild only the Linux x86_64 archive, set `HIRSEL_X86_64_SYSROOT` to a
sysroot with Debian's glibc 2.28 headers, set `LLVM_PREFIX` to the pinned LLVM
tree, and run `sh build.sh --x86-64`.

```sh
hirsel test . --all --frozen -j 2 \
  --grant Foreign=hirsel.ai/sqlite@1/sqlite/Sqlite --grant Tasks --grant Stdout --grant Fs
python3 tests/recovery.py
```

On Linux x86_64, run the C adapter laws with `sh build.sh --test PATH`,
where `PATH` is a writable 64 KiB tmpfs mount. The laws use it to test WAL
index allocation under disk pressure. Set `LLVM_PREFIX` to an LLVM
installation with clang and llvm-objcopy.
