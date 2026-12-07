/* main.c - the extract command line */
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#define ux_mkdir(p) _mkdir(p)
#define PATH_SEP '\\'
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#else
#include <dirent.h>
#include <unistd.h>
#define ux_mkdir(p) mkdir((p), 0777)
#define PATH_SEP '/'
#endif

#include "extract/extract.h"

enum { EXIT_OK = 0, EXIT_FAIL = 1, EXIT_USAGE = 2, EXIT_TOKENIZER = 3, EXIT_ENV = 4 };

#define MAX_TO 8
#define MAX_FROM 32

typedef struct {
    const ux_serializer *to[MAX_TO];
    int                  n_to;
    const ux_format     *from[MAX_FROM];
    int                  n_from;
    const char          *output_dir;
    const char          *output_file;
    int                  recursive;
    int                  report_json;
    int                  verbose, quiet;
    int                  abort_on_error;
    int                  fail_on_partial; /* --fail-on partial: warnings fail too */
    int                  fail_never;
    ux_parse_opts        popts;
    int                  json_indent;
    const char          *tokenizer_path;
    ux_tok              *tokenizer;
    ux_chunk_opts        chunks;
} cli_opts;

typedef struct {
    char **v;
    size_t n, cap;
} strvec;

static int sv_push(strvec *s, const char *str)
{
    char *d;
    if (s->n == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 16;
        char **nv = (char **)realloc(s->v, cap * sizeof(char *));
        if (!nv) return -1;
        s->v = nv;
        s->cap = cap;
    }
    d = (char *)malloc(strlen(str) + 1);
    if (!d) return -1;
    strcpy(d, str);
    s->v[s->n++] = d;
    return 0;
}

static void sv_free(strvec *s)
{
    size_t i;
    for (i = 0; i < s->n; i++) free(s->v[i]);
    free(s->v);
    s->v = NULL;
    s->n = s->cap = 0;
}

