#include "sqlite3.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char *at; int query; } Line;

static char *slurp(const char *name, long *len) {
    FILE *f = fopen(name, "rb");
    if (!f) { perror(name); exit(1); }
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    rewind(f);
    char *b = malloc(*len + 1);
    if (fread(b, 1, *len, f) != (size_t)*len) exit(1);
    b[*len] = 0;
    fclose(f);
    return b;
}

static void check(sqlite3 *d, int rc) {
    if (rc != SQLITE_OK && rc != SQLITE_DONE) { fprintf(stderr, "%s\n", sqlite3_errmsg(d)); exit(1); }
}

int main(int argc, char **argv) {
    long len;
    sqlite3 *d;
    if (argc != 5) return 2;
    if (!strcmp(argv[2], "setup")) {
        check(d, sqlite3_open(argv[1], &d));
        check(d, sqlite3_exec(d, slurp(argv[3], &len), 0, 0, 0));
        return sqlite3_close(d);
    }
    check(d, sqlite3_open_v2(argv[1], &d, SQLITE_OPEN_READONLY, 0));
    char pragma[64];
    snprintf(pragma, sizeof pragma, "PRAGMA cache_size=-%d; PRAGMA mmap_size=0; BEGIN", atoi(argv[2]));
    check(d, sqlite3_exec(d, pragma, 0, 0, 0));
    char *text = slurp(argv[3], &len);
    long repeat = atol(argv[4]);
    int cap = 1024, n = 0, queries = 0;
    Line *lines = malloc(cap * sizeof *lines);
    for (char *p = strtok(text, "\n"); p; p = strtok(0, "\n")) {
        if (n == cap) lines = realloc(lines, (cap *= 2) * sizeof *lines);
        if (*p == 'P') queries++;
        lines[n++] = (Line){p, queries - 1};
    }
    typedef struct { int run, kind; int64_t x; const char *t; int len; } Arg;
    Arg *args = malloc((len + n) * sizeof *args);
    int *ends = malloc((n + 1) * sizeof *ends), used = 0;
    sqlite3_stmt **s = malloc(queries * sizeof *s);
    for (int i = 0; i < n; i++) {
        if (*lines[i].at == 'P') check(d, sqlite3_prepare_v2(d, lines[i].at + 1, -1, &s[lines[i].query], 0));
        else for (char *p = lines[i].at + 1; *p;) {
            char *e = strchr(p, '\t');
            int l = e ? (int)(e - p) : (int)strlen(p);
            args[used++] = (Arg){i, *p, *p == 'i' ? atoll(p + 1) : 0, p + 1, l - 1};
            p += l + (e != 0);
        }
        ends[i] = used;
    }
    unsigned char *row = malloc(1 << 20);
    uint64_t h = 1469598103934665603u, rows = 0;
    const uint64_t m = 1099511628211u;
    for (long r = 0; r < repeat; r++) for (int i = 0; i < n; i++) {
        if (*lines[i].at == 'P') continue;
        sqlite3_stmt *q = s[lines[i].query];
        for (int a = ends[i - 1], k = 1; a < ends[i]; a++, k++) {
            if (args[a].kind == 'i') sqlite3_bind_int64(q, k, args[a].x);
            else sqlite3_bind_text(q, k, args[a].t, args[a].len, SQLITE_STATIC);
        }
        int width = sqlite3_column_count(q), rc;
        while ((rc = sqlite3_step(q)) == SQLITE_ROW) {
            rows++;
            for (int c = 0; c < width; c++) {
                int kind = sqlite3_column_type(q, c);
                uint64_t x = 0;
                if (kind == SQLITE_INTEGER) x = (uint64_t)sqlite3_column_int64(q, c);
                else if (kind == SQLITE_FLOAT) { double f = sqlite3_column_double(q, c); memcpy(&x, &f, 8); }
                else if (kind != SQLITE_NULL) {
                    const void *b = sqlite3_column_blob(q, c);
                    x = (uint64_t)sqlite3_column_bytes(q, c);
                    if (x) { memcpy(row, b, x); x = x * 256 + row[x - 1]; }
                }
                h = ((h ^ (uint64_t)kind) * m ^ x) * m;
            }
        }
        check(d, rc);
        check(d, sqlite3_reset(q));
    }
    printf("%llu %016llx\n", (unsigned long long)rows, (unsigned long long)h);
    return 0;
}
