/*
 * bricks.c - Clay package manager (Bricks)
 *
 * Parses brick.json manifests and implements bricks subcommands:
 *   clay bricks init
 *   clay bricks add <url>
 *   clay bricks install
 *   clay bricks update
 *   clay bricks list
 *   clay bricks remove <name>
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#include <dirent.h>
#endif
#ifdef _MSC_VER
#define strdup _strdup
#endif
#include "bricks.h"
#include "semver.h"
#include "version.h"
#include "cJSON.h"
#include "clay.h"     /* clay_process_call, clay_file_remove_tree */
#ifdef _WIN32
#include <io.h>
#define isatty _isatty
#define fileno _fileno
#endif

/* --- Colour on a terminal (not with NO_COLOR set, nor when piped) --- */

int clay_stdout_is_terminal(void);                       /* runtime: file.c */

static int g_brick_color = 0;      /* set by brick_command */

static void brick_color_init(void) {
    const char *no = getenv("NO_COLOR");
    g_brick_color = !(no && *no) && clay_stdout_is_terminal();
}

/* an ANSI style ("1" bold, "2" dim, "32" green, ...), or "" without colour */
#define BC(code) (g_brick_color ? "\033[" code "m" : "")
#define BC_OFF BC("0")

/* A brick install or update moved to another commit: this stands out */
static void print_moved(const char *name, const char *before, const char *after) {
    printf("  %s%s%s: %s%.7s%s -> %s%.7s%s\n", BC("1;36"), name, BC_OFF,
           BC("2"), before[0] ? before : "?", BC_OFF,
           BC("1;32"), after[0] ? after : "?", BC_OFF);
}

/* Every git command bricks runs: only https and ssh, for the dependencies
 * and for the submodules they bring (git passes -c on to the git commands it
 * starts itself), so no http (readable and changeable on the way), git://,
 * file:// or ext:: URL in a third-party .gitmodules is followed. A
 * protocol.<name>.allow in the user's own git config still wins, for a local
 * mirror say. */
#define GIT_ARGS "git", "-c", "protocol.allow=never", "-c", "protocol.https.allow=always", \
                 "-c", "protocol.ssh.allow=always"
#define GIT_NARGS 7

/* git and the directory removals run without a shell: git through
 * clay_process_call with an argument list, removal by clay_file_remove_tree
 * (which doesn't follow links), so nothing is quoted and nothing in a name
 * can be read as shell syntax. */

/* argv for git, then pre1 and pre2 (if given; "-C", dir say) and the
 * arguments from first on, up to a NULL; argv has room for 32 */
static void git_argv(const char **argv, const char *pre1, const char *pre2,
                     const char *first, va_list ap) {
    static const char *const prefix[] = { GIT_ARGS };
    int n = 0;
    for (; n < GIT_NARGS; n++) argv[n] = prefix[n];
    if (pre1) argv[n++] = pre1;
    if (pre2) argv[n++] = pre2;
    for (const char *a = first; a && n < 31; a = va_arg(ap, const char *)) argv[n++] = a;
    argv[n] = NULL;
}

/* Run git with these arguments (end them with NULL), its output going to
 * ours; its exit code (127 if it could not be started) */
static int run_git(const char *first, ...) {
    const char *argv[32];
    va_list ap;
    va_start(ap, first);
    git_argv(argv, NULL, NULL, first, ap);
    va_end(ap);
    char why[256];
    int rc = clay_process_call(argv, NULL, 0, why, sizeof(why));
    if (rc < 0) {
        fprintf(stderr, "  error: cannot run git (%s)\n", why);
        return 127;
    }
    return rc;
}

/* Delete a directory and everything in it: 1 if it was removed */
static int remove_dir(const char *path) {
    return clay_file_remove_tree(path) > 0;
}

/* --- Input validation ---
 *
 * Brick names, URLs and refs come from brick.json files — including the
 * manifests of transitively-installed bricks, i.e. third-party content — and
 * become git arguments (git clone / checkout) and filesystem paths. Restrict them to a conservative character set so they can
 * never break out of the quoted arguments or escape the bricks/ directory.
 */

/* One or more path segments of [A-Za-z0-9._-]; '/' separates segments when
 * allow_slash is set. Rejects empty segments, "." / ".." segments, and a
 * leading '-' (which git would read as an option). */
static int brick_safe_path(const char *s, int allow_slash) {
    if (!s || !*s || *s == '-' || *s == '/') return 0;
    const char *seg = s;
    for (const char *c = s; ; c++) {
        if (*c == '/' || *c == '\0') {
            size_t len = (size_t)(c - seg);
            if (len == 0) return 0;
            if (len == 1 && seg[0] == '.') return 0;
            if (len == 2 && seg[0] == '.' && seg[1] == '.') return 0;
            if (*c == '\0') return 1;
            if (!allow_slash) return 0;
            seg = c + 1;
            continue;
        }
        char ch = *c;
        int ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                 (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
        if (!ok) return 0;
    }
}

/* A dependency URL: [https://]host/owner/repo[/subpath][@ref] where every
 * part is a safe path (host may also contain ':' for a port). Not http://:
 * code fetched that way can be changed on its way. */
static int brick_safe_url(const char *url) {
    if (!url || !*url) return 0;
    const char *p = url;
    if (strncmp(p, "https://", 8) == 0) p += 8;

    char tmp[BRICK_MAX_PATH];
    size_t n = strlen(p);
    if (n >= sizeof(tmp)) return 0;
    memcpy(tmp, p, n + 1);

    char *at = strchr(tmp, '@');
    if (at) {
        *at = '\0';
        if (!brick_safe_path(at + 1, 1)) return 0;   /* ref: tag, branch or SHA */
    }
    /* host[:port] */
    char *slash = strchr(tmp, '/');
    if (!slash) return 0;
    *slash = '\0';
    char *colon = strchr(tmp, ':');
    if (colon) {
        *colon = '\0';
        for (const char *c = colon + 1; *c; c++)
            if (*c < '0' || *c > '9') return 0;
        if (!colon[1]) return 0;
    }
    if (!brick_safe_path(tmp, 0)) return 0;
    /* owner/repo[/subpath] */
    return brick_safe_path(slash + 1, 1);
}

/* --- Minimal JSON-subset parser for brick.json --- */

/* Skip whitespace */
static const char *skip_ws(const char *s) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    return s;
}

/* Parse a JSON string (no escape handling needed for our simple format).
 * Returns pointer past closing quote, or NULL on error. */
static const char *parse_string(const char *s, char *out, size_t out_sz) {
    if (*s != '"') return NULL;
    s++;
    size_t i = 0;
    while (*s && *s != '"') {
        if (*s == '\\' && *(s + 1)) {
            s++; /* skip escaped char */
        }
        if (i < out_sz - 1) out[i++] = *s;
        s++;
    }
    out[i] = '\0';
    if (*s == '"') s++;
    return s;
}

/* The options a native brick's flags may be: macros, include and library
 * paths, libraries, optimization, debug info, the C standard, -f and -m code
 * generation options and warnings (-Wl, passes linker options). Others, and
 * -fplugin= or a linker plugin, could bring in code from outside the
 * brick's sources (-B, -specs=, -include, -Xlinker...), so reading the
 * sources wouldn't show everything the brick runs. */
static int brick_flag_allowed(const char *flag) {
    static const char *const allowed[] = {
        "-D", "-U", "-I", "-L", "-l", "-O", "-g", "-std=", "-f", "-m", "-W", "-pthread", NULL
    };
    int ok = 0;
    for (int i = 0; allowed[i]; i++)
        if (strncmp(flag, allowed[i], strlen(allowed[i])) == 0) { ok = 1; break; }
    if (!ok) return 0;
    if (strncmp(flag, "-fplugin", 8) == 0) return 0;
    if (strncmp(flag, "-Wa,", 4) == 0 || strncmp(flag, "-Wp,", 4) == 0) return 0;
    if (strncmp(flag, "-Wl,", 4) == 0 && strstr(flag, "plugin")) return 0;
    return 1;
}

int brick_safe_flag(const char *flag) {
    if (!flag || flag[0] != '-' || !flag[1]) return 0;
    if (!brick_flag_allowed(flag)) return 0;
    /* -I@/dir and -L@/dir name a directory inside the brick (see
     * brick_expand_flag): the "@/" is only accepted right after -I or -L */
    const char *c = flag;
    if ((flag[1] == 'I' || flag[1] == 'L') && flag[2] == '@' && flag[3] == '/') c = flag + 4;
    for (; *c; c++) {
        char ch = *c;
        int ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                 (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '=' ||
                 ch == '+' || ch == ',' || ch == '/' || ch == '-';
        if (!ok) return 0;
    }
    return 1;
}

/* A flag as it goes on the command line: -I@/dir becomes -I"<brick_dir>/dir" */
void brick_expand_flag(char *out, size_t sz, const char *flag, const char *brick_dir) {
    if ((flag[1] == 'I' || flag[1] == 'L') && flag[2] == '@' && flag[3] == '/')
        snprintf(out, sz, "-%c\"%s/%s\"", flag[1], brick_dir, flag + 4);
    else
        snprintf(out, sz, "%s", flag);
}

/* Skip any JSON value (string, number, literal, array or object) */
static const char *skip_value(const char *p) {
    p = skip_ws(p);
    if (*p == '"') {
        char discard[1024];
        return parse_string(p, discard, sizeof(discard));
    }
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') {
                char discard[1024];
                p = parse_string(p, discard, sizeof(discard));
                if (!p) return NULL;
                continue;
            }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') { depth--; if (depth == 0) return p + 1; }
            p++;
        }
        return NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']') p++;
    return p;
}

/* ["a", "b"] into out[][width]; returns the end, or NULL if malformed */
static const char *parse_string_array(const char *p, char *out, size_t width,
                                      int max, int *count) {
    p = skip_ws(p);
    if (*p != '[') return NULL;
    p = skip_ws(p + 1);
    while (*p && *p != ']') {
        if (*count >= max) return NULL;
        p = parse_string(p, out + (size_t)(*count) * width, width);
        if (!p) return NULL;
        (*count)++;
        p = skip_ws(p);
        if (*p == ',') p = skip_ws(p + 1);
    }
    return *p == ']' ? p + 1 : NULL;
}

/* The platform a brick is built on: macos, windows or linux (any other Unix) */
static const char *host_platform(void) {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

/* "native": { ... } — validated, since it ends up on a compiler command line */
static const char *parse_native(const char *p, BrickNative *nb) {
    p = skip_ws(p);
    if (*p != '{') return NULL;
    p = skip_ws(p + 1);
    while (p && *p && *p != '}') {
        char key[64] = "";
        p = parse_string(p, key, sizeof(key));
        if (!p) return NULL;
        p = skip_ws(p);
        if (*p != ':') return NULL;
        p = skip_ws(p + 1);
        /* "cflags-macos", "libs-linux", "sources-windows": what a platform
         * adds to the plain lists; other platforms' entries are skipped */
        char *dash = strchr(key, '-');
        if (dash) {
            if (strcmp(dash + 1, host_platform()) == 0) *dash = '\0';
            else {
                p = skip_value(p);
                if (!p) return NULL;
                p = skip_ws(p);
                if (*p == ',') p = skip_ws(p + 1);
                continue;
            }
        }
        if (strcmp(key, "plugin") == 0) {
            p = parse_string(p, nb->plugin, sizeof(nb->plugin));
            if (p && !brick_safe_path(nb->plugin, 0)) {
                fprintf(stderr, "error: brick.json: bad native plugin name \"%s\"\n", nb->plugin);
                return NULL;
            }
        } else if (strcmp(key, "sources") == 0) {
            p = parse_string_array(p, &nb->sources[0][0], BRICK_MAX_PATH, BRICK_MAX_NATIVE, &nb->source_count);
            for (int i = 0; p && i < nb->source_count; i++)
                if (!brick_safe_path(nb->sources[i], 1)) {
                    fprintf(stderr, "error: brick.json: bad native source \"%s\"\n", nb->sources[i]);
                    return NULL;
                }
        } else if (strcmp(key, "cflags") == 0 || strcmp(key, "libs") == 0) {
            int is_c = key[0] == 'c';
            char (*arr)[BRICK_MAX_FLAG] = is_c ? nb->cflags : nb->libs;
            int *count = is_c ? &nb->cflag_count : &nb->lib_count;
            p = parse_string_array(p, &arr[0][0], BRICK_MAX_FLAG, BRICK_MAX_NATIVE, count);
            for (int i = 0; p && i < *count; i++)
                if (!brick_safe_flag(arr[i])) {
                    fprintf(stderr, "error: brick.json: rejecting native flag \"%s\" "
                            "(a flag is one of -D -U -I -L -l -O -g -std= -f -m -W -pthread, "
                            "with no spaces, quotes or shell characters)\n",
                            arr[i]);
                    return NULL;
                }
        } else {
            p = skip_value(p);
        }
        if (!p) return NULL;
        p = skip_ws(p);
        if (*p == ',') p = skip_ws(p + 1);
    }
    if (p && nb->plugin[0] && nb->source_count == 0) {
        fprintf(stderr, "error: brick.json: native plugin \"%s\" has no sources\n", nb->plugin);
        return NULL;
    }
    return (p && *p == '}') ? p + 1 : NULL;
}

/* Parse brick.json content into a BrickManifest */
static int parse_manifest(const char *json, BrickManifest *m) {
    memset(m, 0, sizeof(*m));
    const char *p = skip_ws(json);
    if (*p != '{') return -1;
    p = skip_ws(p + 1);

    while (*p && *p != '}') {
        /* Parse key */
        char key[128] = "";
        p = parse_string(p, key, sizeof(key));
        if (!p) return -1;
        p = skip_ws(p);
        if (*p != ':') return -1;
        p = skip_ws(p + 1);

        if (strcmp(key, "name") == 0) {
            p = parse_string(p, m->name, sizeof(m->name));
        } else if (strcmp(key, "version") == 0) {
            p = parse_string(p, m->version, sizeof(m->version));
        } else if (strcmp(key, "clay") == 0) {
            p = parse_string(p, m->clay, sizeof(m->clay));
        } else if (strcmp(key, "description") == 0) {
            p = parse_string(p, m->description, sizeof(m->description));
        } else if (strcmp(key, "deprecated") == 0) {
            p = parse_string(p, m->deprecated, sizeof(m->deprecated));
            /* shown on the terminal: no control characters (escapes) */
            size_t k = 0;
            for (const char *c = m->deprecated; *c; c++)
                if ((unsigned char)*c >= 32 && *c != 127) m->deprecated[k++] = *c;
            m->deprecated[k] = '\0';
        } else if (strcmp(key, "main") == 0) {
            p = parse_string(p, m->main_file, sizeof(m->main_file));
        } else if (strcmp(key, "deps") == 0) {
            /* Parse deps object */
            if (*p != '{') return -1;
            p = skip_ws(p + 1);
            while (*p && *p != '}') {
                if (m->dep_count >= BRICK_MAX_DEPS) return -1;
                BrickDep *dep = &m->deps[m->dep_count];
                p = parse_string(p, dep->name, sizeof(dep->name));
                if (!p) return -1;
                p = skip_ws(p);
                if (*p != ':') return -1;
                p = skip_ws(p + 1);
                p = parse_string(p, dep->url, sizeof(dep->url));
                if (!p) return -1;
                if (strncmp(dep->url, "http://", 7) == 0) {
                    fprintf(stderr, "error: brick.json: dependency \"%s\" is fetched over "
                            "http (%s); bricks come over https only\n", dep->name, dep->url);
                    return -1;
                }
                if (!brick_safe_path(dep->name, 1) || !brick_safe_url(dep->url)) {
                    fprintf(stderr, "error: brick.json: rejecting unsafe dependency "
                            "\"%s\": \"%s\" (names and URLs may only contain "
                            "letters, digits, '.', '_', '-', '/' and an optional @ref)\n",
                            dep->name, dep->url);
                    return -1;
                }
                m->dep_count++;
                p = skip_ws(p);
                if (*p == ',') p = skip_ws(p + 1);
            }
            if (*p == '}') p++;
        } else if (strcmp(key, "native") == 0) {
            p = parse_native(p, &m->native);
        } else {
            p = skip_value(p);      /* unknown key (any JSON value) */
        }
        if (!p) return -1;
        p = skip_ws(p);
        if (*p == ',') p = skip_ws(p + 1);
    }
    return 0;
}

int brick_parse(const char *path, BrickManifest *out) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf) { fclose(f); return -1; }
    size_t n = fread(buf, 1, (size_t)len, f);
    buf[n] = '\0';
    fclose(f);
    int rc = parse_manifest(buf, out);
    free(buf);
    return rc == 0 ? 0 : -2;  /* -1: file missing, -2: invalid manifest */
}

