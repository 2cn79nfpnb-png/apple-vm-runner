/*
 * macapp-launcher: cross-platform self-extracting launcher for macapp-pack.
 *
 * The packager appends to this executable:
 *   payload archive (MACA1...)
 *   uint64 payload_length (little endian)
 *   "MACAPPF1"
 *
 * Build:
 *   gcc -O2 -static -o macapp-launcher launcher.c
 *   x86_64-w64-mingw32-gcc -O2 -static -o macapp-launcher.exe launcher.c
 *
 * This launcher does not contain a VM itself.  For a real start it drives
 * an installed Reims vGPU `reims-ctl` (Windows or Linux).  `--dry-run`
 * extracts the payload and prints the plan without needing Reims.
 */

#define _FILE_OFFSET_BITS 64
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <process.h>
#include <windows.h>
#define PATHSEP '\\'
#define FSEEK64 _fseeki64
#define FTELL64 _ftelli64
#define MKDIR_ONE(p) _mkdir(p)
static int access_x(const char *p) { return _access(p, 0) == 0; }
#else
#include <sys/wait.h>
#include <unistd.h>
#define PATHSEP '/'
#define FSEEK64 fseeko
#define FTELL64 ftello
#define MKDIR_ONE(p) mkdir((p), 0755)
static int access_x(const char *p) { return access(p, X_OK) == 0; }
#endif

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#endif

#define ARCHIVE_MAGIC "MACA1\0\0\0"
#define FOOTER_MAGIC "MACAPPF1"
#define MAX_CONF 65536

typedef struct {
    char name[256];
    char slug[160];
    char vm_name[256];
    char bundle_id[256];
    char payload[512];
    char ipsw[512];
    char input_type[32];
} Config;

static void err_msg(const char *msg) { fprintf(stderr, "macapp: %s\n", msg); }

static uint32_t rd_u32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64(const unsigned char *p) {
    return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}

static int mkdir_p(const char *path_in) {
    char tmp[PATH_MAX];
    size_t len, i;
    if (!path_in || !*path_in) return -1;
    snprintf(tmp, sizeof(tmp), "%s", path_in);
    len = strlen(tmp);
    while (len > 1 && (tmp[len - 1] == '/' || tmp[len - 1] == '\\')) tmp[--len] = '\0';
    for (i = 1; i < len; i++) {
        char c = tmp[i];
        if (c == '/' || c == '\\') {
            tmp[i] = '\0';
#ifdef _WIN32
            if (!(strlen(tmp) == 2 && tmp[1] == ':'))
#endif
            {
                struct stat st;
                if (stat(tmp, &st) != 0) {
                    if (MKDIR_ONE(tmp) != 0 && errno != EEXIST) return -1;
                } else if (!S_ISDIR(st.st_mode)) {
                    return -1;
                }
            }
            tmp[i] = c;
        }
    }
    {
        struct stat st;
        if (stat(tmp, &st) == 0) return S_ISDIR(st.st_mode) ? 0 : -1;
        return MKDIR_ONE(tmp) == 0 || errno == EEXIST ? 0 : -1;
    }
}

static int mkdir_parent(const char *file_path) {
    char tmp[PATH_MAX];
    char *slash;
    snprintf(tmp, sizeof(tmp), "%s", file_path);
    slash = strrchr(tmp, '/');
    if (!slash) slash = strrchr(tmp, '\\');
    if (!slash) return 0;
    *slash = '\0';
    if (!*tmp) return 0;
    return mkdir_p(tmp);
}

static int get_self_path(char *out, size_t outsz) {
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)outsz);
    if (n == 0 || n >= outsz) return -1;
    return 0;
#else
    ssize_t n = readlink("/proc/self/exe", out, outsz - 1);
    if (n <= 0 || (size_t)n >= outsz) return -1;
    out[n] = '\0';
    return 0;
#endif
}

