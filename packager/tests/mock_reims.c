/*
 * Minimal cross-platform fake `reims-ctl` for macapp-launcher real-mode tests.
 *
 * Env:
 *   MOCK_REIMS_VM_DIR      directory holding first-boot marker files
 *   MOCK_REIMS_STATE_FILE  text file: missing | stopped | running
 *   MOCK_REIMS_CALLS       append every invocation's argv here
 *   MOCK_REIMS_VM_NAME     VM name reported by list --json (default macapp-hello)
 *
 * `start` simulates an arm64 first boot: it creates isc.pre-eacs/aux.pre-eacs,
 * reports running, sleeps ~0.8 s, removes the markers and writes `running`.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#define MKDIR(p) _mkdir(p)
#define SLEEP_MS(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define MKDIR(p) mkdir((p), 0755)
#define SLEEP_MS(ms) usleep((useconds_t)(ms) * 1000)
#endif

/* Build a verbatim path on Windows so `aux.pre-eacs` is created as a real file
 * rather than opening the AUX device. */
static const char *verbatim_path(const char *p, char *buf, size_t bufsz) {
#ifdef _WIN32
    if (p[0] && p[1] == ':' && (p[2] == '\\' || p[2] == '/')) {
        snprintf(buf, bufsz, "\\\\?\\%s", p);
        return buf;
    }
#else
    (void)buf;
    (void)bufsz;
#endif
    return p;
}

static FILE *open_marker(const char *p, const char *mode) {
    char vb[4096];
    return fopen(verbatim_path(p, vb, sizeof(vb)), mode);
}

static void remove_marker(const char *p) {
    char vb[4096];
    remove(verbatim_path(p, vb, sizeof(vb)));
}

static int file_exists(const char *p) {
#ifdef _WIN32
    return _access(p, 0) == 0;
#else
    return access(p, F_OK) == 0;
#endif
}

static void join_path(char *out, size_t outsz, const char *dir, const char *name) {
    size_t n = strlen(dir);
    int slash = n > 0 && (dir[n - 1] == '/' || dir[n - 1] == '\\');
#ifdef _WIN32
    snprintf(out, outsz, "%s%s%s", dir, slash ? "" : "\\", name);
#else
    snprintf(out, outsz, "%s%s%s", dir, slash ? "" : "/", name);
#endif
}

static void write_state(const char *state) {
    const char *path = getenv("MOCK_REIMS_STATE_FILE");
    FILE *f;
    if (!path || !*path) return;
    f = fopen(path, "wb");
    if (!f) return;
    fputs(state, f);
    fputc('\n', f);
    fclose(f);
}

static void read_state(char *buf, size_t sz) {
    const char *path = getenv("MOCK_REIMS_STATE_FILE");
    FILE *f;
    size_t n;
    snprintf(buf, sz, "missing");
    if (!path || !*path) return;
    f = fopen(path, "rb");
    if (!f) return;
    n = fread(buf, 1, sz - 1, f);
    fclose(f);
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }
}

static void log_call(int argc, char **argv) {
    const char *path = getenv("MOCK_REIMS_CALLS");
    FILE *f;
    int i;
    if (!path || !*path) return;
    f = fopen(path, "ab");
    if (!f) return;
    for (i = 1; i < argc; i++) {
        if (i > 1) fputc(' ', f);
        fputs(argv[i], f);
    }
    fputc('\n', f);
    fclose(f);
}

static void json_print_string(const char *s) {
    putchar('"');
    for (; *s; s++) {
        if (*s == '\\' || *s == '"') {
            putchar('\\');
            putchar(*s);
        } else if ((unsigned char)*s >= 0x20) {
            putchar(*s);
        }
    }
    putchar('"');
}

static void print_list_json(void) {
    const char *vmdir = getenv("MOCK_REIMS_VM_DIR");
    const char *vmname = getenv("MOCK_REIMS_VM_NAME");
    char state[64];
    if (!vmdir) vmdir = ".";
    if (!vmname || !*vmname) vmname = "macapp-hello";
    read_state(state, sizeof(state));
    if (strcmp(state, "missing") == 0 || strcmp(state, "absent") == 0) {
        puts("[]");
        return;
    }
    fputs("[{\"name\":", stdout);
    json_print_string(vmname);
    fputs(",\"dir\":", stdout);
    json_print_string(vmdir);
    fputs(",\"state\":", stdout);
    if (strcmp(state, "stopped") == 0) {
        json_print_string("stopped");
    } else {
        json_print_string("running");
    }
    puts("}]");
}

int main(int argc, char **argv) {
    const char *cmd;
    const char *vmdir;
    const char *state_path;
    char state[64];
    log_call(argc, argv);
    if (argc < 2) return 2;
    cmd = argv[1];
    vmdir = getenv("MOCK_REIMS_VM_DIR");
    if (!vmdir || !*vmdir) vmdir = ".";
    state_path = getenv("MOCK_REIMS_STATE_FILE");

    if (strcmp(cmd, "list") == 0) {
        print_list_json();
        return 0;
    }
    if (strcmp(cmd, "show") == 0) {
        read_state(state, sizeof(state));
        if (strcmp(state, "missing") == 0 || strcmp(state, "absent") == 0) return 1;
        printf("state         %s\n", strcmp(state, "stopped") == 0 ? "stopped" : "running");
        return 0;
    }
    if (strcmp(cmd, "create") == 0) {
        char path[4096];
        MKDIR(vmdir);
        join_path(path, sizeof(path), vmdir, "dummy");
        (void)path;
        write_state("stopped");
        return 0;
    }
    if (strcmp(cmd, "start") == 0) {
        char marker[4096];
        MKDIR(vmdir);
        join_path(marker, sizeof(marker), vmdir, "isc.pre-eacs");
        {
            FILE *f = open_marker(marker, "wb");
            if (f) fclose(f);
        }
        join_path(marker, sizeof(marker), vmdir, "aux.pre-eacs");
        {
            FILE *f = open_marker(marker, "wb");
            if (f) fclose(f);
        }
        write_state("running-firstboot");
        SLEEP_MS(800);
        join_path(marker, sizeof(marker), vmdir, "isc.pre-eacs");
        remove_marker(marker);
        join_path(marker, sizeof(marker), vmdir, "aux.pre-eacs");
        remove_marker(marker);
        write_state("running");
        return 0;
    }
    if (strcmp(cmd, "send") == 0) {
        if (argc < 4) {
            fprintf(stderr, "mock-reims: send needs a payload path\n");
            return 1;
        }
        read_state(state, sizeof(state));
        if (strcmp(state, "running") != 0) {
            fprintf(stderr, "mock-reims: VM state is %s, not running\n", state);
            return 1;
        }
        if (!file_exists(argv[3])) {
            fprintf(stderr, "mock-reims: payload does not exist: %s\n", argv[3]);
            return 1;
        }
        return 0;
    }
    (void)state_path;
    return 0;
}