static int sv_has(const strvec *s, const char *str)
{
    size_t i;
    for (i = 0; i < s->n; i++)
        if (strcmp(s->v[i], str) == 0) return 1;
    return 0;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* ---------- usage ---------- */

static void usage(FILE *f)
{
    fputs("usage: extract [convert] [OPTIONS] SOURCE...\n"
          "       extract formats\n"
          "       extract inspect FILE...\n"
          "\n"
          "Convert documents to docling-compatible output. SOURCE is a file, a\n"
          "directory, or - for standard input.\n"
          "\n"
          "options:\n"
#ifdef EXTRACT_NO_GGUF
          "  -t, --to FMT           output format: md json yaml html text doctags   [md]\n"
#else
          "  -t, --to FMT           output format: md json yaml html text doctags chunks   [md]\n"
#endif
          "  -f, --from FMT         only process inputs detected as FMT (repeatable)\n"
          "  -o, --output DIR       write DIR/<stem>.<ext> for every source and format\n"
          "      --output-file PATH exact output path (one source, one --to); - = stdout\n"
          "  -r, --recursive        descend into subdirectories\n"
          "      --charset NAME     input charset for text formats (utf-8, utf-16le,\n"
          "                         utf-16be, windows-1252, iso-8859-1, ...)\n"
          "      --password PW      password for encrypted inputs (reserved)\n"
          "      --max-bytes N      reject inputs larger than N bytes  [536870912]\n"
          "      --max-depth N      nesting cap for containers        [64]\n"
          "      --report text|json per-file diagnostics on stderr     [text]\n"
          "      --abort-on-error   stop at the first failing source\n"
          "      --fail-on never|failure|partial                       [failure]\n"
          "      --compact          compact JSON output\n"
#ifndef EXTRACT_NO_GGUF
          "      --tokenizer PATH   GGUF tokenizer required for chunks\n"
          "      --max-tokens N     chunk token budget                         [512]\n"
          "      --overlap N        blocks (semantic) or tokens (fixed)       [0]\n"
          "      --chunks-shape S   semantic or fixed                          [semantic]\n"
          "      --min-fill R       drop/merge final chunks below this ratio   [0.20]\n"
          "      --pad / --no-pad   fixed chunks only                          [off]\n"
          "      --pad-reserve N    fixed-mode token headroom; -1 = automatic  [automatic]\n"
          "      --chunks-as-tokens include token_ids in chunks JSONL\n"
#endif
          "  -v, --verbose          report every file and its warnings\n"
          "  -q, --quiet            report nothing but usage errors\n"
          "      --version          print the version and exit\n"
          "  -h, --help             print this help and exit\n"
          "\n"
          "docling flags that need neural models (--ocr, --pipeline, --table-mode,\n"
          "--device, --vlm-model, --image-export-mode, ...) are accepted and ignored.\n"
          "\n"
          "exit status: 0 success, 1 a source failed, 2 usage error, 4 output error\n",
          f);
}

static void list_formats(void)
{
    const ux_format *f;
    const ux_serializer *s;
    printf("input formats:\n");
    for (f = ux_formats(); f->name; f++) {
        const char *const *e;
        char exts[96] = "";
        for (e = f->exts; *e; e++) {
            if (exts[0]) strncat(exts, ",", sizeof exts - strlen(exts) - 1);
            strncat(exts, *e, sizeof exts - strlen(exts) - 1);
        }
        printf("  %-6s %-9s %-22s %s\n", f->name, f->parse ? "yes" : "no", exts, f->summary);
    }
    printf("\noutput formats:\n");
    for (s = ux_serializers(); s->name; s++) printf("  %-6s .%s\n", s->name, s->ext);
}

/* ---------- files ---------- */

static int read_stream(FILE *fp, size_t max, uint8_t **data, size_t *len)
{
    size_t cap = 65536, n = 0;
    uint8_t *p = (uint8_t *)malloc(cap);
    if (!p) return UX_E_NOMEM;
    for (;;) {
        size_t got;
        if (n == cap) {
            uint8_t *np;
            if (max && cap > max) { free(p); return UX_E_CAP; }
            cap *= 2;
            np = (uint8_t *)realloc(p, cap);
            if (!np) { free(p); return UX_E_NOMEM; }
            p = np;
        }
        got = fread(p + n, 1, cap - n, fp);
        n += got;
        if (got == 0) break;
    }
    if (ferror(fp)) { free(p); return UX_E_IO; }
    if (max && n > max) { free(p); return UX_E_CAP; }
    *data = p;
    *len = n;
    return 0;
}

static int read_file(const char *path, size_t max, uint8_t **data, size_t *len, ux_err *err)
{
    FILE *fp;
    int rc;
    if (strcmp(path, "-") == 0) {
#ifdef _WIN32
        _setmode(_fileno(stdin), _O_BINARY);
#endif
        rc = read_stream(stdin, max, data, len);
    } else {
        fp = fopen(path, "rb");
        if (!fp) return ux_fail(err, UX_E_IO, UX_NOPOS, "cannot open: %s", strerror(errno));
        rc = read_stream(fp, max, data, len);
        fclose(fp);
    }
    if (rc == UX_E_CAP) return ux_fail(err, UX_E_CAP, UX_NOPOS, "input exceeds --max-bytes %zu", max);
    if (rc == UX_E_NOMEM) return ux_fail(err, UX_E_NOMEM, UX_NOPOS, "out of memory reading input");
    if (rc) return ux_fail(err, UX_E_IO, UX_NOPOS, "read error");
    return 0;
}

static int is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void join_path(char *out, size_t cap, const char *dir, const char *name)
{
    size_t dl = strlen(dir), nl = strlen(name), total = 0;
    int sep;
    if (!cap) return;
    sep = !dl || (dir[dl - 1] != '/' && dir[dl - 1] != '\\');
    if (dl > cap - 1) dl = cap - 1;
    memcpy(out + total, dir, dl);
    total += dl;
    if (sep && total < cap - 1) out[total++] = PATH_SEP;
    if (total + nl > cap - 1) nl = cap - 1 - total;
    memcpy(out + total, name, nl);
    out[total + nl] = '\0';
}

/* Collect regular files below dir (sorted, hidden entries skipped). */
static int walk(const char *dir, int recursive, int depth, strvec *files)
{
    strvec names = {0}, subdirs = {0};
    size_t i;
    char path[4096];
    if (depth > 64) return 0;
#ifdef _WIN32
    {
        WIN32_FIND_DATAA fd;
        HANDLE h;
        join_path(path, sizeof path, dir, "*");
        h = FindFirstFileA(path, &fd);
        if (h == INVALID_HANDLE_VALUE) return -1;
        do {
            if (fd.cFileName[0] == '.') continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (sv_push(&subdirs, fd.cFileName)) break;
            } else if (sv_push(&names, fd.cFileName)) break;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    {
        DIR *d = opendir(dir);
        struct dirent *e;
        if (!d) return -1;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            join_path(path, sizeof path, dir, e->d_name);
            if (is_dir(path)) {
                if (sv_push(&subdirs, e->d_name)) break;
            } else if (sv_push(&names, e->d_name)) break;
        }
        closedir(d);
    }
#endif
    if (names.n) qsort(names.v, names.n, sizeof(char *), cmp_str);
    if (subdirs.n) qsort(subdirs.v, subdirs.n, sizeof(char *), cmp_str);
    for (i = 0; i < names.n; i++) {
        join_path(path, sizeof path, dir, names.v[i]);
        sv_push(files, path);
    }
    if (recursive)
        for (i = 0; i < subdirs.n; i++) {
            join_path(path, sizeof path, dir, subdirs.v[i]);
            walk(path, recursive, depth + 1, files);
        }
    sv_free(&names);
    sv_free(&subdirs);
    return 0;
}

static const char *base_name(const char *path)
{
    const char *b = path, *p;
    for (p = path; *p; p++)
        if (*p == '/' || *p == '\\') b = p + 1;
    return b;
}

static void split_name(const char *path, char *stem, size_t scap, const char **ext)
{
    const char *b = base_name(path), *dot = strrchr(b, '.');
    size_t n;
    if (strcmp(path, "-") == 0) b = "stdin", dot = NULL;
    if (dot == b) dot = NULL; /* ".bashrc" has no extension */
    n = dot ? (size_t)(dot - b) : strlen(b);
    if (n >= scap) n = scap - 1;
    memcpy(stem, b, n);
    stem[n] = '\0';
    *ext = dot ? dot + 1 : NULL;
}

static int mkdirs(const char *path)
{
    char tmp[4096];
    size_t i = 1, n = strlen(path);
    if (n == 0 || n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);
#ifdef _WIN32
    if (n >= 2 && tmp[1] == ':') {
        i = 2;
        if (tmp[i] == '/' || tmp[i] == '\\') i++;
    } else if (n >= 2 && (tmp[0] == '/' || tmp[0] == '\\') &&
               (tmp[1] == '/' || tmp[1] == '\\')) {
        i = 2;
        while (i < n && tmp[i] != '/' && tmp[i] != '\\') i++;
        if (i < n) i++;
        while (i < n && tmp[i] != '/' && tmp[i] != '\\') i++;
    }
#endif
    for (; i <= n; i++) {
        if (tmp[i] == '/' || tmp[i] == '\\' || tmp[i] == '\0') {
            char c = tmp[i];
            tmp[i] = '\0';
            if (!is_dir(tmp) && ux_mkdir(tmp) != 0 &&
                (errno != EEXIST || !is_dir(tmp))) return -1;
            tmp[i] = c;
        }
    }
    return 0;
}

static int write_all(const char *path, const ux_buf *b, ux_err *err)
{
    FILE *fp;
    int to_stdout = path == NULL || strcmp(path, "-") == 0;
    if (to_stdout) {
#ifdef _WIN32
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        fp = stdout;
    } else {
        fp = fopen(path, "wb");
        if (!fp) return ux_fail(err, UX_E_IO, UX_NOPOS, "cannot write %s: %s", path, strerror(errno));
    }
    if (b->n && fwrite(b->p, 1, b->n, fp) != b->n) {
        if (!to_stdout) fclose(fp);
        return ux_fail(err, UX_E_IO, UX_NOPOS, "write failed: %s", path ? path : "stdout");
    }
    if (to_stdout) fflush(fp);
    else if (fclose(fp) != 0) return ux_fail(err, UX_E_IO, UX_NOPOS, "write failed: %s", path);
    return 0;
}

/* ---------- reporting ---------- */

static void report(const cli_opts *o, const char *file, const char *status, const ux_doc *doc,
                   const ux_err *err)
{
    size_t i;
    if (o->quiet) return;
    if (o->report_json) {
        ux_buf b;
        ux_jw w;
        ux_buf_init(&b);
        ux_jw_init(&w, &b, 0);
        ux_jw_obj(&w);
        ux_jw_key(&w, "file");
        ux_jw_cstr(&w, file);
        ux_jw_key(&w, "status");
        ux_jw_cstr(&w, status);
        if (doc && doc->format) {
            ux_jw_key(&w, "format");
            ux_jw_cstr(&w, doc->format);
        }
        if (err) {
            ux_jw_key(&w, "code");
            ux_jw_cstr(&w, ux_code_name(err->code));
            ux_jw_key(&w, "detail");
            ux_jw_cstr(&w, err->detail);
        } else if (doc) {
            ux_jw_key(&w, "blocks");
            ux_jw_uint(&w, doc->n_blocks);
            if (doc->charset) {
                ux_jw_key(&w, "charset");
                ux_jw_cstr(&w, doc->charset);
            }
        }
        ux_jw_key(&w, "warnings");
        ux_jw_arr(&w);
        for (i = 0; doc && i < doc->n_warnings; i++) {
            ux_jw_obj(&w);
            ux_jw_key(&w, "code");
            ux_jw_cstr(&w, ux_code_name(doc->warnings[i].code));
            ux_jw_key(&w, "detail");
            ux_jw_cstr(&w, doc->warnings[i].detail);
            ux_jw_obj_end(&w);
        }
        ux_jw_arr_end(&w);
        ux_jw_obj_end(&w);
        ux_buf_putc(&b, '\n');
        fwrite(b.p, 1, b.n, stderr);
        ux_buf_free(&b);
        return;
    }
    if (err) fprintf(stderr, "extract: %s: %s: %s\n", file, ux_code_name(err->code), err->detail);
    else if (o->verbose) {
        fprintf(stderr, "extract: %s: %s (%s, %zu blocks)\n", file, status, doc && doc->format ? doc->format : "?",
                doc ? doc->n_blocks : 0);
    }
    if (doc && (o->verbose || err == NULL))
        for (i = 0; i < doc->n_warnings && !o->quiet; i++)
            if (o->verbose)
                fprintf(stderr, "extract: %s: warning: %s: %s\n", file, ux_code_name(doc->warnings[i].code),
                        doc->warnings[i].detail);
}

/* ---------- convert ---------- */

static int format_allowed(const cli_opts *o, const ux_format *f)
{
    int i;
    if (!o->n_from) return 1;
    for (i = 0; i < o->n_from; i++)
        if (o->from[i] == f) return 1;
    return 0;
}

static void output_path(const cli_opts *o, const char *stem, const char *ext, strvec *used, char *out, size_t cap)
{
    char name[1024];
    int k;
    snprintf(name, sizeof name, "%s.%s", stem, ext);
    join_path(out, cap, o->output_dir, name);
    for (k = 1; sv_has(used, out) && k < 10000; k++) { /* same stem twice in one run */
        snprintf(name, sizeof name, "%s-%d.%s", stem, k, ext);
        join_path(out, cap, o->output_dir, name);
    }
    sv_push(used, out);
}

/* Returns 0 ok, 1 failed, -1 skipped (filtered), 2 fatal output error */
static int convert_one(const cli_opts *o, const char *path, strvec *used, int single_stdout)
{
    uint8_t *data = NULL;
    size_t len = 0;
    ux_err err;
    ux_doc doc;
    char stem[512];
    const char *ext;
    const ux_format *f;
    int rc, i, result = 0;
    ux_ser_opts so;

    memset(&err, 0, sizeof err);
    split_name(path, stem, sizeof stem, &ext);
    ux_doc_init(&doc, 0);
    if (read_file(path, o->popts.max_bytes, &data, &len, &err)) {
        report(o, path, "error", NULL, &err);
        ux_doc_free(&doc);
        return 1;
    }
    f = ux_detect(data, len, ext);
    if (o->n_from && (!f || !format_allowed(o, f))) {
        doc.format = f ? f->name : NULL;
        if (o->report_json || o->verbose) report(o, path, "skipped", &doc, NULL);
        free(data);
        ux_doc_free(&doc);
        return -1;
    }
    /* arena cap: generous multiple of the input */
    doc.arena.limit = len > ((size_t)-1) / 16 ? 0 : (len * 16 + ((size_t)64 << 20));
    rc = ux_parse(data, len, ext, f, &o->popts, &doc, &err);
    if (rc) {
        report(o, path, "error", &doc, &err);
        free(data);
        ux_doc_free(&doc);
        return 1;
    }

    memset(&so, 0, sizeof so);
    so.name = stem;
    so.filename = strcmp(path, "-") == 0 ? "stdin" : base_name(path);
    so.binary_hash = ux_binary_hash(data, len);
    so.json_indent = o->json_indent;
    so.tokenizer = o->tokenizer;
    so.chunks = &o->chunks;
    so.err = &err;
    free(data);

    for (i = 0; i < o->n_to; i++) {
        ux_buf out;
        char dest[4096];
        const char *target = NULL;
        ux_buf_init(&out);
        rc = o->to[i]->fn(&doc, &so, &out);
        if (rc) {
            if (err.code == UX_OK)
                ux_fail(&err, (ux_code)rc, UX_NOPOS, "%s writer failed", o->to[i]->name);
            report(o, path, "error", &doc, &err);
            ux_buf_free(&out);
            result = rc == UX_E_TOKENIZER ? EXIT_TOKENIZER : 1;
            break;
        }
        if (o->output_file) target = o->output_file;
        else if (!single_stdout) {
            output_path(o, stem, o->to[i]->ext, used, dest, sizeof dest);
            target = dest;
        }
        if (write_all(target, &out, &err)) {
            report(o, path, "error", &doc, &err);
            ux_buf_free(&out);
            result = 2;
            break;
        }
        ux_buf_free(&out);
    }
    if (!result) report(o, path, doc.n_blocks ? "ok" : "empty", &doc, NULL);
    if (!result && o->fail_on_partial && doc.n_warnings) result = 1;
    ux_doc_free(&doc);
    return result;
}

static int parse_size(const char *s, size_t *out)
{
    char *end;
    unsigned long long v;
    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno || end == s || *end || s[0] == '-' || v > SIZE_MAX) return -1;
    *out = (size_t)v;
    return 0;
}