static void dir_of(const char *path, char *out, size_t outsz) {
    char *slash;
    snprintf(out, outsz, "%s", path);
    slash = strrchr(out, '/');
#ifdef _WIN32
    {
        char *bs = strrchr(out, '\\');
        if (!slash || (bs && bs > slash)) slash = bs;
    }
#endif
    if (slash)
        *slash = '\0';
    else
        snprintf(out, outsz, ".");
}



static int copy_stream(FILE *in, FILE *out, uint64_t n) {
    unsigned char buf[65536];
    while (n > 0) {
        size_t want = n > sizeof(buf) ? sizeof(buf) : (size_t)n;
        size_t got = fread(buf, 1, want, in);
        if (got != want) return -1;
        if (fwrite(buf, 1, got, out) != got) return -1;
        n -= got;
    }
    return 0;
}

static int skip_stream(FILE *in, uint64_t n) {
    unsigned char buf[4096];
    while (n > 0) {
        size_t want = n > sizeof(buf) ? sizeof(buf) : (size_t)n;
        size_t got = fread(buf, 1, want, in);
        if (got != want) return -1;
        n -= got;
    }
    return 0;
}

/* Reject absolute paths, drive letters, and ".." components. */
static int safe_rel_path(const char *p) {
    const char *s;
    if (!p || !*p) return 0;
    if (p[0] == '/' || p[0] == '\\') return 0;
    for (s = p; *s; s++)
        if (*s == ':') return 0;
    s = p;
    while (*s) {
        const char *e = s;
        while (*e && *e != '/' && *e != '\\') e++;
        if ((e - s) == 2 && s[0] == '.' && s[1] == '.') return 0;
        s = *e ? e + 1 : e;
    }
    return 1;
}

static int extract_payload(FILE *f, uint64_t payload_off, uint64_t payload_len,
                           const char *dest) {
    unsigned char magic[8], hdr[13];
    unsigned char *path = NULL;
    uint32_t count, i;
    uint64_t remaining = payload_len;
    int rc = -1;

    if (payload_len < 12 || FSEEK64(f, (long long)payload_off, SEEK_SET) != 0) return -1;
    if (fread(magic, 1, 8, f) != 8 || memcmp(magic, ARCHIVE_MAGIC, 8) != 0) {
        err_msg("payload magic mismatch");
        return -1;
    }
    if (fread(hdr, 1, 4, f) != 4) return -1;
    remaining -= 12;
    count = rd_u32(hdr);
    if (count == 0 || count > 1000000) {
        err_msg("bad archive entry count");
        return -1;
    }
    for (i = 0; i < count; i++) {
        unsigned char kind;
        uint32_t path_len;
        uint64_t data_len;
        char *full = NULL;
        size_t full_len;
        if (remaining < 13 || fread(hdr, 1, 13, f) != 13) goto done;
        remaining -= 13;
        kind = hdr[0];
        path_len = rd_u32(hdr + 1);
        data_len = rd_u64(hdr + 5);
        if (path_len == 0 || path_len > 4095 || remaining < (uint64_t)path_len + data_len) {
            err_msg("corrupt archive entry");
            goto done;
        }
        path = (unsigned char *)malloc((size_t)path_len + 1);
        if (!path) goto done;
        if (fread(path, 1, path_len, f) != path_len) goto done;
        path[path_len] = '\0';
        remaining -= path_len;
        if (!safe_rel_path((const char *)path)) {
            err_msg("unsafe path in archive");
            goto done;
        }
        full_len = strlen(dest) + 1 + path_len + 1;
        full = (char *)malloc(full_len);
        if (!full) goto done;
        snprintf(full, full_len, "%s/%s", dest, (char *)path);

        if (kind == 'D' || kind == 'd') {
            if (mkdir_p(full) != 0) {
                err_msg("mkdir failed");
                free(full);
                goto done;
            }
            if (data_len && skip_stream(f, data_len) != 0) {
                free(full);
                goto done;
            }
        } else if (kind == 'F' || kind == 'f') {
            FILE *out;
            if (mkdir_parent(full) != 0) {
                err_msg("mkdir parent failed");
                free(full);
                goto done;
            }
            out = fopen(full, "wb");
            if (!out) {
                err_msg("cannot create extracted file");
                free(full);
                goto done;
            }
            if (copy_stream(f, out, data_len) != 0) {
                fclose(out);
                free(full);
                err_msg("short read while extracting");
                goto done;
            }
            fclose(out);
        } else if (kind == 'L' || kind == 'l') {
#ifdef _WIN32
            if (skip_stream(f, data_len) != 0) {
                free(full);
                goto done;
            }
#else
            char *target = (char *)malloc((size_t)data_len + 1);
            if (!target || mkdir_parent(full) != 0) {
                free(target);
                free(full);
                goto done;
            }
            if (fread(target, 1, (size_t)data_len, f) != data_len) {
                free(target);
                free(full);
                goto done;
            }
            target[data_len] = '\0';
            unlink(full);
            if (symlink(target, full) != 0) {
                /* Non-fatal: some filesystems don't allow symlinks. */
            }
            free(target);
#endif
        } else {
            err_msg("unknown archive entry kind");
            free(full);
            goto done;
        }
        remaining -= data_len;
        free(full);
        free(path);
        path = NULL;
    }
    rc = 0;
done:
    free(path);
    return rc;
}

