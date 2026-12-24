#!/bin/sh
set -eu
test_root=
x86_only=
if [ "${1:-}" = --test ]; then
    test_root=$(cd "$2" && pwd)
    shift 2
elif [ "${1:-}" = --x86-64 ]; then
    x86_only=yes
    shift
fi
cd "$(dirname "$0")"
compiler=${HIRSEL:-hirsel}
llvm=${LLVM_PREFIX:?set LLVM_PREFIX to the pinned LLVM tree}
stage=$(mktemp -d)
test_dir=
trap 'rm -rf "$stage" ${test_dir:+"$test_dir"}' EXIT
"$compiler" inspect . --foreign-header hirsel.ai/sqlite@1/native "$@" > "$stage/native.h"
# The laws need only sqlite3.h. SQLITE_HEADER names a pinned copy of 3.54.1's
# header. Without it the amalgamation is fetched.
if [ -n "$test_root" ] && [ -n "${SQLITE_HEADER:-}" ]; then
    cp "$SQLITE_HEADER" "$stage/sqlite3.h"
else (
    cd "$stage"
    curl --fail --silent --show-error --location \
        https://sqlite.org/2026/sqlite-amalgamation-3540100.zip -o amalgamation.zip
    expected=92281c86e2957f9b9305890f9ac04204caa7b677cc868dc326d942689df28e30
    observed=$(openssl dgst -sha3-256 -r amalgamation.zip)
    if [ "${observed%% *}" != "$expected" ]; then
        echo "SQLite 3.54.1 SHA3-256: expected $expected, found ${observed%% *}" >&2
        exit 1
    fi
    unzip -q -j amalgamation.zip '*/sqlite3.c' '*/sqlite3.h'
) fi
if [ -n "$test_root" ]; then
    # SQLite's public C API stays local in the shipped archive.
    "$llvm/bin/llvm-objcopy" \
        --globalize-symbol=sqlite3_auto_extension --globalize-symbol=sqlite3_db_config \
        --globalize-symbol=sqlite3_db_status --globalize-symbol=sqlite3_file_control \
        --globalize-symbol=sqlite3_vfs_find --globalize-symbol=sqlite3_db_mutex \
        --globalize-symbol=sqlite3_mutex_enter --globalize-symbol=sqlite3_mutex_leave \
        libhirsel_sqlite.a "$stage/test.a"
    "$llvm/bin/clang" -std=c11 -Wall -Wextra -Werror -I "$stage" native_laws.c \
        "$stage/test.a" -Wl,--wrap=fcntl,--wrap=pread,--wrap=preadv2,--wrap=pwrite \
        -Wl,--wrap=fsync,--wrap=syscall,--wrap=ftruncate,--wrap=unlinkat \
        -Wl,--wrap=nanosleep,--wrap=pthread_mutex_lock -lpthread -lm -o "$stage/native-laws"
    test_dir=$(mktemp -d "$test_root/sqlite-laws.XXXXXX")
    (cd "$test_dir" && ulimit -c 0 && "$stage/native-laws")
    exit
fi
cp hirsel_sqlite.c hirsel_sqlite_os.c hirsel_sqlite_os.h "$stage"
# The ELF rows: three objects, one relocatable link, every non-hsq_ symbol
# made local. Both read the glibc 2.28 headers README.md names.
x86_sysroot=${HIRSEL_X86_64_SYSROOT:?set HIRSEL_X86_64_SYSROOT to a glibc 2.28 x86-64 sysroot}
(
    cd "$stage"
    for file in sqlite3 hirsel_sqlite hirsel_sqlite_os; do
        "$llvm/bin/clang" --target=x86_64-unknown-linux-gnu "--sysroot=$x86_sysroot" -std=c11 -O2 \
            -fPIC -fno-ident "-ffile-prefix-map=$PWD=." "-ffile-prefix-map=$x86_sysroot=sysroot" \
            -DSQLITE_OS_OTHER=1 -DSQLITE_THREADSAFE=1 -DSQLITE_TEMP_STORE=3 \
            -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_DESERIALIZE -DSQLITE_OMIT_LOCALTIME \
            -DSQLITE_USE_URI=0 -DSQLITE_DQS=0 -DSQLITE_DEFAULT_FOREIGN_KEYS=1 \
            -c "$file.c" -o "$file.o"
    done
    "$llvm/bin/ld.lld" -r sqlite3.o hirsel_sqlite.o hirsel_sqlite_os.o -o hsq.o
    "$llvm/bin/llvm-objcopy" --wildcard --keep-global-symbol='hsq_*' hsq.o
    "$llvm/bin/llvm-ar" rcs libhirsel_sqlite.a hsq.o
)
if [ -n "$x86_only" ]; then
    cp "$stage/libhirsel_sqlite.a" .
    exit