#ifndef EXTRACT_NO_GGUF
static int parse_ratio(const char *s, double *out)
{
    char *end;
    double v;
    errno = 0;
    v = strtod(s, &end);
    if (errno || end == s || *end || v != v || v < 0 || v > 1) return -1;
    *out = v;
    return 0;
}
#endif

static int arg_err(const char *fmt, const char *a)
{
    fprintf(stderr, "extract: ");
    fprintf(stderr, fmt, a);
    fprintf(stderr, "\nTry 'extract --help'.\n");
    return EXIT_USAGE;
}

/* docling options that select neural models: accepted and ignored */
static int ignored_flag(const char *name, int *takes_value)
{
    static const char *const with_value[] = {"--pipeline", "--table-mode", "--device", "--vlm-model",
                                             "--asr-model", "--ocr-engine", "--ocr-lang", "--image-export-mode",
                                             "--num-threads", "--artifacts-path", "--document-timeout",
                                             "--pdf-backend", "--headers", "--enrich-picture-classes", NULL};
    static const char *const flags[] = {"--ocr", "--no-ocr", "--force-ocr", "--no-force-ocr", "--tables",
                                        "--no-tables", "--enrich-code", "--enrich-formula",
                                        "--enrich-picture-description", "--enrich-picture-classes",
                                        "--show-layout", "--allow-external-plugins", NULL};
    int k;
    for (k = 0; with_value[k]; k++)
        if (strcmp(name, with_value[k]) == 0) { *takes_value = 1; return 1; }
    for (k = 0; flags[k]; k++)
        if (strcmp(name, flags[k]) == 0) { *takes_value = 0; return 1; }
    return 0;
}

