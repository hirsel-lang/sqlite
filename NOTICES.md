# Third-party notices

The static archives include [SQLite 3.54.1](https://sqlite.org/), which is
[dedicated to the public domain](https://sqlite.org/copyright.html).
[build.sh](build.sh) pins the upstream amalgamation by its SHA3-256 digest.

[tests/speedtest1](tests/speedtest1/speedtest1.hirsel) ports the `main` test set of
SQLite's `test/speedtest1.c`, SHA-256
`e071ce555da9f0de59645fceab9a599fcb83e5b09d06d5efc9d9e5c88c3f2c16`, which is also in
the public domain.

[tests/parity/corpus.hirsel](tests/parity/corpus.hirsel) holds queries and recorded results from
[sqllogictest](https://sqlite.org/sqllogictest/), at commit
`c93ac416f05635ff5cc490009add936d9753d01d` of its Git mirror, under its CC0 license option.