int brick_write(const char *path, const BrickManifest *m) {
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fprintf(f, "{\n");
    fprintf(f, "  \"name\": \"%s\",\n", m->name);
    fprintf(f, "  \"version\": \"%s\",\n", m->version);
    fprintf(f, "  \"description\": \"%s\",\n", m->description);
    fprintf(f, "  \"main\": \"%s\",\n", m->main_file);
    fprintf(f, "  \"deps\": {");
    for (int i = 0; i < m->dep_count; i++) {
        fprintf(f, "%s\n    \"%s\": \"%s\"",
                i > 0 ? "," : "", m->deps[i].name, m->deps[i].url);
    }
    if (m->dep_count > 0) fprintf(f, "\n  ");
    fprintf(f, "}");
    const BrickNative *nb = &m->native;
    if (nb->plugin[0]) {
        fprintf(f, ",\n  \"native\": {\n    \"plugin\": \"%s\",\n    \"sources\": [", nb->plugin);
        for (int i = 0; i < nb->source_count; i++)
            fprintf(f, "%s\"%s\"", i ? ", " : "", nb->sources[i]);
        fprintf(f, "],\n    \"cflags\": [");
        for (int i = 0; i < nb->cflag_count; i++)
            fprintf(f, "%s\"%s\"", i ? ", " : "", nb->cflags[i]);
        fprintf(f, "],\n    \"libs\": [");
        for (int i = 0; i < nb->lib_count; i++)
            fprintf(f, "%s\"%s\"", i ? ", " : "", nb->libs[i]);
        fprintf(f, "]\n  }");
    }
    fprintf(f, "\n}\n");
    fclose(f);
    return 0;
}

/* Update the "deps" of an existing brick.json and nothing else: the other
 * fields (name, license, ...), the native section with its per-platform lists,
 * the key order and the formatting stay as they are. A file without "deps"
 * gets one added after its last field. Returns 0, or -1 if the file can't be
 * read, isn't a JSON object or can't be written. */
static int brick_save_deps(const char *path, const BrickManifest *m) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long flen = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = flen < 0 ? NULL : (char *)malloc((size_t)flen + 1);
    if (!buf) { fclose(f); return -1; }
    size_t len = fread(buf, 1, (size_t)flen, f);
    buf[len] = '\0';
    fclose(f);

    /* find the value of the top-level "deps", and the object's closing brace */
    const char *p = skip_ws(buf);
    const char *vstart = NULL, *vend = NULL, *key_at = NULL;
    if (*p != '{') { free(buf); return -1; }
    p = skip_ws(p + 1);
    while (p && *p && *p != '}') {
        const char *kstart = p;
        char key[128] = "";
        p = parse_string(p, key, sizeof(key));
        if (!p) break;
        p = skip_ws(p);
        if (*p != ':') { p = NULL; break; }
        p = skip_ws(p + 1);
        const char *vs = p;
        p = skip_value(p);
        if (!p) break;
        if (strcmp(key, "deps") == 0 && !vstart) { vstart = vs; vend = p; key_at = kstart; }
        p = skip_ws(p);
        if (*p == ',') p = skip_ws(p + 1);
    }
    if (!p || *p != '}') { free(buf); return -1; }
    const char *close = p;

    /* line ends and indentation as the file has them */
    const char *nl = "\n";
    for (size_t i = 0; i < len; i++)
        if (buf[i] == '\n') { if (i > 0 && buf[i - 1] == '\r') nl = "\r\n"; break; }
    char indent[32] = "  ";
    if (key_at) {
        const char *ls = key_at;
        while (ls > buf && ls[-1] != '\n' && (ls[-1] == ' ' || ls[-1] == '\t')) ls--;
        if (ls == buf || ls[-1] == '\n') {
            size_t n = (size_t)(key_at - ls);
            if (n < sizeof(indent) - 3) { memcpy(indent, ls, n); indent[n] = '\0'; }
        }
    }

    /* the new "deps" object */
    size_t cap = 256;
    for (int i = 0; i < m->dep_count; i++)
        cap += strlen(m->deps[i].name) + strlen(m->deps[i].url) + 2 * strlen(indent) + 16;
    char *deps = (char *)malloc(cap + 2 * strlen(nl));
    if (!deps) { free(buf); return -1; }
    size_t n = 0;
    n += (size_t)snprintf(deps + n, cap - n, "{");
    for (int i = 0; i < m->dep_count; i++)
        n += (size_t)snprintf(deps + n, cap - n, "%s%s%s  \"%s\": \"%s\"",
                              i > 0 ? "," : "", nl, indent, m->deps[i].name, m->deps[i].url);
    if (m->dep_count > 0) n += (size_t)snprintf(deps + n, cap - n, "%s%s", nl, indent);
    n += (size_t)snprintf(deps + n, cap - n, "}");

    FILE *out = fopen(path, "wb");
    if (!out) { free(deps); free(buf); return -1; }
    if (vstart) {
        fwrite(buf, 1, (size_t)(vstart - buf), out);
        fwrite(deps, 1, n, out);
        fputs(vend, out);
    } else {
        const char *q = close;
        while (q > buf && (q[-1] == ' ' || q[-1] == '\t' || q[-1] == '\n' || q[-1] == '\r')) q--;
        int comma = q[-1] != '{' && q[-1] != ',';
        fwrite(buf, 1, (size_t)(q - buf), out);
        fprintf(out, "%s%s%s\"deps\": ", comma ? "," : "", nl, indent);
        fwrite(deps, 1, n, out);
        fputs(q, out);
    }
    int rc = fclose(out) == 0 ? 0 : -1;
    free(deps);
    free(buf);
    return rc;
}

/* --- Lockfile support --- */

#define BRICK_LOCK_VERSION 1
#define BRICK_LOCK_FILE "brick.lock"

/* Forward declarations for functions used by lockfile code */
static void split_url_parts(const char *url,
                             char *clone_url, size_t url_sz,
                             char *subpath, size_t sub_sz,
                             char *ref, size_t ref_sz);
static void url_to_repo_name(const char *url, char *name, size_t sz);
static void dep_repo_dir(const char *url, const char *name, char *out, size_t sz);

/* Every dependency installed, the project's own and theirs: one entry each */
#define BRICK_MAX_LOCKED (BRICK_MAX_DEPS * 4)

typedef struct {
    char name[BRICK_MAX_NAME];
    char url[BRICK_MAX_PATH];
    char version[64];
    char resolved[128]; /* git commit SHA or empty for local */
    char parent[BRICK_MAX_NAME]; /* "dependency_of": the brick that needs it,
                                  * "" for one of the project's own */
} BrickLockEntry;

typedef struct {
    int lockfile_version;
    BrickLockEntry entries[BRICK_MAX_LOCKED];
    int entry_count;
} BrickLock;

/* Parse a brick.lock file. Returns 0 on success, -1 on error. */
static int parse_lock(const char *json, BrickLock *lock) {
    memset(lock, 0, sizeof(*lock));
    lock->lockfile_version = 0;
    const char *p = skip_ws(json);
    if (*p != '{') return -1;
    p = skip_ws(p + 1);

    while (*p && *p != '}') {
        char key[128] = "";
        p = parse_string(p, key, sizeof(key));
        if (!p) return -1;
        p = skip_ws(p);
        if (*p != ':') return -1;
        p = skip_ws(p + 1);

        if (strcmp(key, "lockfile_version") == 0) {
            /* Parse integer */
            lock->lockfile_version = (int)strtol(p, (char **)&p, 10);
        } else if (strcmp(key, "locked") == 0) {
            if (*p != '{') return -1;
            p = skip_ws(p + 1);
            while (*p && *p != '}') {
                if (lock->entry_count >= BRICK_MAX_LOCKED) return -1;
                BrickLockEntry *e = &lock->entries[lock->entry_count];
                p = parse_string(p, e->name, sizeof(e->name));
                if (!p) return -1;
                p = skip_ws(p);
                if (*p != ':') return -1;
                p = skip_ws(p + 1);
                /* Parse entry object */
                if (*p != '{') return -1;
                p = skip_ws(p + 1);
                while (*p && *p != '}') {
                    char ekey[64] = "";
                    p = parse_string(p, ekey, sizeof(ekey));
                    if (!p) return -1;
                    p = skip_ws(p);
                    if (*p != ':') return -1;
                    p = skip_ws(p + 1);
                    if (strcmp(ekey, "url") == 0) {
                        p = parse_string(p, e->url, sizeof(e->url));
                    } else if (strcmp(ekey, "version") == 0) {
                        p = parse_string(p, e->version, sizeof(e->version));
                    } else if (strcmp(ekey, "resolved") == 0) {
                        p = parse_string(p, e->resolved, sizeof(e->resolved));
                    } else if (strcmp(ekey, "dependency_of") == 0) {
                        p = parse_string(p, e->parent, sizeof(e->parent));
                    } else {
                        /* Skip unknown value */
                        if (*p == '"') {
                            char discard[1024];
                            p = parse_string(p, discard, sizeof(discard));
                        } else {
                            while (*p && *p != ',' && *p != '}') p++;
                        }
                    }
                    if (!p) return -1;
                    p = skip_ws(p);
                    if (*p == ',') p = skip_ws(p + 1);
                }
                if (*p == '}') p++;
                lock->entry_count++;
                p = skip_ws(p);
                if (*p == ',') p = skip_ws(p + 1);
            }
            if (*p == '}') p++;
        } else {
            /* Skip unknown value */
            if (*p == '"') {
                char discard[1024];
                p = parse_string(p, discard, sizeof(discard));
            } else {
                while (*p && *p != ',' && *p != '}') p++;
            }
        }
        if (!p) return -1;
        p = skip_ws(p);
        if (*p == ',') p = skip_ws(p + 1);
    }
    return 0;
}

static int bricks_read_lock(BrickLock *lock) {
    FILE *f = fopen(BRICK_LOCK_FILE, "r");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf) { fclose(f); return -1; }
    size_t n = fread(buf, 1, (size_t)len, f);
    buf[n] = '\0';
    fclose(f);
    int rc = parse_lock(buf, lock);
    free(buf);
    return rc;
}

static int bricks_has_lock(void) {
    struct stat st;
    return stat(BRICK_LOCK_FILE, &st) == 0;
}

/* Run `git -C <dir> <args...>` (end the arguments with NULL) and keep the
 * first line of its output. Returns 0 on success, -1 if git failed or
 * printed nothing. */
static int git_output(const char *dir, char *out, size_t out_sz, const char *first, ...) {
    const char *argv[32];
    va_list ap;
    va_start(ap, first);
    git_argv(argv, "-C", dir, first, ap);
    va_end(ap);
    int rc = clay_process_call(argv, out, out_sz, NULL, 0);
    out[strcspn(out, "\r\n")] = '\0';
    return (rc == 0 && out[0] != '\0') ? 0 : -1;
}

/* Get the resolved git commit SHA for a dependency directory.
 * Returns 0 on success, -1 if not a git repo or error. */
static int get_dep_resolved(const char *dep_dir, char *out, size_t out_sz) {
    return git_output(dep_dir, out, out_sz, "rev-parse", "HEAD", NULL);
}

/* One entry of brick.lock: the commit checked out for a dependency, and the
 * brick that needs it (parent; "" for one of the project's own) */
static void lock_write_entry(FILE *f, int *count, const char *url, const char *name,
                             const char *parent) {
    char clone_url[BRICK_MAX_PATH], subpath[BRICK_MAX_PATH], ref[256];
    split_url_parts(url, clone_url, sizeof(clone_url),
                    subpath, sizeof(subpath), ref, sizeof(ref));

    /* Determine the git directory for this dep */
    char git_dir[BRICK_MAX_PATH];
    dep_repo_dir(url, name, git_dir, sizeof(git_dir));

    /* Try to resolve commit SHA */
    char resolved[128] = "";
    get_dep_resolved(git_dir, resolved, sizeof(resolved));

    fprintf(f, "%s\n    \"%s\": {\n", *count > 0 ? "," : "", name);
    fprintf(f, "      \"url\": \"%s\",\n", url);
    fprintf(f, "      \"version\": \"%s\",\n", ref[0] ? ref : "latest");
    if (parent[0]) {
        fprintf(f, "      \"resolved\": \"%s\",\n", resolved);
        fprintf(f, "      \"dependency_of\": \"%s\"\n", parent);
    } else {
        fprintf(f, "      \"resolved\": \"%s\"\n", resolved);
    }
    fprintf(f, "    }");
    (*count)++;
}

