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
#include <time.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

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
#include <fcntl.h>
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
    char installer[256];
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
#elif defined(__APPLE__)
    uint32_t size = (uint32_t)outsz;
    if (_NSGetExecutablePath(out, &size) != 0 || size > outsz) return -1;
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
        else if (strcmp(line, "installer") == 0)
            snprintf(c->installer, sizeof(c->installer), "%s", eq);
    }
    fclose(f);
    if (!c->slug[0] || !c->payload[0]) return -1;
    if (!c->vm_name[0]) snprintf(c->vm_name, sizeof(c->vm_name), "macapp-%s", c->slug);
    if (!c->name[0]) snprintf(c->name, sizeof(c->name), "%s", c->slug);
    if (!c->installer[0]) snprintf(c->installer, sizeof(c->installer), "Install %s.command", c->name);
    return 0;
}

static void cache_root(char *out, size_t outsz) {
    const char *override = getenv("MACAPP_CACHE_DIR");
    if (override && *override) {
        snprintf(out, outsz, "%s", override);
        return;
    }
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
    int i;
    quote_arg(reims, q, sizeof(q));
    used += (size_t)snprintf(cmd + used, sizeof(cmd) - used, "%s", q);
    for (i = 0; i < nargs; i++) {
        quote_arg(args[i], q, sizeof(q));
        if (used + strlen(q) + 2 >= sizeof(cmd)) return -1;
        used += (size_t)snprintf(cmd + used, sizeof(cmd) - used, " %s", q);
    }
#ifdef _WIN32
    {
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        HANDLE hIn = NULL, hOut = NULL, hErr = NULL;
        DWORD code = 1;
        BOOL ok;
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        if (quiet) {
            SECURITY_ATTRIBUTES sa;
            memset(&sa, 0, sizeof(sa));
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = TRUE;
            hIn = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            hOut = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            hErr = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        } else {
            HANDLE src[3];
            HANDLE dst[3] = { NULL, NULL, NULL };
            int k;
            src[0] = GetStdHandle(STD_INPUT_HANDLE);
            src[1] = GetStdHandle(STD_OUTPUT_HANDLE);
            src[2] = GetStdHandle(STD_ERROR_HANDLE);
            for (k = 0; k < 3; k++) {
                if (src[k] != NULL && src[k] != INVALID_HANDLE_VALUE &&
                    DuplicateHandle(GetCurrentProcess(), src[k], GetCurrentProcess(), &dst[k],
                                    0, TRUE, DUPLICATE_SAME_ACCESS)) {
                    /* dst[k] is inheritable */
                } else {
                    SECURITY_ATTRIBUTES sa;
                    memset(&sa, 0, sizeof(sa));
                    sa.nLength = sizeof(sa);
                    sa.bInheritHandle = TRUE;
                    if (k == 0)
                        dst[k] = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                             &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                    else
                        dst[k] = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                             &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                }
            }
            hIn = dst[0];
            hOut = dst[1];
            hErr = dst[2];
        }
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = hIn;
        si.hStdOutput = hOut;
        si.hStdError = hErr;
        ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, quiet ? CREATE_NO_WINDOW : 0,
                            NULL, NULL, &si, &pi);
        if (quiet) {
            if (hIn != NULL && hIn != INVALID_HANDLE_VALUE) CloseHandle(hIn);
            if (hOut != NULL && hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);
            if (hErr != NULL && hErr != INVALID_HANDLE_VALUE) CloseHandle(hErr);
        } else {
            if (hIn != NULL) CloseHandle(hIn);
            if (hOut != NULL) CloseHandle(hOut);
            if (hErr != NULL) CloseHandle(hErr);
        }
        if (!ok) return -1;
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return (int)code;
    }
#else
    {
        int rc;
        if (quiet && used + 24 < sizeof(cmd))
            snprintf(cmd + used, sizeof(cmd) - used, " >/dev/null 2>&1");
        rc = system(cmd);
        if (rc == -1) return -1;
        return (rc >= 0 && WIFEXITED(rc)) ? WEXITSTATUS(rc) : -1;
    }