static int cmd_inspect(const cli_opts *o, int argc, char **argv)
{
    int i, status = EXIT_OK;
    for (i = 0; i < argc; i++) {
        uint8_t *data = NULL;
        size_t len = 0;
        ux_err err;
        const char *ext;
        char stem[512];
        const ux_format *f;
        ux_buf b;
        ux_jw w;
        memset(&err, 0, sizeof err);
        split_name(argv[i], stem, sizeof stem, &ext);
        if (read_file(argv[i], o->popts.max_bytes, &data, &len, &err)) {
            fprintf(stderr, "extract: %s: %s: %s\n", argv[i], ux_code_name(err.code), err.detail);
            status = EXIT_FAIL;
            continue;
        }
        f = ux_detect(data, len, ext);
        ux_buf_init(&b);
        ux_jw_init(&w, &b, o->json_indent);
        ux_jw_obj(&w);
        ux_jw_key(&w, "file");
        ux_jw_cstr(&w, argv[i]);
        ux_jw_key(&w, "size");
        ux_jw_uint(&w, len);
        ux_jw_key(&w, "format");
        ux_jw_cstr(&w, f ? f->name : NULL);
        ux_jw_key(&w, "mimetype");
        ux_jw_cstr(&w, f ? f->mimetype : NULL);
        ux_jw_key(&w, "supported");
        ux_jw_bool(&w, f && f->parse);
        ux_jw_key(&w, "binary_hash");
        ux_jw_uint(&w, ux_binary_hash(data, len));
        if (f && f->parse) {
            ux_doc doc;
            ux_doc_init(&doc, 0);
            if (ux_parse(data, len, ext, f, &o->popts, &doc, &err) == 0) {
                ux_block *bl;
                size_t counts[UX_KIND_COUNT] = {0};
                for (bl = doc.head; bl; bl = bl->next) counts[bl->kind]++;
                ux_jw_key(&w, "charset");
                ux_jw_cstr(&w, doc.charset);
                ux_jw_key(&w, "blocks");
                ux_jw_obj(&w);
                ux_jw_key(&w, "heading"); ux_jw_uint(&w, counts[UX_HEADING]);
                ux_jw_key(&w, "paragraph"); ux_jw_uint(&w, counts[UX_PARAGRAPH]);
                ux_jw_key(&w, "list_item"); ux_jw_uint(&w, counts[UX_LIST_ITEM]);
                ux_jw_key(&w, "table"); ux_jw_uint(&w, counts[UX_TABLE]);
                ux_jw_key(&w, "code"); ux_jw_uint(&w, counts[UX_CODE]);
                ux_jw_key(&w, "quote"); ux_jw_uint(&w, counts[UX_QUOTE]);
                ux_jw_obj_end(&w);
            } else {
                ux_jw_key(&w, "error");
                ux_jw_cstr(&w, err.detail);
                status = EXIT_FAIL;
            }
            ux_doc_free(&doc);
        }
        ux_jw_obj_end(&w);
        ux_buf_putc(&b, '\n');
        fwrite(b.p, 1, b.n, stdout);
        ux_buf_free(&b);
        free(data);
    }
    return status;
}