fi

sysroot=${HIRSEL_AARCH64_SYSROOT:?set HIRSEL_AARCH64_SYSROOT to a glibc 2.28 arm64 sysroot}
# The Darwin row reads the pinned Zig's Darwin headers: lib/libc/include/any-darwin-any
# at Zig commit bff490a23889750de7096d9057c0a432efc929a8, the link kit's pin.
darwin=${ZIG_DARWIN_INCLUDE:?set ZIG_DARWIN_INCLUDE to the pinned Zig Darwin headers}
darwin_llvm_triple=arm64-apple-macos26.0
darwin_triple=aarch64-apple-darwin
(
    cd "$stage"
    mkdir aarch64
    for file in sqlite3 hirsel_sqlite hirsel_sqlite_os; do
        "$llvm/bin/clang" --target=aarch64-unknown-linux-gnu "--sysroot=$sysroot" -std=c11 -O2 \
            -fPIC -fno-ident "-ffile-prefix-map=$PWD=." "-ffile-prefix-map=$sysroot=sysroot" \
            -DSQLITE_OS_OTHER=1 -DSQLITE_THREADSAFE=1 -DSQLITE_TEMP_STORE=3 \
            -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_DESERIALIZE -DSQLITE_OMIT_LOCALTIME \
            -DSQLITE_USE_URI=0 -DSQLITE_DQS=0 -DSQLITE_DEFAULT_FOREIGN_KEYS=1 \
            -c "$file.c" -o "aarch64/$file.o"
    done
    "$llvm/bin/ld.lld" -r aarch64/sqlite3.o aarch64/hirsel_sqlite.o aarch64/hirsel_sqlite_os.o \
        -o aarch64/hsq.o
    "$llvm/bin/llvm-objcopy" --wildcard --keep-global-symbol='hsq_*' aarch64/hsq.o
    (cd aarch64 && "$llvm/bin/llvm-ar" rcs ../libhirsel_sqlite-aarch64-unknown-linux-gnu.a hsq.o)
    # The Darwin row: ld64 has no relocatable link that makes symbols local, so
    # the three files are one unit, with SQLite's API and the OS layer's shared
    # names static; only the hsq_ functions stay external.
    cat > hsq.c <<'UNIT'
#define SQLITE_API static
#define SQLITE_EXTERN
#define HSQ_SHARED static
#define HSQ_SHARED_DATA static
#include "sqlite3.c"
#include "hirsel_sqlite_os.c"
#include "hirsel_sqlite.c"
UNIT
    "$llvm/bin/clang" "--target=$darwin_llvm_triple" -nostdlibinc -isystem "$darwin" \
        -std=c11 -O2 -fno-ident "-ffile-prefix-map=$PWD=." "-ffile-prefix-map=$darwin=darwin" \
        -D_FORTIFY_SOURCE=0 -DSQLITE_WITHOUT_ZONEMALLOC \
        -DSQLITE_OS_OTHER=1 -DSQLITE_THREADSAFE=1 -DSQLITE_TEMP_STORE=3 \
        -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_DESERIALIZE -DSQLITE_OMIT_LOCALTIME \
        -DSQLITE_USE_URI=0 -DSQLITE_DQS=0 -DSQLITE_DEFAULT_FOREIGN_KEYS=1 \
        -c hsq.c -o hsq-darwin.o
    "$llvm/bin/llvm-ar" --format=darwin rcs "libhirsel_sqlite-$darwin_triple.a" hsq-darwin.o
)
for row in libhirsel_sqlite.a libhirsel_sqlite-aarch64-unknown-linux-gnu.a \
    "libhirsel_sqlite-$darwin_triple.a"; do
    cp "$stage/$row" "$row"
done