static void strip_eol(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
}

static int load_conf(const char *path, Config *c) {
    FILE *f;
    char line[1024];
    memset(c, 0, sizeof(*c));
    snprintf(c->ipsw, sizeof(c->ipsw), "latest");
    f = fopen(path, "rb");
    if (!f) return -1;
    while (fgets(line, sizeof(line), f)) {
        char *eq;
        strip_eol(line);
        if (line[0] == '#' || line[0] == '\0') continue;
        eq = strchr(line, '=');
        if (!eq) continue;
        *eq++ = '\0';
        if (strcmp(line, "name") == 0)
            snprintf(c->name, sizeof(c->name), "%s", eq);
        else if (strcmp(line, "slug") == 0)
            snprintf(c->slug, sizeof(c->slug), "%s", eq);
        else if (strcmp(line, "vm_name") == 0)
            snprintf(c->vm_name, sizeof(c->vm_name), "%s", eq);
        else if (strcmp(line, "bundle_id") == 0)
            snprintf(c->bundle_id, sizeof(c->bundle_id), "%s", eq);
        else if (strcmp(line, "payload") == 0)
            snprintf(c->payload, sizeof(c->payload), "%s", eq);
        else if (strcmp(line, "ipsw") == 0)
            snprintf(c->ipsw, sizeof(c->ipsw), "%s", eq);
        else if (strcmp(line, "input_type") == 0)
            snprintf(c->input_type, sizeof(c->input_type), "%s", eq);
    }
    fclose(f);
    if (!c->slug[0] || !c->payload[0]) return -1;
    if (!c->vm_name[0]) snprintf(c->vm_name, sizeof(c->vm_name), "macapp-%s", c->slug);
    if (!c->name[0]) snprintf(c->name, sizeof(c->name), "%s", c->slug);
    return 0;
}

static void cache_root(char *out, size_t outsz) {
#ifdef _WIN32
    const char *base = getenv("LOCALAPPDATA");
    if (!base || !*base) base = getenv("TEMP");
    if (!base || !*base) base = ".";
    snprintf(out, outsz, "%s/MacAppPackager", base);
#else
    const char *base = getenv("XDG_DATA_HOME");
    if (base && *base) {
        snprintf(out, outsz, "%s/macapp-packager", base);
    } else {
        const char *home = getenv("HOME");
        if (!home || !*home) home = ".";
        snprintf(out, outsz, "%s/.local/share/macapp-packager", home);
    }
#endif
}