int main(int argc, char **argv)
{
    cli_opts o;
    strvec sources = {0}, files = {0}, used = {0};
    int i, only_args = 0, status = EXIT_OK, n_fail = 0, n_ok = 0;
    enum { CMD_CONVERT, CMD_FORMATS, CMD_INSPECT } cmd = CMD_CONVERT;
    int first = 1;
    size_t k;

    memset(&o, 0, sizeof o);
    ux_parse_opts_default(&o.popts);
    o.json_indent = 2;
    o.chunks.shape = UX_SHAPE_SEMANTIC;
    o.chunks.max_tokens = 512;
    o.chunks.min_fill = 0.20;
    o.chunks.pad_reserve = -1;
    o.chunks.add_special = 1;

    if (argc > 1) {
        if (strcmp(argv[1], "convert") == 0) first = 2;
        else if (strcmp(argv[1], "formats") == 0) { cmd = CMD_FORMATS; first = 2; }
        else if (strcmp(argv[1], "inspect") == 0) { cmd = CMD_INSPECT; first = 2; }
    }

    for (i = first; i < argc; i++) {
        const char *a = argv[i];
        const char *val = NULL;
        char name[64];
        const char *eq;
        int takes;
        if (only_args || a[0] != '-' || strcmp(a, "-") == 0) {
            if (sv_push(&sources, a)) { status = EXIT_FAIL; goto done; }
            continue;
        }
        if (strcmp(a, "--") == 0) { only_args = 1; continue; }
        /* split --opt=value */
        eq = strncmp(a, "--", 2) == 0 ? strchr(a, '=') : NULL;
        if (eq) {
            size_t nl = (size_t)(eq - a);
            if (nl >= sizeof name) { status = arg_err("unknown option '%s'", a); goto done; }
            memcpy(name, a, nl);
            name[nl] = '\0';
            val = eq + 1;
        } else {
            snprintf(name, sizeof name, "%s", a);
        }
#define NEED_VALUE()                                                              \
    do {                                                                          \
        if (!val) {                                                               \
            if (i + 1 >= argc) { status = arg_err("option '%s' needs a value", name); goto done; } \
            val = argv[++i];                                                      \
        }                                                                         \
    } while (0)

        if (!strcmp(name, "-h") || !strcmp(name, "--help")) { usage(stdout); goto done; }
        if (!strcmp(name, "--version")) { printf("extract %s\n", EXTRACT_VERSION); goto done; }
        if (!strcmp(name, "-t") || !strcmp(name, "--to")) {
            const ux_serializer *s;
            NEED_VALUE();
            s = ux_serializer_by_name(val);
            if (!s) {
#ifdef EXTRACT_NO_GGUF
                if (!strcmp(val, "chunks"))
                    { status = arg_err("%s", "chunks output is unavailable: this build has no GGUF support"); goto done; }
#endif
                if (!strcmp(val, "yaml") || !strcmp(val, "doctags") || !strcmp(val, "chunks") ||
                    !strcmp(val, "html_split_page") || !strcmp(val, "vtt") || !strcmp(val, "latex"))
                    { status = arg_err("output format '%s' is not implemented yet", val); goto done; }
                { status = arg_err("unknown output format '%s'", val); goto done; }
            }
            if (o.n_to < MAX_TO) {
                int dup = 0, j;
                for (j = 0; j < o.n_to; j++) dup |= o.to[j] == s;
                if (!dup) o.to[o.n_to++] = s;
            }
        } else if (!strcmp(name, "-f") || !strcmp(name, "--from")) {
            const ux_format *f;
            NEED_VALUE();
            f = ux_format_by_name(val);
            if (!f) { status = arg_err("unknown input format '%s'", val); goto done; }
            if (o.n_from < MAX_FROM) o.from[o.n_from++] = f;
        } else if (!strcmp(name, "-o") || !strcmp(name, "--output")) {
            NEED_VALUE();
            o.output_dir = val;
        } else if (!strcmp(name, "--output-file")) {
            NEED_VALUE();
            o.output_file = val;
#ifndef EXTRACT_NO_GGUF
        } else if (!strcmp(name, "--tokenizer")) {
            NEED_VALUE();
            o.tokenizer_path = val;
        } else if (!strcmp(name, "--max-tokens")) {
            size_t n;
            NEED_VALUE();
            if (parse_size(val, &n) || n == 0 || n > UINT32_MAX) { status = arg_err("invalid --max-tokens '%s'", val); goto done; }
            o.chunks.max_tokens = (uint32_t)n;
        } else if (!strcmp(name, "--overlap")) {
            size_t n;
            NEED_VALUE();
            if (parse_size(val, &n) || n > UINT32_MAX) { status = arg_err("invalid --overlap '%s'", val); goto done; }
            o.chunks.overlap = (uint32_t)n;
        } else if (!strcmp(name, "--min-fill")) {
            NEED_VALUE();
            if (parse_ratio(val, &o.chunks.min_fill)) { status = arg_err("invalid --min-fill '%s'", val); goto done; }
            o.chunks.min_fill_explicit = 1;
        } else if (!strcmp(name, "--chunks-shape")) {
            NEED_VALUE();
            if (!strcmp(val, "semantic")) o.chunks.shape = UX_SHAPE_SEMANTIC;
            else if (!strcmp(val, "fixed")) o.chunks.shape = UX_SHAPE_FIXED;
            else { status = arg_err("invalid --chunks-shape '%s' (semantic or fixed)", val); goto done; }
        } else if (!strcmp(name, "--pad")) {
            o.chunks.pad = 1;
        } else if (!strcmp(name, "--no-pad")) {
            o.chunks.pad = 0;
        } else if (!strcmp(name, "--pad-reserve")) {
            size_t n;
            NEED_VALUE();
            if (parse_size(val, &n) || n > INT_MAX) { status = arg_err("invalid --pad-reserve '%s'", val); goto done; }
            o.chunks.pad_reserve = (int)n;
        } else if (!strcmp(name, "--chunks-as-tokens")) {
            o.chunks.include_token_ids = 1;
#endif
        } else if (!strcmp(name, "-r") || !strcmp(name, "--recursive")) {
            o.recursive = 1;
        } else if (!strcmp(name, "--charset")) {
            NEED_VALUE();
            o.popts.charset = ux_charset_from_name(val, strlen(val));
            if (o.popts.charset == UX_CS_UNKNOWN) { status = arg_err("unsupported charset '%s'", val); goto done; }
        } else if (!strcmp(name, "--password") || !strcmp(name, "--pdf-password")) {
            NEED_VALUE();
            o.popts.password = val;
        } else if (!strcmp(name, "--max-bytes")) {
            NEED_VALUE();
            if (parse_size(val, &o.popts.max_bytes)) { status = arg_err("invalid --max-bytes '%s'", val); goto done; }
        } else if (!strcmp(name, "--max-depth")) {
            size_t d;
            NEED_VALUE();
            if (parse_size(val, &d) || d == 0 || d > 1024) { status = arg_err("invalid --max-depth '%s'", val); goto done; }
            o.popts.max_depth = (int)d;
        } else if (!strcmp(name, "--report")) {
            NEED_VALUE();
            if (!strcmp(val, "json")) o.report_json = 1;
            else if (!strcmp(val, "text")) o.report_json = 0;
            else { status = arg_err("invalid --report '%s' (text or json)", val); goto done; }
        } else if (!strcmp(name, "--abort-on-error")) {
            o.abort_on_error = 1;
        } else if (!strcmp(name, "--fail-on")) {
            NEED_VALUE();
            if (!strcmp(val, "never")) o.fail_never = 1;
            else if (!strcmp(val, "partial")) o.fail_on_partial = 1;
            else if (strcmp(val, "failure")) { status = arg_err("invalid --fail-on '%s'", val); goto done; }
        } else if (!strcmp(name, "--compact")) {
            o.json_indent = 0;
        } else if (!strcmp(name, "-v") || !strcmp(name, "--verbose") || !strcmp(name, "-vv")) {
            o.verbose = 1;
        } else if (!strcmp(name, "-q") || !strcmp(name, "--quiet")) {
            o.quiet = 1;
        } else if (ignored_flag(name, &takes)) {
            if (takes) NEED_VALUE();
            if (o.verbose) fprintf(stderr, "extract: ignoring %s (no neural models in this build)\n", name);
        } else {
            { status = arg_err("unknown option '%s'", a); goto done; }
        }
#undef NEED_VALUE
    }

    if (cmd == CMD_FORMATS) {
        list_formats();
        goto done;
    }
    if (!sources.n) {
        usage(stderr);
        status = EXIT_USAGE;
        goto done;
    }
    if (cmd == CMD_INSPECT) {
        status = cmd_inspect(&o, (int)sources.n, sources.v);
        goto done;
    }
    if (!o.n_to) o.to[o.n_to++] = ux_serializer_by_name("md");
#ifndef EXTRACT_NO_GGUF
    {
        int j, wants_chunks = 0;
        for (j = 0; j < o.n_to; j++) if (!strcmp(o.to[j]->name, "chunks")) wants_chunks = 1;
        if (wants_chunks) {
            ux_err err;
            if (!o.tokenizer_path) {
                fprintf(stderr, "extract: E_TOKENIZER: --to chunks requires --tokenizer PATH\n");
                status = EXIT_TOKENIZER;
                goto done;
            }
            if (o.chunks.pad && o.chunks.shape != UX_SHAPE_FIXED) {
                status = arg_err("%s", "--pad is only valid with --chunks-shape fixed");
                goto done;
            }
            if (o.chunks.pad_reserve >= 0 && o.chunks.shape != UX_SHAPE_FIXED) {
                status = arg_err("%s", "--pad-reserve is only valid with --chunks-shape fixed");
                goto done;
            }
            memset(&err, 0, sizeof err);
            if (ux_tok_open(o.tokenizer_path, &o.tokenizer, &err)) {
                fprintf(stderr, "extract: %s: %s\n", ux_code_name(err.code), err.detail);
                status = EXIT_TOKENIZER;
                goto done;
            }
            if (o.verbose && !o.quiet) {
#ifdef EXTRACT_USE_LLAMA_CPP
                fprintf(stderr, "extract: tokenizer backend: llama.cpp\n");
#else
                fprintf(stderr, "extract: tokenizer backend: builtin\n");
#endif
            }
        }
    }
#endif

    /* expand directories */
    for (k = 0; k < sources.n; k++) {
        if (strcmp(sources.v[k], "-") != 0 && is_dir(sources.v[k])) {
            if (walk(sources.v[k], o.recursive, 0, &files)) {
                fprintf(stderr, "extract: %s: cannot read directory\n", sources.v[k]);
                n_fail++;
            }
        } else {
            sv_push(&files, sources.v[k]);
        }
    }

    if (o.output_file && o.output_dir) { status = arg_err("%s", "--output and --output-file are exclusive"); goto done; }
    if (o.output_file && (files.n != 1 || o.n_to != 1))
        { status = arg_err("%s", "--output-file needs exactly one source and one --to"); goto done; }
    if (!o.output_file && !o.output_dir && (files.n > 1 || o.n_to > 1 || sources.n > 1 || is_dir(sources.v[0])))
        { status = arg_err("%s", "several sources or formats need --output DIR"); goto done; }
    if (o.output_dir && mkdirs(o.output_dir)) {
        fprintf(stderr, "extract: cannot create output directory '%s'\n", o.output_dir);
        status = EXIT_ENV;
        goto done;
    }

    for (k = 0; k < files.n; k++) {
        int rc = convert_one(&o, files.v[k], &used, !o.output_dir && !o.output_file);
        if (rc == 0) n_ok++;
        else if (rc > 0) {
            n_fail++;
            if (rc == 2) { status = EXIT_ENV; break; }
            if (rc == EXIT_TOKENIZER) { status = EXIT_TOKENIZER; break; }
            if (o.abort_on_error) break;
        }
    }
    if (status == EXIT_OK && n_fail && !o.fail_never) status = EXIT_FAIL;
    if (o.verbose && !o.quiet && !o.report_json)
        fprintf(stderr, "extract: %d converted, %d failed\n", n_ok, n_fail);
done:
#ifndef EXTRACT_NO_GGUF
    ux_tok_close(o.tokenizer);
#endif
    sv_free(&sources);
    sv_free(&files);
    sv_free(&used);
    return status;
}