static int brick_mark_visited(const char *name);
static void brick_reset_visited(void);
static void brick_install_dir(const char *url, const char *name, char *out, size_t sz);

/* The dependencies of the installed brick (url, name), in the order install
 * reaches them: a brick's own first, then theirs (so a name's entry is the
 * one that was installed) */
static void lock_write_deps(FILE *f, int *count, const char *url, const char *name) {
    char manifest[BRICK_MAX_PATH + 16];
    char dir[BRICK_MAX_PATH];
    brick_install_dir(url, name, dir, sizeof(dir));
    snprintf(manifest, sizeof(manifest), "%s/brick.json", dir);
    BrickManifest sub;
    if (brick_parse(manifest, &sub) != 0) return;
    int fresh[BRICK_MAX_DEPS];
    for (int i = 0; i < sub.dep_count; i++) {
        fresh[i] = brick_mark_visited(sub.deps[i].name);
        if (fresh[i]) lock_write_entry(f, count, sub.deps[i].url, sub.deps[i].name, name);
    }
    for (int i = 0; i < sub.dep_count; i++)
        if (fresh[i]) lock_write_deps(f, count, sub.deps[i].url, sub.deps[i].name);
}

/* Write brick.lock: the commit of every dependency installed, the project's
 * own and, marked "dependency_of", theirs */
static void bricks_write_lock(const BrickManifest *m) {
    FILE *f = fopen(BRICK_LOCK_FILE, "w");
    if (!f) {
        fprintf(stderr, "warning: could not write %s\n", BRICK_LOCK_FILE);
        return;
    }

    fprintf(f, "{\n");
    fprintf(f, "  \"lockfile_version\": %d,\n", BRICK_LOCK_VERSION);
    fprintf(f, "  \"locked\": {");

    int count = 0;
    brick_reset_visited();
    for (int i = 0; i < m->dep_count; i++) {
        brick_mark_visited(m->deps[i].name);
        lock_write_entry(f, &count, m->deps[i].url, m->deps[i].name, "");
    }
    for (int i = 0; i < m->dep_count; i++)
        lock_write_deps(f, &count, m->deps[i].url, m->deps[i].name);
    brick_reset_visited();

    if (count > 0) fprintf(f, "\n  ");
    fprintf(f, "}\n}\n");
    fclose(f);
    printf("Wrote %s\n", BRICK_LOCK_FILE);
}

/* Check if the lock matches the current manifest.
 * Returns 1 if lock is up-to-date, 0 if not. */
static int bricks_lock_matches(const BrickManifest *m, const BrickLock *lock) {
    if (lock->lockfile_version != BRICK_LOCK_VERSION) return 0;
    /* the project's own entries (the others are its dependencies') */
    int own = 0;
    for (int j = 0; j < lock->entry_count; j++)
        if (!lock->entries[j].parent[0]) own++;
    if (own != m->dep_count) return 0;

    for (int i = 0; i < m->dep_count; i++) {
        int found = 0;
        for (int j = 0; j < lock->entry_count; j++) {
            if (!lock->entries[j].parent[0] &&
                strcmp(m->deps[i].name, lock->entries[j].name) == 0 &&
                strcmp(m->deps[i].url, lock->entries[j].url) == 0) {
                found = 1;
                break;
            }
        }
        if (!found) return 0;
    }
    return 1;
}

/* --- Subcommands --- */

/* snprintf for a name, URL or path that is clipped to its buffer when it is
 * too long, as strncpy clips them elsewhere in this file. (Formatting through
 * vsnprintf also says so to GCC, whose -Wformat-truncation reports a plain
 * snprintf that may clip.) */
static void clip_fmt(char *buf, size_t sz, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sz, fmt, ap);
    va_end(ap);
}

/* The entries of bricks/, to undo a failed `bricks add` */
#define BRICK_SNAP_MAX 512
typedef struct {
    char names[BRICK_SNAP_MAX][BRICK_MAX_NAME];
    int  count;
} BrickDirSnap;