static int find_reims_ctl(const char *self_path, const char *override_path,
                          char *out, size_t outsz) {
    char dir[PATH_MAX], cand[PATH_MAX];
    if (override_path && *override_path && access_x(override_path)) {
        snprintf(out, outsz, "%s", override_path);
        return 0;
    }
    {
        const char *env = getenv("REIMS_CTL");
        if (env && *env && access_x(env)) {
            snprintf(out, outsz, "%s", env);
            return 0;
        }
    }
    dir_of(self_path, dir, sizeof(dir));
#ifdef _WIN32
    snprintf(cand, sizeof(cand), "%s/reims-ctl.exe", dir);
    if (access_x(cand)) {
        snprintf(out, outsz, "%s", cand);
        return 0;
    }
    {
        char found[MAX_PATH];
        if (SearchPathA(NULL, "reims-ctl.exe", NULL, (DWORD)sizeof(found), found, NULL) > 0) {
            snprintf(out, outsz, "%s", found);
            return 0;
        }
    }
#else
    snprintf(cand, sizeof(cand), "%s/reims-ctl", dir);
    if (access_x(cand)) {
        snprintf(out, outsz, "%s", cand);
        return 0;
    }
    {
        const char *path_env = getenv("PATH");
        if (path_env) {
            const char *p = path_env;
            while (*p) {
                const char *e = strchr(p, ':');
                size_t n = e ? (size_t)(e - p) : strlen(p);
                if (n > 0 && n + 16 < sizeof(cand)) {
                    memcpy(cand, p, n);
                    cand[n] = '\0';
                    strncat(cand, "/reims-ctl", sizeof(cand) - strlen(cand) - 1);
                    if (access_x(cand)) {
                        snprintf(out, outsz, "%s", cand);
                        return 0;
                    }
                }
                if (!e) break;
                p = e + 1;
            }
        }
    }
#endif
    return -1;
}

static void quote_arg(const char *arg, char *out, size_t outsz) {
    size_t o = 0;
    const char *p;
#ifdef _WIN32
    if (o + 2 < outsz) out[o++] = '"';
    for (p = arg; *p && o + 3 < outsz; p++) {
        if (*p == '"' && o + 3 < outsz) out[o++] = '\\';
        out[o++] = *p;
    }
    if (o + 1 < outsz) out[o++] = '"';
#else
    if (o + 2 < outsz) out[o++] = '\'';
    for (p = arg; *p && o + 4 < outsz; p++) {
        if (*p == '\'') {
            memcpy(out + o, "'\\''", 4);
            o += 4;
        } else {
            out[o++] = *p;
        }
    }
    if (o + 1 < outsz) out[o++] = '\'';
#endif
    out[o] = '\0';
}

/* Build and run: reims_ctl arg1 arg2 ...; if quiet, redirect output. */
static int run_reims(const char *reims, const char *const *args, int nargs, int quiet) {
    char cmd[16384];
    char q[PATH_MAX + 32];
    size_t used = 0;
    int i, rc;
    quote_arg(reims, q, sizeof(q));
    used += (size_t)snprintf(cmd + used, sizeof(cmd) - used, "%s", q);
    for (i = 0; i < nargs; i++) {
        quote_arg(args[i], q, sizeof(q));
        if (used + strlen(q) + 2 >= sizeof(cmd)) return -1;
        used += (size_t)snprintf(cmd + used, sizeof(cmd) - used, " %s", q);
    }
#ifdef _WIN32
    if (used + 20 < sizeof(cmd))
        used += (size_t)snprintf(cmd + used, sizeof(cmd) - used, quiet ? " >NUL 2>NUL" : "");
#else
    if (used + 24 < sizeof(cmd))
        used += (size_t)snprintf(cmd + used, sizeof(cmd) - used, quiet ? " >/dev/null 2>&1" : "");
#endif
    rc = system(cmd);
    if (rc == -1) return -1;
#ifdef _WIN32
    return rc;
#else
    return (rc >= 0 && WIFEXITED(rc)) ? WEXITSTATUS(rc) : -1;
#endif
}

