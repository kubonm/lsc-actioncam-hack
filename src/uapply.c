/* uapply <file> <unified diff>: apply a patch exactly, for a camera whose BusyBox has no patch.
 * No fuzz and no offsets: every context and removed line must be where the diff says, otherwise
 * nothing is written. That is what we want, the files are known byte for byte. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *load(const char *p, long *n) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(2); }
    fseek(f, 0, SEEK_END); *n = ftell(f); rewind(f);
    char *b = malloc(*n + 1);
    if (!b || fread(b, 1, *n, f) != (size_t)*n) { fprintf(stderr, "%s: read error\n", p); exit(2); }
    b[*n] = 0; fclose(f);
    return b;
}
static long line_len(const char *p, const char *end) {       /* with the newline */
    const char *e = memchr(p, '\n', end - p);
    return e ? e - p + 1 : end - p;
}
static int fail(const char *file, long line) { fprintf(stderr, "%s: patch does not fit at line %ld, nothing written\n", file, line); return 1; }

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: uapply file diff\n"); return 2; }
    long n, m, at = 1, hunks = 0;
    char *src = load(argv[1], &n), *d = load(argv[2], &m), *s = src, *se = src + n, *p = d, *pe = d + m;
    char *out = malloc(n + m + 1), *o = out;
    if (!out) return 2;
    while (p < pe) {
        long l = line_len(p, pe), start, cnt = 1;
        if (strncmp(p, "@@ -", 4) != 0) { p += l; continue; }
        if (sscanf(p, "@@ -%ld,%ld", &start, &cnt) < 1) return fail(argv[1], at);
        p += l; hunks++;
        if (cnt == 0) start++;                                /* pure insertion after that line */
        while (at < start) { if (s >= se) return fail(argv[1], at); l = line_len(s, se); memcpy(o, s, l); o += l; s += l; at++; }
        while (p < pe && (*p == ' ' || *p == '-' || *p == '+')) {
            l = line_len(p, pe) - 1;
            if (*p == '+') { memcpy(o, p + 1, l); o += l; }
            else {
                if (line_len(s, se) != l || memcmp(s, p + 1, l) != 0) return fail(argv[1], at);
                if (*p == ' ') { memcpy(o, s, l); o += l; }
                s += l; at++;
            }
            p += l + 1;
            if (p < pe && *p == '\\') return fail(argv[1], at); /* "no newline at end of file": not needed */
        }
    }
    if (!hunks) { fprintf(stderr, "%s: no patch inside\n", argv[2]); return 1; }
    memcpy(o, s, se - s); o += se - s;
    FILE *f = fopen(argv[1], "wb");                           /* keeps the mode of the file */
    if (!f || fwrite(out, 1, o - out, f) != (size_t)(o - out) || fclose(f) != 0) { perror(argv[1]); return 2; }
    return 0;
}