static void brick_snap(BrickDirSnap *s) {
    s->count = 0;
#ifdef _WIN32
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA("bricks\\*", &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (strcmp(fd.cFileName, ".") && strcmp(fd.cFileName, "..") && s->count < BRICK_SNAP_MAX)
            clip_fmt(s->names[s->count++], BRICK_MAX_NAME, "%s", fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir("bricks");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && s->count < BRICK_SNAP_MAX)
            clip_fmt(s->names[s->count++], BRICK_MAX_NAME, "%s", e->d_name);
    closedir(d);
#endif
}

static int brick_snap_has(const BrickDirSnap *s, const char *name) {
    for (int i = 0; i < s->count; i++)
        if (strcmp(s->names[i], name) == 0) return 1;
    return 0;
}

/* Remove what a failed install added to bricks/ (anything not in `before`) */
static void brick_undo_install(const BrickDirSnap *before) {
    static BrickDirSnap after;
    brick_snap(&after);
    for (int i = 0; i < after.count; i++) {
        const char *name = after.names[i];
        if (brick_snap_has(before, name) || !brick_safe_path(name, 0)) continue;
        char path[BRICK_MAX_PATH];
        snprintf(path, sizeof(path), "bricks/%s", name);
        if (remove_dir(path)) fprintf(stderr, "  removed the partial install bricks/%s\n", name);
    }
}

static void make_dir(const char *path) {
#ifdef _WIN32
    _mkdir(path);
#else
    mkdir(path, 0755);
#endif
}

/* Split URL into clone URL and ref: "github.com/user/lib@v1.0" → "https://github.com/user/lib", "v1.0" */
static void split_url_ref(const char *url, char *clone_url, size_t url_sz,
                           char *ref, size_t ref_sz) {
    strncpy(clone_url, url, url_sz - 1);
    clone_url[url_sz - 1] = '\0';
    ref[0] = '\0';

    char *at = strchr(clone_url, '@');
    if (at) {
        strncpy(ref, at + 1, ref_sz - 1);
        ref[ref_sz - 1] = '\0';
        *at = '\0';
    }

    /* Prepend https:// if not already a full URL */
    if (strncmp(clone_url, "http://", 7) != 0 &&
        strncmp(clone_url, "https://", 8) != 0 &&
        strncmp(clone_url, "git@", 4) != 0) {
        char tmp[BRICK_MAX_PATH];
        snprintf(tmp, sizeof(tmp), "https://%s", clone_url);
        strncpy(clone_url, tmp, url_sz - 1);
    }
}

/*
 * Split a monorepo URL into repo URL, subpath, and ref.
 * "github.com/user/repo/sub/path@v1.0" →
 *   clone_url = "https://github.com/user/repo"
 *   subpath   = "sub/path"
 *   ref       = "v1.0"
 *
 * URL format: host/owner/repo[/subpath][@ref]
 * The first 3 slash-separated segments (after stripping protocol) are the repo.
 */
static void split_url_parts(const char *url,
                             char *clone_url, size_t url_sz,
                             char *subpath, size_t sub_sz,
                             char *ref, size_t ref_sz) {
    char tmp[BRICK_MAX_PATH];
    strncpy(tmp, url, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';

    /* Strip @ref */
    ref[0] = '\0';
    char *at = strchr(tmp, '@');
    if (at) {
        strncpy(ref, at + 1, ref_sz - 1);
        ref[ref_sz - 1] = '\0';
        *at = '\0';
    }

    /* Strip protocol prefix for segment counting */
    const char *path_start = tmp;
    const char *prefix = "";
    if (strncmp(tmp, "https://", 8) == 0) { path_start = tmp + 8; prefix = "https://"; }
    else if (strncmp(tmp, "http://", 7) == 0) { path_start = tmp + 7; prefix = "http://"; }
    else { prefix = "https://"; }

    /* Count 3 segments: host/owner/repo */
    int slashes = 0;
    const char *p = path_start;
    const char *repo_end = NULL;
    while (*p) {
        if (*p == '/') {
            slashes++;
            if (slashes == 3) { repo_end = p; break; }
        }
        p++;
    }

    subpath[0] = '\0';
    if (repo_end) {
        /* Have subpath after 3rd slash */
        size_t repo_len = (size_t)(repo_end - path_start);
        snprintf(clone_url, url_sz, "%s%.*s", prefix, (int)repo_len, path_start);
        if (*(repo_end + 1)) {
            strncpy(subpath, repo_end + 1, sub_sz - 1);
            subpath[sub_sz - 1] = '\0';
        }
    } else {
        /* No subpath — simple repo URL */
        clip_fmt(clone_url, url_sz, "%s%s", prefix, path_start);
    }
}

/* Extract repo name from URL path (3rd segment): "github.com/user/my-repo/..." → "my-repo" */
static void url_to_repo_name(const char *url, char *name, size_t sz) {
    char tmp[BRICK_MAX_PATH];
    strncpy(tmp, url, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    char *at = strchr(tmp, '@');
    if (at) *at = '\0';

    /* Strip protocol */
    const char *p = tmp;
    if (strncmp(p, "https://", 8) == 0) p += 8;
    else if (strncmp(p, "http://", 7) == 0) p += 7;

    /* Find 3rd segment (repo name) = between 2nd and 3rd slash */
    int slashes = 0;
    const char *seg_start = NULL;
    const char *seg_end = NULL;
    for (const char *c = p; *c; c++) {
        if (*c == '/') {
            slashes++;
            if (slashes == 2) seg_start = c + 1;
            if (slashes == 3) { seg_end = c; break; }
        }
    }
    if (seg_start && !seg_end) seg_end = p + strlen(p);
    if (seg_start && seg_end > seg_start) {
        size_t len = (size_t)(seg_end - seg_start);
        if (len >= sz) len = sz - 1;
        memcpy(name, seg_start, len);
        name[len] = '\0';
    } else {
        /* Fallback: last segment */
        const char *last = strrchr(tmp, '/');
        strncpy(name, last ? last + 1 : tmp, sz - 1);
        name[sz - 1] = '\0';
    }
}

/* Extract brick name from URL.
 * Simple: "github.com/user/my-lib@v1.0" → "my-lib"
 * Monorepo: "github.com/user/stdlib/match@v1.0" → "stdlib/match" */
static void url_to_name(const char *url, char *name, size_t sz) {
    char clone_url[BRICK_MAX_PATH], subpath[BRICK_MAX_PATH], ref[256];
    split_url_parts(url, clone_url, sizeof(clone_url),
                    subpath, sizeof(subpath), ref, sizeof(ref));

    if (subpath[0]) {
        /* Monorepo: name = repo-name/subpath */
        char repo[BRICK_MAX_NAME];
        url_to_repo_name(url, repo, sizeof(repo));
        clip_fmt(name, sz, "%s/%s", repo, subpath);
    } else {
        /* Simple: last segment of URL */
        char tmp[BRICK_MAX_PATH];
        strncpy(tmp, url, sizeof(tmp) - 1);
        tmp[sizeof(tmp) - 1] = '\0';
        char *at = strchr(tmp, '@');
        if (at) *at = '\0';
        const char *last = strrchr(tmp, '/');
        if (last) last++;
        else last = tmp;
        strncpy(name, last, sz - 1);
        name[sz - 1] = '\0';
    }
}

/* The directory holding a dependency's git checkout. A dependency's name is
 * its import path, so the name decides where it lives, not the repository:
 * a single brick "json" is bricks/json, and a monorepo sub-brick "std/json"
 * lives in the checkout bricks/std, whatever the repository is called. A
 * monorepo name without a slash falls back to the repository's name. */
static void dep_repo_dir(const char *url, const char *name, char *out, size_t sz) {
    char clone_url[BRICK_MAX_PATH], subpath[BRICK_MAX_PATH], ref[256];
    split_url_parts(url, clone_url, sizeof(clone_url),
                    subpath, sizeof(subpath), ref, sizeof(ref));
    const char *slash = strchr(name, '/');
    if (!subpath[0]) {
        snprintf(out, sz, "bricks/%s", name);
    } else if (slash) {
        snprintf(out, sz, "bricks/%.*s", (int)(slash - name), name);
    } else {
        char repo_name[BRICK_MAX_NAME];
        url_to_repo_name(url, repo_name, sizeof(repo_name));
        snprintf(out, sz, "bricks/%s", repo_name);
    }
}

/* Compare two git URLs ignoring the protocol, a trailing ".git" and '/' */
static int same_repo_url(const char *a, const char *b) {
    const char *ua[2] = { a, b };
    char norm[2][BRICK_MAX_PATH];
    for (int k = 0; k < 2; k++) {
        const char *p = ua[k];
        if (strncmp(p, "https://", 8) == 0) p += 8;
        else if (strncmp(p, "http://", 7) == 0) p += 7;
        strncpy(norm[k], p, BRICK_MAX_PATH - 1);
        norm[k][BRICK_MAX_PATH - 1] = '\0';
        size_t n = strlen(norm[k]);
        while (n > 0 && norm[k][n-1] == '/') norm[k][--n] = '\0';
        if (n > 4 && strcmp(norm[k] + n - 4, ".git") == 0) norm[k][n-4] = '\0';
    }
    return strcmp(norm[0], norm[1]) == 0;
}

/* An existing checkout at `dir` must come from `clone_url`: two different
 * repositories installed under the same name would otherwise share it.
 * Returns 0 if it matches (or its origin can't be read), -1 on a clash. */
static int check_repo_origin(const char *dir, const char *clone_url, const char *name) {
    char origin[BRICK_MAX_PATH];
    if (git_output(dir, origin, sizeof(origin), "config", "--get", "remote.origin.url", NULL) != 0)
        return 0;
    if (same_repo_url(origin, clone_url)) return 0;
    fprintf(stderr, "  error: %s is already installed from %s, not %s\n"
                    "         (give one of them another name: clay bricks add <url> <name>)\n",
            dir, origin, clone_url);
    (void)name;
    return -1;
}

/* Lock file consulted by install_dep() to pin each dependency to the commit
 * recorded in brick.lock (set by cmd_install when a matching lock exists). */
static const BrickLock *g_install_lock = NULL;

/* Names already visited during this install — guards against dependency
 * cycles — with the URL each was installed from and the brick that asked for
 * it ("" for the project; both "" when not known) */
#define BRICK_MAX_VISITED (BRICK_MAX_DEPS * 4)
static char g_visited[BRICK_MAX_VISITED][BRICK_MAX_NAME];
static char g_visited_url[BRICK_MAX_VISITED][BRICK_MAX_PATH];
static char g_visited_by[BRICK_MAX_VISITED][BRICK_MAX_NAME];
static int  g_visited_count = 0;

static void brick_reset_visited(void) { g_visited_count = 0; }

static int brick_visited_index(const char *name) {
    for (int i = 0; i < g_visited_count; i++)
        if (strcmp(g_visited[i], name) == 0) return i;
    return -1;
}

static int brick_was_visited(const char *name) { return brick_visited_index(name) >= 0; }

/* 1 the first time a name is seen in this run, 0 after */
static int brick_visit(const char *name, const char *url, const char *by) {
    if (brick_visited_index(name) >= 0) return 0;
    if (g_visited_count < BRICK_MAX_VISITED) {
        snprintf(g_visited[g_visited_count], BRICK_MAX_NAME, "%s", name);
        snprintf(g_visited_url[g_visited_count], BRICK_MAX_PATH, "%s", url);
        snprintf(g_visited_by[g_visited_count], BRICK_MAX_NAME, "%s", by);
        g_visited_count++;
    }
    return 1;
}

static int brick_mark_visited(const char *name) { return brick_visit(name, "", ""); }

/* `by` asks for `name` from `url`, but this run installed the name already,
 * from the URL the brick nearest the project gave. Say so when that isn't
 * what `by` pinned: it gets a version it didn't ask for. */
static void brick_warn_other_pin(const char *name, const char *url, const char *by) {
    int i = brick_visited_index(name);
    if (i < 0 || !g_visited_url[i][0] || strcmp(g_visited_url[i], url) == 0) return;
    char a[BRICK_MAX_PATH], b[BRICK_MAX_PATH], sa[BRICK_MAX_PATH], sb[BRICK_MAX_PATH];
    char ra[256], rb[256];
    split_url_parts(url, a, sizeof(a), sa, sizeof(sa), ra, sizeof(ra));
    split_url_parts(g_visited_url[i], b, sizeof(b), sb, sizeof(sb), rb, sizeof(rb));
    if (!ra[0] && strcmp(a, b) == 0 && strcmp(sa, sb) == 0) return;   /* any version will do */
    fprintf(stderr, "  warning: %s asks for %s as '%s'; using %s (from %s)\n",
            by[0] ? by : "this project", url, name, g_visited_url[i],
            g_visited_by[i][0] ? g_visited_by[i] : "this project");
}

/* Did another dependency installed in this run use the checkout `repo_dir`
 * (a repository of bricks)? Then that one put it at its commit. */
static int brick_repo_placed(const char *repo_dir, const char *name) {
    for (int i = 0; i < g_visited_count; i++) {
        if (!g_visited_url[i][0] || strcmp(g_visited[i], name) == 0) continue;
        char other[BRICK_MAX_PATH];
        dep_repo_dir(g_visited_url[i], g_visited[i], other, sizeof(other));
        if (strcmp(other, repo_dir) == 0) return 1;
    }
    return 0;
}

/* The locked commit SHA for the dependency (name, url), or NULL if not
 * locked. A name has one checkout, so its entry applies to any URL of the
 * same repository (one brick may pin it, another not). */
static const char *brick_locked_sha(const char *name, const char *url) {
    if (!g_install_lock) return NULL;
    for (int i = 0; i < g_install_lock->entry_count; i++) {
        const BrickLockEntry *e = &g_install_lock->entries[i];
        if (strcmp(e->name, name) != 0) continue;
        if (strcmp(e->url, url) != 0) {
            char a[BRICK_MAX_PATH], b[BRICK_MAX_PATH], sub[BRICK_MAX_PATH], ref[256];
            split_url_parts(e->url, a, sizeof(a), sub, sizeof(sub), ref, sizeof(ref));
            split_url_parts(url, b, sizeof(b), sub, sizeof(sub), ref, sizeof(ref));
            if (strcmp(a, b) != 0) continue;
        }
        size_t n = strlen(e->resolved);
        if (n < 7 || n > 64) return NULL;
        for (size_t k = 0; k < n; k++) {
            char c = e->resolved[k];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return NULL;
        }
        return e->resolved;
    }
    return NULL;
}

static int install_deps(const BrickDep *deps, int n, const char *by);
static int install_dep(const char *url, const char *name, const char *by);

/* Does this Clay satisfy the manifest's "clay" range? `who` names the brick
 * in the error ("" for the project's own brick.json). */
static int brick_clay_ok(const BrickManifest *m, const char *who) {
    if (!m->clay[0]) return 1;
    int r = semver_satisfies(CLAY_VERSION, m->clay);
    if (r == 1) return 1;
    if (r < 0)
        fprintf(stderr, "%serror: %s%sbrick.json has an invalid \"clay\" version range '%s'\n",
                who[0] ? "  " : "", who, who[0] ? "'s " : "", m->clay);
    else
        fprintf(stderr, "%serror: %s needs Clay %s, but this is Clay %s\n",
                who[0] ? "  " : "", who[0] ? who : "this project", m->clay, CLAY_VERSION);
    return 0;
}

/* Install the dependencies listed in <dir>/brick.json, if any */
static int install_subdeps(const char *dir, const char *name) {
    char sub_manifest[BRICK_MAX_PATH];
    snprintf(sub_manifest, sizeof(sub_manifest), "%s/brick.json", dir);
    BrickManifest sub;
    int prc = brick_parse(sub_manifest, &sub);
    if (prc == -1) return 0;               /* no manifest: nothing to do */
    if (prc != 0) {
        fprintf(stderr, "  error: invalid brick.json in %s\n", name);
        return -1;
    }
    if (!brick_clay_ok(&sub, name)) return -1;
    if (sub.deprecated[0])
        fprintf(stderr, "  warning: %s is deprecated: %s\n", name, sub.deprecated);
    int failed = 0;
    if (sub.dep_count > 0) {
        printf("  Installing dependencies of %s...\n", name);
        failed = install_deps(sub.deps, sub.dep_count, name);
    }
    return failed ? -1 : 0;
}

/* Check out `ref` (or the locked commit, which takes precedence) in `dir` */
/* Bring a brick's git submodules (e.g. a native brick's C library) to the
 * commits the checked-out revision records */
static void sync_submodules(const char *dir) {
    if (run_git("-C", dir, "submodule", "update", "--init", "--recursive", "--quiet", NULL) != 0)
        fprintf(stderr, "  warning: could not update the submodules of %s\n", dir);
}

/* Put the checkout at `dir` at the dependency's locked commit, else at the
 * URL's @ref; an unpinned one stays where it is. A pin that can't be
 * honoured is an error, never a warning: carrying on would run code nobody
 * chose (a tag moved, say, or a locked commit gone). An existing checkout
 * (fresh = 0) is checked too, so editing a pin in brick.json and installing
 * moves it. 0 if it was there already, 1 if it moved, -1 on an error. */
static int brick_checkout(const char *dir, const char *name, const char *url,
                          const char *ref, int fresh) {
    const char *target = brick_locked_sha(name, url);
    if (!target && ref[0]) target = ref;
    if (!target) return 0;
    char before[128] = "", want[128] = "", spec[512];
    if (!fresh) {
        get_dep_resolved(dir, before, sizeof(before));
        snprintf(spec, sizeof(spec), "%s^{commit}", target);
        int known = git_output(dir, want, sizeof(want), "rev-parse", "--verify", "--quiet", spec, NULL) == 0;
        if (known && before[0] && strcmp(before, want) == 0) return 0;
        if (!known) {
            /* a tag or commit this checkout hasn't seen: fetch it (how that
             * goes doesn't matter, the checkout below must work) */
            int rc = run_git("-C", dir, "fetch", "--quiet", "--tags", "origin", NULL);
            (void)rc;
        }
    }
    if (run_git("-C", dir, "checkout", "--quiet", target, NULL) != 0) {
        fprintf(stderr, "  error: could not check out '%s' for %s\n", target, name);
        return -1;
    }
    sync_submodules(dir);
    if (fresh) return 0;
    char after[128] = "";
    get_dep_resolved(dir, after, sizeof(after));
    print_moved(name, before, after);
    return 1;
}

/* Install one dependency, not its dependencies: 1 if it is there now, 0 if
 * this run reached it already (a cycle, or a name another brick chose
 * first), -1 on an error */
static int install_one(const char *url, const char *name, const char *by) {
    if (!brick_visit(name, url, by)) {         /* cycle or diamond: done already */
        brick_warn_other_pin(name, url, by);
        return 0;
    }

    char clone_url[BRICK_MAX_PATH], subpath[BRICK_MAX_PATH], ref[256];
    split_url_parts(url, clone_url, sizeof(clone_url),
                    subpath, sizeof(subpath), ref, sizeof(ref));

    if (subpath[0]) {
        /* Monorepo: one checkout (named by the dependency, see dep_repo_dir)
         * shared by its sub-bricks, each at its subpath */
        char repo_dest[BRICK_MAX_PATH];
        dep_repo_dir(url, name, repo_dest, sizeof(repo_dest));

        struct stat st;
        if (stat(repo_dest, &st) != 0) {
            /* Clone the repo (first sub-brick from this repo) */
            printf("  Cloning %s into %s...\n", clone_url, repo_dest);
            if (run_git("clone", "--quiet", "--recurse-submodules", clone_url, repo_dest, NULL) != 0) {
                fprintf(stderr, "  error: failed to clone %s\n", clone_url);
                return -1;
            }
            if (brick_checkout(repo_dest, name, url, ref, 1) < 0) return -1;
        } else if (check_repo_origin(repo_dest, clone_url, name) != 0) {
            return -1;
        } else if (!brick_repo_placed(repo_dest, name) &&
                   brick_checkout(repo_dest, name, url, ref, 0) < 0) {
            return -1;      /* (the first of its bricks this run decides its commit) */
        }

        /* Verify the sub-brick exists */
        char brick_dir[BRICK_MAX_PATH * 2];
        snprintf(brick_dir, sizeof(brick_dir), "%s/%s", repo_dest, subpath);
        struct stat st2;
        if (stat(brick_dir, &st2) != 0) {
            fprintf(stderr, "  error: sub-brick '%s' not found in %s\n",
                    subpath, clone_url);
            return -1;
        }

        /* The import path is the directory under bricks/ */
        const char *slash = strchr(name, '/');
        if (slash && strcmp(slash + 1, subpath) != 0)
            fprintf(stderr, "  warning: '%s' is installed at %s; import it as \"%s\"\n",
                    name, brick_dir, brick_dir + strlen("bricks/"));

        printf("  Installed %s\n", name);
        return 1;
    }

    /* Simple single-brick repo */
    char dest[BRICK_MAX_PATH];
    snprintf(dest, sizeof(dest), "bricks/%s", name);

    struct stat st;
    if (stat(dest, &st) == 0) {
        if (check_repo_origin(dest, clone_url, name) != 0) return -1;
        int moved = brick_checkout(dest, name, url, ref, 0);
        if (moved < 0) return -1;
        if (!moved) printf("  %s%s: already installed%s\n", BC("2"), name, BC_OFF);
        /* (its dependencies are still checked: an interrupted install can
         * leave the checkout without them) */
        return 1;
    }

    printf("  Installing %s from %s...\n", name, clone_url);
    if (run_git("clone", "--quiet", "--recurse-submodules", clone_url, dest, NULL) != 0) {
        fprintf(stderr, "  error: failed to clone %s\n", clone_url);
        return -1;
    }
    if (brick_checkout(dest, name, url, ref, 1) < 0) return -1;
    return 1;
}

/* Install a list of dependencies (a manifest's): each of them first, then
 * their dependencies, so a brick's own choice for a name (a pinned version,
 * say) wins over one further down. Returns how many failed. */
static int install_deps(const BrickDep *deps, int n, const char *by) {
    int state[BRICK_MAX_DEPS];
    int failed = 0;
    for (int i = 0; i < n; i++) {
        state[i] = install_one(deps[i].url, deps[i].name, by);
        if (state[i] < 0) failed++;
    }
    for (int i = 0; i < n; i++) {
        if (state[i] != 1) continue;
        char dir[BRICK_MAX_PATH];
        brick_install_dir(deps[i].url, deps[i].name, dir, sizeof(dir));
        if (install_subdeps(dir, deps[i].name) != 0) failed++;
    }
    return failed;
}

/* Install a dependency (one `by` asks for: "" for the project) and, in turn,
 * its dependencies. Returns 0 on success. */
static int install_dep(const char *url, const char *name, const char *by) {
    static BrickDep d;
    snprintf(d.url, sizeof(d.url), "%s", url);
    snprintf(d.name, sizeof(d.name), "%s", name);
    return install_deps(&d, 1, by) ? -1 : 0;
}

/* Directory a dependency is installed into (bricks/<name> or <checkout>/<sub>) */
static void brick_install_dir(const char *url, const char *name, char *out, size_t sz) {
    char clone_url[BRICK_MAX_PATH], subpath[BRICK_MAX_PATH], ref[256];
    split_url_parts(url, clone_url, sizeof(clone_url),
                    subpath, sizeof(subpath), ref, sizeof(ref));
    char repo_dir[BRICK_MAX_PATH];
    dep_repo_dir(url, name, repo_dir, sizeof(repo_dir));
    if (subpath[0]) clip_fmt(out, sz, "%.*s/%s", (int)(sz / 2), repo_dir, subpath);
    else snprintf(out, sz, "%s", repo_dir);
}

static int cmd_init(void) {
    struct stat st;
    if (stat("brick.json", &st) == 0) {
        fprintf(stderr, "brick.json already exists\n");
        return 1;
    }

    /* Derive name from current directory */
    char cwd[BRICK_MAX_PATH];
#ifdef _WIN32
    _getcwd(cwd, sizeof(cwd));
#else
    if (!getcwd(cwd, sizeof(cwd))) {
        strcpy(cwd, "my-project");
    }
#endif
    const char *dir = strrchr(cwd, '/');
    if (!dir) dir = strrchr(cwd, '\\');
    const char *name = dir ? dir + 1 : cwd;

    BrickManifest m;
    memset(&m, 0, sizeof(m));
    strncpy(m.name, name, sizeof(m.name) - 1);
    strcpy(m.version, "0.1.0");
    strcpy(m.main_file, "src/main.clay");

    brick_write("brick.json", &m);
    printf("Created brick.json for '%s'\n", m.name);
    return 0;
}

/* --- `bricks new`: scaffold a brick ---
 *
 * The files below are the same as the ones selfhost/clay-bricks writes (kept
 * in step by CTest clay_selfhost_bricks, which compares what both create).
 * @NAME@, @CAMEL@ and @PLUGIN@ stand for the brick's name (foo-bar), its
 * prototype name (FooBar) and its C identifier (foo_bar); @D@ is a dollar sign
 * (written this way because a Clay string can't contain ${). The CI workflow
 * is the last file of each list, so --no-ci leaves it out. */
typedef struct { const char *path; const char *body; } BrickTemplate;

static const char TPL_PURE_JSON[] =
    "{\n"
    "  \"name\": \"@NAME@\",\n"
    "  \"version\": \"0.1.0\",\n"
    "  \"clay\": \">=@CLAY@\",\n"
    "  \"description\": \"TODO: what @NAME@ does, in one line\",\n"
    "  \"main\": \"src/main.clay\",\n"
    "  \"deps\": {}\n"
    "}\n";

static const char TPL_NATIVE_JSON[] =
    "{\n"
    "  \"name\": \"@NAME@\",\n"
    "  \"version\": \"0.1.0\",\n"
    "  \"clay\": \">=@CLAY@\",\n"
    "  \"description\": \"TODO: what @NAME@ does, in one line\",\n"
    "  \"main\": \"src/main.clay\",\n"
    "  \"deps\": {},\n"
    "  \"native\": {\n"
    "    \"plugin\": \"@PLUGIN@\",\n"
    "    \"sources\": [\n"
    "      \"native/@PLUGIN@.c\"\n"
    "    ],\n"
    "    \"cflags\": [],\n"
    "    \"libs\": []\n"
    "  }\n"
    "}\n";

static const char TPL_PURE_MAIN[] =
    "// @NAME@ -- TODO: what this brick does, in one line\n"
    "//\n"
    "// Usage:\n"
    "//   import(\"@NAME@\")\n"
    "//\n"
    "//   @CAMEL@ greet(\"world\") println      // Hello, world!\n"
    "//\n"
    "// Every brick shares one set of top-level names with the program that imports\n"
    "// it, so keep yours few and distinctive: typically just the objects you provide.\n"
    "\n"
    "@CAMEL@ = Object clone {\n"
    "    greet(who) { \"Hello, \" + who + \"!\" }\n"
    "}\n";

static const char TPL_NATIVE_MAIN[] =
    "// @NAME@ -- TODO: what this brick does, in one line\n"
    "//\n"
    "// Usage:\n"
    "//   import(\"@NAME@\")\n"
    "//\n"
    "//   c = @CAMEL@ counter(10)\n"
    "//   c add(5)\n"
    "//   c value println          // 15\n"
    "//\n"
    "// How it fits together: `@CAMEL@` (below) is Clay and only makes counters. Each\n"
    "// counter is a clone of `@CAMEL@Core`, the prototype the C plugin registers\n"
    "// (native/@PLUGIN@.c), so its methods are written in C. Put the friendly API\n"
    "// here and the heavy work in C.\n"
    "//\n"
    "// Every brick shares one set of top-level names with the program that imports\n"
    "// it, so keep yours few and distinctive.\n"
    "\n"
    "@CAMEL@ = Object clone {\n"
    "    counter(start = 0) { @CAMEL@Core create(start) }\n"
    "}\n";

static const char TPL_PURE_TEST[] =
    "// Tests for the @NAME@ brick. Run them from the brick's directory:\n"
    "//   clay tests/test_@PLUGIN@.clay\n"
    "// (a brick can be imported by its own name from inside its own directory)\n"
    "// They use stdlib/test, which comes with Clay: `Test run` prints a summary\n"
    "// and exits with status 1 if any test failed.\n"
    "import(\"@NAME@\")\n"
    "import(\"stdlib/test\")\n"
    "\n"
    "Test describe(\"@CAMEL@\") {\n"
    "    Test it(\"greets\") {\n"
    "        Test assertEqual(@CAMEL@ greet(\"world\"), \"Hello, world!\")\n"
    "    }\n"
    "}\n"
    "\n"
    "Test run\n";

static const char TPL_NATIVE_TEST[] =
    "// Tests for the @NAME@ brick. Run them from the brick's directory:\n"
    "//   clay tests/test_@PLUGIN@.clay\n"
    "// The first run builds the C plugin (into build/, which is not committed); a\n"
    "// brick can be imported by its own name from inside its own directory.\n"
    "// They use stdlib/test, which comes with Clay: `Test run` prints a summary\n"
    "// and exits with status 1 if any test failed.\n"
    "import(\"@NAME@\")\n"
    "import(\"stdlib/test\")\n"
    "\n"
    "Test describe(\"@CAMEL@ counter\") {\n"
    "    Test it(\"starts where it is told\") {\n"
    "        Test assertEqual((@CAMEL@ counter(10)) value, 10)\n"
    "    }\n"
    "    Test it(\"starts at 0 by default\") {\n"
    "        Test assertEqual((@CAMEL@ counter) value, 0)\n"
    "    }\n"
    "    Test it(\"adds\") {\n"
    "        c = @CAMEL@ counter(10)\n"
    "        c add(5)\n"
    "        Test assertEqual(c value, 15)\n"
    "    }\n"
    "    Test it(\"chains adds\") {\n"
    "        Test assertEqual(((@CAMEL@ counter(15)) add(1) add(2)) value, 18)\n"
    "    }\n"
    "    Test it(\"keeps counters independent\") {\n"
    "        c = @CAMEL@ counter(18)\n"
    "        d = @CAMEL@ counter(1)\n"
    "        d add(1)\n"
    "        Test assertEqual([c value, d value], [18, 2])\n"
    "    }\n"
    "    Test it(\"rejects a bad argument\") {\n"
    "        Test assertRaises({ (@CAMEL@ counter) add(\"x\") }, \"ArgumentError\")\n"
    "    }\n"
    "}\n"
    "\n"
    "Test run\n";

static const char TPL_NATIVE_C[] =
    "/* @PLUGIN@.c -- the native part of the @NAME@ brick.\n"
    " *\n"
    " * It registers one prototype, @CAMEL@Core, whose objects each own a C struct.\n"
    " * src/main.clay wraps it in a Clay API. The C API is in clay_plugin.h (see\n"
    " * \"Native plugins\" in the Clay guide): values cross as opaque handles,\n"
    " * arguments are borrowed, and what a method returns is a new reference (or\n"
    " * its own receiver). The entry point must be named <plugin>_plugin_init.\n"
    " */\n"
    "#include \"clay_plugin.h\"\n"
    "#include <stdlib.h>\n"
    "\n"
    "static const ClayPluginAPI *api;\n"
    "\n"
    "/* what each counter owns */\n"
    "typedef struct {\n"
    "    intptr_t total;\n"
    "} Counter;\n"
    "\n"
    "/* runs when the Clay object is freed */\n"
    "static void counter_free(void *data) { free(data); }\n"
    "\n"
    "static Counter *counter_of(ClayPluginObject self) {\n"
    "    Counter *c = (Counter *)api->get_data(self);\n"
    "    if (!c) api->raise(\"@CAMEL@Core: not a counter (make one with @CAMEL@ counter)\", \"RuntimeError\");\n"
    "    return c;\n"
    "}\n"
    "\n"
    "/* @CAMEL@Core create(start) -> a new counter; self is the prototype */\n"
    "static ClayPluginValue core_create(ClayPluginObject self, int argc, ClayPluginValue *argv) {\n"
    "    Counter *c = (Counter *)calloc(1, sizeof(Counter));\n"
    "    if (!c) { api->raise(\"@NAME@: out of memory\", \"RuntimeError\"); return CLAY_NIL; }\n"
    "    if (argc > 0) {\n"
    "        if (!api->is_int(argv[0])) {\n"
    "            free(c);\n"
    "            api->raise(\"create expects an integer\", \"ArgumentError\");\n"
    "            return CLAY_NIL;\n"
    "        }\n"
    "        c->total = api->to_int(argv[0]);\n"
    "    }\n"
    "    ClayPluginObject obj = api->clone(self);\n"
    "    api->set_data(obj, c);\n"
    "    return (ClayPluginValue)obj;\n"
    "}\n"
    "\n"
    "/* counter add(n) -> the counter, so calls chain */\n"
    "static ClayPluginValue core_add(ClayPluginObject self, int argc, ClayPluginValue *argv) {\n"
    "    Counter *c = counter_of(self);\n"
    "    if (!c) return CLAY_NIL;\n"
    "    if (argc < 1 || !api->is_int(argv[0])) {\n"
    "        api->raise(\"add expects an integer\", \"ArgumentError\");\n"
    "        return CLAY_NIL;\n"
    "    }\n"
    "    c->total += api->to_int(argv[0]);\n"
    "    return (ClayPluginValue)self;\n"
    "}\n"
    "\n"
    "/* counter value -> the total */\n"
    "static ClayPluginValue core_value(ClayPluginObject self, int argc, ClayPluginValue *argv) {\n"
    "    CLAY_UNUSED(argc); CLAY_UNUSED(argv);\n"
    "    Counter *c = counter_of(self);\n"
    "    if (!c) return CLAY_NIL;\n"
    "    return api->make_int(c->total);\n"
    "}\n"
    "\n"
    "static ClayPluginMethod methods[] = {\n"
    "    { \"create\", core_create },\n"
    "    { \"add\",    core_add },\n"
    "    { \"value\",  core_value },\n"
    "    { NULL, NULL }\n"
    "};\n"
    "\n"
    "CLAY_PLUGIN_EXPORT void @PLUGIN@_plugin_init(const ClayPluginAPI *clay_api) {\n"
    "    api = clay_api;\n"
    "    ClayPluginType def = { \"@CAMEL@Core\", methods, counter_free, 0 };\n"
    "    api->register_type(&def);\n"
    "}\n";

static const char TPL_PURE_README[] =
    "# @NAME@\n"
    "\n"
    "TODO: what @NAME@ does.\n"
    "\n"
    "```clay\n"
    "import(\"@NAME@\")\n"
    "\n"
    "@CAMEL@ greet(\"world\") println      // Hello, world!\n"
    "```\n"
    "\n"
    "## Install\n"
    "\n"
    "```sh\n"
    "clay bricks add github.com/YOU/@NAME@\n"
    "```\n"
    "\n"
    "## Develop\n"
    "\n"
    "```sh\n"
    "clay tests/test_@PLUGIN@.clay       # a brick can import itself by name\n"
    "```\n"
    "\n"
    "`.github/workflows/test.yml` runs the tests on Linux, macOS and Windows for every push and\n"
    "pull request on GitHub (it builds Clay from source; pin `CLAY_REF` to a release once you\n"
    "depend on one). On another Git host, delete it.\n"
    "\n"
    "## Publish\n"
    "\n"
    "1. Choose a license and add a `LICENSE` file.\n"
    "2. Fill in `description` in `brick.json`, commit, and push to GitHub (or another Git host).\n"
    "3. Tag a release: `git tag v0.1.0 && git push --tags`.\n"
    "4. To let people find it, list it in the\n"
    "   [clay-registry](https://github.com/mseminatore/clay-registry) with a pull request.\n";

static const char TPL_NATIVE_README[] =
    "# @NAME@\n"
    "\n"
    "TODO: what @NAME@ does. A native brick: part of it is C, built with your C compiler\n"
    "the first time it is imported.\n"
    "\n"
    "```clay\n"
    "import(\"@NAME@\")\n"
    "\n"
    "c = @CAMEL@ counter(10)\n"
    "c add(5)\n"
    "c value println          // 15\n"
    "```\n"
    "\n"
    "## Install\n"
    "\n"
    "```sh\n"
    "clay bricks add github.com/YOU/@NAME@\n"
    "```\n"
    "\n"
    "`clay bricks add` tells people that a brick runs C code and asks before going ahead.\n"
    "\n"
    "## Layout\n"
    "\n"
    "| File | What |\n"
    "|---|---|\n"
    "| `brick.json` | the manifest; `native` lists the C sources, flags and libraries |\n"
    "| `native/@PLUGIN@.c` | the plugin: registers `@CAMEL@Core` (entry point `@PLUGIN@_plugin_init`) |\n"
    "| `src/main.clay` | the Clay API that wraps it |\n"
    "| `tests/test_@PLUGIN@.clay` | tests |\n"
    "\n"
    "`.github/workflows/test.yml` runs the tests on Linux, macOS and Windows for every push and\n"
    "pull request on GitHub, which is where a native brick's platform differences show up. It\n"
    "builds Clay from source; pin `CLAY_REF` to a release once you depend on one. On another Git\n"
    "host, delete it.\n"
    "\n"
    "Per-platform flags go in `cflags-macos`, `libs-linux`, `sources-windows` and so on;\n"
    "`-I@/dir` names a directory inside the brick. See \"Native bricks\" in the Clay guide.\n"
    "\n"
    "## Develop\n"
    "\n"
    "```sh\n"
    "clay tests/test_@PLUGIN@.clay       # builds the plugin on first use; a brick imports itself by name\n"
    "```\n"
    "\n"
    "The plugin is cached in `build/` (not committed); delete it to force a rebuild. To\n"
    "debug, add `\"-g\", \"-O0\"` to `cflags` in `brick.json` and run under `lldb` or `gdb`:\n"
    "`lldb -- clay tests/test_@PLUGIN@.clay`. Use `api->write_output` instead of `printf`\n"
    "for text people should see.\n"
    "\n"
    "## Publish\n"
    "\n"
    "1. Choose a license and add a `LICENSE` file.\n"
    "2. Fill in `description` in `brick.json`, commit, and push to GitHub (or another Git host).\n"
    "3. Tag a release: `git tag v0.1.0 && git push --tags`.\n"
    "4. Check it on Linux, macOS and Windows (C differs between them), then list it in the\n"
    "   [clay-registry](https://github.com/mseminatore/clay-registry) with a pull request.\n";

static const char TPL_CI_WORKFLOW[] =
    "name: Test\n"
    "\n"
    "# Runs the brick's tests with Clay on Linux, macOS and Windows. This is for GitHub;\n"
    "# on another host, delete this folder (or make bricks with `clay bricks new --no-ci`).\n"
    "on:\n"
    "  push:\n"
    "    branches: [main]\n"
    "  pull_request:\n"
    "  workflow_dispatch:\n"
    "\n"
    "env:\n"
    "  # The Clay to test with: a branch, or a release tag such as v0.2.0\n"
    "  CLAY_REF: main\n"
    "\n"
    "jobs:\n"
    "  test:\n"
    "    strategy:\n"
    "      fail-fast: false\n"
    "      matrix:\n"
    "        os: [ubuntu-latest, macos-latest, windows-latest]\n"
    "    runs-on: @D@{{ matrix.os }}\n"
    "    defaults:\n"
    "      run:\n"
    "        shell: bash\n"
    "    steps:\n"
    "      - uses: actions/checkout@v4\n"
    "\n"
    "      - name: Get Clay\n"
    "        uses: actions/checkout@v4\n"
    "        with:\n"
    "          repository: mseminatore/clay\n"
    "          ref: @D@{{ env.CLAY_REF }}\n"
    "          submodules: recursive\n"
    "          path: clay\n"
    "\n"
    "      - name: Build Clay\n"
    "        run: |\n"
    "          cmake -S clay -B clay/build -DCMAKE_BUILD_TYPE=Release -DCMAKE_DISABLE_FIND_PACKAGE_SDL2=ON\n"
    "          cmake --build clay/build --config Release --target clay_compiler -j4\n"
    "\n"
    "      - name: Install dependencies\n"
    "        run: |\n"
    "          if [ \"@D@{{ runner.os }}\" = \"Windows\" ]; then\n"
    "            CLAY=\"$PWD/clay/build/Release/clay.exe\"\n"
    "          else\n"
    "            CLAY=\"$PWD/clay/build/clay\"\n"
    "          fi\n"
    "          \"$CLAY\" bricks install\n"
    "\n"
    "      - name: Test\n"
    "        run: |\n"
    "          if [ \"@D@{{ runner.os }}\" = \"Windows\" ]; then\n"
    "            CLAY=\"$PWD/clay/build/Release/clay.exe\"\n"
    "          else\n"
    "            CLAY=\"$PWD/clay/build/clay\"\n"
    "          fi\n"
    "          status=0\n"
    "          for t in tests/test_*.clay; do\n"
    "            echo \"== $t\"\n"
    "            \"$CLAY\" \"$t\" || status=1\n"
    "          done\n"
    "          exit $status\n";

static const char TPL_PURE_GITIGNORE[] =
    "# bricks installed by `clay bricks install`\n"
    "bricks/\n";

static const char TPL_NATIVE_GITIGNORE[] =
    "# the plugin built on first use (clay native bricks)\n"
    "build/\n"
    "# bricks installed by `clay bricks install`\n"
    "bricks/\n";


static const BrickTemplate brick_tpl_pure[] = {
    { "brick.json", TPL_PURE_JSON },
    { "src/main.clay", TPL_PURE_MAIN },
    { "tests/test_@PLUGIN@.clay", TPL_PURE_TEST },
    { "README.md", TPL_PURE_README },
    { ".gitignore", TPL_PURE_GITIGNORE },
    { ".github/workflows/test.yml", TPL_CI_WORKFLOW }
};

static const BrickTemplate brick_tpl_native[] = {
    { "brick.json", TPL_NATIVE_JSON },
    { "src/main.clay", TPL_NATIVE_MAIN },
    { "native/@PLUGIN@.c", TPL_NATIVE_C },
    { "tests/test_@PLUGIN@.clay", TPL_NATIVE_TEST },
    { "README.md", TPL_NATIVE_README },
    { ".gitignore", TPL_NATIVE_GITIGNORE },
    { ".github/workflows/test.yml", TPL_CI_WORKFLOW }
};

/* "foo-bar" -> "FooBar" */
static void brick_camel(const char *name, char *out, size_t sz) {
    size_t n = 0;
    int up = 1;
    for (const char *c = name; *c && n + 1 < sz; c++) {
        if (*c == '-') { up = 1; continue; }
        out[n++] = (char)(up ? toupper((unsigned char)*c) : *c);
        up = 0;
    }
    out[n] = '\0';
}

/* "foo-bar" -> "foo_bar" */
static void brick_c_name(const char *name, char *out, size_t sz) {
    size_t n = 0;
    for (const char *c = name; *c && n + 1 < sz; c++) out[n++] = *c == '-' ? '_' : *c;
    out[n] = '\0';
}

/* what the registry accepts: a lowercase letter, then lowercase letters, digits
 * and '-', at most 64 characters */
static int brick_new_name_ok(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n > 64 || s[0] < 'a' || s[0] > 'z') return 0;
    for (size_t i = 1; i < n; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9') || s[i] == '-')) return 0;
    return 1;
}

/* a template with @NAME@, @CAMEL@ and @PLUGIN@ replaced (malloc'd) */
static char *brick_fill(const char *tpl, const char *name, const char *camel, const char *plugin) {
    size_t cap = strlen(tpl) + 1 + 64 * (strlen(name) + strlen(camel) + strlen(plugin) +
                                         strlen(CLAY_VERSION));
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    size_t n = 0;
    for (const char *c = tpl; *c; ) {
        const char *with = NULL;
        size_t skip = 0;
        if (strncmp(c, "@NAME@", 6) == 0) { with = name; skip = 6; }
        else if (strncmp(c, "@CAMEL@", 7) == 0) { with = camel; skip = 7; }
        else if (strncmp(c, "@PLUGIN@", 8) == 0) { with = plugin; skip = 8; }
        else if (strncmp(c, "@CLAY@", 6) == 0) { with = CLAY_VERSION; skip = 6; }   /* the "clay" range */
        else if (strncmp(c, "@D@", 3) == 0) { with = "$"; skip = 3; }      /* a dollar: Clay strings can't hold ${ */
        if (with) {
            size_t len = strlen(with);
            if (n + len + 1 >= cap) { free(out); return NULL; }
            memcpy(out + n, with, len);
            n += len;
            c += skip;
        } else {
            if (n + 2 >= cap) { free(out); return NULL; }
            out[n++] = *c++;
        }
    }
    out[n] = '\0';
    return out;
}

static int cmd_new(const char *name, int native, int ci) {
    if (!brick_new_name_ok(name)) {
        fprintf(stderr, "error: invalid brick name '%s' (use lowercase letters, digits and '-', "
                        "starting with a letter; at most 64 characters)\n", name);
        return 1;
    }
    struct stat st;
    if (stat(name, &st) == 0) {
        fprintf(stderr, "error: '%s' already exists\n", name);
        return 1;
    }
    char camel[80], plugin[80];
    brick_camel(name, camel, sizeof(camel));
    brick_c_name(name, plugin, sizeof(plugin));

    const BrickTemplate *files = native ? brick_tpl_native : brick_tpl_pure;
    int count = native ? (int)(sizeof(brick_tpl_native) / sizeof(brick_tpl_native[0]))
                       : (int)(sizeof(brick_tpl_pure) / sizeof(brick_tpl_pure[0]));
    if (!ci) count--;                   /* the workflow is the last file */
    make_dir(name);
    if (stat(name, &st) != 0) {
        fprintf(stderr, "error: cannot create %s\n", name);
        return 1;
    }
    char shown[16][BRICK_MAX_PATH];     /* (at most 16 files) */
    for (int i = 0; i < count; i++) {
        char *rel = brick_fill(files[i].path, name, camel, plugin);
        char *body = brick_fill(files[i].body, name, camel, plugin);
        char path[BRICK_MAX_PATH];
        if (!rel || !body || strlen(name) + strlen(rel) + 2 > sizeof(path)) {
            free(rel); free(body);
            fprintf(stderr, "error: cannot write %s\n", name);
            return 1;
        }
        clip_fmt(path, sizeof(path), "%s/%s", name, rel);       /* (checked above to fit) */
        for (char *c = path + strlen(name) + 1; *c; c++)       /* the folders on the way */
            if (*c == '/') { *c = '\0'; make_dir(path); *c = '/'; }
        FILE *f = fopen(path, "wb");
        int ok = f && fwrite(body, 1, strlen(body), f) == strlen(body);
        if (f && fclose(f) != 0) ok = 0;
        if (!ok) {
            fprintf(stderr, "error: cannot write %s\n", path);
            free(rel); free(body);
            return 1;
        }
        snprintf(shown[i], sizeof(shown[i]), "%s", path);
        free(rel);
        free(body);
    }
    printf("Created %sbrick '%s' in %s/\n", native ? "native " : "", name, name);
    for (int i = 0; i < count; i++) printf("  %s\n", shown[i]);
    printf("Next:\n  cd %s\n  clay tests/test_%s.clay\n", name, plugin);
    if (native)
        printf("(the C plugin is built the first time the brick is imported; see \"Native bricks\" in the guide)\n");
    return 0;
}

static int cmd_install(void) {
    BrickManifest m;
    int prc = brick_parse("brick.json", &m);
    if (prc != 0) {
        if (prc == -1) fprintf(stderr, "error: no brick.json found (run 'clay bricks init' first)\n");
        else fprintf(stderr, "error: brick.json is invalid\n");
        return 1;
    }
    if (!brick_clay_ok(&m, "")) return 1;
    if (m.dep_count == 0) {
        printf("No dependencies to install.\n");
        return 0;
    }

    /* With a matching lockfile, install exactly the locked commits. If every
     * dependency is also already present, there is nothing to do. */
    static BrickLock lock;
    int locked = bricks_has_lock() && bricks_read_lock(&lock) == 0 &&
                 bricks_lock_matches(&m, &lock);
    if (locked) {
        /* every locked one, the project's and theirs, there and at its
         * locked commit */
        int all_present = 1;
        for (int i = 0; i < lock.entry_count && all_present; i++) {
            const BrickLockEntry *e = &lock.entries[i];
            char dir[BRICK_MAX_PATH], repo[BRICK_MAX_PATH], head[128] = "";
            struct stat st;
            brick_install_dir(e->url, e->name, dir, sizeof(dir));
            if (stat(dir, &st) != 0) { all_present = 0; break; }
            if (!e->resolved[0]) continue;
            dep_repo_dir(e->url, e->name, repo, sizeof(repo));
            get_dep_resolved(repo, head, sizeof(head));
            if (strcmp(head, e->resolved) != 0) all_present = 0;
        }
        if (all_present) {
            printf("Dependencies already locked and up to date.\n");
            return 0;
        }
        g_install_lock = &lock;
    }

    make_dir("bricks");
    printf("Installing %d dependencies%s...\n", m.dep_count,
           locked ? " (from brick.lock)" : "");
    g_visited_count = 0;
    int failed = install_deps(m.deps, m.dep_count, "");
    g_install_lock = NULL;
    if (failed) {
        fprintf(stderr, "%d dependencies failed to install.\n", failed);
        return 1;
    }
    bricks_write_lock(&m);
    printf("Done.\n");
    return 0;
}

/* Add a dependency. `as` (optional) names it, which is also its import path
 * and install directory: "stdlib" for a repository, or the part before the
 * sub-brick for a monorepo URL ("stdlib" + ".../markdown" → "stdlib/markdown"). */
/* --- The registry: a list of bricks, for finding them -----------------------
 *
 * clay-registry (github.com/mseminatore/clay-registry) publishes index.json,
 * one entry per listed brick: name, repo, description, tags, license, native.
 * `search` and `info` only print what they find; installing is still
 * `clay bricks add <url or name>`, by hand, so the registry can't make anything run.
 * The index is data from strangers: entries are checked and clipped before
 * they're shown. CLAY_REGISTRY names another index (a URL, or a local file). */

void clay_bootstrap(void);                               /* runtime */
char *clay_http_get_text(const char *url, int *status);  /* runtime: http.c */

#define REGISTRY_URL "https://raw.githubusercontent.com/mseminatore/clay-registry/index/index.json"
#define REGISTRY_MAX_INDEX (4 * 1024 * 1024)

static const char *registry_hosts[] = { "github.com/", "gitlab.com/", "codeberg.org/", "bitbucket.org/", NULL };

/* ~/.clay/registry.json: the last index fetched, used when the network isn't there */
static int registry_cache_path(char *out, size_t sz) {
    const char *home = getenv("HOME");
    if (!home) home = getenv("USERPROFILE");
    if (!home || !*home) return 0;
    snprintf(out, sz, "%s/.clay", home);
    make_dir(out);
    snprintf(out, sz, "%s/.clay/registry.json", home);
    return 1;
}

static char *read_whole_file(const char *path, size_t limit) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = (char *)malloc(limit + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, limit, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

/* the index text: CLAY_REGISTRY (a file or URL), else the registry, else the cache */
static char *registry_fetch(int *from_cache) {
    *from_cache = 0;
    const char *src = getenv("CLAY_REGISTRY");
    if (src && *src && strncmp(src, "http://", 7) != 0 && strncmp(src, "https://", 8) != 0) {
        char *text = read_whole_file(src, REGISTRY_MAX_INDEX);
        if (!text) fprintf(stderr, "error: cannot read CLAY_REGISTRY file '%s'\n", src);
        return text;
    }
    const char *url = src && *src ? src : REGISTRY_URL;
    clay_bootstrap();                         /* Http lives in the runtime */
    int status = 0;
    char *text = clay_http_get_text(url, &status);
    char cache[BRICK_MAX_PATH];
    int have_cache = registry_cache_path(cache, sizeof(cache));
    if (text && strlen(text) <= REGISTRY_MAX_INDEX) {
        if (have_cache) {
            FILE *f = fopen(cache, "wb");
            if (f) { fputs(text, f); fclose(f); }
        }
        return text;
    }
    free(text);
    if (have_cache && (text = read_whole_file(cache, REGISTRY_MAX_INDEX)) != NULL) {
        *from_cache = 1;
        fprintf(stderr, "(cannot reach %s%s; using the copy from the last search)\n",
                url, status ? "" : "");
        return text;
    }
    fprintf(stderr, "error: cannot fetch the brick index from %s (HTTP %d)\n", url, status);
    return NULL;
}

/* the entry's string field, clipped to width and stripped of control characters;
 * "" when absent or not a string */
static void registry_text(const cJSON *entry, const char *key, char *out, size_t width) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(entry, key);
    size_t n = 0;
    if (cJSON_IsString(v) && v->valuestring)
        for (const unsigned char *c = (const unsigned char *)v->valuestring; *c && n + 1 < width; c++)
            if (*c >= 32 && *c != 127) out[n++] = (char)*c;
    out[n] = '\0';
}

/* a listed brick worth showing: a safe name and an https repo on a known host */
static int registry_entry_ok(const cJSON *e, char *name, size_t nsz, char *repo, size_t rsz) {
    registry_text(e, "name", name, nsz);
    registry_text(e, "repo", repo, rsz);
    if (!name[0] || !brick_safe_path(name, 0)) return 0;
    if (!repo[0] || strstr(repo, "..") || !brick_safe_url(repo) || strncmp(repo, "http", 4) == 0) return 0;
    for (int i = 0; registry_hosts[i]; i++)
        if (strncmp(repo, registry_hosts[i], strlen(registry_hosts[i])) == 0 && repo[strlen(registry_hosts[i])])
            return 1;
    return 0;
}

static int registry_is_native(const cJSON *e) {
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(e, "native"));
}

static void registry_tags(const cJSON *e, char *out, size_t sz) {
    out[0] = '\0';
    const cJSON *tags = cJSON_GetObjectItemCaseSensitive(e, "tags");
    size_t n = 0;
    int count = 0;
    const cJSON *t;
    cJSON_ArrayForEach(t, tags) {
        if (count++ >= 8) break;
        char tag[40];
        size_t k = 0;
        if (!cJSON_IsString(t) || !t->valuestring) continue;
        for (const char *c = t->valuestring; *c && k + 1 < sizeof(tag); c++)
            if ((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-') tag[k++] = *c;
        tag[k] = '\0';
        if (k) n += (size_t)snprintf(out + n, sz > n ? sz - n : 0, "%s%s", n ? ", " : "", tag);
    }
}

static int str_contains_nocase(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    if (!n) return 1;
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == n) return 1;
    }
    return 0;
}

static cJSON *registry_load(void) {
    int from_cache;
    char *text = registry_fetch(&from_cache);
    if (!text) return NULL;
    cJSON *index = cJSON_Parse(text);
    free(text);
    cJSON *bricks = index ? cJSON_GetObjectItemCaseSensitive(index, "bricks") : NULL;
    if (!cJSON_IsArray(bricks)) {
        fprintf(stderr, "error: the brick index is not in the expected format\n");
        cJSON_Delete(index);
        return NULL;
    }
    return index;
}

/* --- How search and info print: wrapped to REGISTRY_WIDTH columns --- */

#define REGISTRY_WIDTH 78

/* columns a UTF-8 text takes (one per character) */
static size_t text_cols(const char *s, size_t n) {
    size_t cols = 0;
    for (size_t i = 0; i < n; i++)
        if (((unsigned char)s[i] & 0xC0) != 0x80) cols++;
    return cols;
}

/* text's words, wrapped to REGISTRY_WIDTH: the first line continues at column
 * `col` (already printed), the next ones start with `indent` spaces */
static void print_wrapped(const char *text, size_t col, int indent) {
    int first = 1;
    const char *p = text;
    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *w = p;
        while (*p && *p != ' ') p++;
        size_t n = (size_t)(p - w), cols = text_cols(w, n);
        if (!first && col + 1 + cols > REGISTRY_WIDTH) {
            printf("\n%*s", indent, "");
            col = (size_t)indent;
        } else if (!first) {
            putchar(' ');
            col++;
        }
        printf("%.*s", (int)n, w);
        col += cols;
        first = 0;
    }
    putchar('\n');
}

/* clay bricks search [words]: the listed bricks whose name, description or tags
 * contain every word (all of them with no words) */
static int cmd_search(int argc, char **argv) {
    cJSON *index = registry_load();
    if (!index) return 1;
    const cJSON *bricks = cJSON_GetObjectItemCaseSensitive(index, "bricks");
    int shown = 0;
    const cJSON *e;
    cJSON_ArrayForEach(e, bricks) {
        char name[BRICK_MAX_NAME], repo[BRICK_MAX_PATH], desc[256], tags[256], version[40];
        if (!cJSON_IsObject(e) || !registry_entry_ok(e, name, sizeof(name), repo, sizeof(repo))) continue;
        registry_text(e, "description", desc, sizeof(desc));
        registry_tags(e, tags, sizeof(tags));
        int match = 1;
        for (int i = 0; i < argc && match; i++)
            match = str_contains_nocase(name, argv[i]) || str_contains_nocase(desc, argv[i]) ||
                    str_contains_nocase(tags, argv[i]);
        if (!match) continue;
        registry_text(e, "version", version, sizeof(version));
        if (shown) printf("\n");
        printf("%s%s%s", BC("1;36"), name, BC_OFF);
        if (version[0]) printf("  %s%s%s", BC("32"), version, BC_OFF);
        if (registry_is_native(e)) printf("  %s(native: builds C code)%s", BC("33"), BC_OFF);
        char deprecated[256];
        registry_text(e, "deprecated", deprecated, sizeof(deprecated));
        if (deprecated[0]) printf("  %s(deprecated)%s", BC("31"), BC_OFF);
        printf("\n    ");
        print_wrapped(desc, 4, 4);
        printf("    %shttps://%s%s\n", BC("4"), repo, BC_OFF);
        shown++;
    }
    if (!shown) printf("no bricks match\n");
    else printf("\n%d brick%s.  Details: %sclay bricks info <name>%s  Install: %sclay bricks add <name>%s\n",
                shown, shown == 1 ? "" : "s", BC("1"), BC_OFF, BC("1"), BC_OFF);
    cJSON_Delete(index);
    return 0;
}

/* the index's entry for a brick of that name, or NULL */
static const cJSON *registry_find(const cJSON *index, const char *wanted, char *repo, size_t rsz) {
    const cJSON *bricks = cJSON_GetObjectItemCaseSensitive(index, "bricks");
    const cJSON *e;
    cJSON_ArrayForEach(e, bricks) {
        char name[BRICK_MAX_NAME];
        if (!cJSON_IsObject(e) || !registry_entry_ok(e, name, sizeof(name), repo, rsz)) continue;
        if (strcmp(name, wanted) == 0) return e;
    }
    return NULL;
}

static void info_field(const char *key, const char *value) {
    printf("  %s%-11s%s ", BC("36"), key, BC_OFF);
    print_wrapped(value, 14, 14);
}

/* clay bricks info <name>: everything the index says about one brick */
static int cmd_info(const char *wanted) {
    cJSON *index = registry_load();
    if (!index) return 1;
    char repo[BRICK_MAX_PATH], text[256], url[BRICK_MAX_PATH + 16];
    const cJSON *e = registry_find(index, wanted, repo, sizeof(repo));
    if (!e) {
        printf("'%s' is not in the brick index (try: clay bricks search %s)\n", wanted, wanted);
        cJSON_Delete(index);
        return 1;
    }
    registry_text(e, "version", text, 40);
    printf("%s%s%s", BC("1;36"), wanted, BC_OFF);
    if (text[0]) printf("  %s%s%s", BC("32"), text, BC_OFF);
    printf("\n");
    registry_text(e, "description", text, sizeof(text));
    if (text[0]) { printf("  "); print_wrapped(text, 2, 2); }
    printf("\n");
    snprintf(url, sizeof(url), "https://%s", repo);
    info_field("repository:", url);
    registry_text(e, "license", text, 40);
    if (text[0]) info_field("license:", text);
    registry_tags(e, text, sizeof(text));
    if (text[0]) info_field("tags:", text);
    registry_text(e, "homepage", text, sizeof(text));
    if (strncmp(text, "https://", 8) == 0) info_field("homepage:", text);
    info_field("native:", registry_is_native(e) ? "yes: its C code is built on first import" : "no");
    registry_text(e, "deprecated", text, sizeof(text));
    if (text[0]) info_field("deprecated:", text);
    printf("\nInstall with: %sclay bricks add %s%s\n", BC("1"), wanted, BC_OFF);
    cJSON_Delete(index);
    return 0;
}

/* `clay bricks add <name>[@ref]`: a brick named in the index, by its
 * repository (with that ref). 1 with `url` set, else 0 (reported). */
static int registry_resolve(const char *given, char *url, size_t usz) {
    char wanted[BRICK_MAX_NAME], repo[BRICK_MAX_PATH];
    const char *at = strchr(given, '@');
    size_t n = at ? (size_t)(at - given) : strlen(given);
    if (n >= sizeof(wanted)) n = sizeof(wanted) - 1;
    memcpy(wanted, given, n);
    wanted[n] = '\0';
    cJSON *index = registry_load();
    if (!index) return 0;
    const cJSON *e = registry_find(index, wanted, repo, sizeof(repo));
    cJSON_Delete(index);
    if (!e) {
        fprintf(stderr, "error: '%s' is neither a URL nor a brick in the index (try: clay bricks search %s)\n",
                wanted, wanted);
        return 0;
    }
    clip_fmt(url, usz, "%s%s", repo, at ? at : "");
    printf("Found '%s' in the brick index: %s\n", wanted, url);
    return 1;
}

/* A brick that compiles C code is a bigger step than one that's only Clay: say so
 * when it's added, and ask when someone is there to answer (a terminal). Returns 1 to
 * go ahead. */
static int native_consent(const char *url, const char *name, const char *dir, int yes) {
    char mpath[BRICK_MAX_PATH * 2 + 16];
    snprintf(mpath, sizeof(mpath), "%s/brick.json", dir);
    static BrickManifest m;
    if (brick_parse(mpath, &m) != 0 || !m.native.plugin[0]) return 1;
    printf("note: '%s' is a native brick: when it's first imported, Clay compiles the C code in\n"
           "      %s (%d source file%s) with your C compiler and loads it.\n",
           name, url, m.native.source_count, m.native.source_count == 1 ? "" : "s");
    if (yes || !isatty(fileno(stdin))) return 1;
    printf("Add it? [y/N] ");
    fflush(stdout);
    char answer[16] = "";
    if (!fgets(answer, sizeof(answer), stdin)) return 0;
    return answer[0] == 'y' || answer[0] == 'Y';
}

/* After `bricks add <url>` without a name: a brick whose own brick.json names
 * it differently from its repository ("learn" in a repository called
 * clay-learn) is moved from bricks/<name> to bricks/<its name>, so
 * import("<its name>") works as its README says. When that name is taken (a
 * dependency has it, or bricks/ has a directory of it) it keeps the
 * repository's name, with a note. `name` is updated to the name it got. */
static void brick_take_own_name(char *name, size_t sz, const BrickManifest *project) {
    char dir[BRICK_MAX_PATH], path[BRICK_MAX_PATH + 16], to[BRICK_MAX_PATH];
    static BrickManifest own;
    snprintf(dir, sizeof(dir), "bricks/%s", name);
    snprintf(path, sizeof(path), "%s/brick.json", dir);
    if (brick_parse(path, &own) != 0) return;
    if (!own.name[0] || strcmp(own.name, name) == 0) return;
    if (!brick_safe_path(own.name, 0)) return;
    const char *taken = NULL;
    for (int i = 0; i < project->dep_count; i++)
        if (strcmp(project->deps[i].name, own.name) == 0) taken = "a dependency already has that name";
    snprintf(to, sizeof(to), "bricks/%s", own.name);
    struct stat st;
    if (!taken && stat(to, &st) == 0) taken = "bricks/ already has a directory of that name";
    if (!taken && rename(dir, to) != 0) taken = "its directory could not be renamed";
    if (taken) {
        printf("  note: its brick.json calls it '%s', but %s: it is '%s' here, imported as \"%s\"\n",
               own.name, taken, name, name);
        return;
    }
    printf("  Named it '%s', as its brick.json does (to choose: clay bricks add <url> <name>)\n", own.name);
    snprintf(name, sz, "%s", own.name);
}

static int cmd_add(const char *url, const char *as, int yes) {
    BrickManifest m;
    int prc = brick_parse("brick.json", &m);
    if (prc != 0) {
        if (prc == -1) fprintf(stderr, "error: no brick.json found (run 'clay bricks init' first)\n");
        else fprintf(stderr, "error: brick.json is invalid\n");
        return 1;
    }

    /* no '/': a brick's name in the index (learn, learn@v0.2.0), for its repository */
    char found_url[BRICK_MAX_PATH];
    if (!strchr(url, '/')) {
        if (!registry_resolve(url, found_url, sizeof(found_url))) return 1;
        url = found_url;
    }

    if (strncmp(url, "http://", 7) == 0) {
        fprintf(stderr, "error: %s is fetched over http; bricks come over https only\n", url);
        return 1;
    }
    if (!brick_safe_url(url)) {
        fprintf(stderr, "error: invalid brick URL '%s'\n", url);
        return 1;
    }

    /* Determine brick name */
    char name[BRICK_MAX_NAME];
    url_to_name(url, name, sizeof(name));
    int own_name = 0;       /* may take the name its brick.json gives, once installed */
    if (!as) {
        char clone_url[BRICK_MAX_PATH], subpath[BRICK_MAX_PATH], ref[256];
        split_url_parts(url, clone_url, sizeof(clone_url),
                        subpath, sizeof(subpath), ref, sizeof(ref));
        if (!subpath[0]) {
            own_name = 1;
            /* the same repository added before, under whatever name, is that
             * dependency (to add it again, or change its pin) */
            for (int i = 0; i < m.dep_count; i++) {
                char a[BRICK_MAX_PATH], sa[BRICK_MAX_PATH], ra[256];
                split_url_parts(m.deps[i].url, a, sizeof(a), sa, sizeof(sa), ra, sizeof(ra));
                if (!sa[0] && same_repo_url(a, clone_url)) {
                    snprintf(name, sizeof(name), "%s", m.deps[i].name);
                    own_name = 0;
                    break;
                }
            }
        }
    }
    if (as) {
        char clone_url[BRICK_MAX_PATH], subpath[BRICK_MAX_PATH], ref[256];
        split_url_parts(url, clone_url, sizeof(clone_url),
                        subpath, sizeof(subpath), ref, sizeof(ref));
        if (!brick_safe_path(as, 0)) {
            fprintf(stderr, "error: invalid brick name '%s'\n", as);
            return 1;
        }
        if (subpath[0]) clip_fmt(name, sizeof(name), "%s/%s", as, subpath);
        else snprintf(name, sizeof(name), "%s", as);
    }
    if (!brick_safe_path(name, 1)) {
        fprintf(stderr, "error: invalid brick name '%s' derived from URL\n", name);
        return 1;
    }

    /* Already a dependency: the same URL is nothing to do; the same
     * repository with another @ref changes its pin (as `uv add`, `cargo add`
     * and `go get` do); another repository needs its own name. */
    int repin = -1;
    for (int i = 0; i < m.dep_count; i++) {
        if (strcmp(m.deps[i].name, name) != 0) continue;
        char a[BRICK_MAX_PATH], b[BRICK_MAX_PATH], sa[BRICK_MAX_PATH], sb[BRICK_MAX_PATH];
        char ra[256], rb[256];
        split_url_parts(m.deps[i].url, a, sizeof(a), sa, sizeof(sa), ra, sizeof(ra));
        split_url_parts(url, b, sizeof(b), sb, sizeof(sb), rb, sizeof(rb));
        if (strcmp(m.deps[i].url, url) == 0 || !same_repo_url(a, b) || strcmp(sa, sb) != 0) {
            if (strcmp(m.deps[i].url, url) == 0)
                fprintf(stderr, "'%s' is already a dependency\n", name);
            else
                fprintf(stderr, "'%s' is already a dependency, from %s\n"
                        "(remove it first, or give this one another name: clay bricks add <url> <name>)\n",
                        name, m.deps[i].url);
            return 1;
        }
        repin = i;
    }
    if (repin >= 0) {
        make_dir("bricks");
        static BrickDirSnap before_repin;
        brick_snap(&before_repin);
        g_visited_count = 0;
        if (install_dep(url, name, "") != 0) {
            brick_undo_install(&before_repin);
            fprintf(stderr, "'%s' was not changed\n", name);
            return 1;
        }
        printf("Changed '%s' from %s to %s\n", name, m.deps[repin].url, url);
        snprintf(m.deps[repin].url, sizeof(m.deps[repin].url), "%s", url);
        if (brick_save_deps("brick.json", &m) != 0) {
            fprintf(stderr, "error: cannot update brick.json\n");
            return 1;
        }
        bricks_write_lock(&m);
        return 0;
    }
    if (m.dep_count >= BRICK_MAX_DEPS) {
        fprintf(stderr, "error: too many dependencies\n");
        return 1;
    }

    /* Install it; on failure, take away whatever it left in bricks/ */
    make_dir("bricks");
    static BrickDirSnap before;
    brick_snap(&before);
    g_visited_count = 0;
    if (install_dep(url, name, "") != 0) {
        brick_undo_install(&before);
        fprintf(stderr, "'%s' was not added\n", name);
        return 1;
    }
    if (own_name) brick_take_own_name(name, sizeof(name), &m);
    char dir[BRICK_MAX_PATH * 2];
    brick_install_dir(url, name, dir, sizeof(dir));
    if (!native_consent(url, name, dir, yes)) {
        brick_undo_install(&before);
        printf("'%s' was not added\n", name);
        return 1;
    }

    /* Add to manifest */
    BrickDep *dep = &m.deps[m.dep_count++];
    strncpy(dep->name, name, sizeof(dep->name) - 1);
    strncpy(dep->url, url, sizeof(dep->url) - 1);
    if (brick_save_deps("brick.json", &m) != 0) {
        fprintf(stderr, "error: cannot update brick.json\n");
        return 1;
    }
    printf("Added '%s' to brick.json\n", name);
    bricks_write_lock(&m);
    return 0;
}

static int cmd_remove(const char *name) {
    BrickManifest m;
    int prc = brick_parse("brick.json", &m);
    if (prc != 0) {
        if (prc == -1) fprintf(stderr, "error: no brick.json found\n");
        else fprintf(stderr, "error: brick.json is invalid\n");
        return 1;
    }

    int found = -1;
    for (int i = 0; i < m.dep_count; i++) {
        if (strcmp(m.deps[i].name, name) == 0) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        fprintf(stderr, "'%s' is not a dependency\n", name);
        return 1;
    }

    /* The checkout this dependency lives in, worked out before it's removed */
    char clone_url[BRICK_MAX_PATH], subpath[BRICK_MAX_PATH], ref[256];
    split_url_parts(m.deps[found].url, clone_url, sizeof(clone_url),
                    subpath, sizeof(subpath), ref, sizeof(ref));
    char repo_dir[BRICK_MAX_PATH];
    dep_repo_dir(m.deps[found].url, m.deps[found].name, repo_dir, sizeof(repo_dir));

    /* Remove from array */
    for (int i = found; i < m.dep_count - 1; i++) {
        m.deps[i] = m.deps[i + 1];
    }
    m.dep_count--;
    if (brick_save_deps("brick.json", &m) != 0) {
        fprintf(stderr, "error: cannot update brick.json\n");
        return 1;
    }
    printf("Removed '%s' from brick.json\n", name);

    /* Delete the checkout unless another dependency still lives in it */
    int others_use_repo = 0;
    for (int i = 0; i < m.dep_count; i++) {
        char other_dir[BRICK_MAX_PATH];
        dep_repo_dir(m.deps[i].url, m.deps[i].name, other_dir, sizeof(other_dir));
        if (strcmp(other_dir, repo_dir) == 0) {
            others_use_repo = 1;
            break;
        }
    }
    if (!others_use_repo) {
        remove_dir(repo_dir);     /* nothing there to remove is fine too */
    }
    bricks_write_lock(&m);
    return 0;
}

static int cmd_list(void) {
    BrickManifest m;
    int prc = brick_parse("brick.json", &m);
    if (prc != 0) {
        if (prc == -1) fprintf(stderr, "error: no brick.json found\n");
        else fprintf(stderr, "error: brick.json is invalid\n");
        return 1;
    }
    printf("%s v%s\n", m.name, m.version);
    if (m.dep_count == 0) {
        printf("  (no dependencies)\n");
    } else {
        printf("  Dependencies:\n");
        for (int i = 0; i < m.dep_count; i++) {
            printf("    %s -> %s\n", m.deps[i].name, m.deps[i].url);
        }
    }
    return 0;
}

/* Update a single installed dependency by pulling latest or re-cloning */
/* Update one dependency; *changed is set when its checkout moved to a
 * different commit (or it had to be installed) */
static int update_dep(const char *url, const char *name, const char *by, int *changed) {
    *changed = 0;
    char clone_url[BRICK_MAX_PATH], subpath[BRICK_MAX_PATH], ref[256];
    split_url_parts(url, clone_url, sizeof(clone_url),
                    subpath, sizeof(subpath), ref, sizeof(ref));

    /* For monorepo, git operations target the repo root */
    char git_dir[BRICK_MAX_PATH];
    dep_repo_dir(url, name, git_dir, sizeof(git_dir));

    struct stat st;
    if (stat(git_dir, &st) != 0) {
        printf("  %s%s%s: not installed, installing...\n", BC("1;36"), name, BC_OFF);
        *changed = 1;
        return install_dep(url, name, by);  /* (and its dependencies) */
    }
    brick_visit(name, url, by);

    char before[128] = "", after[128] = "";
    get_dep_resolved(git_dir, before, sizeof(before));

    if (ref[0]) {
        if (run_git("-C", git_dir, "fetch", "--quiet", "origin", NULL) != 0) {
            fprintf(stderr, "  warning: fetch failed for %s\n", name);
            return -1;
        }
        if (run_git("-C", git_dir, "checkout", "--quiet", ref, NULL) != 0) {
            fprintf(stderr, "  error: could not check out '%s' for %s\n", ref, name);
            return -1;
        }
        sync_submodules(git_dir);
    } else {
        /* fetch, then move to the remote's default branch: a checkout made
         * from brick.lock is on a detached HEAD, where `git pull` fails */
        int rc = run_git("-C", git_dir, "fetch", "--quiet", "origin", NULL);
        if (rc == 0) rc = run_git("-C", git_dir, "checkout", "--quiet", "--detach", "origin/HEAD", NULL);
        if (rc != 0) {
            fprintf(stderr, "  warning: update failed for %s\n", name);
            return -1;
        }
        sync_submodules(git_dir);
    }
    get_dep_resolved(git_dir, after, sizeof(after));
    *changed = strcmp(before, after) != 0;
    if (*changed)
        print_moved(name, before, after);
    else
        printf("  %s%s: up to date (%.7s)%s\n", BC("2"), name, after, BC_OFF);
    return 0;
}

/* Update a list of dependencies (a manifest's), then the dependencies their
 * brick.json lists now, in the order install takes them. *updated counts
 * those that moved, *total those reached. Returns how many failed. */
static int update_deps(const BrickDep *deps, int n, const char *by, int *updated, int *total) {
    int state[BRICK_MAX_DEPS];
    int failed = 0;
    for (int i = 0; i < n; i++) {
        state[i] = 0;
        if (brick_was_visited(deps[i].name)) {
            brick_warn_other_pin(deps[i].name, deps[i].url, by);
            continue;
        }
        int changed = 0;
        (*total)++;
        if (update_dep(deps[i].url, deps[i].name, by, &changed) != 0) {
            failed++;
            continue;
        }
        if (changed) (*updated)++;
        state[i] = 1;
    }
    for (int i = 0; i < n; i++) {
        if (!state[i]) continue;
        char dir[BRICK_MAX_PATH], manifest[BRICK_MAX_PATH + 16];
        brick_install_dir(deps[i].url, deps[i].name, dir, sizeof(dir));
        snprintf(manifest, sizeof(manifest), "%s/brick.json", dir);
        BrickManifest sub;
        if (brick_parse(manifest, &sub) != 0 || sub.dep_count == 0) continue;
        failed += update_deps(sub.deps, sub.dep_count, deps[i].name, updated, total);
    }
    return failed;
}

static int cmd_update(void) {
    BrickManifest m;
    int prc = brick_parse("brick.json", &m);
    if (prc != 0) {
        if (prc == -1) fprintf(stderr, "error: no brick.json found\n");
        else fprintf(stderr, "error: brick.json is invalid\n");
        return 1;
    }
    if (m.dep_count == 0) {
        printf("No dependencies to update.\n");
        return 0;
    }
    printf("Updating %d dependenc%s...\n", m.dep_count,
           m.dep_count == 1 ? "y" : "ies");
    int updated = 0, total = 0;
    g_visited_count = 0;
    int failures = update_deps(m.deps, m.dep_count, "", &updated, &total);
    if (failures) {
        printf("%sDone with %d failure(s).%s\n", BC("31"), failures, BC_OFF);
    } else {
        bricks_write_lock(&m);
        if (updated == 0)
            printf("Everything was already up to date.\n");
        else
            printf("%sUpdated %d of %d dependenc%s.%s\n", BC("32"), updated, total,
                   total == 1 ? "y" : "ies", BC_OFF);
    }
    return failures ? 1 : 0;
}

static void bricks_usage(FILE *out) {
    fprintf(out, "Usage: clay bricks <command>\n\n");
    fprintf(out, "Commands:\n");
    fprintf(out, "  init              Create a new brick.json\n");
    fprintf(out, "  new <name> [--native] [--no-ci]\n");
    fprintf(out, "                    Create a brick in a new folder (--native: with a C plugin;\n");
    fprintf(out, "                    --no-ci: without the GitHub Actions workflow)\n");
    fprintf(out, "  install           Install dependencies from brick.json\n");
    fprintf(out, "  update            Update installed dependencies\n");
    fprintf(out, "  add <url> [name]  Add a dependency (name = its import path)\n");
    fprintf(out, "  add <brick>       Add a brick from the registry by its name\n");
    fprintf(out, "                    --yes: add a native brick without asking\n");
    fprintf(out, "  remove <name>     Remove a dependency\n");
    fprintf(out, "  list              Show project info and dependencies\n");
    fprintf(out, "  search [words]    Find bricks in the registry (clay-registry on GitHub)\n");
    fprintf(out, "  info <name>       What the registry says about a brick\n");
    fprintf(out, "  help              This list (also --help)\n");
}

int brick_command(int argc, char **argv) {
    /* unbuffered, so progress and errors (stderr) interleave in order even
     * when piped; these commands print little */
    setvbuf(stdout, NULL, _IONBF, 0);
    brick_color_init();
    if (argc < 1) {
        bricks_usage(stderr);
        return 1;
    }

    const char *cmd = argv[0];
    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
        bricks_usage(stdout);               /* asked for, so it is output and a success */
        return 0;
    } else if (strcmp(cmd, "init") == 0) {
        return cmd_init();
    } else if (strcmp(cmd, "new") == 0) {
        const char *given = NULL;
        int nargs = 0, native = 0, ci = 1;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--native") == 0) native = 1;
            else if (strcmp(argv[i], "--no-ci") == 0) ci = 0;
            else if (nargs++ == 0) given = argv[i];
        }
        if (nargs != 1) {
            fprintf(stderr, "Usage: clay bricks new <name> [--native] [--no-ci]\n");
            return 1;
        }
        return cmd_new(given, native, ci);
    } else if (strcmp(cmd, "install") == 0) {
        return cmd_install();
    } else if (strcmp(cmd, "update") == 0) {
        return cmd_update();
    } else if (strcmp(cmd, "add") == 0) {
        const char *args[2] = { NULL, NULL };
        int nargs = 0, yes = 0;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--yes") == 0 || strcmp(argv[i], "-y") == 0) yes = 1;
            else if (nargs < 2) args[nargs++] = argv[i];
            else nargs++;
        }
        if (nargs < 1 || nargs > 2) {
            fprintf(stderr, "Usage: clay bricks add <url|brick> [name] [--yes]\n");
            return 1;
        }
        return cmd_add(args[0], args[1], yes);
    } else if (strcmp(cmd, "search") == 0) {
        return cmd_search(argc - 1, argv + 1);
    } else if (strcmp(cmd, "info") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: clay bricks info <name>\n");
            return 1;
        }
        return cmd_info(argv[1]);
    } else if (strcmp(cmd, "remove") == 0) {
        if (argc < 2) {
            fprintf(stderr, "Usage: clay bricks remove <name>\n");
            return 1;
        }
        return cmd_remove(argv[1]);
    } else if (strcmp(cmd, "list") == 0) {
        return cmd_list();
    } else {
        fprintf(stderr, "Unknown bricks command: %s (clay bricks --help lists them)\n", cmd);
        return 1;
    }
}