static void print_plan(const Config *c, const char *dir, const char *reims) {
    char payload_path[PATH_MAX + 600];
    const char *prog = reims && *reims ? reims : "reims-ctl";
    snprintf(payload_path, sizeof(payload_path), "%s/%s", dir, c->payload);
    printf("MacApp package: %s\n", c->name);
    if (c->bundle_id[0]) printf("Bundle id:      %s\n", c->bundle_id);
    printf("Extracted to:   %s\n", dir);
    printf("Reims VM:       %s (arm64 Apple Silicon macOS guest; x86-64 host uses TCG)\n", c->vm_name);
    printf("Payload:        %s\n", payload_path);
    printf("Planned commands:\n");
    printf("  %s show %s || %s create %s --ipsw %s   # first run creates the VM\n", prog, c->vm_name, prog, c->vm_name, c->ipsw);
    printf("  %s start %s%*s   # finish macOS Setup Assistant once\n", prog, c->vm_name, 6, "");
    printf("  %s send %s \"%s\"   # while the VM is running\n", prog, c->vm_name, payload_path);
    printf("Then in macOS: Finder > Files > unzip > double-click \"Install %s.command\".\n", c->name);
}

static void usage(void) {
    printf(
        "macapp-launcher (macapp-pack self-extracting launcher)\n"
        "Usage: <app>.exe [options]\n"
        "  --dry-run            extract payload and print the plan; no Reims needed\n"
        "  --print-plan         same as --dry-run\n"
        "  --where              print extraction directory and exit\n"
        "  --reims-ctl PATH     use this reims-ctl binary\n"
        "  --reims-ctl=PATH\n"
        "  --help, --version\n"
        "Without --dry-run/--where, runs reims-ctl to create/reuse the VM, send\n"
        "the payload, and start it. Set REIMS_CTL or MACAPP_IPSW to override.\n");
}