#endif
}

#ifdef _WIN32
#define POPEN _popen
#define PCLOSE _pclose
#else
#define POPEN popen
#define PCLOSE pclose
#endif

static int file_exists(const char *path) {
#ifdef _WIN32
    return _access(path, 0) == 0;
#else
    return access(path, F_OK) == 0;
#endif
}

/* True only for a regular file. On Windows `aux.pre-eacs` is a reserved device
 * name, so plain `_access`/`stat` on it hits the AUX device instead of the file
 * that Reims stores in the VM directory. Query the verbatim path first and fall
 * back to enumerating the directory (Wine and Windows both honour `\\?\`). */
static int regular_file_exists(const char *path) {
#ifdef _WIN32
    char vp[PATH_MAX + 16];
    DWORD attrs;
    if (strlen(path) + 5 < sizeof(vp) &&
        path[0] && path[1] == ':' && (path[2] == '\\' || path[2] == '/')) {
        snprintf(vp, sizeof(vp), "\\\\?\\%s", path);
        attrs = GetFileAttributesA(vp);
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
            return 1;
    }
    attrs = GetFileAttributesA(path);
    if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY))
        return 1;
    {
        char dir[PATH_MAX], pat[PATH_MAX + 8];
        const char *base = NULL, *q;
        WIN32_FIND_DATAA fd;
        HANDLE h;
        for (q = path; *q; q++)
            if (*q == '\\' || *q == '/') base = q;
        if (!base || base == path) return 0;
        if ((size_t)(base - path) + 3 >= sizeof(dir)) return 0;
        memcpy(dir, path, (size_t)(base - path));
        dir[base - path] = '\0';
        snprintf(pat, sizeof(pat), "%s/*", dir);
        h = FindFirstFileA(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) return 0;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                _stricmp(fd.cFileName, base + 1) == 0) {
                FindClose(h);
                return 1;
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    return 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static void sleep_ms(unsigned int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
#endif
}

/* Run reims-ctl and capture stdout into out. Returns exit status. */
static int run_capture(const char *reims, const char *const *args, int nargs,
                       char *out, size_t outsz) {
    char cmd[16384];
    char q[PATH_MAX + 32];
    size_t used = 0;
    int i, rc;
    FILE *pipe;
    size_t got = 0;
    if (outsz) out[0] = '\0';
    quote_arg(reims, q, sizeof(q));
    used += (size_t)snprintf(cmd + used, sizeof(cmd) - used, "%s", q);
    for (i = 0; i < nargs; i++) {
        quote_arg(args[i], q, sizeof(q));
        if (used + strlen(q) + 2 >= sizeof(cmd)) return -1;
        used += (size_t)snprintf(cmd + used, sizeof(cmd) - used, " %s", q);
    }
#ifdef _WIN32
    {
        SECURITY_ATTRIBUTES sa;
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        HANDLE hRead = NULL, hWrite = NULL, hNul = INVALID_HANDLE_VALUE;
        DWORD exit_code = 1;
        BOOL ok;
        memset(&sa, 0, sizeof(sa));
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return -1;
        SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
        hNul = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = hNul;
        si.hStdOutput = hWrite;
        si.hStdError = hNul;
        ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL,
                            &si, &pi);
        CloseHandle(hWrite);
        if (!ok) {
            CloseHandle(hRead);
            if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
            return -1;
        }
        if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
        for (;;) {
            DWORD n = 0;
            if (got + 1 >= outsz) break;
            if (!ReadFile(hRead, out + got, (DWORD)(outsz - 1 - got), &n, NULL) || n == 0)
                break;
            got += n;
        }
        out[got] = '\0';
        CloseHandle(hRead);
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return (int)exit_code;
    }
#else
    pipe = POPEN(cmd, "r");
    if (!pipe) return -1;
    while (got + 1 < outsz) {
        size_t n = fread(out + got, 1, outsz - 1 - got, pipe);
        got += n;
        if (n == 0) break;
    }
    out[got] = '\0';
    rc = PCLOSE(pipe);
    return (rc >= 0 && WIFEXITED(rc)) ? WEXITSTATUS(rc) : -1;
#endif
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int json_u4(const char *p, unsigned int *v) {
    unsigned int x = 0;
    int i;
    for (i = 0; i < 4; i++) {
        int h = hexval((unsigned char)p[i]);
        if (h < 0) return -1;
        x = (x << 4) | (unsigned int)h;
    }
    *v = x;
    return 0;
}

static size_t utf8_put(unsigned int cp, char *out, size_t o, size_t outsz) {
    if (cp < 0x80) {
        if (o + 1 < outsz) out[o++] = (char)cp;
    } else if (cp < 0x800) {
        if (o + 2 < outsz) {
            out[o++] = (char)(0xC0 | (cp >> 6));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp < 0x10000) {
        if (o + 3 < outsz) {
            out[o++] = (char)(0xE0 | (cp >> 12));
            out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (o + 4 < outsz) {
        out[o++] = (char)(0xF0 | (cp >> 18));
        out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[o++] = (char)(0x80 | (cp & 0x3F));
    }
    return o;
}

/* Parse a JSON string starting at p (which points at the opening quote).
 * Returns pointer just past the closing quote, or NULL. */
static const char *json_string(const char *p, char *out, size_t outsz) {
    size_t o = 0;
    if (!p || *p != '"') return NULL;
    p++;
    while (*p && *p != '"') {
        unsigned int cp;
        if (*p == '\\') {
            p++;
            switch (*p) {
                case '"': case '\\': case '/': cp = (unsigned char)*p; p++; break;
                case 'b': cp = '\b'; p++; break;
                case 'f': cp = '\f'; p++; break;
                case 'n': cp = '\n'; p++; break;
                case 'r': cp = '\r'; p++; break;
                case 't': cp = '\t'; p++; break;
                case 'u':
                    if (json_u4(p + 1, &cp) != 0) return NULL;
                    p += 5;
                    if (cp >= 0xD800 && cp <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                        unsigned int low;
                        if (json_u4(p + 2, &low) == 0 && low >= 0xDC00 && low <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                            p += 6;
                        }
                    }
                    break;
                default: return NULL;
            }
        } else {
            cp = (unsigned char)*p++;
        }
        if (out) o = utf8_put(cp, out, o, outsz);
    }
    if (*p != '"') return NULL;
    if (out && outsz) out[o < outsz ? o : outsz - 1] = '\0';
    return p + 1;
}

/* Find a string field "key": "value" between start and end. */
static const char *json_field(const char *start, const char *end, const char *key,
                              char *out, size_t outsz) {
    char pat[64];
    const char *p = start;
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    while ((p = strstr(p, pat)) != NULL && (!end || p < end)) {
        const char *q = p + strlen(pat);
        while ((!end || q < end) && isspace((unsigned char)*q)) q++;
        if (q < end && *q == ':') {
            const char *v;
            q++;
            while ((!end || q < end) && isspace((unsigned char)*q)) q++;
            if (q < end && *q == '"') {
                v = json_string(q, out, outsz);
                if (v) return v;
            }
        }
        p = q;
    }
    return NULL;
}

typedef struct {
    int exists;
    int running;
    int first_boot_left;
    int has_dir;
    char dir[PATH_MAX];
    char state[64];
} VmInfo;

/* Ask `reims-ctl list --json` about the VM. Returns 0 on a valid query (even if missing). */
static int query_vm_state(const char *reims, const char *vm, VmInfo *vi) {
    const char *args[2] = { "list", "--json" };
    char *buf;
    const char *p;
    int rc;
    memset(vi, 0, sizeof(*vi));
    buf = (char *)malloc(262144);
    if (!buf) return -1;
    rc = run_capture(reims, args, 2, buf, 262144);
    if (rc != 0 || !buf[0]) {
        free(buf);
        return -1;
    }
    p = buf;
    while ((p = strstr(p, "\"name\"")) != NULL) {
        const char *obj_start = p;
        const char *obj_end = strchr(p, '}');
        char name[256];
        if (!obj_end) obj_end = p + strlen(p);
        while (obj_start > buf && *obj_start != '{') obj_start--;
        if (json_field(obj_start, obj_end, "name", name, sizeof(name)) &&
            strcmp(name, vm) == 0) {
            char state[64] = "";
            char dir[PATH_MAX] = "";
            vi->exists = 1;
            if (json_field(obj_start, obj_end, "state", state, sizeof(state))) {
                snprintf(vi->state, sizeof(vi->state), "%s", state);
                vi->running = strcmp(state, "running") == 0 || strcmp(state, "paused") == 0;
            }
            if (json_field(obj_start, obj_end, "dir", dir, sizeof(dir))) {
                vi->has_dir = 1;
                snprintf(vi->dir, sizeof(vi->dir), "%s", dir);
                if (dir[0]) {
                    /* Same rule as upstream reims-ctl first_boot::left(): both
                     * copies must be regular files. */
                    char isc[PATH_MAX + 32], aux[PATH_MAX + 32];
                    int isc_ok, aux_ok;
                    snprintf(isc, sizeof(isc), "%s/isc.pre-eacs", dir);
                    snprintf(aux, sizeof(aux), "%s/aux.pre-eacs", dir);
                    isc_ok = regular_file_exists(isc);
                    aux_ok = regular_file_exists(aux);
                    if (isc_ok && aux_ok) vi->first_boot_left = 1;
                    if (getenv("MACAPP_DEBUG"))
                        fprintf(stderr, "macapp-debug: dir=%s isc=%d aux=%d\n",
                                dir, isc_ok, aux_ok);
                }
            }
            break;
        }
        p = obj_end;
    }
    free(buf);
    return 0;
}

/* Start `reims-ctl start <vm>` detached from this process. Returns 0 if spawned. */
static int spawn_background(const char *reims, const char *vm, const char *log_path) {
#ifdef _WIN32
    char cmd[PATH_MAX * 2 + 64];
    char qr[PATH_MAX + 32], qv[PATH_MAX + 32];
    SECURITY_ATTRIBUTES sa;
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    HANDLE hLog, hIn;
    BOOL ok;
    quote_arg(reims, qr, sizeof(qr));
    quote_arg(vm, qv, sizeof(qv));
    snprintf(cmd, sizeof(cmd), "%s start %s", qr, qv);
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    hLog = CreateFileA(log_path, FILE_APPEND_DATA,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    hIn = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hIn;
    si.hStdOutput = hLog;
    si.hStdError = hLog;
    ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE,
                        CREATE_NEW_PROCESS_GROUP | CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
    if (hIn != INVALID_HANDLE_VALUE) CloseHandle(hIn);
    if (!ok) return -1;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
#else
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int devnull, logfd;
        setsid();
        devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        }
        logfd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (logfd >= 0) {
            dup2(logfd, STDOUT_FILENO);
            dup2(logfd, STDERR_FILENO);
            close(logfd);
        }
        execl(reims, reims, "start", vm, (char *)NULL);
        _exit(127);
    }
    return 0;
#endif
}

static void print_wait_status(const VmInfo *vi, const char *vm) {
    if (!vi->exists) {
        printf("macapp: waiting for VM %s to appear...\n", vm);
    } else if (!vi->running) {
        printf("macapp: waiting for VM %s to start (state: %s)...\n", vm,
               vi->state[0] ? vi->state : "unknown");
    } else if (vi->first_boot_left) {
        printf("macapp: waiting for %s's first boot to finish (macOS Data volume)...\n", vm);
    }
}

/* Wait until VM exists, is running, and its first boot (if any) has finished. */
static int wait_vm_ready(const char *reims, const char *vm, int timeout_sec, int poll_sec) {
    time_t start = time(NULL), last_note = 0;
    for (;;) {
        VmInfo vi;
        time_t now;
        int ok = query_vm_state(reims, vm, &vi) == 0 && vi.exists && vi.running &&
                 !vi.first_boot_left;
        if (ok) return 0;
        now = time(NULL);
        if (timeout_sec > 0 && now - start >= timeout_sec) return -1;
        if (now - last_note >= 15) {
            print_wait_status(&vi, vm);
            last_note = now;
        }
        sleep_ms((unsigned int)(poll_sec > 0 ? poll_sec : 5) * 1000u);
    }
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
    printf("Real-mode flow:\n");
    printf("  1. %s list --json   # if VM is missing: %s create %s --ipsw %s\n", prog, prog, c->vm_name, c->ipsw);
    printf("  2. %s start %s &   # if not running; wait until first boot finishes\n", prog, c->vm_name);
    printf("  3. %s send %s \"%s\"   # while the VM is running\n", prog, c->vm_name, payload_path);
    printf("Then in macOS: Finder > Files > unzip > double-click \"%s\".\n", c->installer);
}

static void usage(void) {
    printf(
        "macapp-launcher (macapp-pack self-extracting launcher)\n"
        "Usage: <app>.exe [options]\n"
        "  --dry-run            extract payload and print the plan; no Reims needed\n"
        "  --print-plan         same as --dry-run\n"
        "  --where              print extraction directory and exit\n"
        "  --reims-ctl PATH     use this reims-ctl binary (also --reims-ctl=PATH)\n"
        "  --no-start           never start the VM; create or send only\n"
        "  --timeout SECONDS    give up waiting for the VM (0 = wait forever; default 0)\n"
        "  --poll SECONDS       status poll interval while waiting (default 5)\n"
        "  --ipsw VALUE         macOS version or local IPSW path (default from package)\n"
        "  --help, --version\n"
        "Without --dry-run/--where: creates the Reims VM if missing, starts it in the\n"
        "background if needed, waits for its first boot to finish, then sends the payload\n"
        "to the read-only Files disc. Set REIMS_CTL, MACAPP_IPSW or MACAPP_CACHE_DIR to override.\n");
}

int main(int argc, char **argv) {
    char self[PATH_MAX];
    char root[PATH_MAX], dir[PATH_MAX];
    char conf_path[PATH_MAX + 32];
    char payload_path[PATH_MAX + 600];
    char log_path[PATH_MAX + 64];
    char reims[PATH_MAX];
    const char *reims_opt = NULL;
    const char *ipsw_opt = NULL;
    int dry_run = 0, print_plan_only = 0, where_only = 0, no_start = 0;
    int timeout_sec = 0, poll_sec = 5;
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
            printf("macapp-launcher 0.3.0\n");
            return 0;
        } else if (strcmp(argv[i], "--dry-run") == 0 || strcmp(argv[i], "--print-plan") == 0) {
            dry_run = 1;
            print_plan_only = 1;
        } else if (strcmp(argv[i], "--where") == 0) {
            where_only = 1;
        } else if (strcmp(argv[i], "--no-start") == 0) {
            no_start = 1;
        } else if (strcmp(argv[i], "--reims-ctl") == 0 && i + 1 < argc) {
            reims_opt = argv[++i];
        } else if (strncmp(argv[i], "--reims-ctl=", 12) == 0) {
            reims_opt = argv[i] + 12;
        } else if (strcmp(argv[i], "--ipsw") == 0 && i + 1 < argc) {
            ipsw_opt = argv[++i];
        } else if (strncmp(argv[i], "--ipsw=", 7) == 0) {
            ipsw_opt = argv[i] + 7;
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            timeout_sec = atoi(argv[++i]);
            if (timeout_sec < 0) timeout_sec = 0;
        } else if (strncmp(argv[i], "--timeout=", 10) == 0) {
            timeout_sec = atoi(argv[i] + 10);
            if (timeout_sec < 0) timeout_sec = 0;
        } else if (strcmp(argv[i], "--poll") == 0 && i + 1 < argc) {
            poll_sec = atoi(argv[++i]);
            if (poll_sec < 1) poll_sec = 1;
        } else if (strncmp(argv[i], "--poll=", 7) == 0) {
            poll_sec = atoi(argv[i] + 7);
            if (poll_sec < 1) poll_sec = 1;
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
        /* Extract under the length-based directory, then read macapp.conf. */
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
    if (ipsw_opt && *ipsw_opt) {
        snprintf(cfg.ipsw, sizeof(cfg.ipsw), "%s", ipsw_opt);
    } else {
        const char *env_ipsw = getenv("MACAPP_IPSW");
        if (env_ipsw && *env_ipsw) snprintf(cfg.ipsw, sizeof(cfg.ipsw), "%s", env_ipsw);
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
        const char *create_args[4] = { "create", cfg.vm_name, "--ipsw", cfg.ipsw };
        const char *send_args[3] = { "send", cfg.vm_name, payload_path };
        VmInfo vi;
        if (query_vm_state(reims, cfg.vm_name, &vi) != 0) {
            err_msg("could not run `reims-ctl list --json` (is reims-ctl working?)");
            return 1;
        }
        if (!vi.exists) {
            printf("macapp: creating VM %s (IPSW: %s)...\n", cfg.vm_name, cfg.ipsw);
            rc = run_reims(reims, create_args, 4, 0);
            if (rc != 0) {
                fprintf(stderr, "macapp: reims-ctl create failed (exit %d)\n", rc);
                return rc ? rc : 1;
            }
            query_vm_state(reims, cfg.vm_name, &vi);
        } else {
            printf("macapp: VM %s exists (state: %s)\n", cfg.vm_name,
                   vi.state[0] ? vi.state : "unknown");
        }

        snprintf(log_path, sizeof(log_path), "%s/reims-start.log", dir);
        if (!(vi.exists && vi.running && !vi.first_boot_left)) {
            if (no_start) {
                fprintf(stderr,
                        "macapp: VM %s is not ready (state: %s). Start it and rerun:\n"
                        "  \"%s\" start %s\n"
                        "If macOS already has a Files disc mounted, eject it first and rerun.\n",
                        cfg.vm_name, vi.state[0] ? vi.state : "missing", reims, cfg.vm_name);
                return 3;
            }
            if (!vi.running) {
                printf("macapp: starting VM %s in the background (log: %s)...\n",
                       cfg.vm_name, log_path);
                if (spawn_background(reims, cfg.vm_name, log_path) != 0) {
                    fprintf(stderr, "macapp: could not start VM in the background; run:\n  \"%s\" start %s\n",
                            reims, cfg.vm_name);
                    return 1;
                }
            }
            printf("macapp: waiting for VM %s to become ready (first boot may take a while on emulated CPU)...\n",
                   cfg.vm_name);
            if (wait_vm_ready(reims, cfg.vm_name, timeout_sec, poll_sec) != 0) {
                fprintf(stderr,
                        "macapp: timed out after %d s waiting for VM %s.\n"
                        "Check \"%s\" and the VM window; then rerun this launcher.\n",
                        timeout_sec, cfg.vm_name, log_path);
                return 4;
            }
            printf("macapp: VM %s is running and ready.\n", cfg.vm_name);
        }

        printf("macapp: sending payload to the read-only \"Files\" disc...\n");
        rc = run_reims(reims, send_args, 3, 0);
        if (rc != 0) {
            fprintf(stderr,
                    "macapp: reims-ctl send failed (exit %d).\n"
                    "If macOS already has a Files disc, eject it there first, then rerun.\n",
                    rc);
            return 3;
        }
        printf("\nmacapp: payload delivered.\n"
               "In macOS open Finder > Files (/Volumes/Files), unzip the payload and\n"
               "double-click \"%s\" (or open the .dmg when payload is a DMG).\n",
               cfg.installer);
    }
    return 0;
}