int main(int argc, char **argv) {
    char self[PATH_MAX];
    char root[PATH_MAX], dir[PATH_MAX];
    char conf_path[PATH_MAX + 32];
    char payload_path[PATH_MAX + 600];
    char reims[PATH_MAX];
    const char *reims_opt = NULL;
    int dry_run = 0, print_plan_only = 0, where_only = 0;
    int i, rc;
    FILE *f;
    unsigned char footer[16];
    uint64_t payload_len, file_size, payload_off;
    Config cfg;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage();
            return 0;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("macapp-launcher 0.2.0\n");
            return 0;
        } else if (strcmp(argv[i], "--dry-run") == 0 || strcmp(argv[i], "--print-plan") == 0) {
            dry_run = 1;
            print_plan_only = 1;
        } else if (strcmp(argv[i], "--where") == 0) {
            where_only = 1;
        } else if (strcmp(argv[i], "--reims-ctl") == 0 && i + 1 < argc) {
            reims_opt = argv[++i];
        } else if (strncmp(argv[i], "--reims-ctl=", 12) == 0) {
            reims_opt = argv[i] + 12;
        } else {
            fprintf(stderr, "macapp: unknown option: %s\n", argv[i]);
            usage();
            return 64;
        }
    }

    if (get_self_path(self, sizeof(self)) != 0) {
        err_msg("cannot locate own executable");
        return 1;
    }
    f = fopen(self, "rb");
    if (!f) {
        err_msg("cannot open own executable");
        return 1;
    }
    if (FSEEK64(f, 0, SEEK_END) != 0 || (file_size = (uint64_t)FTELL64(f)) < 24 ||
        FSEEK64(f, -16, SEEK_END) != 0 || fread(footer, 1, 16, f) != 16 ||
        memcmp(footer + 8, FOOTER_MAGIC, 8) != 0) {
        err_msg("no embedded MacApp payload (is this a raw launcher template?)");
        fclose(f);
        return 1;
    }
    payload_len = rd_u64(footer);
    if (payload_len > file_size - 16 || payload_len < 12) {
        err_msg("corrupt payload length");
        fclose(f);
        return 1;
    }
    payload_off = file_size - 16 - payload_len;

    cache_root(root, sizeof(root));
    if (mkdir_p(root) != 0) {
        err_msg("cannot create cache directory");
        fclose(f);
        return 1;
    }
    {
        /* We need the slug from the archive, but the destination directory is
         * derived from the payload length; extract to a temp name first, then
         * read macapp.conf and reuse that directory.  Simpler: scan conf from
         * a tiny extraction under the length-based dir, then keep it. */
        char tmpdir[PATH_MAX + 64];
        snprintf(tmpdir, sizeof(tmpdir), "%s/pkg-%08llx", root, (unsigned long long)payload_len);
        if (mkdir_p(tmpdir) != 0) {
            err_msg("cannot create extraction directory");
            fclose(f);
            return 1;
        }
        if (extract_payload(f, payload_off, payload_len, tmpdir) != 0) {
            fclose(f);
            return 1;
        }
        fclose(f);
        snprintf(conf_path, sizeof(conf_path), "%s/macapp.conf", tmpdir);
        if (load_conf(conf_path, &cfg) != 0) {
            err_msg("macapp.conf missing or invalid in payload");
            return 1;
        }
        snprintf(dir, sizeof(dir), "%s", tmpdir);
    }

    if (where_only) {
        printf("%s\n", dir);
        return 0;
    }
    snprintf(payload_path, sizeof(payload_path), "%s/%s", dir, cfg.payload);

    if (dry_run || print_plan_only) {
        print_plan(&cfg, dir, reims_opt);
        return 0;
    }

    if (find_reims_ctl(self, reims_opt, reims, sizeof(reims)) != 0) {
        fprintf(stderr,
                "macapp: reims-ctl not found.\n"
                "  Windows: irm https://raw.githubusercontent.com/steelbrain/reims-vgpu/master/scripts/get.ps1 | iex\n"
                "  Linux:   curl -fsSL https://raw.githubusercontent.com/steelbrain/reims-vgpu/master/scripts/get.sh | sh\n"
                "Or pass --reims-ctl PATH. Use --dry-run to inspect the package without Reims.\n");
        return 2;
    }

    {
        const char *show_args[2] = { "show", cfg.vm_name };
        const char *create_args[4] = { "create", cfg.vm_name, "--ipsw", cfg.ipsw };
        const char *send_args[3] = { "send", cfg.vm_name, payload_path };
        if (run_reims(reims, show_args, 2, 1) != 0) {
            printf("macapp: creating VM %s (IPSW: %s)...\n", cfg.vm_name, cfg.ipsw);
            rc = run_reims(reims, create_args, 4, 0);
            if (rc != 0) {
                fprintf(stderr, "macapp: reims-ctl create failed (exit %d)\n", rc);
                return rc ? rc : 1;
            }
            printf("\nmacapp: VM created. First-time setup:\n"
                   "  1. run:  \"%s\" start %s\n"
                   "  2. finish macOS Setup Assistant in the VM window.\n"
                   "  3. while the VM is running, run this launcher again to send the app.\n",
                   reims, cfg.vm_name);
            return 0;
        }
        printf("macapp: VM %s exists; sending payload to its read-only \"Files\" disc...\n", cfg.vm_name);
        rc = run_reims(reims, send_args, 3, 0);
        if (rc != 0) {
            fprintf(stderr,
                    "macapp: the VM is not running (or the Files disc is still attached).\n"
                    "Start it and run this launcher again:\n"
                    "  \"%s\" start %s\n"
                    "If macOS already has a Files disc mounted, eject it first and rerun.\n",
                    reims, cfg.vm_name);
            return 3;
        }
        printf("\nmacapp: payload delivered.\n"
               "In macOS open Finder > Files (/Volumes/Files), unzip the payload and\n"
               "double-click \"Install %s.command\" (or open the .dmg when payload is a DMG).\n",
               cfg.name);
    }
    return 0;
}
