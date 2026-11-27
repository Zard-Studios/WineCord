#define _DARWIN_C_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define WINECORD_VERSION "0.1.25"
#define WINECORD_LABEL "com.zardstudios.winecord.agent"
#define WINECORD_FALLBACK_CLIENT_ID "1508914471433928824"
#define WINECORD_DEFAULT_PORT 38477
#define WINECORD_PIPE_COUNT 10
#define WINECORD_TOKEN_BYTES 32
#define MAX_CANDIDATES 64
#define MAX_TRACKED_BOTTLES 16
#define MAX_STEAM_ACTIVITY 32
#define WINECORD_FALLBACK_POLL_SECONDS 5
#define WINECORD_FALLBACK_GRACE_SECONDS 15
#define WINECORD_FALLBACK_REFRESH_SECONDS 60
#define WINECORD_FALLBACK_MISSING_POLLS 3
#define WINECORD_RPC_SUPPRESS_SECONDS 90
#define WINECORD_UPDATE_CHECK_INTERVAL 86400
#define WINECORD_FORMULA_URL "https://raw.githubusercontent.com/Zard-Studios/homebrew-tap/main/Formula/winecord.rb"

typedef struct {
    char app_dir[PATH_MAX];
    char log_dir[PATH_MAX];
    char config_path[PATH_MAX];
    char host[64];
    int port;
    char token[(WINECORD_TOKEN_BYTES * 2) + 1];
    char wine_path[PATH_MAX];
    char bottle_paths[MAX_TRACKED_BOTTLES][PATH_MAX];
    int bottle_count;
} Config;

typedef struct {
    int client_fd;
    char token[(WINECORD_TOKEN_BYTES * 2) + 1];
    char state_path[PATH_MAX];
} ClientContext;

typedef struct {
    char client_id[80];
    long pid;
    bool saw_set_activity;
    unsigned char pending[32768];
    size_t pending_len;
} IpcSession;

typedef struct {
    char appid[32];
    int process_count;
} SteamActivityCounter;

typedef struct {
    char appid[32];
    char name[256];
    char installdir[256];
    char prefix[PATH_MAX];
    int process_count;
} SteamActivity;

typedef struct {
    Config cfg;
} FallbackContext;

/* Per-prefix incremental Steam log state — used to avoid re-reading the
 * entire streaming_log.txt from the start on every poll cycle (Bug 2 fix). */
typedef struct {
    char prefix[PATH_MAX];
    long offset;      /* byte offset of the next unread byte in the log */
    long file_size;   /* last known file size; if it shrinks, log was rotated */
    SteamActivityCounter games[MAX_STEAM_ACTIVITY];
    int game_count;
} SteamLogState;

#define MAX_LOG_STATES MAX_TRACKED_BOTTLES
static SteamLogState g_log_states[MAX_LOG_STATES];
static int           g_log_state_count = 0;
static pthread_mutex_t g_log_state_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t g_presence_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_rpc_connections = 0;
static int g_real_rpc_sessions = 0;
static time_t g_last_rpc_seen = 0;

static void usage(FILE *out);
static void *fallback_monitor_thread(void *arg);
static void rpc_connection_started(void);
static void rpc_connection_stopped(void);
static void real_rpc_session_started(void);
static void real_rpc_session_stopped(void);
static bool real_rpc_active(void);
static bool find_whisky_runner(const char *prefix, char *whisky_path, size_t whisky_len,
                               char *bottle_name, size_t name_len);
static bool find_wine_runner(const Config *cfg, const char *prefix,
                             const char *override_wine, char *out, size_t out_len);

/* ── Bug 1: TCC / Removable Volume helpers ─────────────────────────────── */

/* Returns true if the given path resides on a removable/external volume.
 * Uses statfs(2) with the MNT_LOCAL flag: external volumes are not local. */
static bool is_removable_volume(const char *path) {
    if (!path || !*path) return false;
    struct statfs sfs;
    if (statfs(path, &sfs) != 0) return false;
    /* MNT_LOCAL is set for locally mounted (internal) filesystems.
     * If it is NOT set, the volume is remote or removable. */
    if (!(sfs.f_flags & MNT_LOCAL)) return true;
    /* Additionally treat anything under /Volumes/ as potentially removable. */
    return strncmp(path, "/Volumes/", 9) == 0;
}

/* Opens and immediately closes a single file/directory within the given path
 * to consolidate TCC access prompts into one dialog rather than many.
 * Call this once before any glob/stat loop over an external prefix. */
static void tcc_preflight_path(const char *path) {
    if (!path || !*path) return;
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd >= 0) close(fd);
}

/* ── Bug 2: Incremental log state helpers ──────────────────────────────── */

static SteamLogState *log_state_for_prefix(const char *prefix) {
    if (!prefix || !*prefix) return NULL;
    pthread_mutex_lock(&g_log_state_lock);
    for (int i = 0; i < g_log_state_count; i++) {
        if (strcmp(g_log_states[i].prefix, prefix) == 0) {
            pthread_mutex_unlock(&g_log_state_lock);
            return &g_log_states[i];
        }
    }
    if (g_log_state_count < MAX_LOG_STATES) {
        SteamLogState *s = &g_log_states[g_log_state_count++];
        snprintf(s->prefix, sizeof(s->prefix), "%s", prefix);
        s->offset = 0;
        s->file_size = 0;
        s->game_count = 0;
        memset(s->games, 0, sizeof(s->games));
        pthread_mutex_unlock(&g_log_state_lock);
        return s;
    }
    pthread_mutex_unlock(&g_log_state_lock);
    return NULL;
}

/* Returns true if any wineserver/wine64/wine process is currently running.
 * Used to guard against stale log state after a Wine session ends. */
static bool is_wine_process_running(void) {
    FILE *p = popen("pgrep -x 'wineserver|wine64|wine' >/dev/null 2>&1 && echo 1", "r");
    if (!p) return false;
    char buf[8] = "";
    (void)fgets(buf, sizeof(buf), p);
    pclose(p);
    return buf[0] == '1';
}

/* ── Bug 3: Steam CDN URL validation ───────────────────────────────────── */

/* Performs a HEAD request via curl to check whether a CDN URL actually exists.
 * Returns true only for 2xx HTTP status codes. Timeout is kept very short
 * (1s connect, 2s total) to avoid delaying Rich Presence startup. */
static bool steam_cdn_url_exists(const char *url) {
    if (!url || !*url) return false;
    char cmd[1024];
    if (snprintf(cmd, sizeof(cmd),
                 "/usr/bin/curl -fsS -o /dev/null -w '%%{http_code}' "
                 "--connect-timeout 1 --max-time 2 --head %s 2>/dev/null",
                 url) >= (int)sizeof(cmd)) return false;
    FILE *p = popen(cmd, "r");
    if (!p) return false;
    char status[8] = "";
    (void)fgets(status, sizeof(status), p);
    pclose(p);
    /* Accept any 2xx response */
    return status[0] == '2';
}

static const char *home_dir(void) {
    const char *home = getenv("HOME");
    return (home && *home) ? home : ".";
}

static void chomp(char *s) {
    if (!s) return;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) {
        s[--n] = '\0';
    }
}

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    if (*s == '\0') return s;
    char *end = s + strlen(s) - 1;
    while (end > s && isspace((unsigned char)*end)) *end-- = '\0';
    return s;
}

static bool color_enabled(FILE *stream) {
    const char *no_color = getenv("NO_COLOR");
    const char *wc_no_color = getenv("WINECORD_NO_COLOR");
    const char *term = getenv("TERM");
    if ((no_color && *no_color) || (wc_no_color && *wc_no_color)) return false;
    if (term && strcmp(term, "dumb") == 0) return false;
    return stream && isatty(fileno(stream));
}

static void styled_printf(FILE *stream, const char *style, const char *fmt, ...) {
    va_list args;
    if (style && color_enabled(stream)) fputs(style, stream);
    va_start(args, fmt);
    vfprintf(stream, fmt, args);
    va_end(args);
    if (style && color_enabled(stream)) fputs("\033[0m", stream);
}

static void print_header(const char *text) {
    styled_printf(stdout, "\033[1;36m", "\n==> %s\n", text);
}

static void print_success(const char *fmt, ...) {
    if (color_enabled(stdout)) fputs("\033[32m", stdout);
    fputs("✓ ", stdout);
    va_list args;
    va_start(args, fmt);
    vfprintf(stdout, fmt, args);
    va_end(args);
    if (color_enabled(stdout)) fputs("\033[0m", stdout);
}

static void print_note(const char *fmt, ...) {
    if (color_enabled(stdout)) fputs("\033[2m", stdout);
    va_list args;
    va_start(args, fmt);
    vfprintf(stdout, fmt, args);
    va_end(args);
    if (color_enabled(stdout)) fputs("\033[0m", stdout);
}

static void print_warning_stdout(const char *fmt, ...) {
    if (color_enabled(stdout)) fputs("\033[33m", stdout);
    fputs("Warning: ", stdout);
    va_list args;
    va_start(args, fmt);
    vfprintf(stdout, fmt, args);
    va_end(args);
    if (color_enabled(stdout)) fputs("\033[0m", stdout);
}

static bool path_exists(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0;
}

static bool is_directory(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool is_socket_path(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

static int mkdir_p(const char *path, mode_t mode) {
    if (!path || !*path) return -1;

    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int)sizeof(tmp)) return -1;

    size_t len = strlen(tmp);
    if (len == 0) return -1;
    if (tmp[len - 1] == '/') tmp[len - 1] = '\0';

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }

    if (mkdir(tmp, mode) != 0 && errno != EEXIST) return -1;
    return 0;
}

static int parent_dir(const char *path, char *out, size_t out_len) {
    if (!path || !out || out_len == 0) return -1;
    if (snprintf(out, out_len, "%s", path) >= (int)out_len) return -1;
    char *slash = strrchr(out, '/');
    if (!slash) {
        snprintf(out, out_len, ".");
        return 0;
    }
    if (slash == out) {
        slash[1] = '\0';
        return 0;
    }
    *slash = '\0';
    return 0;
}

static int current_executable(char *out, size_t out_len) {
    uint32_t size = (uint32_t)out_len;
    if (_NSGetExecutablePath(out, &size) != 0) return -1;
    char resolved[PATH_MAX];
    if (realpath(out, resolved)) {
        snprintf(out, out_len, "%s", resolved);
    }
    return 0;
}

static void launch_executable(char *out, size_t out_len) {
    if (current_executable(out, out_len) != 0) {
        snprintf(out, out_len, "winecord");
        return;
    }

    const char marker[] = "/Cellar/winecord/";
    char *cellar = strstr(out, marker);
    if (!cellar) return;

    char prefix[PATH_MAX];
    size_t prefix_len = (size_t)(cellar - out);
    if (prefix_len == 0 || prefix_len >= sizeof(prefix)) return;
    memcpy(prefix, out, prefix_len);
    prefix[prefix_len] = '\0';

    char stable[PATH_MAX];
    if (snprintf(stable, sizeof(stable), "%s/opt/winecord/bin/winecord", prefix) >= (int)sizeof(stable)) return;
    if (path_exists(stable)) snprintf(out, out_len, "%s", stable);
}

static void default_config(Config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    snprintf(cfg->app_dir, sizeof(cfg->app_dir),
             "%s/Library/Application Support/WineCord", home_dir());
    snprintf(cfg->log_dir, sizeof(cfg->log_dir),
             "%s/Library/Logs/WineCord", home_dir());
    snprintf(cfg->config_path, sizeof(cfg->config_path), "%s/config.ini", cfg->app_dir);
    snprintf(cfg->host, sizeof(cfg->host), "127.0.0.1");
    cfg->port = WINECORD_DEFAULT_PORT;
}

static void normalize_path_copy(char *out, size_t out_len, const char *path) {
    if (!out || out_len == 0) return;
    out[0] = '\0';
    if (!path || !*path) return;

    const char *src = path;
    char expanded[PATH_MAX];
    if (path[0] == '~' && (path[1] == '/' || path[1] == '\0')) {
        if (snprintf(expanded, sizeof(expanded), "%s%s", home_dir(), path + 1) < (int)sizeof(expanded)) {
            src = expanded;
        }
    }

    if (snprintf(out, out_len, "%s", src) >= (int)out_len) {
        out[out_len - 1] = '\0';
    }
    size_t len = strlen(out);
    while (len > 1 && out[len - 1] == '/') out[--len] = '\0';
}

static void remember_bottle(Config *cfg, const char *path) {
    if (!cfg || !path || !*path) return;

    char normalized[PATH_MAX];
    char resolved[PATH_MAX];
    if (realpath(path, resolved)) normalize_path_copy(normalized, sizeof(normalized), resolved);
    else normalize_path_copy(normalized, sizeof(normalized), path);
    if (!normalized[0]) return;

    for (int i = 0; i < cfg->bottle_count; i++) {
        if (strcmp(cfg->bottle_paths[i], normalized) == 0) return;
    }
    if (cfg->bottle_count >= MAX_TRACKED_BOTTLES) return;
    snprintf(cfg->bottle_paths[cfg->bottle_count++], PATH_MAX, "%s", normalized);
}

static bool add_path_target(char paths[][PATH_MAX], int *count, const char *path) {
    if (!paths || !count || !path || !*path || *count >= MAX_TRACKED_BOTTLES) return false;

    char normalized[PATH_MAX];
    char resolved[PATH_MAX];
    if (realpath(path, resolved)) normalize_path_copy(normalized, sizeof(normalized), resolved);
    else normalize_path_copy(normalized, sizeof(normalized), path);
    if (!normalized[0]) return false;

    for (int i = 0; i < *count; i++) {
        if (strcmp(paths[i], normalized) == 0) return false;
    }
    snprintf(paths[*count], PATH_MAX, "%s", normalized);
    (*count)++;
    return true;
}

static int generate_token(char *out, size_t out_len) {
    if (out_len < (WINECORD_TOKEN_BYTES * 2) + 1) return -1;

    unsigned char bytes[WINECORD_TOKEN_BYTES];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t off = 0;
        while (off < sizeof(bytes)) {
            ssize_t n = read(fd, bytes + off, sizeof(bytes) - off);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            off += (size_t)n;
        }
        close(fd);
        if (off != sizeof(bytes)) fd = -1;
    }

    if (fd < 0) {
        srand((unsigned int)(time(NULL) ^ getpid()));
        for (size_t i = 0; i < sizeof(bytes); i++) bytes[i] = (unsigned char)(rand() & 0xff);
    }

    for (size_t i = 0; i < sizeof(bytes); i++) {
        snprintf(out + (i * 2), out_len - (i * 2), "%02x", bytes[i]);
    }
    out[WINECORD_TOKEN_BYTES * 2] = '\0';
    return 0;
}

static int save_config(const Config *cfg) {
    if (mkdir_p(cfg->app_dir, 0700) != 0) {
        fprintf(stderr, "Could not create %s: %s\n", cfg->app_dir, strerror(errno));
        return -1;
    }

    FILE *f = fopen(cfg->config_path, "w");
    if (!f) {
        fprintf(stderr, "Could not write %s: %s\n", cfg->config_path, strerror(errno));
        return -1;
    }

    fprintf(f, "host=%s\n", cfg->host);
    fprintf(f, "port=%d\n", cfg->port);
    fprintf(f, "token=%s\n", cfg->token);
    if (cfg->wine_path[0]) fprintf(f, "wine=%s\n", cfg->wine_path);
    for (int i = 0; i < cfg->bottle_count; i++) {
        fprintf(f, "prefix=%s\n", cfg->bottle_paths[i]);
    }
    fclose(f);
    chmod(cfg->config_path, 0600);
    return 0;
}

static int load_config(Config *cfg) {
    default_config(cfg);

    const char *override = getenv("WINECORD_CONFIG");
    if (override && *override) snprintf(cfg->config_path, sizeof(cfg->config_path), "%s", override);

    FILE *f = fopen(cfg->config_path, "r");
    if (!f) {
        if (generate_token(cfg->token, sizeof(cfg->token)) != 0) return -1;
        return save_config(cfg);
    }

    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        chomp(line);
        char *p = trim(line);
        if (*p == '\0' || *p == '#') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim(p);
        char *value = trim(eq + 1);
        if (strcmp(key, "host") == 0 && *value) {
            snprintf(cfg->host, sizeof(cfg->host), "%s", value);
        } else if (strcmp(key, "port") == 0 && *value) {
            cfg->port = atoi(value);
        } else if (strcmp(key, "token") == 0 && *value) {
            snprintf(cfg->token, sizeof(cfg->token), "%s", value);
        } else if (strcmp(key, "wine") == 0 && *value) {
            normalize_path_copy(cfg->wine_path, sizeof(cfg->wine_path), value);
        } else if ((strcmp(key, "prefix") == 0 || strcmp(key, "bottle") == 0) && *value) {
            remember_bottle(cfg, value);
        }
    }
    fclose(f);

    const char *env_port = getenv("WINECORD_PORT");
    const char *env_token = getenv("WINECORD_TOKEN");
    if (env_port && *env_port) cfg->port = atoi(env_port);
    if (env_token && *env_token) snprintf(cfg->token, sizeof(cfg->token), "%s", env_token);

    if (cfg->port <= 0 || cfg->port > 65535) cfg->port = WINECORD_DEFAULT_PORT;
    if (cfg->token[0] == '\0') {
        if (generate_token(cfg->token, sizeof(cfg->token)) != 0) return -1;
        return save_config(cfg);
    }

    return 0;
}

static void token_redacted(const Config *cfg, char *out, size_t out_len) {
    size_t len = strlen(cfg->token);
    if (len < 12) {
        snprintf(out, out_len, "<set>");
        return;
    }
    snprintf(out, out_len, "%.6s...%.6s", cfg->token, cfg->token + len - 6);
}

static void state_path_for_config(const Config *cfg, char *out, size_t out_len) {
    snprintf(out, out_len, "%s/state.ini", cfg->app_dir);
}

static bool add_candidate(char paths[][PATH_MAX], int *count, const char *path) {
    if (!path || !*path || *count >= MAX_CANDIDATES) return false;
    if (!is_socket_path(path)) return false;

    for (int i = 0; i < *count; i++) {
        if (strcmp(paths[i], path) == 0) return false;
    }
    snprintf(paths[*count], PATH_MAX, "%s", path);
    (*count)++;
    return true;
}

static void add_from_dir(char paths[][PATH_MAX], int *count, const char *dir) {
    if (!dir || !*dir) return;
    char clean[PATH_MAX];
    if (snprintf(clean, sizeof(clean), "%s", dir) >= (int)sizeof(clean)) return;
    size_t len = strlen(clean);
    while (len > 1 && clean[len - 1] == '/') clean[--len] = '\0';
    for (int i = 0; i < WINECORD_PIPE_COUNT; i++) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/discord-ipc-%d", clean, i) < (int)sizeof(path)) {
            add_candidate(paths, count, path);
        }
    }
}

static void add_from_glob(char paths[][PATH_MAX], int *count, const char *pattern) {
    glob_t g;
    memset(&g, 0, sizeof(g));
    if (glob(pattern, 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            add_candidate(paths, count, g.gl_pathv[i]);
        }
    }
    globfree(&g);
}

static int collect_discord_sockets(char paths[][PATH_MAX], int max_paths) {
    (void)max_paths;
    int count = 0;

    const char *explicit_path = getenv("WINECORD_DISCORD_IPC");
    if (explicit_path && *explicit_path) add_candidate(paths, &count, explicit_path);

    add_from_dir(paths, &count, getenv("XDG_RUNTIME_DIR"));
    add_from_dir(paths, &count, getenv("TMPDIR"));
    add_from_dir(paths, &count, getenv("TMP"));
    add_from_dir(paths, &count, getenv("TEMP"));
    add_from_dir(paths, &count, "/tmp");

    add_from_glob(paths, &count, "/var/folders/*/*/T/discord-ipc-*");
    add_from_glob(paths, &count, "/var/folders/*/*/*/discord-ipc-*");

    return count;
}

static int connect_unix_socket(const char *path) {
    if (strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        fprintf(stderr, "Discord IPC path too long for AF_UNIX: %s\n", path);
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
#ifdef __APPLE__
    addr.sun_len = sizeof(addr);
#endif
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

#ifdef SUN_LEN
    socklen_t len = (socklen_t)SUN_LEN(&addr);
#else
    socklen_t len = (socklen_t)(sizeof(addr.sun_family) + strlen(addr.sun_path) + 1);
#endif
    if (connect(fd, (struct sockaddr *)&addr, len) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int connect_discord(char *chosen, size_t chosen_len) {
    char paths[MAX_CANDIDATES][PATH_MAX];
    int count = collect_discord_sockets(paths, MAX_CANDIDATES);
    for (int i = 0; i < count; i++) {
        int fd = connect_unix_socket(paths[i]);
        if (fd >= 0) {
            snprintf(chosen, chosen_len, "%s", paths[i]);
            return fd;
        }
    }
    return -1;
}

static ssize_t write_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t total = 0;
    while (total < len) {
        ssize_t n = write(fd, p + total, len - total);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        total += (size_t)n;
    }
    return (ssize_t)total;
}

static uint32_t read_le32(const unsigned char *p) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void write_le32(unsigned char *p, uint32_t value) {
    p[0] = (unsigned char)(value & 0xff);
    p[1] = (unsigned char)((value >> 8) & 0xff);
    p[2] = (unsigned char)((value >> 16) & 0xff);
    p[3] = (unsigned char)((value >> 24) & 0xff);
}

static void extract_json_string(const unsigned char *payload, size_t payload_len,
                                const char *key, char *out, size_t out_len) {
    out[0] = '\0';
    if (!payload || !key || out_len == 0) return;

    char needle[96];
    if (snprintf(needle, sizeof(needle), "\"%s\"", key) >= (int)sizeof(needle)) return;
    size_t needle_len = strlen(needle);

    for (size_t i = 0; i + needle_len < payload_len; i++) {
        if (memcmp(payload + i, needle, needle_len) != 0) continue;

        size_t j = i + needle_len;
        while (j < payload_len && payload[j] != ':') j++;
        if (j >= payload_len) return;
        j++;
        while (j < payload_len && isspace((unsigned char)payload[j])) j++;
        if (j >= payload_len || payload[j] != '"') return;
        j++;

        size_t pos = 0;
        while (j < payload_len && payload[j] != '"' && pos + 1 < out_len) {
            if (payload[j] == '\\' && j + 1 < payload_len) j++;
            unsigned char c = payload[j++];
            out[pos++] = (c >= 32 && c < 127) ? (char)c : '?';
        }
        out[pos] = '\0';
        return;
    }
}

static bool extract_json_long(const unsigned char *payload, size_t payload_len,
                              const char *key, long *out) {
    if (!payload || !key || !out) return false;

    char needle[96];
    if (snprintf(needle, sizeof(needle), "\"%s\"", key) >= (int)sizeof(needle)) return false;
    size_t needle_len = strlen(needle);

    for (size_t i = 0; i + needle_len < payload_len; i++) {
        if (memcmp(payload + i, needle, needle_len) != 0) continue;

        size_t j = i + needle_len;
        while (j < payload_len && payload[j] != ':') j++;
        if (j >= payload_len) return false;
        j++;
        while (j < payload_len && isspace((unsigned char)payload[j])) j++;
        if (j >= payload_len) return false;

        char num[32];
        size_t pos = 0;
        if (payload[j] == '-') num[pos++] = (char)payload[j++];
        while (j < payload_len && isdigit((unsigned char)payload[j]) && pos + 1 < sizeof(num)) {
            num[pos++] = (char)payload[j++];
        }
        if (pos == 0 || (pos == 1 && num[0] == '-')) return false;
        num[pos] = '\0';
        *out = strtol(num, NULL, 10);
        return true;
    }
    return false;
}

static int write_ipc_frame(int fd, uint32_t opcode, const char *json) {
    size_t len = strlen(json);
    if (len > UINT32_MAX) return -1;

    unsigned char header[8];
    write_le32(header, opcode);
    write_le32(header + 4, (uint32_t)len);
    if (write_all(fd, header, sizeof(header)) < 0) return -1;
    return write_all(fd, json, len) < 0 ? -1 : 0;
}

static void json_escape_string(const char *in, char *out, size_t out_len) {
    if (!out || out_len == 0) return;
    out[0] = '\0';
    if (!in) return;

    size_t pos = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && pos + 1 < out_len; p++) {
        if (*p == '"' || *p == '\\') {
            if (pos + 2 >= out_len) break;
            out[pos++] = '\\';
            out[pos++] = (char)*p;
        } else if (*p == '\n') {
            if (pos + 2 >= out_len) break;
            out[pos++] = '\\';
            out[pos++] = 'n';
        } else if (*p == '\r') {
            if (pos + 2 >= out_len) break;
            out[pos++] = '\\';
            out[pos++] = 'r';
        } else if (*p == '\t') {
            if (pos + 2 >= out_len) break;
            out[pos++] = '\\';
            out[pos++] = 't';
        } else if (*p >= 32) {
            out[pos++] = (char)*p;
        }
    }
    out[pos] = '\0';
}

static int read_full_timeout(int fd, unsigned char *buf, size_t len, int timeout_ms) {
    size_t total = 0;
    while (total < len) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) return -1;
        ssize_t n = read(fd, buf + total, len - total);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        total += (size_t)n;
    }
    return 0;
}

static int read_ipc_frame_timeout(int fd, uint32_t *opcode, char *payload,
                                  size_t payload_len, int timeout_ms) {
    unsigned char header[8];
    if (read_full_timeout(fd, header, sizeof(header), timeout_ms) != 0) return -1;
    uint32_t op = read_le32(header);
    uint32_t len = read_le32(header + 4);

    size_t keep = len;
    if (payload && payload_len > 0 && keep >= payload_len) keep = payload_len - 1;
    if (keep > 0 && read_full_timeout(fd, (unsigned char *)payload, keep, timeout_ms) != 0) return -1;
    if (payload && payload_len > 0) payload[keep] = '\0';

    unsigned char discard[512];
    uint32_t remaining = len > keep ? len - (uint32_t)keep : 0;
    while (remaining > 0) {
        size_t chunk = remaining < sizeof(discard) ? remaining : sizeof(discard);
        if (read_full_timeout(fd, discard, chunk, timeout_ms) != 0) return -1;
        remaining -= (uint32_t)chunk;
    }

    if (opcode) *opcode = op;
    return 0;
}

static void save_activity_state(const char *state_path, const IpcSession *session) {
    if (!state_path || !*state_path || !session || !session->client_id[0]) return;

    char parent[PATH_MAX];
    if (parent_dir(state_path, parent, sizeof(parent)) != 0 || mkdir_p(parent, 0700) != 0) return;

    FILE *f = fopen(state_path, "w");
    if (!f) return;
    fprintf(f, "client_id=%s\n", session->client_id);
    fprintf(f, "pid=%ld\n", session->pid > 0 ? session->pid : (long)getpid());
    fprintf(f, "updated=%ld\n", (long)time(NULL));
    fclose(f);
    chmod(state_path, 0600);
}

static void inspect_client_ipc_frame(uint32_t opcode, const unsigned char *payload,
                                     size_t payload_len, IpcSession *session,
                                     const char *state_path) {
    if (opcode == 0) {
        char client_id[sizeof(session->client_id)];
        extract_json_string(payload, payload_len, "client_id", client_id, sizeof(client_id));
        if (client_id[0]) snprintf(session->client_id, sizeof(session->client_id), "%s", client_id);
    } else if (opcode == 1) {
        char command[80];
        extract_json_string(payload, payload_len, "cmd", command, sizeof(command));
        if (strcmp(command, "SET_ACTIVITY") == 0) {
            long pid = 0;
            if (extract_json_long(payload, payload_len, "pid", &pid) && pid > 0) {
                session->pid = pid;
            }
            if (!session->saw_set_activity) real_rpc_session_started();
            session->saw_set_activity = true;
            save_activity_state(state_path, session);
        }
    }
}

static void inspect_client_ipc_frames(const unsigned char *buf, ssize_t n,
                                      IpcSession *session, const char *state_path) {
    if (!buf || n <= 0 || !session) return;

    size_t incoming = (size_t)n;
    if (incoming > sizeof(session->pending) ||
        session->pending_len > sizeof(session->pending) - incoming) {
        session->pending_len = 0;
        if (incoming > sizeof(session->pending)) return;
    }
    memcpy(session->pending + session->pending_len, buf, incoming);
    session->pending_len += incoming;

    size_t pos = 0;
    while (pos + 8 <= session->pending_len) {
        uint32_t opcode = read_le32(session->pending + pos);
        uint32_t declared_len = read_le32(session->pending + pos + 4);
        if (declared_len > sizeof(session->pending) - 8) {
            session->pending_len = 0;
            return;
        }

        size_t frame_len = 8 + (size_t)declared_len;
        if (frame_len > session->pending_len - pos) break;
        inspect_client_ipc_frame(opcode, session->pending + pos + 8,
                                 declared_len, session, state_path);
        pos += frame_len;
    }

    if (pos > 0) {
        session->pending_len -= pos;
        memmove(session->pending, session->pending + pos, session->pending_len);
    }
}

static void log_ipc_frame(const char *direction, const unsigned char *buf, ssize_t n) {
    if (n < 8) {
        fprintf(stdout, "%s IPC bytes: %zd (partial frame)\n", direction, n);
        fflush(stdout);
        return;
    }

    uint32_t opcode = read_le32(buf);
    uint32_t declared_len = read_le32(buf + 4);
    size_t available = (size_t)n > 8 ? (size_t)n - 8 : 0;
    size_t payload_len = declared_len < available ? declared_len : available;
    const unsigned char *payload = buf + 8;

    char client_id[80];
    char command[80];
    extract_json_string(payload, payload_len, "client_id", client_id, sizeof(client_id));
    extract_json_string(payload, payload_len, "cmd", command, sizeof(command));

    fprintf(stdout, "%s IPC frame: opcode=%u length=%u",
            direction, opcode, declared_len);
    if (client_id[0]) fprintf(stdout, " client_id=%s", client_id);
    if (command[0]) fprintf(stdout, " cmd=%s", command);
    if ((uint32_t)payload_len < declared_len) fprintf(stdout, " payload=partial");
    fprintf(stdout, "\n");
    fflush(stdout);
}

static int send_clear_activity(int discord_fd, const IpcSession *session) {
    if (!session || !session->client_id[0] || !session->saw_set_activity) return 0;

    long pid = session->pid > 0 ? session->pid : (long)getpid();
    char json[512];
    snprintf(json, sizeof(json),
             "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%ld,\"activity\":null},"
             "\"nonce\":\"winecord-clear-%ld\"}",
             pid, (long)time(NULL));

    if (write_ipc_frame(discord_fd, 1, json) != 0) {
        fprintf(stderr, "Could not clear Discord activity for client_id=%s\n", session->client_id);
        return -1;
    }
    fprintf(stdout, "Cleared Discord activity for client_id=%s pid=%ld\n", session->client_id, pid);
    fflush(stdout);
    usleep(100000);
    return 0;
}

static void rpc_connection_started(void) {
    pthread_mutex_lock(&g_presence_lock);
    g_rpc_connections++;
    g_last_rpc_seen = time(NULL);
    pthread_mutex_unlock(&g_presence_lock);
}

static void rpc_connection_stopped(void) {
    pthread_mutex_lock(&g_presence_lock);
    if (g_rpc_connections > 0) g_rpc_connections--;
    g_last_rpc_seen = time(NULL);
    pthread_mutex_unlock(&g_presence_lock);
}

static void real_rpc_session_started(void) {
    pthread_mutex_lock(&g_presence_lock);
    g_real_rpc_sessions++;
    g_last_rpc_seen = time(NULL);
    pthread_mutex_unlock(&g_presence_lock);
}

static void real_rpc_session_stopped(void) {
    pthread_mutex_lock(&g_presence_lock);
    if (g_real_rpc_sessions > 0) g_real_rpc_sessions--;
    pthread_mutex_unlock(&g_presence_lock);
}

static bool real_rpc_active(void) {
    pthread_mutex_lock(&g_presence_lock);
    time_t now = time(NULL);
    bool recently_seen = g_last_rpc_seen > 0 && now - g_last_rpc_seen < WINECORD_RPC_SUPPRESS_SECONDS;
    bool active = g_rpc_connections > 0 || g_real_rpc_sessions > 0 || recently_seen;
    pthread_mutex_unlock(&g_presence_lock);
    return active;
}

static int bridge_loop(int a, int b, IpcSession *session, const char *state_path) {
    unsigned char buf[16384];
    struct pollfd fds[2];
    bool logged_client_frame = false;
    bool logged_discord_frame = false;
    fds[0].fd = a;
    fds[0].events = POLLIN;
    fds[1].fd = b;
    fds[1].events = POLLIN;

    for (;;) {
        int pr = poll(fds, 2, -1);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) return -1;

        for (int i = 0; i < 2; i++) {
            if (fds[i].revents & POLLIN) {
                int from = fds[i].fd;
                int to = fds[i == 0 ? 1 : 0].fd;
                ssize_t n = read(from, buf, sizeof(buf));
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return 0;
                if (from == a) inspect_client_ipc_frames(buf, n, session, state_path);
                if (from == a && !logged_client_frame) {
                    log_ipc_frame("Client -> Discord", buf, n);
                    logged_client_frame = true;
                } else if (from == b && !logged_discord_frame) {
                    log_ipc_frame("Discord -> Client", buf, n);
                    logged_discord_frame = true;
                }
                if (write_all(to, buf, (size_t)n) < 0) return -1;
            }
            if (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) return 0;
        }
    }
}

static int read_preamble(int fd, char *out, size_t out_len) {
    size_t pos = 0;
    while (pos + 1 < out_len) {
        char c;
        ssize_t n = read(fd, &c, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        out[pos++] = c;
        if (c == '\n') break;
    }
    out[pos] = '\0';
    chomp(out);
    return 0;
}

static void *client_thread(void *arg) {
    ClientContext *ctx = (ClientContext *)arg;
    int client_fd = ctx->client_fd;
    char expected[(WINECORD_TOKEN_BYTES * 2) + 1];
    snprintf(expected, sizeof(expected), "%s", ctx->token);
    char state_path[PATH_MAX];
    snprintf(state_path, sizeof(state_path), "%s", ctx->state_path);
    free(ctx);

    char preamble[256];
    if (read_preamble(client_fd, preamble, sizeof(preamble)) != 0) {
        close(client_fd);
        return NULL;
    }

    const char prefix[] = "WINECORD/1 ";
    if (strncmp(preamble, prefix, strlen(prefix)) != 0 ||
        strcmp(preamble + strlen(prefix), expected) != 0) {
        fprintf(stderr, "Rejected bridge client with invalid token\n");
        close(client_fd);
        return NULL;
    }

    char discord_path[PATH_MAX];
    int discord_fd = connect_discord(discord_path, sizeof(discord_path));
    if (discord_fd < 0) {
        fprintf(stderr, "Could not connect to Discord IPC socket. Is Discord open?\n");
        close(client_fd);
        return NULL;
    }

    fprintf(stdout, "Bridge client connected -> %s\n", discord_path);
    fflush(stdout);
    rpc_connection_started();
    IpcSession session;
    memset(&session, 0, sizeof(session));
    bridge_loop(client_fd, discord_fd, &session, state_path);
    send_clear_activity(discord_fd, &session);
    if (session.saw_set_activity) real_rpc_session_stopped();
    rpc_connection_stopped();
    close(discord_fd);
    close(client_fd);
    fprintf(stdout, "Bridge client disconnected\n");
    fflush(stdout);
    return NULL;
}

static int run_agent(const Config *cfg) {
    signal(SIGPIPE, SIG_IGN);
    if (mkdir_p(cfg->log_dir, 0700) != 0) {
        fprintf(stderr, "Could not create log dir %s: %s\n", cfg->log_dir, strerror(errno));
    }

    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        fprintf(stderr, "socket(AF_INET): %s\n", strerror(errno));
        return 1;
    }

    int yes = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)cfg->port);
    if (inet_pton(AF_INET, cfg->host, &addr.sin_addr) != 1) {
        fprintf(stderr, "Invalid listen host: %s\n", cfg->host);
        close(listen_fd);
        return 1;
    }

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "bind(%s:%d): %s\n", cfg->host, cfg->port, strerror(errno));
        close(listen_fd);
        return 1;
    }

    if (listen(listen_fd, 32) != 0) {
        fprintf(stderr, "listen: %s\n", strerror(errno));
        close(listen_fd);
        return 1;
    }

    fprintf(stdout, "WineCord agent listening on %s:%d\n", cfg->host, cfg->port);
    fflush(stdout);

    FallbackContext *fallback = calloc(1, sizeof(*fallback));
    if (fallback) {
        fallback->cfg = *cfg;
        pthread_t fallback_tid;
        if (pthread_create(&fallback_tid, NULL, fallback_monitor_thread, fallback) == 0) {
            pthread_detach(fallback_tid);
        } else {
            fprintf(stderr, "Could not start Steam fallback monitor.\n");
            free(fallback);
        }
    }

    for (;;) {
        int client_fd = accept(listen_fd, NULL, NULL);
        if (client_fd < 0 && errno == EINTR) continue;
        if (client_fd < 0) {
            fprintf(stderr, "accept: %s\n", strerror(errno));
            continue;
        }

        ClientContext *ctx = calloc(1, sizeof(*ctx));
        if (!ctx) {
            close(client_fd);
            continue;
        }
        ctx->client_fd = client_fd;
        snprintf(ctx->token, sizeof(ctx->token), "%s", cfg->token);
        state_path_for_config(cfg, ctx->state_path, sizeof(ctx->state_path));

        pthread_t tid;
        if (pthread_create(&tid, NULL, client_thread, ctx) != 0) {
            fprintf(stderr, "pthread_create failed\n");
            close(client_fd);
            free(ctx);
            continue;
        }
        pthread_detach(tid);
    }
}

static int command_capture(const char *cmd, char *out, size_t out_len) {
    if (!out || out_len == 0) return -1;
    out[0] = '\0';

    FILE *p = popen(cmd, "r");
    if (!p) return -1;
    if (!fgets(out, (int)out_len, p)) {
        pclose(p);
        return -1;
    }
    int status = pclose(p);
    chomp(out);
    return status == 0 && out[0] != '\0' ? 0 : -1;
}

static void print_discord_sockets(void) {
    char paths[MAX_CANDIDATES][PATH_MAX];
    int count = collect_discord_sockets(paths, MAX_CANDIDATES);
    if (count == 0) {
        printf("Discord IPC: not found\n");
        return;
    }
    printf("Discord IPC candidates:\n");
    for (int i = 0; i < count; i++) {
        int fd = connect_unix_socket(paths[i]);
        if (fd >= 0) {
            close(fd);
            printf("  %s (connectable)\n", paths[i]);
        } else {
            printf("  %s (stale or not accepting)\n", paths[i]);
        }
    }
}

static bool is_wine_prefix(const char *path) {
    if (!path || !is_directory(path)) return false;
    char drive_c[PATH_MAX];
    snprintf(drive_c, sizeof(drive_c), "%s/drive_c", path);
    return is_directory(drive_c);
}

static bool path_has_component(const char *path, const char *needle) {
    return path && needle && strstr(path, needle) != NULL;
}

static void add_prefix_candidate(char paths[][PATH_MAX], int *count, const char *path) {
    if (!path || !*path || !paths || !count || *count >= MAX_TRACKED_BOTTLES) return;

    char normalized[PATH_MAX];
    char resolved[PATH_MAX];
    char clean[PATH_MAX];
    normalize_path_copy(clean, sizeof(clean), path);
    if (realpath(clean, resolved)) normalize_path_copy(normalized, sizeof(normalized), resolved);
    else normalize_path_copy(normalized, sizeof(normalized), clean);
    if (!is_wine_prefix(normalized)) return;

    for (int i = 0; i < *count; i++) {
        if (strcmp(paths[i], normalized) == 0) return;
    }
    snprintf(paths[*count], PATH_MAX, "%s", normalized);
    (*count)++;
}

static void add_prefix_glob(char paths[][PATH_MAX], int *count, const char *pattern) {
    glob_t g;
    memset(&g, 0, sizeof(g));
    if (glob(pattern, 0, NULL, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc && *count < MAX_TRACKED_BOTTLES; i++) {
            add_prefix_candidate(paths, count, g.gl_pathv[i]);
        }
    }
    globfree(&g);
}

static void add_whisky_cli_prefixes(char paths[][PATH_MAX], int *count) {
    FILE *p = popen("command -v whisky >/dev/null 2>&1 && whisky list 2>/dev/null", "r");
    if (!p) return;

    char line[4096];
    while (fgets(line, sizeof(line), p) && *count < MAX_TRACKED_BOTTLES) {
        if (line[0] != '|') continue;
        char *last = strrchr(line, '|');
        if (!last) continue;
        *last = '\0';
        char *prev = strrchr(line, '|');
        if (!prev) continue;
        char *path = trim(prev + 1);
        if (*path == '~' || *path == '/') add_prefix_candidate(paths, count, path);
    }
    pclose(p);
}

static void add_crossOver_prefixes(char paths[][PATH_MAX], int *count) {
    char base[PATH_MAX];
    const char *commands[] = {
        "defaults read com.codeweavers.CrossOver BottleDir 2>/dev/null",
        "defaults read com.codeweavers.CrossOver.plist BottleDir 2>/dev/null",
        "defaults read com.codeweavers.CrossOverGames BottleDir 2>/dev/null",
        "defaults read com.codeweavers.CrossOverGames.plist BottleDir 2>/dev/null",
        "defaults read com.codeweavers.CrossOver ManagedBottleDirs 2>/dev/null",
        "defaults read com.codeweavers.CrossOver.plist ManagedBottleDirs 2>/dev/null",
        NULL
    };

    for (int i = 0; commands[i]; i++) {
        if (command_capture(commands[i], base, sizeof(base)) == 0) {
            char pattern[PATH_MAX];
            snprintf(pattern, sizeof(pattern), "%s/*", base);
            add_prefix_glob(paths, count, pattern);
        }
    }

    snprintf(base, sizeof(base), "%s/Library/Application Support/CrossOver/Bottles/*", home_dir());
    add_prefix_glob(paths, count, base);
}

/* Discovers Wineskin / Sikarugir-style .app wrappers.
 * In these wrappers the WINEPREFIX is at MyGame.app/Contents/ (drive_c lives
 * directly inside Contents/).  We glob for *.app bundles in the standard
 * Sikarugir install folders and in the user/system Applications folder and
 * add any Contents/ directory that passes is_wine_prefix(). */
static void add_wineskin_prefixes(char paths[][PATH_MAX], int *count) {
    char pattern[PATH_MAX];

    /* Sikarugir stores wrappers under ~/Applications/Sikarugir/ */
    snprintf(pattern, sizeof(pattern), "%s/Applications/Sikarugir/*.app/Contents", home_dir());
    add_prefix_glob(paths, count, pattern);
    add_prefix_glob(paths, count, "/Applications/Sikarugir/*.app/Contents");

    /* Generic Wineskin wrappers anywhere in ~/Applications or /Applications */
    snprintf(pattern, sizeof(pattern), "%s/Applications/*.app/Contents", home_dir());
    add_prefix_glob(paths, count, pattern);
    add_prefix_glob(paths, count, "/Applications/*.app/Contents");
}

/* ── NotProton (Steam Play for macOS) ─────────────────────────────────────
 * NotProton runs Windows Steam games from the native macOS Steam client using a
 * private, patched CrossOver copy in ~/Library/Application Support/notproton.
 * Every game gets its own plain Wine prefix at
 *   <Steam library>/steamapps/compatdata/<appid>/pfx
 * (a WINEPREFIX, not a CrossOver bottle), so it needs its own runner handling.
 * Everything below is additive: nothing happens unless NotProton is installed. */
static bool is_steam_compat_prefix(const char *prefix) {
    if (!prefix) return false;
    size_t n = strlen(prefix);
    return n > 4 && strcmp(prefix + n - 4, "/pfx") == 0 &&
           strstr(prefix, "/steamapps/compatdata/") != NULL;
}

static bool is_notproton_runner_path(const char *path) {
    return path_has_component(path, "/notproton/runners/crossover-");
}

static bool notproton_runners_dir(char *out, size_t out_len) {
    if (snprintf(out, out_len, "%s/Library/Application Support/notproton/runners",
                 home_dir()) >= (int)out_len) return false;
    return is_directory(out);
}

/* Returns the CrossOver root NotProton used for this prefix (it records the
 * build next to pfx in "notproton-build"), or else the newest installed one. */
static bool notproton_runner_root_for_prefix(const char *prefix, char *out, size_t out_len) {
    char runners[PATH_MAX];
    if (!notproton_runners_dir(runners, sizeof(runners))) return false;

    char parent[PATH_MAX];
    char file[PATH_MAX];
    if (prefix && parent_dir(prefix, parent, sizeof(parent)) == 0 &&
        snprintf(file, sizeof(file), "%s/notproton-build", parent) < (int)sizeof(file)) {
        FILE *f = fopen(file, "r");
        if (f) {
            char build[128] = "";
            if (fgets(build, sizeof(build), f)) {
                char *nl = strpbrk(build, "\r\n");
                if (nl) *nl = '\0';
                bool valid = build[0] != '\0';
                for (const char *c = build; *c; c++) {
                    if (!isdigit((unsigned char)*c) && *c != '.') valid = false;
                }
                char root[PATH_MAX];
                if (valid && snprintf(root, sizeof(root), "%s/crossover-%s/CrossOver",
                                      runners, build) < (int)sizeof(root) && is_directory(root)) {
                    snprintf(out, out_len, "%s", root);
                    fclose(f);
                    return true;
                }
            }
            fclose(f);
        }
    }

    char pattern[PATH_MAX];
    if (snprintf(pattern, sizeof(pattern), "%s/crossover-*/CrossOver", runners) >= (int)sizeof(pattern)) return false;
    glob_t g;
    memset(&g, 0, sizeof(g));
    bool found = false;
    if (glob(pattern, 0, NULL, &g) == 0) {
        for (size_t i = g.gl_pathc; i > 0; i--) {
            if (is_directory(g.gl_pathv[i - 1])) {
                snprintf(out, out_len, "%s", g.gl_pathv[i - 1]);
                found = true;
                break;
            }
        }
    }
    globfree(&g);
    return found;
}

/* True when the prefix's ntdll.dll is ARM64 (FEX); false for x86_64 (Rosetta). */
static bool notproton_prefix_is_arm64(const char *prefix) {
    char dll[PATH_MAX];
    if (snprintf(dll, sizeof(dll), "%s/drive_c/windows/system32/ntdll.dll", prefix) >= (int)sizeof(dll)) return false;
    FILE *f = fopen(dll, "rb");
    if (!f) return false;
    unsigned char b[4];
    bool arm = false;
    if (fseek(f, 60, SEEK_SET) == 0 && fread(b, 1, 4, f) == 4) {
        long off = (long)b[0] | ((long)b[1] << 8) | ((long)b[2] << 16) | ((long)b[3] << 24);
        unsigned char sig[6];
        if (off > 0 && off < 4096 && fseek(f, off, SEEK_SET) == 0 && fread(sig, 1, 6, f) == 6 &&
            sig[0] == 'P' && sig[1] == 'E' && sig[2] == 0 && sig[3] == 0) {
            arm = sig[4] == 0x64 && sig[5] == 0xaa;
        }
    }
    fclose(f);
    return arm;
}

static bool notproton_loader_for_prefix(const char *prefix, char *out, size_t out_len) {
    char root[PATH_MAX];
    if (!notproton_runner_root_for_prefix(prefix, root, sizeof(root))) return false;
    char loader[PATH_MAX];
    int n = notproton_prefix_is_arm64(prefix)
        ? snprintf(loader, sizeof(loader), "%s/lib/wine/aarch64-unix/wine.app/Contents/MacOS/wine", root)
        : snprintf(loader, sizeof(loader), "%s/lib/wine/x86_64-unix/wine", root);
    if (n >= (int)sizeof(loader) || !path_exists(loader)) return false;
    snprintf(out, out_len, "%s", loader);
    return true;
}

/* Collects the "path" entries of Steam's libraryfolders.vdf. */
static int steam_library_roots(char roots[][PATH_MAX], int max_roots) {
    int count = 0;
    char steam[PATH_MAX];
    snprintf(steam, sizeof(steam), "%s/Library/Application Support/Steam", home_dir());
    if (max_roots > 0) snprintf(roots[count++], PATH_MAX, "%s", steam);

    char vdf[PATH_MAX];
    if (snprintf(vdf, sizeof(vdf), "%s/steamapps/libraryfolders.vdf", steam) >= (int)sizeof(vdf)) return count;
    FILE *f = fopen(vdf, "r");
    if (!f) return count;
    char line[PATH_MAX + 64];
    while (fgets(line, sizeof(line), f) && count < max_roots) {
        char *key = strstr(line, "\"path\"");
        if (!key) continue;
        char *q1 = strchr(key + 6, '"');
        if (!q1) continue;
        char *q2 = strchr(q1 + 1, '"');
        if (!q2 || q2 == q1 + 1) continue;
        *q2 = '\0';
        if (q1[1] != '/') continue;
        snprintf(roots[count++], PATH_MAX, "%s", q1 + 1);
    }
    fclose(f);
    return count;
}

static void add_steam_compat_prefixes(char paths[][PATH_MAX], int *count) {
    char runners[PATH_MAX];
    if (!notproton_runners_dir(runners, sizeof(runners))) return;

    char roots[MAX_TRACKED_BOTTLES][PATH_MAX];
    int root_count = steam_library_roots(roots, MAX_TRACKED_BOTTLES);
    for (int i = 0; i < root_count; i++) {
        char pattern[PATH_MAX];
        if (snprintf(pattern, sizeof(pattern), "%s/steamapps/compatdata/*/pfx", roots[i]) >= (int)sizeof(pattern)) continue;
        /* Only prefixes Wine has already initialized (system.reg exists); never
         * adopt an empty stub and let a Wine run populate it. */
        glob_t g;
        memset(&g, 0, sizeof(g));
        if (glob(pattern, 0, NULL, &g) == 0) {
            for (size_t k = 0; k < g.gl_pathc && *count < MAX_TRACKED_BOTTLES; k++) {
                char reg[PATH_MAX];
                if (snprintf(reg, sizeof(reg), "%s/system.reg", g.gl_pathv[k]) < (int)sizeof(reg) &&
                    path_exists(reg)) {
                    add_prefix_candidate(paths, count, g.gl_pathv[k]);
                }
            }
        }
        globfree(&g);
    }
}

/* ── MacRunner ─────────────────────────────────────────────────────────────
 * MacRunner (github.com/t0b1kent/macrunner-app) keeps plain Wine prefixes under
 * ~/Library/Application Support/MacRunnerControlCenter/Bottles/<name> and runs
 * them with the Wine bundled in MacRunner.app, which only starts with the
 * environment listed in the app's ENGINE.json. Additive: needs MacRunner.app. */
#define MACRUNNER_WINE_SUFFIX "/Contents/Resources/engine/wine/bin/wine"

static bool is_macrunner_engine_wine(const char *wine) {
    return path_has_component(wine, "/MacRunner.app" MACRUNNER_WINE_SUFFIX);
}

static bool is_macrunner_bottle(const char *prefix) {
    return path_has_component(prefix, "/MacRunnerControlCenter/Bottles/");
}

static bool macrunner_wine_path(char *out, size_t out_len) {
    char candidate[PATH_MAX];
    snprintf(candidate, sizeof(candidate), "/Applications/MacRunner.app%s", MACRUNNER_WINE_SUFFIX);
    if (!path_exists(candidate)) {
        snprintf(candidate, sizeof(candidate), "%s/Applications/MacRunner.app%s", home_dir(), MACRUNNER_WINE_SUFFIX);
        if (!path_exists(candidate)) return false;
    }
    snprintf(out, out_len, "%s", candidate);
    return true;
}

static void add_macrunner_prefixes(char paths[][PATH_MAX], int *count) {
    char wine[PATH_MAX];
    if (!macrunner_wine_path(wine, sizeof(wine))) return;
    char pattern[PATH_MAX];
    snprintf(pattern, sizeof(pattern),
             "%s/Library/Application Support/MacRunnerControlCenter/Bottles/*", home_dir());
    add_prefix_glob(paths, count, pattern);
}

/* Replaces ${ENGINE} and ${DATA} in a manifest value. */
static void macrunner_expand(const char *in, const char *engine, const char *data,
                             char *out, size_t out_len) {
    size_t n = 0;
    while (*in && n + 1 < out_len) {
        const char *rep = NULL;
        size_t skip = 0;
        if (strncmp(in, "${ENGINE}", 9) == 0) { rep = engine; skip = 9; }
        else if (strncmp(in, "${DATA}", 7) == 0) { rep = data; skip = 7; }
        if (rep) {
            size_t rl = strlen(rep);
            if (n + rl + 1 >= out_len) break;
            memcpy(out + n, rep, rl);
            n += rl;
            in += skip;
        } else {
            out[n++] = *in++;
        }
    }
    out[n] = '\0';
}

/* Reads one JSON string starting at the opening quote; returns the pointer after
 * the closing quote, or NULL. Only the escapes a manifest of paths can contain. */
static const char *macrunner_json_string(const char *p, char *out, size_t out_len) {
    if (*p != '"') return NULL;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\') {
            c = *p++;
            switch (c) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'u': { /* ASCII range only; anything else is not expected here */
                    unsigned v = 0;
                    for (int i = 0; i < 4 && isxdigit((unsigned char)*p); i++, p++) {
                        v = v * 16 + (unsigned)(isdigit((unsigned char)*p) ? *p - '0' : (tolower((unsigned char)*p) - 'a' + 10));
                    }
                    c = v < 128 ? (char)v : '?';
                    break;
                }
                default: break; /* \" \\ \/ keep the character itself */
            }
        }
        if (c == '\0' || n + 1 >= out_len) return NULL;
        out[n++] = c;
    }
    if (*p != '"') return NULL;
    out[n] = '\0';
    return p + 1;
}

/* Exports the "environment" object of the engine's ENGINE.json into this process.
 * Returns the number of variables set (0 means the manifest could not be used). */
static int macrunner_load_engine_env(const char *wine, const char *data_dir) {
    char engine[PATH_MAX];
    size_t wl = strlen(wine), sl = strlen("/wine/bin/wine");
    if (wl <= sl || wl - sl >= sizeof(engine)) return 0;
    memcpy(engine, wine, wl - sl);
    engine[wl - sl] = '\0';

    char manifest[PATH_MAX];
    if (snprintf(manifest, sizeof(manifest), "%s/ENGINE.json", engine) >= (int)sizeof(manifest)) return 0;
    FILE *f = fopen(manifest, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > 16 * 1024 * 1024) { fclose(f); return 0; }
    char *buf = malloc((size_t)size + 1);
    if (!buf || fread(buf, 1, (size_t)size, f) != (size_t)size) { free(buf); fclose(f); return 0; }
    fclose(f);
    buf[size] = '\0';

    int set = 0;
    const char *p = strstr(buf, "\"environment\"");
    if (p) p = strchr(p, '{');
    if (p) {
        p++;
        char key[256], raw[4096], val[8192];
        for (;;) {
            while (*p && *p != '"' && *p != '}') p++;
            if (*p != '"') break;
            p = macrunner_json_string(p, key, sizeof(key));
            if (!p) break;
            while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t' || *p == ':') p++;
            p = macrunner_json_string(p, raw, sizeof(raw));
            if (!p) break;
            macrunner_expand(raw, engine, data_dir, val, sizeof(val));
            if (key[0] && setenv(key, val, 1) == 0) set++;
        }
    }
    free(buf);
    return set;
}

/* include_steam_compat adds NotProton's and MacRunner's prefixes. It is only set by
 * setup/status/uninstall, so the agent's periodic polling never scans Steam libraries. */
static int discover_wine_prefixes_ex(const Config *cfg, char paths[][PATH_MAX], int max_paths,
                                     bool include_steam_compat) {
    int count = 0;
    if (max_paths <= 0) return 0;

    const char *envs[] = {
        getenv("WINECORD_PREFIX"),
        getenv("WINECORD_BOTTLE"),
        getenv("WINEPREFIX")
    };
    for (int i = 0; i < 3 && count < max_paths; i++) add_prefix_candidate(paths, &count, envs[i]);

    if (cfg) {
        for (int i = 0; i < cfg->bottle_count && count < max_paths; i++) {
            add_prefix_candidate(paths, &count, cfg->bottle_paths[i]);
        }
    }

    add_crossOver_prefixes(paths, &count);
    add_whisky_cli_prefixes(paths, &count);
    add_wineskin_prefixes(paths, &count);

    char pattern[PATH_MAX];
    snprintf(pattern, sizeof(pattern), "%s/Library/Containers/com.isaacmarovitz.Whisky/Bottles/*", home_dir());
    add_prefix_glob(paths, &count, pattern);
    snprintf(pattern, sizeof(pattern), "%s/Library/Containers/com.franke.Whisky/Bottles/*", home_dir());
    add_prefix_glob(paths, &count, pattern);

    snprintf(pattern, sizeof(pattern), "%s/Games/Heroic/Prefixes/*", home_dir());
    add_prefix_glob(paths, &count, pattern);
    snprintf(pattern, sizeof(pattern), "%s/Games/Heroic/Prefixes/default/*", home_dir());
    add_prefix_glob(paths, &count, pattern);
    snprintf(pattern, sizeof(pattern), "%s/Library/Application Support/heroic/Prefixes/*", home_dir());
    add_prefix_glob(paths, &count, pattern);

    snprintf(pattern, sizeof(pattern), "%s/Applications/*.app/Contents/SharedSupport/prefix", home_dir());
    add_prefix_glob(paths, &count, pattern);
    add_prefix_glob(paths, &count, "/Applications/*.app/Contents/SharedSupport/prefix");

    snprintf(pattern, sizeof(pattern), "%s/.wine", home_dir());
    add_prefix_candidate(paths, &count, pattern);
    snprintf(pattern, sizeof(pattern), "%s/wineprefixes/*", home_dir());
    add_prefix_glob(paths, &count, pattern);
    snprintf(pattern, sizeof(pattern), "%s/Wine Prefixes/*", home_dir());
    add_prefix_glob(paths, &count, pattern);

    if (include_steam_compat) {
        add_steam_compat_prefixes(paths, &count);
        add_macrunner_prefixes(paths, &count);
    }

    return count;
}

static int discover_wine_prefixes(const Config *cfg, char paths[][PATH_MAX], int max_paths) {
    return discover_wine_prefixes_ex(cfg, paths, max_paths, false);
}

static void resolve_bottle(const Config *cfg, char *out, size_t out_len) {
    out[0] = '\0';

    const char *env = getenv("WINECORD_PREFIX");
    if (env && *env && is_wine_prefix(env)) {
        normalize_path_copy(out, out_len, env);
        return;
    }

    env = getenv("WINECORD_BOTTLE");
    if (env && *env && is_wine_prefix(env)) {
        normalize_path_copy(out, out_len, env);
        return;
    }

    if (cfg) {
        for (int i = 0; i < cfg->bottle_count; i++) {
            if (is_wine_prefix(cfg->bottle_paths[i])) {
                normalize_path_copy(out, out_len, cfg->bottle_paths[i]);
                return;
            }
        }
    }

    char prefixes[MAX_TRACKED_BOTTLES][PATH_MAX];
    int count = discover_wine_prefixes(cfg, prefixes, MAX_TRACKED_BOTTLES);
    if (count > 0) snprintf(out, out_len, "%s", prefixes[0]);
}

/* NotProton games run under the native macOS Steam client, which writes the same
 * streaming_log.txt format as Windows Steam. When NotProton is installed, the native
 * Steam folder is treated as one more place to read Steam activity from. */
static bool native_steam_root(char *out, size_t out_len) {
    char runners[PATH_MAX];
    if (!notproton_runners_dir(runners, sizeof(runners))) return false;
    if (snprintf(out, out_len, "%s/Library/Application Support/Steam", home_dir()) >= (int)out_len) return false;
    return is_directory(out);
}

static int append_native_steam_root(char paths[][PATH_MAX], int count, int max_paths) {
    char root[PATH_MAX];
    if (count >= max_paths || !native_steam_root(root, sizeof(root))) return count;
    snprintf(paths[count], PATH_MAX, "%s", root);
    return count + 1;
}

static bool steam_root_for_prefix(const char *prefix, char *out, size_t out_len) {
    if (!prefix || !*prefix || !out || out_len == 0) return false;

    char candidate[PATH_MAX];
    if (native_steam_root(candidate, sizeof(candidate)) && strcmp(prefix, candidate) == 0) {
        snprintf(out, out_len, "%s", candidate);
        return true;
    }
    snprintf(candidate, sizeof(candidate), "%s/drive_c/Program Files (x86)/Steam", prefix);
    if (is_directory(candidate)) {
        snprintf(out, out_len, "%s", candidate);
        return true;
    }

    snprintf(candidate, sizeof(candidate), "%s/drive_c/Program Files/Steam", prefix);
    if (is_directory(candidate)) {
        snprintf(out, out_len, "%s", candidate);
        return true;
    }

    out[0] = '\0';
    return false;
}

static bool parse_gameid_after(const char *line, const char *marker,
                               char *out, size_t out_len) {
    if (!line || !marker || !out || out_len == 0) return false;
    const char *p = strstr(line, marker);
    if (!p) return false;
    p += strlen(marker);

    while (*p && !isdigit((unsigned char)*p)) p++;
    size_t pos = 0;
    while (isdigit((unsigned char)*p) && pos + 1 < out_len) {
        out[pos++] = *p++;
    }
    out[pos] = '\0';
    return out[0] != '\0';
}

static int steam_activity_slot(SteamActivityCounter games[], int *count,
                               const char *appid) {
    if (!games || !count || !appid || !*appid) return -1;
    for (int i = 0; i < *count; i++) {
        if (strcmp(games[i].appid, appid) == 0) return i;
    }
    if (*count >= MAX_STEAM_ACTIVITY) return -1;
    snprintf(games[*count].appid, sizeof(games[*count].appid), "%s", appid);
    games[*count].process_count = 0;
    return (*count)++;
}

static bool read_vdf_value(const char *line, const char *key, char *out, size_t out_len) {
    if (!line || !key || !out || out_len == 0) return false;
    out[0] = '\0';

    char needle[128];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(line, needle);
    if (!p) return false;
    p += strlen(needle);

    const char *start = strchr(p, '"');
    if (!start) return false;
    start++;
    const char *end = strchr(start, '"');
    if (!end || end <= start) return false;

    size_t len = (size_t)(end - start);
    if (len >= out_len) len = out_len - 1;
    memcpy(out, start, len);
    out[len] = '\0';
    return true;
}

static bool steam_manifest_value(const char *steamapps_dir, const char *appid,
                                 const char *key, char *out, size_t out_len) {
    char manifest[PATH_MAX];
    if (snprintf(manifest, sizeof(manifest), "%s/appmanifest_%s.acf",
                 steamapps_dir, appid) >= (int)sizeof(manifest)) {
        return false;
    }
    FILE *f = fopen(manifest, "r");
    if (!f) return false;

    char line[1024];
    bool found = false;
    while (fgets(line, sizeof(line), f)) {
        char name[256];
        if (read_vdf_value(line, key, name, sizeof(name))) {
            snprintf(out, out_len, "%s", name);
            found = true;
            break;
        }
    }
    fclose(f);
    return found;
}

/* Maps a Windows library path from libraryfolders.vdf (e.g. "D:\\\\Games\\\\Steam")
 * to its location inside the Wine prefix. */
static bool steam_library_host_path(const char *prefix, const char *win_path,
                                    char *out, size_t out_len) {
    if (!prefix || !*prefix || !win_path || !isalpha((unsigned char)win_path[0]) ||
        win_path[1] != ':') {
        return false;
    }
    char rest[PATH_MAX];
    size_t n = 0;
    for (const char *p = win_path + 2; *p && n + 1 < sizeof(rest); p++) {
        if (*p == '\\') {
            if (p[1] == '\\') p++;
            rest[n++] = '/';
        } else {
            rest[n++] = *p;
        }
    }
    rest[n] = '\0';

    char drive = (char)tolower((unsigned char)win_path[0]);
    int len = (drive == 'c')
        ? snprintf(out, out_len, "%s/drive_c%s/steamapps", prefix, rest)
        : snprintf(out, out_len, "%s/dosdevices/%c:%s/steamapps", prefix, drive, rest);
    return len > 0 && (size_t)len < out_len;
}

/* Looks the app name up in the Steam Store API. Results (including misses)
 * are cached for the lifetime of the process so polling never re-fetches. */
static bool steam_store_api_name(const char *appid, char *out, size_t out_len) {
    enum { CACHE_SIZE = 32 };
    static struct { char appid[24]; char name[256]; } cache[CACHE_SIZE];
    static int cache_count = 0;

    for (int i = 0; i < cache_count; i++) {
        if (strcmp(cache[i].appid, appid) == 0) {
            if (!cache[i].name[0]) return false;
            snprintf(out, out_len, "%s", cache[i].name);
            return true;
        }
    }

    for (const char *c = appid; *c; c++) {
        if (!isdigit((unsigned char)*c)) return false;
    }

    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "/usr/bin/curl -fsS --connect-timeout 2 --max-time 4 "
             "'https://store.steampowered.com/api/appdetails?appids=%s&filters=basic' "
             "2>/dev/null", appid);
    char name[256] = "";
    FILE *p = popen(cmd, "r");
    if (p) {
        char body[8192];
        size_t got = fread(body, 1, sizeof(body) - 1, p);
        pclose(p);
        body[got] = '\0';
        const char *key = strstr(body, "\"name\":\"");
        if (key) {
            key += 8;
            size_t n = 0;
            while (*key && *key != '"' && n + 1 < sizeof(name)) {
                if (*key == '\\' && key[1]) key++;
                name[n++] = *key++;
            }
            name[n] = '\0';
        }
    }

    if (cache_count < CACHE_SIZE) {
        snprintf(cache[cache_count].appid, sizeof(cache[cache_count].appid), "%s", appid);
        snprintf(cache[cache_count].name, sizeof(cache[cache_count].name), "%s", name);
        cache_count++;
    }
    if (!name[0]) return false;
    snprintf(out, out_len, "%s", name);
    return true;
}

static bool steam_app_manifest_value(const char *steam_root, const char *appid,
                                     const char *key, char *out, size_t out_len) {
    if (!appid || !out || out_len == 0) return false;
    out[0] = '\0';
    if (!steam_root || !*steam_root) return false;

    char steamapps[PATH_MAX];
    snprintf(steamapps, sizeof(steamapps), "%s/steamapps", steam_root);
    if (steam_manifest_value(steamapps, appid, key, out, out_len)) return true;

    /* Native macOS Steam (NotProton): search every library in libraryfolders.vdf. */
    if (!strstr(steam_root, "/drive_c/")) {
        char roots[MAX_TRACKED_BOTTLES][PATH_MAX];
        int n = steam_library_roots(roots, MAX_TRACKED_BOTTLES);
        for (int i = 0; i < n; i++) {
            char dir[PATH_MAX];
            if (snprintf(dir, sizeof(dir), "%s/steamapps", roots[i]) >= (int)sizeof(dir)) continue;
            if (steam_manifest_value(dir, appid, key, out, out_len)) return true;
        }
        return false;
    }

    /* The game may live in an additional Steam library folder. */
    char prefix[PATH_MAX];
    snprintf(prefix, sizeof(prefix), "%s", steam_root);
    char *drive_c = strstr(prefix, "/drive_c/");
    if (!drive_c) return false;
    *drive_c = '\0';

    char vdf_path[PATH_MAX];
    snprintf(vdf_path, sizeof(vdf_path), "%s/libraryfolders.vdf", steamapps);
    FILE *f = fopen(vdf_path, "r");
    if (!f) return false;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        char lib[PATH_MAX], host[PATH_MAX];
        if (!read_vdf_value(line, "path", lib, sizeof(lib))) continue;
        if (!steam_library_host_path(prefix, lib, host, sizeof(host))) continue;
        if (steam_manifest_value(host, appid, key, out, out_len)) {
            fclose(f);
            return true;
        }
    }
    fclose(f);
    return false;
}

static bool steam_app_name(const char *steam_root, const char *appid,
                           char *out, size_t out_len) {
    if (steam_app_manifest_value(steam_root, appid, "name", out, out_len)) return true;
    if (!appid || !out || out_len == 0) return false;
    return steam_store_api_name(appid, out, out_len);
}

static bool steam_cache_icon_hash(const char *filename, char *out, size_t out_len) {
    if (!filename || !out || out_len < 41) return false;

    size_t hash_len = 0;
    size_t len = strlen(filename);
    if (len == 40) {
        hash_len = 40;
    } else if (len == 44 &&
               filename[40] == '.' &&
               tolower((unsigned char)filename[41]) == 'j' &&
               tolower((unsigned char)filename[42]) == 'p' &&
               tolower((unsigned char)filename[43]) == 'g') {
        hash_len = 40;
    } else {
        return false;
    }

    for (size_t i = 0; i < hash_len; i++) {
        if (!isxdigit((unsigned char)filename[i])) return false;
    }

    memcpy(out, filename, hash_len);
    out[hash_len] = '\0';
    return true;
}

static bool steam_app_icon_url(const char *steam_root, const char *appid,
                               char *out, size_t out_len) {
    if (!steam_root || !appid || !out || out_len == 0) return false;
    out[0] = '\0';

    char cache_dir[PATH_MAX];
    if (snprintf(cache_dir, sizeof(cache_dir), "%s/appcache/librarycache/%s",
                 steam_root, appid) >= (int)sizeof(cache_dir)) {
        return false;
    }

    DIR *dir = opendir(cache_dir);
    if (!dir) return false;

    bool found = false;
    bool found_jpg = false;
    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        char hash[41];
        if (!steam_cache_icon_hash(entry->d_name, hash, sizeof(hash))) continue;
        /* Newer Steam clients keep per-asset folders named by a bare 40-char hash;
         * only "<hash>.jpg" is the real icon, so prefer it over a bare hash. */
        bool is_jpg = strlen(entry->d_name) == 44;
        if (found && (found_jpg || !is_jpg)) continue;

        snprintf(out, out_len,
                 "https://cdn.cloudflare.steamstatic.com/steamcommunity/public/images/apps/%s/%s.jpg",
                 appid, hash);
        found = true;
        found_jpg = is_jpg;
        if (is_jpg) break;
    }

    closedir(dir);
    return found;
}

static bool steam_cache_asset_exists(const char *steam_root, const char *appid,
                                     const char *asset_name) {
    if (!steam_root || !appid || !asset_name) return false;

    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/appcache/librarycache/%s/%s",
                 steam_root, appid, asset_name) >= (int)sizeof(path)) {
        return false;
    }
    return path_exists(path);
}

static void steam_fallback_art_url(const char *steam_root, const char *appid,
                                   char *out, size_t out_len) {
    if (!appid || !out || out_len == 0) return;
    out[0] = '\0';

    /* Bug 3 fix — High-quality image priority queue for Discord Rich Presence.
     *
     * Discord's large_image is displayed as a small square (~160×160 px), so
     * resolution matters more than aspect ratio.  We try sources from highest
     * to lowest quality, using the local Steam cache as a fast availability
     * hint where possible, and a HEAD request for assets without a cache file.
     *
     * Priority:
     *  1. library_600x900_2x.jpg — 2× capsule (1200×1800), best quality
     *  2. logo.png               — transparent logo, crisp on dark background
     *  3. library_hero.jpg       — hero art, typically 1920×620, very sharp
     *  4. library_600x900.jpg    — standard capsule (600×900)
     *  5. capsule_616x353.jpg    — horizontal capsule header
     *  6. header.jpg             — final safe fallback
     */

    char url[512];

    /* 1 — 2× capsule: if the local cache has the 1× version the 2× is almost
     *     certainly on the CDN too (Valve always uploads both together). */
    if (steam_cache_asset_exists(steam_root, appid, "library_600x900.jpg")) {
        snprintf(url, sizeof(url),
                 "https://cdn.cloudflare.steamstatic.com/steam/apps/%s/library_600x900_2x.jpg",
                 appid);
        /* Verify the 2x file actually exists on the CDN; fall through if not. */
        if (steam_cdn_url_exists(url)) {
            snprintf(out, out_len, "%s", url);
            return;
        }
        /* 2x not available — use the 1x we already know exists. */
        snprintf(out, out_len,
                 "https://cdn.cloudflare.steamstatic.com/steam/apps/%s/library_600x900.jpg",
                 appid);
        return;
    }

    /* 2 — Transparent logo PNG (no reliable local cache indicator; use HEAD). */
    snprintf(url, sizeof(url),
             "https://cdn.cloudflare.steamstatic.com/steam/apps/%s/logo.png", appid);
    if (steam_cdn_url_exists(url)) {
        snprintf(out, out_len, "%s", url);
        return;
    }

    /* 3 — Hero art (no local cache indicator; use HEAD). */
    snprintf(url, sizeof(url),
             "https://cdn.cloudflare.steamstatic.com/steam/apps/%s/library_hero.jpg", appid);
    if (steam_cdn_url_exists(url)) {
        snprintf(out, out_len, "%s", url);
        return;
    }

    /* 4 — Horizontal capsule header (local cache check). */
    if (steam_cache_asset_exists(steam_root, appid, "header.jpg")) {
        snprintf(out, out_len,
                 "https://cdn.cloudflare.steamstatic.com/steam/apps/%s/capsule_616x353.jpg",
                 appid);
        return;
    }

    /* 5 — Icon hash from local appcache (original behaviour, kept as fallback). */
    if (steam_app_icon_url(steam_root, appid, out, out_len)) return;

    /* 6 — Ultimate safe fallback. */
    snprintf(out, out_len,
             "https://cdn.cloudflare.steamstatic.com/steam/apps/%s/header.jpg",
             appid);
}

static void collect_steam_activity_for_prefix(const char *prefix,
                                              SteamActivityCounter games[],
                                              int *game_count_ptr,
                                              int max_games,
                                              bool *saw_log) {
    (void)max_games;
    if (saw_log) *saw_log = false;
    if (!prefix || !games || !game_count_ptr) return;

    char steam_root[PATH_MAX];
    if (!steam_root_for_prefix(prefix, steam_root, sizeof(steam_root))) return;

    /* Bug 1 fix: if the steam_root is on a removable volume, preflight it
     * before opening any files to consolidate TCC dialogs. */
    if (is_removable_volume(steam_root)) tcc_preflight_path(steam_root);

    char log_path[PATH_MAX];
    snprintf(log_path, sizeof(log_path), "%s/logs/streaming_log.txt", steam_root);

    /* Bug 2 fix — Incremental log reading:
     * Retrieve (or create) the persistent state for this prefix so we only
     * process new log lines on each poll cycle. */
    SteamLogState *ls = log_state_for_prefix(prefix);

    struct stat st;
    bool file_rotated = false;
    int count = *game_count_ptr;

    if (stat(log_path, &st) == 0) {
        if (ls && st.st_size < ls->file_size) {
            /* File was truncated or rotated — start fresh. */
            file_rotated = true;
            ls->offset = 0;
            ls->file_size = 0;
            ls->game_count = 0;
            memset(ls->games, 0, sizeof(ls->games));
            count = 0;
        }
    }

    FILE *f = fopen(log_path, "r");
    if (!f) return;
    if (saw_log) *saw_log = true;

    /* If we have a valid saved offset and the file was not rotated, seek to it
     * so we only process lines that are genuinely new since the last poll. */
    if (ls && ls->offset > 0 && !file_rotated) {
        if (fseek(f, ls->offset, SEEK_SET) != 0) {
            /* Seek failed — fall back to reading from the start. */
            rewind(f);
            if (ls) {
                ls->offset = 0;
                ls->file_size = 0;
                ls->game_count = 0;
                memset(ls->games, 0, sizeof(ls->games));
            }
            count = 0;
        }
    }

    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        char appid[sizeof(games[0].appid)];
        int slot = -1;

        if (strstr(line, "Client version")) {
            /* Steam client restarted — clear all previous session state. */
            for (int i = 0; i < count; i++) {
                games[i].process_count = 0;
            }
        } else if (strstr(line, "Adding process") &&
            parse_gameid_after(line, "for gameID ", appid, sizeof(appid))) {
            slot = steam_activity_slot(games, &count, appid);
            if (slot >= 0) games[slot].process_count++;
        } else if (strstr(line, "Removing process") &&
                   parse_gameid_after(line, "for gameID ", appid, sizeof(appid))) {
            slot = steam_activity_slot(games, &count, appid);
            if (slot >= 0 && games[slot].process_count > 0) games[slot].process_count--;
        } else if (parse_gameid_after(line, "game stopped [gameid=", appid, sizeof(appid))) {
            slot = steam_activity_slot(games, &count, appid);
            if (slot >= 0) games[slot].process_count = 0;
        }
    }

    /* Persist the current end-of-file position for the next poll cycle. */
    if (ls) {
        long pos = ftell(f);
        if (pos >= 0) ls->offset = pos;
        if (stat(log_path, &st) == 0) ls->file_size = (long)st.st_size;
    }

    fclose(f);
    *game_count_ptr = count;
}

static int print_steam_activity_for_prefixes(char prefixes[][PATH_MAX], int prefix_count) {
    printf("\nSteam Activity:\n");
    if (prefix_count <= 0) {
        printf("  prefixes: not found\n");
        return 0;
    }

    bool saw_any_log = false;
    int active_total = 0;
    for (int i = 0; i < prefix_count; i++) {
        SteamLogState *ls = log_state_for_prefix(prefixes[i]);
        SteamActivityCounter *games;
        int *game_count_ptr;
        SteamActivityCounter local_games[MAX_STEAM_ACTIVITY];
        int local_game_count = 0;
        bool saw_log = false;

        if (ls) {
            games = ls->games;
            game_count_ptr = &ls->game_count;
        } else {
            memset(local_games, 0, sizeof(local_games));
            games = local_games;
            game_count_ptr = &local_game_count;
        }

        collect_steam_activity_for_prefix(prefixes[i], games, game_count_ptr,
                                           MAX_STEAM_ACTIVITY, &saw_log);
        saw_any_log = saw_any_log || saw_log;
        if (!saw_log) continue;

        char steam_root[PATH_MAX] = "";
        steam_root_for_prefix(prefixes[i], steam_root, sizeof(steam_root));
        for (int j = 0; j < *game_count_ptr; j++) {
            if (games[j].process_count <= 0) continue;
            char name[256] = "";
            steam_app_name(steam_root, games[j].appid, name, sizeof(name));
            printf("  active: %s%s%s (Steam AppID %s, %d process%s)\n",
                   name[0] ? name : "Steam app ",
                   name[0] ? "" : games[j].appid,
                   name[0] ? "" : "",
                   games[j].appid,
                   games[j].process_count,
                   games[j].process_count == 1 ? "" : "es");
            printf("    prefix: %s\n", prefixes[i]);
            active_total++;
        }
    }

    if (!saw_any_log) {
        printf("  logs: not found in configured Steam prefixes\n");
    } else if (active_total == 0) {
        printf("  active games: none detected from Steam logs\n");
    }
    return active_total;
}

static int steam_activity_command(const Config *cfg) {
    char prefixes[MAX_TRACKED_BOTTLES][PATH_MAX];
    int prefix_count = discover_wine_prefixes(cfg, prefixes, MAX_TRACKED_BOTTLES);
    prefix_count = append_native_steam_root(prefixes, prefix_count, MAX_TRACKED_BOTTLES);
    printf("WineCord Steam activity detector\n");
    print_steam_activity_for_prefixes(prefixes, prefix_count);
    return 0;
}

/* ── Process liveness ──────────────────────────────────────────────────── */

static bool contains_nocase(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (; *hay; hay++) {
        if (strncasecmp(hay, needle, nlen) == 0) return true;
    }
    return false;
}

/* Wine/Steam helper executables that keep running with no game open. */
static bool is_wine_infrastructure_cmd(const char *cmd) {
    static const char *const names[] = {
        "steam.exe", "steamwebhelper", "steamservice", "steamerrorreporter",
        "gameoverlayui", "services.exe", "winedevice", "explorer.exe",
        "plugplay", "svchost", "rpcss", "conhost", "wineboot", "winemenubuilder",
        "crashhandler", "tabtip", "start.exe", "cmd.exe", "wineserver",
        "vcredist", "dxsetup", "dotnet", "installscript", NULL
    };
    for (int i = 0; names[i]; i++) {
        if (contains_nocase(cmd, names[i])) return true;
    }
    return false;
}

/* Checks the real process table for a running game, independent of Steam logs.
 * Returns false only when it can be sure no game is running: Wine .exe command
 * lines must be visible in `ps` (otherwise we cannot judge and keep trusting
 * the logs) and none of them may belong to the game or be a non-helper exe. */
static bool wine_game_process_alive(const char *installdir) {
    FILE *p = popen("/bin/ps -axww -o command= 2>/dev/null", "r");
    if (!p) return true;

    bool saw_exe = false;
    bool alive = false;
    char line[4096];
    while (fgets(line, sizeof(line), p)) {
        if (!contains_nocase(line, ".exe")) continue;
        saw_exe = true;
        if ((installdir && *installdir && contains_nocase(line, installdir)) ||
            !is_wine_infrastructure_cmd(line)) {
            alive = true;
        }
    }
    pclose(p);
    return saw_exe ? alive : true;
}

/* Forget a game's process count so it only returns on a fresh "Adding process". */
static void steam_activity_forget(const char *prefix, const char *appid) {
    pthread_mutex_lock(&g_log_state_lock);
    for (int i = 0; i < g_log_state_count; i++) {
        if (strcmp(g_log_states[i].prefix, prefix) != 0) continue;
        for (int j = 0; j < g_log_states[i].game_count; j++) {
            if (strcmp(g_log_states[i].games[j].appid, appid) == 0) {
                g_log_states[i].games[j].process_count = 0;
            }
        }
    }
    pthread_mutex_unlock(&g_log_state_lock);
}

static bool find_active_steam_game(const Config *cfg, SteamActivity *out) {
    if (!cfg || !out) return false;
    memset(out, 0, sizeof(*out));

    char prefixes[MAX_TRACKED_BOTTLES][PATH_MAX];
    int prefix_count = discover_wine_prefixes(cfg, prefixes, MAX_TRACKED_BOTTLES);
    prefix_count = append_native_steam_root(prefixes, prefix_count, MAX_TRACKED_BOTTLES);
    for (int i = 0; i < prefix_count; i++) {
        SteamLogState *ls = log_state_for_prefix(prefixes[i]);
        SteamActivityCounter *games;
        int *game_count_ptr;
        SteamActivityCounter local_games[MAX_STEAM_ACTIVITY];
        int local_game_count = 0;
        bool saw_log = false;

        if (ls) {
            games = ls->games;
            game_count_ptr = &ls->game_count;
        } else {
            memset(local_games, 0, sizeof(local_games));
            games = local_games;
            game_count_ptr = &local_game_count;
        }

        collect_steam_activity_for_prefix(prefixes[i], games, game_count_ptr,
                                           MAX_STEAM_ACTIVITY, &saw_log);
        if (!saw_log) continue;

        char steam_root[PATH_MAX] = "";
        steam_root_for_prefix(prefixes[i], steam_root, sizeof(steam_root));
        for (int j = 0; j < *game_count_ptr; j++) {
            if (games[j].process_count <= 0) continue;
            snprintf(out->appid, sizeof(out->appid), "%s", games[j].appid);
            snprintf(out->prefix, sizeof(out->prefix), "%s", prefixes[i]);
            out->process_count = games[j].process_count;
            steam_app_manifest_value(steam_root, games[j].appid, "installdir",
                                     out->installdir, sizeof(out->installdir));
            if (!steam_app_name(steam_root, games[j].appid, out->name, sizeof(out->name))) {
                snprintf(out->name, sizeof(out->name), "Steam app %s", games[j].appid);
            }
            return true;
        }
    }
    return false;
}

/* ── Discord game database ─────────────────────────────────────────────────
 * Discord publishes the games it recognises, each with its own application id and
 * the Steam AppID it was sold under. When the running Steam game is in that list,
 * presence is opened with the game's own application id so Discord shows its
 * official name and icon. Nothing is stored except one tiny line per game: the list
 * is streamed (gzip, ~2 MB) through a small buffer, only when a game is seen for the
 * first time, and the download stops as soon as the game is found. */
#define WINECORD_DETECTABLE_URL "https://discord.com/api/v10/applications/detectable"
#define WINECORD_DISCORD_HIT_TTL (90L * 24 * 3600)
#define WINECORD_DISCORD_MISS_TTL (30L * 24 * 3600)
#define WINECORD_DISCORD_RETRY (3600L)

static void discord_ids_cache_path(const Config *cfg, char *out, size_t out_len) {
    snprintf(out, out_len, "%s/steam-discord-ids.txt", cfg->app_dir);
}

static bool all_digits(const char *s) {
    if (!s || !*s) return false;
    for (; *s; s++) if (!isdigit((unsigned char)*s)) return false;
    return true;
}

/* Cache line: "<steamid> <discordid|-> <epoch>". Returns true if a fresh entry exists. */
static bool discord_ids_cache_lookup(const Config *cfg, const char *steam_appid,
                                     char *out, size_t out_len, bool *hit) {
    char path[PATH_MAX];
    discord_ids_cache_path(cfg, path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[128];
    bool found = false;
    time_t now = time(NULL);
    while (fgets(line, sizeof(line), f)) {
        char sid[32], aid[32];
        long ts = 0;
        if (sscanf(line, "%31s %31s %ld", sid, aid, &ts) != 3 || strcmp(sid, steam_appid) != 0) continue;
        bool is_hit = all_digits(aid);
        long ttl = is_hit ? WINECORD_DISCORD_HIT_TTL : WINECORD_DISCORD_MISS_TTL;
        if (now - (time_t)ts > ttl) continue;
        *hit = is_hit;
        if (is_hit) snprintf(out, out_len, "%s", aid);
        found = true;
    }
    fclose(f);
    return found;
}

static void discord_ids_cache_store(const Config *cfg, const char *steam_appid, const char *discord_id) {
    char path[PATH_MAX], tmp[PATH_MAX];
    discord_ids_cache_path(cfg, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (mkdir_p(cfg->app_dir, 0700) != 0) return;
    FILE *out = fopen(tmp, "w");
    if (!out) return;
    time_t now = time(NULL);
    /* Rewrite keeping the other games' entries, replacing this one. */
    FILE *in = fopen(path, "r");
    if (in) {
        char line[128];
        while (fgets(line, sizeof(line), in)) {
            char sid[32];
            if (sscanf(line, "%31s", sid) == 1 && strcmp(sid, steam_appid) != 0) fputs(line, out);
        }
        fclose(in);
    }
    fprintf(out, "%s %s %ld\n", steam_appid, discord_id && *discord_id ? discord_id : "-", (long)now);
    fclose(out);
    rename(tmp, path);
}

/* Streams Discord's list and returns the application id of the game sold on Steam
 * under steam_appid. *completed is true if the whole answer was read (so "not found"
 * is trustworthy). Memory use is a few KB. */
static bool discord_stream_find_steam_game(const char *steam_appid, char *out, size_t out_len,
                                           bool *completed) {
    *completed = false;
    out[0] = '\0';
    char cmd[256];
    snprintf(cmd, sizeof(cmd),
             "/usr/bin/curl -fsS --compressed --connect-timeout 5 --max-time 30 '%s' 2>/dev/null",
             WINECORD_DETECTABLE_URL);
    FILE *p = popen(cmd, "r");
    if (!p) return false;

    char marker[96];
    snprintf(marker, sizeof(marker), "\"distributor\": \"steam\", \"id\": \"%s\"", steam_appid);
    const char *hook_pat = "\"hook\":";
    const char *id_pat = "\"id\": \"";
    enum { BUF = 16384, KEEP = 160 };
    char buf[BUF + 1];
    size_t have = 0;
    bool want_id = false;
    char current[32] = "";
    bool found = false;

    for (;;) {
        size_t got = fread(buf + have, 1, BUF - have, p);
        bool eof = got == 0;
        have += got;
        buf[have] = '\0';
        size_t limit = eof ? have : (have > KEEP ? have - KEEP : 0);

        size_t pos = 0;
        while (pos < limit) {
            const char *h = want_id ? NULL : strstr(buf + pos, hook_pat);
            const char *i = want_id ? strstr(buf + pos, id_pat) : NULL;
            const char *m = strstr(buf + pos, marker);
            const char *next = NULL;
            int kind = 0;
            if (h && (!next || h < next)) { next = h; kind = 1; }
            if (i && (!next || i < next)) { next = i; kind = 2; }
            if (m && (!next || m < next)) { next = m; kind = 3; }
            if (!next || (size_t)(next - buf) >= limit) break;
            if (kind == 1) {
                want_id = true;
                pos = (size_t)(next - buf) + strlen(hook_pat);
            } else if (kind == 2) {
                const char *d = next + strlen(id_pat);
                size_t n = 0;
                while (isdigit((unsigned char)*d) && n + 1 < sizeof(current)) current[n++] = *d++;
                current[n] = '\0';
                want_id = false;
                pos = (size_t)(next - buf) + strlen(id_pat);
            } else {
                found = current[0] != '\0';
                break;
            }
        }
        if (found || eof) { *completed = eof && !found ? true : *completed; break; }
        size_t keep_from = limit;
        memmove(buf, buf + keep_from, have - keep_from);
        have -= keep_from;
    }
    if (found) snprintf(out, out_len, "%s", current);
    /* Stop the download early; a completed read exits curl by itself. */
    int status = pclose(p);
    if (!found && *completed && status != 0) *completed = false; /* curl failed midway */
    return found;
}

/* Returns Discord's application id for a Steam AppID, if Discord lists the game. */
static bool discord_app_id_for_steam(const Config *cfg, const char *steam_appid,
                                     char *out, size_t out_len) {
    static time_t last_attempt = 0;
    if (!cfg || !all_digits(steam_appid) || strlen(steam_appid) > 20 || !out || out_len == 0) return false;
    out[0] = '\0';

    bool hit = false;
    if (discord_ids_cache_lookup(cfg, steam_appid, out, out_len, &hit)) return hit;

    time_t now = time(NULL);
    if (last_attempt && now - last_attempt < WINECORD_DISCORD_RETRY) return false;

    bool completed = false;
    bool found = discord_stream_find_steam_game(steam_appid, out, out_len, &completed);
    if (!found && !completed) last_attempt = now; /* network trouble: retry in an hour */
    if (found) {
        discord_ids_cache_store(cfg, steam_appid, out);
        return true;
    }
    if (completed) discord_ids_cache_store(cfg, steam_appid, "-"); /* remember: not listed */
    return false;
}

static int open_fallback_discord(const char *client_id) {
    char discord_path[PATH_MAX];
    int fd = connect_discord(discord_path, sizeof(discord_path));
    if (fd < 0) return -1;

    char json[256];
    snprintf(json, sizeof(json), "{\"v\":1,\"client_id\":\"%s\"}",
             (client_id && *client_id) ? client_id : WINECORD_FALLBACK_CLIENT_ID);
    if (write_ipc_frame(fd, 0, json) != 0) {
        close(fd);
        return -1;
    }

    uint32_t opcode = 0;
    char response[4096];
    if (read_ipc_frame_timeout(fd, &opcode, response, sizeof(response), 2500) != 0 || opcode == 2) {
        close(fd);
        return -1;
    }
    return fd;
}

static int send_fallback_clear(int fd) {
    if (fd < 0) return -1;

    char json[512];
    snprintf(json, sizeof(json),
             "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%ld,\"activity\":null},"
             "\"nonce\":\"winecord-fallback-clear-%ld\"}",
             (long)getpid(), (long)time(NULL));
    if (write_ipc_frame(fd, 1, json) != 0) return -1;

    uint32_t opcode = 0;
    char response[4096];
    read_ipc_frame_timeout(fd, &opcode, response, sizeof(response), 1000);
    return 0;
}

static int send_fallback_activity(int fd, const SteamActivity *game, time_t started_at) {
    if (fd < 0 || !game || !game->appid[0]) return -1;

    char name_json[512];
    json_escape_string(game->name[0] ? game->name : "Steam game", name_json, sizeof(name_json));

    char image_url[512];
    char steam_root[PATH_MAX] = "";
    steam_root_for_prefix(game->prefix, steam_root, sizeof(steam_root));
    steam_fallback_art_url(steam_root, game->appid, image_url, sizeof(image_url));

    char json[3072];
    snprintf(json, sizeof(json),
             "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%ld,\"activity\":{"
             "\"name\":\"%s\","
             "\"type\":0,"
             "\"status_display_type\":2,"
             "\"details\":\"%s\","
             "\"state\":\"Steam game through Wine\","
             "\"timestamps\":{\"start\":%ld},"
             "\"assets\":{\"large_image\":\"%s\",\"large_text\":\"%s\"}"
             "}},\"nonce\":\"winecord-fallback-%s-%ld\"}",
             (long)getpid(),
             name_json,
             name_json,
             (long)started_at,
             image_url,
             name_json,
             game->appid,
             (long)time(NULL));

    if (write_ipc_frame(fd, 1, json) != 0) return -1;

    uint32_t opcode = 0;
    char response[4096];
    if (read_ipc_frame_timeout(fd, &opcode, response, sizeof(response), 2500) != 0 || opcode == 2) {
        return -1;
    }
    return 0;
}

static void *fallback_monitor_thread(void *arg) {
    FallbackContext *ctx = (FallbackContext *)arg;
    Config cfg = ctx->cfg;
    free(ctx);

    int discord_fd = -1;
    char active_appid[32] = "";
    char active_name[256] = "";
    char candidate_appid[32] = "";
    time_t started_at = 0;
    time_t candidate_since = 0;
    time_t last_sent = 0;
    int missing_polls = 0;

    for (;;) {
        SteamActivity game;
        bool wine_running = is_wine_process_running();
        bool has_game = false;
        if (wine_running && !real_rpc_active()) {
            has_game = find_active_steam_game(&cfg, &game);
        }

        /* If we had a game active previously, but now no Wine process is running,
         * we immediately reset the log state for all prefixes so next time they start fresh. */
        if (!wine_running && active_appid[0]) {
            pthread_mutex_lock(&g_log_state_lock);
            for (int i = 0; i < g_log_state_count; i++) {
                g_log_states[i].offset = 0;
                g_log_states[i].file_size = 0;
                g_log_states[i].game_count = 0;
                memset(g_log_states[i].games, 0, sizeof(g_log_states[i].games));
            }
            pthread_mutex_unlock(&g_log_state_lock);
        }

        /* Liveness guard: the Steam log can miss the "game stopped" line (crash,
         * kill, unknown launcher). Cross-check the real process table and, after
         * a few consecutive polls without the game, drop the presence. */
        if (has_game) {
            if (wine_game_process_alive(game.installdir)) {
                missing_polls = 0;
            } else if (++missing_polls >= WINECORD_FALLBACK_MISSING_POLLS) {
                fprintf(stdout, "Steam fallback: %s no longer running — clearing presence\n",
                        game.name);
                fflush(stdout);
                steam_activity_forget(game.prefix, game.appid);
                has_game = false;
                missing_polls = 0;
            }
        } else {
            missing_polls = 0;
        }

        if (!has_game) {
            if (discord_fd >= 0) {
                send_fallback_clear(discord_fd);
                close(discord_fd);
                discord_fd = -1;
                if (active_appid[0]) {
                    fprintf(stdout, "Steam fallback cleared for %s\n", active_name[0] ? active_name : active_appid);
                    fflush(stdout);
                }
            }
            active_appid[0] = '\0';
            active_name[0] = '\0';
            candidate_appid[0] = '\0';
            started_at = 0;
            candidate_since = 0;
            last_sent = 0;
            sleep(WINECORD_FALLBACK_POLL_SECONDS);
            continue;
        }

        time_t now = time(NULL);
        if (strcmp(candidate_appid, game.appid) != 0) {
            snprintf(candidate_appid, sizeof(candidate_appid), "%s", game.appid);
            candidate_since = now;
        }

        if (active_appid[0] && strcmp(active_appid, game.appid) != 0) {
            if (discord_fd >= 0) {
                send_fallback_clear(discord_fd);
                close(discord_fd);
                discord_fd = -1;
            }
            active_appid[0] = '\0';
            active_name[0] = '\0';
            started_at = 0;
            last_sent = 0;
        }

        if (!active_appid[0] && now - candidate_since < WINECORD_FALLBACK_GRACE_SECONDS) {
            sleep(WINECORD_FALLBACK_POLL_SECONDS);
            continue;
        }

        bool changed = strcmp(active_appid, game.appid) != 0;
        if (changed) {
            snprintf(active_appid, sizeof(active_appid), "%s", game.appid);
            snprintf(active_name, sizeof(active_name), "%s", game.name);
            started_at = now;
            last_sent = 0;
        }

        if (discord_fd < 0) {
            char game_client_id[32] = "";
            if (discord_app_id_for_steam(&cfg, game.appid, game_client_id, sizeof(game_client_id))) {
                fprintf(stdout, "Steam fallback: using Discord's own app id %s for %s\n",
                        game_client_id, game.name);
                fflush(stdout);
            }
            discord_fd = open_fallback_discord(game_client_id);
        }
        if (discord_fd >= 0 &&
            (changed || last_sent == 0 || now - last_sent >= WINECORD_FALLBACK_REFRESH_SECONDS)) {
            if (send_fallback_activity(discord_fd, &game, started_at) == 0) {
                last_sent = now;
                if (changed) {
                    fprintf(stdout, "Steam fallback activity: %s (AppID %s)\n", game.name, game.appid);
                    fflush(stdout);
                }
            } else {
                close(discord_fd);
                discord_fd = -1;
            }
        }

        sleep(WINECORD_FALLBACK_POLL_SECONDS);
    }
}

static int doctor(const Config *cfg) {
    char token[80];
    token_redacted(cfg, token, sizeof(token));
    printf("WineCord %s\n", WINECORD_VERSION);
    printf("Created by Zard Studios. Copyright (c) 2026 Zard Studios.\n");
    printf("\nConfig:\n");
    printf("  path:  %s\n", cfg->config_path);
    printf("  agent: %s:%d\n", cfg->host, cfg->port);
    printf("  token: %s\n", token);
    char state_path[PATH_MAX];
    state_path_for_config(cfg, state_path, sizeof(state_path));
    printf("  state: %s\n", state_path);
    printf("\n");
    print_discord_sockets();

    char prefixes[MAX_TRACKED_BOTTLES][PATH_MAX];
    int prefix_count = discover_wine_prefixes_ex(cfg, prefixes, MAX_TRACKED_BOTTLES, true);
    printf("\nWine:\n");
    printf("  CrossOver: %s\n", is_directory("/Applications/CrossOver.app") ? "/Applications/CrossOver.app" : "not found");
    printf("  Whisky:    %s\n", is_directory("/Applications/Whisky.app") ? "/Applications/Whisky.app" : "not found");
    printf("  saved wine runner: %s\n", cfg->wine_path[0] ? cfg->wine_path : "not set");
    if (prefix_count == 0) {
        printf("  prefixes: not found; pass --prefix PATH\n");
    } else {
        printf("  prefixes:\n");
    }
    for (int i = 0; i < prefix_count; i++) {
        const char *bottle = prefixes[i];
        char runner[PATH_MAX] = "";
        char whisky_path[PATH_MAX] = "";
        char whisky_name[256] = "";
        char helper[PATH_MAX];
        snprintf(helper, sizeof(helper), "%s/drive_c/windows/winecord-bridge.exe", bottle);
        if (find_whisky_runner(bottle, whisky_path, sizeof(whisky_path), whisky_name, sizeof(whisky_name))) {
            snprintf(runner, sizeof(runner), "%s run %s", whisky_path, whisky_name);
        } else {
            find_wine_runner(cfg, bottle, NULL, runner, sizeof(runner));
        }
        bool on_ext = is_removable_volume(bottle);
        printf("    %s%s\n", bottle, on_ext ? " [external volume]" : "");
        if (on_ext) {
            printf("      note: prefix is on an external volume. macOS may show a\n");
            printf("            Privacy > Files and Folders prompt the first time WineCord\n");
            printf("            accesses it. To silence it permanently, grant Full Disk\n");
            printf("            Access to the winecord binary in System Settings > Privacy.\n");
        }
        printf("      runner: %s\n", runner[0] ? runner : "not found; pass --wine PATH");
        printf("      helper: %s\n", path_exists(helper) ? helper : "not installed");
    }

    print_steam_activity_for_prefixes(prefixes, prefix_count);

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "launchctl print gui/%d/%s 2>/dev/null", getuid(), WINECORD_LABEL);
    FILE *p = popen(cmd, "r");
    char state[64] = "not loaded";
    char program[PATH_MAX] = "not loaded";
    if (p) {
        char line[1024];
        while (fgets(line, sizeof(line), p)) {
            char *t = trim(line);
            const char state_prefix[] = "state = ";
            const char program_prefix[] = "program = ";
            if (strncmp(t, state_prefix, strlen(state_prefix)) == 0) {
                snprintf(state, sizeof(state), "%s", t + strlen(state_prefix));
            } else if (strncmp(t, program_prefix, strlen(program_prefix)) == 0) {
                snprintf(program, sizeof(program), "%s", t + strlen(program_prefix));
            }
        }
        pclose(p);
    }

    char expected[PATH_MAX];
    launch_executable(expected, sizeof(expected));
    printf("\nLaunchAgent:\n");
    printf("  state:    %s\n", state);
    printf("  program:  %s\n", program);
    printf("  expected: %s\n", expected);
    if (strcmp(program, "not loaded") != 0 && strcmp(program, expected) != 0) {
        printf("  warning: LaunchAgent is still using an older WineCord path; run `winecord setup` to reload it.\n");
    }
    return 0;
}

static int shell_quote(const char *in, char *out, size_t out_len) {
    size_t pos = 0;
    if (pos + 1 >= out_len) return -1;
    out[pos++] = '\'';
    for (const char *p = in; *p; p++) {
        if (*p == '\'') {
            const char repl[] = "'\\''";
            size_t n = strlen(repl);
            if (pos + n >= out_len) return -1;
            memcpy(out + pos, repl, n);
            pos += n;
        } else {
            if (pos + 1 >= out_len) return -1;
            out[pos++] = *p;
        }
    }
    if (pos + 2 > out_len) return -1;
    out[pos++] = '\'';
    out[pos] = '\0';
    return 0;
}

static int show_logs(const Config *cfg, int argc, char **argv) {
    const char *bottle = NULL;
    bool follow = false;

    for (int i = 0; i < argc; i++) {
        if ((strcmp(argv[i], "--bottle") == 0 || strcmp(argv[i], "--prefix") == 0) && i + 1 < argc) {
            bottle = argv[++i];
        } else if (strcmp(argv[i], "--follow") == 0 || strcmp(argv[i], "-f") == 0) {
            follow = true;
        } else {
            fprintf(stderr, "Unknown logs option: %s\n", argv[i]);
            return 1;
        }
    }

    char discovered[PATH_MAX];
    if (!bottle) {
        resolve_bottle(cfg, discovered, sizeof(discovered));
        bottle = discovered[0] ? discovered : NULL;
    }

    char agent_log[PATH_MAX];
    char bridge_log[PATH_MAX];
    snprintf(agent_log, sizeof(agent_log), "%s/agent.log", cfg->log_dir);
    if (bottle) {
        snprintf(bridge_log, sizeof(bridge_log), "%s/drive_c/users/Public/WineCord/bridge.log", bottle);
    } else {
        bridge_log[0] = '\0';
    }

    printf("Agent log:  %s\n", agent_log);
    if (bridge_log[0]) printf("Bridge log: %s\n", bridge_log);
    printf("\n");
    fflush(stdout);

    char q_agent[PATH_MAX + 8];
    char q_bridge[PATH_MAX + 8];
    if (shell_quote(agent_log, q_agent, sizeof(q_agent)) != 0) return 1;

    char cmd[(PATH_MAX * 3) + 128];
    const char *mode = follow ? "-f" : "";
    if (bridge_log[0] && path_exists(bridge_log) && shell_quote(bridge_log, q_bridge, sizeof(q_bridge)) == 0) {
        snprintf(cmd, sizeof(cmd), "tail -n 80 %s %s %s", mode, q_agent, q_bridge);
    } else {
        snprintf(cmd, sizeof(cmd), "tail -n 80 %s %s", mode, q_agent);
    }
    int rc = system(cmd);
    return rc == 0 ? 0 : 1;
}

static bool load_activity_state(const char *state_path, char *client_id,
                                size_t client_id_len, long *pid) {
    if (client_id && client_id_len > 0) client_id[0] = '\0';
    if (pid) *pid = 0;
    FILE *f = fopen(state_path, "r");
    if (!f) return false;

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        chomp(line);
        char *p = trim(line);
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim(p);
        char *value = trim(eq + 1);
        if (strcmp(key, "client_id") == 0 && client_id && client_id_len > 0) {
            snprintf(client_id, client_id_len, "%s", value);
        } else if (strcmp(key, "pid") == 0 && pid) {
            *pid = strtol(value, NULL, 10);
        }
    }
    fclose(f);
    return client_id && client_id[0];
}

static bool parse_last_client_id_from_log(const Config *cfg, char *client_id, size_t client_id_len) {
    if (!client_id || client_id_len == 0) return false;
    client_id[0] = '\0';

    char log_path[PATH_MAX];
    snprintf(log_path, sizeof(log_path), "%s/agent.log", cfg->log_dir);
    FILE *f = fopen(log_path, "r");
    if (!f) return false;

    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        char *p = strstr(line, "client_id=");
        if (!p) continue;
        p += strlen("client_id=");
        size_t pos = 0;
        while (isdigit((unsigned char)p[pos]) && pos + 1 < client_id_len) {
            client_id[pos] = p[pos];
            pos++;
        }
        client_id[pos] = '\0';
    }
    fclose(f);
    return client_id[0] != '\0';
}

static int clear_activity_for_client(const char *client_id, long pid) {
    if (!client_id || !*client_id) {
        fprintf(stderr, "No Discord client_id available to clear.\n");
        return 1;
    }
    if (pid <= 0) pid = (long)getpid();

    char discord_path[PATH_MAX];
    int fd = connect_discord(discord_path, sizeof(discord_path));
    if (fd < 0) {
        fprintf(stderr, "Could not connect to Discord IPC socket. Is Discord open?\n");
        return 1;
    }

    char json[512];
    snprintf(json, sizeof(json), "{\"v\":1,\"client_id\":\"%s\"}", client_id);
    if (write_ipc_frame(fd, 0, json) != 0) {
        fprintf(stderr, "Could not send Discord handshake.\n");
        close(fd);
        return 1;
    }

    uint32_t opcode = 0;
    char response[4096];
    if (read_ipc_frame_timeout(fd, &opcode, response, sizeof(response), 2500) != 0 || opcode == 2) {
        fprintf(stderr, "Discord rejected or did not answer the handshake for client_id=%s.\n", client_id);
        close(fd);
        return 1;
    }

    snprintf(json, sizeof(json),
             "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%ld,\"activity\":null},"
             "\"nonce\":\"winecord-clear-%ld\"}",
             pid, (long)time(NULL));
    if (write_ipc_frame(fd, 1, json) != 0) {
        fprintf(stderr, "Could not send clear activity request.\n");
        close(fd);
        return 1;
    }

    read_ipc_frame_timeout(fd, &opcode, response, sizeof(response), 1000);
    close(fd);
    printf("Cleared Discord activity for client_id=%s pid=%ld\n", client_id, pid);
    return 0;
}

static int clear_activity_command(const Config *cfg, int argc, char **argv) {
    char client_id[80] = "";
    long pid = 0;

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--client-id") == 0 && i + 1 < argc) {
            snprintf(client_id, sizeof(client_id), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
            pid = strtol(argv[++i], NULL, 10);
        } else {
            fprintf(stderr, "Unknown clear option: %s\n", argv[i]);
            return 1;
        }
    }

    if (!client_id[0]) {
        char state_path[PATH_MAX];
        state_path_for_config(cfg, state_path, sizeof(state_path));
        load_activity_state(state_path, client_id, sizeof(client_id), &pid);
    }
    if (!client_id[0]) parse_last_client_id_from_log(cfg, client_id, sizeof(client_id));

    return clear_activity_for_client(client_id, pid);
}

static int install_agent(const Config *cfg) {
    char exe[PATH_MAX];
    launch_executable(exe, sizeof(exe));

    char agents_dir[PATH_MAX];
    snprintf(agents_dir, sizeof(agents_dir), "%s/Library/LaunchAgents", home_dir());
    if (mkdir_p(agents_dir, 0700) != 0) {
        fprintf(stderr, "Could not create %s: %s\n", agents_dir, strerror(errno));
        return 1;
    }
    mkdir_p(cfg->log_dir, 0700);

    char plist[PATH_MAX];
    snprintf(plist, sizeof(plist), "%s/%s.plist", agents_dir, WINECORD_LABEL);

    FILE *f = fopen(plist, "w");
    if (!f) {
        fprintf(stderr, "Could not write %s: %s\n", plist, strerror(errno));
        return 1;
    }
    fprintf(f,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
            "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n"
            "<dict>\n"
            "  <key>Label</key><string>%s</string>\n"
            "  <key>ProgramArguments</key>\n"
            "  <array>\n"
            "    <string>%s</string>\n"
            "    <string>agent</string>\n"
            "  </array>\n"
            "  <key>RunAtLoad</key><true/>\n"
            "  <key>KeepAlive</key><false/>\n"
            "  <key>StandardOutPath</key><string>%s/agent.log</string>\n"
            "  <key>StandardErrorPath</key><string>%s/agent.err.log</string>\n"
            "</dict>\n"
            "</plist>\n",
            WINECORD_LABEL, exe, cfg->log_dir, cfg->log_dir);
    fclose(f);

    char qplist[PATH_MAX + 8];
    char cmd[(PATH_MAX * 2) + 128];
    shell_quote(plist, qplist, sizeof(qplist));
    snprintf(cmd, sizeof(cmd), "launchctl bootout gui/%d/%s 2>/dev/null || true", getuid(), WINECORD_LABEL);
    system(cmd);
    snprintf(cmd, sizeof(cmd), "launchctl bootstrap gui/%d %s", getuid(), qplist);
    if (system(cmd) != 0) {
        fprintf(stderr, "Could not load LaunchAgent with launchctl.\n");
        return 1;
    }
    snprintf(cmd, sizeof(cmd), "launchctl kickstart -k gui/%d/%s 2>/dev/null || true", getuid(), WINECORD_LABEL);
    system(cmd);

    print_success("Installed LaunchAgent\n");
    print_note("  %s\n", plist);
    return 0;
}

static int uninstall_agent(void) {
    char plist[PATH_MAX];
    snprintf(plist, sizeof(plist), "%s/Library/LaunchAgents/%s.plist", home_dir(), WINECORD_LABEL);

    char cmd[512];
    snprintf(cmd, sizeof(cmd), "launchctl bootout gui/%d/%s 2>/dev/null || true", getuid(), WINECORD_LABEL);
    system(cmd);

    if (unlink(plist) != 0 && errno != ENOENT) {
        fprintf(stderr, "Could not remove %s: %s\n", plist, strerror(errno));
        return 1;
    }
    print_success("Removed LaunchAgent\n");
    print_note("  %s\n", plist);
    return 0;
}

static int start_agent(const Config *cfg) {
    char plist[PATH_MAX];
    snprintf(plist, sizeof(plist), "%s/Library/LaunchAgents/%s.plist", home_dir(), WINECORD_LABEL);
    if (!path_exists(plist)) return install_agent(cfg);

    char cmd[(PATH_MAX * 2) + 128];
    char qplist[PATH_MAX + 8];
    if (shell_quote(plist, qplist, sizeof(qplist)) != 0) return 1;

    for (int attempt = 0; attempt < 8; attempt++) {
        snprintf(cmd, sizeof(cmd), "launchctl print gui/%d/%s >/dev/null 2>&1",
                 getuid(), WINECORD_LABEL);
        if (system(cmd) != 0) {
            snprintf(cmd, sizeof(cmd), "launchctl bootstrap gui/%d %s >/dev/null 2>&1",
                     getuid(), qplist);
            system(cmd);
        }

        snprintf(cmd, sizeof(cmd), "launchctl kickstart -k gui/%d/%s >/dev/null 2>&1",
                 getuid(), WINECORD_LABEL);
        if (system(cmd) == 0) return 0;
        usleep(250000);
    }

    fprintf(stderr, "Could not start LaunchAgent. Run `winecord setup` to repair it.\n");
    return 1;
}

static int stop_agent(void) {
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "launchctl bootout gui/%d/%s 2>/dev/null || true", getuid(), WINECORD_LABEL);
    system(cmd);
    return 0;
}

static int copy_file(const char *src, const char *dst, mode_t mode) {
    int in = open(src, O_RDONLY);
    if (in < 0) {
        fprintf(stderr, "Could not open %s: %s\n", src, strerror(errno));
        return -1;
    }

    char parent[PATH_MAX];
    if (parent_dir(dst, parent, sizeof(parent)) != 0 || mkdir_p(parent, 0755) != 0) {
        fprintf(stderr, "Could not create %s: %s\n", parent, strerror(errno));
        close(in);
        return -1;
    }

    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) {
        fprintf(stderr, "Could not write %s: %s\n", dst, strerror(errno));
        close(in);
        return -1;
    }

    char buf[65536];
    for (;;) {
        ssize_t n = read(in, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            fprintf(stderr, "Read failed from %s: %s\n", src, strerror(errno));
            close(in);
            close(out);
            return -1;
        }
        if (n == 0) break;
        if (write_all(out, buf, (size_t)n) < 0) {
            fprintf(stderr, "Write failed to %s: %s\n", dst, strerror(errno));
            close(in);
            close(out);
            return -1;
        }
    }

    close(in);
    close(out);
    chmod(dst, mode);
    return 0;
}

static bool find_helper(char *out, size_t out_len) {
    const char *env = getenv("WINECORD_BRIDGE_EXE");
    if (env && *env && path_exists(env)) {
        snprintf(out, out_len, "%s", env);
        return true;
    }

    const char *candidates[] = {
        "build/winecord-bridge.exe",
        "dist/winecord-bridge.exe",
        NULL
    };
    for (int i = 0; candidates[i]; i++) {
        if (path_exists(candidates[i])) {
            char resolved[PATH_MAX];
            if (realpath(candidates[i], resolved)) snprintf(out, out_len, "%s", resolved);
            else snprintf(out, out_len, "%s", candidates[i]);
            return true;
        }
    }

    char exe[PATH_MAX];
    if (current_executable(exe, sizeof(exe)) == 0) {
        char dir[PATH_MAX];
        parent_dir(exe, dir, sizeof(dir));
        const char *relative[] = {
            "%s/winecord-bridge.exe",
            "%s/../libexec/winecord/winecord-bridge.exe",
            "%s/../share/winecord/winecord-bridge.exe",
            NULL
        };
        for (int i = 0; relative[i]; i++) {
            char candidate[PATH_MAX];
            if (snprintf(candidate, sizeof(candidate), relative[i], dir) >= (int)sizeof(candidate)) continue;
            char resolved[PATH_MAX];
            const char *check = realpath(candidate, resolved) ? resolved : candidate;
            if (path_exists(check)) {
                snprintf(out, out_len, "%s", check);
                return true;
            }
        }

        const char marker[] = "/Cellar/winecord/";
        char *cellar = strstr(exe, marker);
        if (cellar) {
            char prefix[PATH_MAX];
            size_t prefix_len = (size_t)(cellar - exe);
            if (prefix_len > 0 && prefix_len < sizeof(prefix)) {
                memcpy(prefix, exe, prefix_len);
                prefix[prefix_len] = '\0';
                char candidate[PATH_MAX];
                snprintf(candidate, sizeof(candidate), "%s/opt/winecord/libexec/winecord/winecord-bridge.exe", prefix);
                if (path_exists(candidate)) {
                    snprintf(out, out_len, "%s", candidate);
                    return true;
                }
            }
        }
    }
    return false;
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static bool is_safe_command_name(const char *name) {
    if (!name || !*name) return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (isalnum(*p) || *p == '_' || *p == '-' || *p == '.' || *p == '+') continue;
        return false;
    }
    return true;
}

static bool command_path(const char *name, char *out, size_t out_len) {
    if (!is_safe_command_name(name)) return false;
    char cmd[128];
    if (snprintf(cmd, sizeof(cmd), "command -v %s 2>/dev/null", name) >= (int)sizeof(cmd)) return false;
    return command_capture(cmd, out, out_len) == 0 && path_exists(out);
}

static char *read_text_file_limited(const char *path, size_t limit) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long size = ftell(f);
    if (size < 0 || (size_t)size > limit) {
        fclose(f);
        return NULL;
    }
    rewind(f);

    char *buf = calloc((size_t)size + 1, 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    buf[got] = '\0';
    return buf;
}

static bool json_string_after_key(const char *json, const char *key, char *out, size_t out_len) {
    if (!json || !key || !out || out_len == 0) return false;
    out[0] = '\0';

    char needle[128];
    if (snprintf(needle, sizeof(needle), "\"%s\"", key) >= (int)sizeof(needle)) return false;
    const char *p = strstr(json, needle);
    if (!p) return false;
    p += strlen(needle);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return false;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '"') return false;
    p++;

    size_t pos = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\') {
            c = *p++;
            if (!c) return false;
            switch (c) {
                case '"':
                case '\\':
                case '/':
                    break;
                case 'n':
                    c = '\n';
                    break;
                case 'r':
                    c = '\r';
                    break;
                case 't':
                    c = '\t';
                    break;
                default:
                    break;
            }
        }
        if (pos + 1 >= out_len) return false;
        out[pos++] = c;
    }
    if (*p != '"') return false;
    out[pos] = '\0';
    return out[0] != '\0';
}

static bool prefix_matches_configured_prefix(const char *prefix, const char *configured) {
    char normalized_prefix[PATH_MAX];
    char normalized_configured[PATH_MAX];
    char resolved[PATH_MAX];

    if (realpath(prefix, resolved)) normalize_path_copy(normalized_prefix, sizeof(normalized_prefix), resolved);
    else normalize_path_copy(normalized_prefix, sizeof(normalized_prefix), prefix);

    if (realpath(configured, resolved)) normalize_path_copy(normalized_configured, sizeof(normalized_configured), resolved);
    else normalize_path_copy(normalized_configured, sizeof(normalized_configured), configured);

    if (strcmp(normalized_prefix, normalized_configured) == 0) return true;

    size_t len = strlen(normalized_configured);
    return len > 0 &&
           strncmp(normalized_prefix, normalized_configured, len) == 0 &&
           normalized_prefix[len] == '/';
}

static bool config_tracks_prefix(const Config *cfg, const char *prefix) {
    if (!cfg || !prefix || !*prefix) return false;
    for (int i = 0; i < cfg->bottle_count; i++) {
        if (prefix_matches_configured_prefix(prefix, cfg->bottle_paths[i])) return true;
    }
    return false;
}

static bool heroic_runner_from_json(const char *path, const char *prefix, char *out, size_t out_len) {
    char *json = read_text_file_limited(path, 1024 * 1024);
    if (!json) return false;

    char configured_prefix[PATH_MAX];
    char runner[PATH_MAX];
    bool found = false;
    if (json_string_after_key(json, "winePrefix", configured_prefix, sizeof(configured_prefix)) &&
        prefix_matches_configured_prefix(prefix, configured_prefix) &&
        json_string_after_key(json, "bin", runner, sizeof(runner)) &&
        path_exists(runner)) {
        normalize_path_copy(out, out_len, runner);
        found = true;
    }
    free(json);
    return found;
}

static bool find_heroic_runner(const char *prefix, char *out, size_t out_len) {
    if (!prefix || !*prefix) return false;

    char path[PATH_MAX];
    const char *bases[] = {
        "%s/Library/Application Support/heroic/GamesConfig/*.json",
        "%s/Library/Application Support/Heroic/GamesConfig/*.json",
        NULL
    };

    for (int i = 0; bases[i]; i++) {
        if (snprintf(path, sizeof(path), bases[i], home_dir()) >= (int)sizeof(path)) continue;
        glob_t g;
        memset(&g, 0, sizeof(g));
        if (glob(path, 0, NULL, &g) == 0) {
            for (size_t j = 0; j < g.gl_pathc; j++) {
                if (heroic_runner_from_json(g.gl_pathv[j], prefix, out, out_len)) {
                    globfree(&g);
                    return true;
                }
            }
        }
        globfree(&g);
    }

    const char *configs[] = {
        "%s/Library/Application Support/heroic/config.json",
        "%s/Library/Application Support/heroic/store/config.json",
        "%s/Library/Application Support/Heroic/config.json",
        "%s/Library/Application Support/Heroic/store/config.json",
        NULL
    };
    for (int i = 0; configs[i]; i++) {
        if (snprintf(path, sizeof(path), configs[i], home_dir()) >= (int)sizeof(path)) continue;
        if (heroic_runner_from_json(path, prefix, out, out_len)) return true;
    }

    if (path_has_component(prefix, "/Games/Heroic/Prefixes/")) {
        const char *fallbacks[] = {
            "%s/Library/Application Support/heroic/tools/game-porting-toolkit/Game-Porting-Toolkit-latest/Contents/Resources/wine/bin/wine64",
            "%s/Library/Application Support/Heroic/tools/game-porting-toolkit/Game-Porting-Toolkit-latest/Contents/Resources/wine/bin/wine64",
            "%s/Library/Application Support/heroic/tools/game-porting-toolkit/Game-Porting-Toolkit-latest/Contents/MacOS/wine",
            "%s/Library/Application Support/Heroic/tools/game-porting-toolkit/Game-Porting-Toolkit-latest/Contents/MacOS/wine",
            NULL
        };
        for (int i = 0; fallbacks[i]; i++) {
            if (snprintf(path, sizeof(path), fallbacks[i], home_dir()) >= (int)sizeof(path)) continue;
            if (path_exists(path)) {
                normalize_path_copy(out, out_len, path);
                return true;
            }
        }
    }

    return false;
}

static bool is_crossover_prefix(const char *prefix) {
    return path_has_component(prefix, "/CrossOver/Bottles/");
}

static bool is_crossover_cli_runner(const char *wine) {
    return path_has_component(wine, "/CrossOver/bin/wine");
}

static bool is_crossover_runner(const char *wine) {
    return is_crossover_cli_runner(wine) ||
           path_has_component(wine, "/CrossOver-Hosted Application/wine");
}

static bool find_whisky_runner(const char *prefix, char *whisky_path, size_t whisky_len,
                               char *bottle_name, size_t name_len) {
    if (!prefix || !*prefix) return false;
    if (!command_path("whisky", whisky_path, whisky_len)) {
        const char *fallback = "/usr/local/bin/whisky";
        if (!path_exists(fallback)) return false;
        normalize_path_copy(whisky_path, whisky_len, fallback);
    }

    char target[PATH_MAX];
    char resolved[PATH_MAX];
    if (realpath(prefix, resolved)) normalize_path_copy(target, sizeof(target), resolved);
    else normalize_path_copy(target, sizeof(target), prefix);

    const char *list_cmd = strcmp(whisky_path, "/usr/local/bin/whisky") == 0
        ? "/usr/local/bin/whisky list 2>/dev/null"
        : "whisky list 2>/dev/null";
    FILE *p = popen(list_cmd, "r");
    if (!p) return false;

    bool found = false;
    char line[4096];
    while (fgets(line, sizeof(line), p)) {
        if (line[0] != '|') continue;

        char *fields[4] = {0};
        char *saveptr = NULL;
        int field_count = 0;
        for (char *part = strtok_r(line, "|", &saveptr);
             part && field_count < 4;
             part = strtok_r(NULL, "|", &saveptr)) {
            fields[field_count++] = trim(part);
        }

        if (field_count < 3 || strcmp(fields[0], "Name") == 0 || strcmp(fields[2], "Path") == 0) continue;

        char candidate[PATH_MAX];
        char candidate_resolved[PATH_MAX];
        normalize_path_copy(candidate, sizeof(candidate), fields[2]);
        if (realpath(candidate, candidate_resolved)) {
            normalize_path_copy(candidate, sizeof(candidate), candidate_resolved);
        }

        if (strcmp(candidate, target) == 0) {
            snprintf(bottle_name, name_len, "%s", fields[0]);
            found = bottle_name[0] != '\0';
            break;
        }
    }
    pclose(p);
    return found;
}

static bool find_wine_runner(const Config *cfg, const char *prefix,
                             const char *override_wine, char *out, size_t out_len) {
    out[0] = '\0';

    const char *env_wine = getenv("WINECORD_WINE");

    /* NotProton's per-game Steam prefixes must use NotProton's own CrossOver. */
    if (is_steam_compat_prefix(prefix) && (!override_wine || !*override_wine) &&
        (!env_wine || !*env_wine) && notproton_loader_for_prefix(prefix, out, out_len)) {
        return true;
    }

    if (is_macrunner_bottle(prefix) && (!override_wine || !*override_wine) &&
        (!env_wine || !*env_wine) && macrunner_wine_path(out, out_len)) {
        return true;
    }

    const char *candidates[] = {
        override_wine,
        env_wine,
        "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wine",
        (cfg && config_tracks_prefix(cfg, prefix)) ? cfg->wine_path : NULL,
        "/opt/homebrew/bin/wine64",
        "/opt/homebrew/bin/wine",
        "/usr/local/bin/wine64",
        "/usr/local/bin/wine",
        "/Applications/Wine Stable.app/Contents/Resources/wine/bin/wine64",
        "/Applications/Wine Stable.app/Contents/Resources/wine/bin/wine",
    };

    size_t candidate_count = sizeof(candidates) / sizeof(candidates[0]);
    for (size_t i = 0; i < candidate_count; i++) {
        if (!candidates[i] || !*candidates[i]) continue;
        if (i == 2 && !is_crossover_prefix(prefix)) continue;
        if (!strchr(candidates[i], '/')) {
            if (command_path(candidates[i], out, out_len)) return true;
            continue;
        }
        if (path_exists(candidates[i])) {
            normalize_path_copy(out, out_len, candidates[i]);
            return true;
        }
    }

    char candidate[PATH_MAX];
    if (find_heroic_runner(prefix, candidate, sizeof(candidate))) {
        normalize_path_copy(out, out_len, candidate);
        return true;
    }

    snprintf(candidate, sizeof(candidate), "%s/Library/Application Support/com.isaacmarovitz.Whisky/Libraries/Wine/bin/wine64", home_dir());
    if (path_exists(candidate)) {
        normalize_path_copy(out, out_len, candidate);
        return true;
    }
    snprintf(candidate, sizeof(candidate), "%s/Library/Application Support/com.franke.Whisky/Libraries/Wine/bin/wine64", home_dir());
    if (path_exists(candidate)) {
        normalize_path_copy(out, out_len, candidate);
        return true;
    }

    /* Detect any prefix that lives inside a .app bundle (handles Wineskin,
     * Sikarugir, Porting Kit, and similar wrapper tools).  The prefix is
     * typically at MyGame.app/Contents/ or a subdirectory thereof, so we
     * look for the nearest ".app" component and search for the Wine binary
     * relative to it. */
    const char *marker = strstr(prefix, ".app/Contents/SharedSupport/prefix");
    if (!marker) marker = strstr(prefix, ".app/Contents/Resources");
    if (!marker) marker = strstr(prefix, ".app/Contents");  /* generic Wineskin/Sikarugir */
    if (marker) {
        char app[PATH_MAX];
        size_t app_len = (size_t)(marker - prefix) + strlen(".app");
        if (app_len < sizeof(app)) {
            memcpy(app, prefix, app_len);
            app[app_len] = '\0';

            const char *formats[] = {
                /* Wineskin / Sikarugir embedded engine */
                "%s/Contents/Frameworks/wswine.bundle/bin/wine64",
                "%s/Contents/Frameworks/wswine.bundle/bin/wine",
                /* Other common embedded layouts */
                "%s/Contents/Resources/wine/bin/wine64",
                "%s/Contents/Resources/wine/bin/wine",
                "%s/Contents/SharedSupport/wine/bin/wine64",
                "%s/Contents/SharedSupport/wine/bin/wine",
                "%s/Contents/MacOS/wine64",
                "%s/Contents/MacOS/wine",
                "%s/Contents/wine/bin/wine64",
                "%s/Contents/wine/bin/wine",
                NULL
            };
            for (int i = 0; formats[i]; i++) {
                snprintf(candidate, sizeof(candidate), formats[i], app);
                if (path_exists(candidate)) {
                    normalize_path_copy(out, out_len, candidate);
                    return true;
                }
            }
        }
    }

    /* Sikarugir stores Wine engines centrally rather than embedding them
     * inside each wrapper.  Check the known engine store locations. */
    snprintf(candidate, sizeof(candidate),
             "%s/Library/Application Support/Sikarugir/engines", home_dir());
    if (is_directory(candidate)) {
        char eng_pattern[PATH_MAX];
        glob_t eg;
        memset(&eg, 0, sizeof(eg));
        snprintf(eng_pattern, sizeof(eng_pattern), "%s/*/bin/wine64", candidate);
        if (glob(eng_pattern, 0, NULL, &eg) == 0 && eg.gl_pathc > 0) {
            normalize_path_copy(out, out_len, eg.gl_pathv[0]);
            globfree(&eg);
            return true;
        }
        globfree(&eg);
        snprintf(eng_pattern, sizeof(eng_pattern), "%s/*/bin/wine", candidate);
        memset(&eg, 0, sizeof(eg));
        if (glob(eng_pattern, 0, NULL, &eg) == 0 && eg.gl_pathc > 0) {
            normalize_path_copy(out, out_len, eg.gl_pathv[0]);
            globfree(&eg);
            return true;
        }
        globfree(&eg);
    }

    if (command_path("wine64", out, out_len)) return true;
    if (command_path("wine", out, out_len)) return true;
    return false;
}

static int run_whisky_helper(const char *prefix, const char *whisky_path, const char *bottle_name,
                             const char *helper_path, const char *helper_arg, bool quiet) {
    if (!path_exists(whisky_path) || !bottle_name || !*bottle_name) return 1;

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "fork failed: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        execl(whisky_path, "whisky", "run", bottle_name, helper_path, helper_arg, (char *)NULL);
        _exit(127);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (!quiet) {
            fprintf(stderr, "Whisky command failed through prefix %s (status %d).\n", prefix, status);
            fprintf(stderr, "Manual command:\n  \"%s\" run \"%s\" \"%s\" %s\n",
                    whisky_path, bottle_name, helper_path, helper_arg);
        }
        return 1;
    }
    return 0;
}

static bool prefix_path_to_windows_c(const char *prefix, const char *path, char *out, size_t out_len) {
    if (!prefix || !path || !out || out_len == 0) return false;
    out[0] = '\0';

    char root[PATH_MAX];
    if (snprintf(root, sizeof(root), "%s/drive_c/", prefix) >= (int)sizeof(root)) return false;
    size_t root_len = strlen(root);
    if (strncmp(path, root, root_len) != 0) return false;

    const char *relative = path + root_len;
    if (snprintf(out, out_len, "C:\\%s", relative) >= (int)out_len) return false;
    for (char *p = out; *p; p++) {
        if (*p == '/') *p = '\\';
    }
    return true;
}

static int run_crossover_helper(const char *bottle, const char *wine,
                                const char *helper_path, const char *helper_arg, bool quiet) {
    if (!path_exists(wine)) {
        if (!quiet) printf("CrossOver wine wrapper not found: %s\n", wine);
        return quiet ? 0 : 1;
    }

    const char *bottle_name = base_name(bottle);
    char bottle_parent[PATH_MAX];
    parent_dir(bottle, bottle_parent, sizeof(bottle_parent));

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "fork failed: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        setenv("CX_BOTTLE_PATH", bottle_parent, 1);
        if (is_crossover_cli_runner(wine)) {
            char windows_path[PATH_MAX];
            const char *cx_app = prefix_path_to_windows_c(bottle, helper_path, windows_path, sizeof(windows_path))
                ? windows_path
                : helper_path;
            execl(wine, "wine", "--bottle", bottle_name, "--no-gui", "--cx-app", cx_app, helper_arg, (char *)NULL);
        } else {
            execl(wine, "wine", "--bottle", bottle_name, "--no-gui", helper_path, helper_arg, (char *)NULL);
        }
        _exit(127);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (!quiet) {
            fprintf(stderr, "CrossOver command failed through bottle %s (status %d).\n", bottle_name, status);
            if (is_crossover_cli_runner(wine)) {
                char windows_path[PATH_MAX];
                const char *cx_app = prefix_path_to_windows_c(bottle, helper_path, windows_path, sizeof(windows_path))
                    ? windows_path
                    : helper_path;
                fprintf(stderr, "Manual command:\n  CX_BOTTLE_PATH=\"%s\" \"%s\" --bottle \"%s\" --no-gui --cx-app \"%s\" %s\n",
                        bottle_parent, wine, bottle_name, cx_app, helper_arg);
            } else {
                fprintf(stderr, "Manual command:\n  CX_BOTTLE_PATH=\"%s\" \"%s\" --bottle \"%s\" --no-gui \"%s\" %s\n",
                        bottle_parent, wine, bottle_name, helper_path, helper_arg);
            }
        }
        return 1;
    }
    return 0;
}

static int run_generic_wine_helper(const char *prefix, const char *wine,
                                   const char *helper_path, const char *helper_arg, bool quiet) {
    if (!path_exists(wine)) {
        if (!quiet) fprintf(stderr, "Wine runner not found: %s\n", wine);
        return quiet ? 0 : 1;
    }

    char wine_dir[PATH_MAX];
    parent_dir(wine, wine_dir, sizeof(wine_dir));

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "fork failed: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        const char *old_path = getenv("PATH");
        char new_path[PATH_MAX * 2];
        snprintf(new_path, sizeof(new_path), "%s:%s", wine_dir, old_path ? old_path : "/usr/bin:/bin:/usr/sbin:/sbin");
        setenv("PATH", new_path, 1);

        char wine_root[PATH_MAX];
        char wine_lib[PATH_MAX];
        parent_dir(wine_dir, wine_root, sizeof(wine_root));
        snprintf(wine_lib, sizeof(wine_lib), "%s/lib", wine_root);
        if (is_directory(wine_lib)) {
            const char *old_dyld = getenv("DYLD_FALLBACK_LIBRARY_PATH");
            char new_dyld[PATH_MAX * 2];
            snprintf(new_dyld, sizeof(new_dyld), "%s:%s", wine_lib,
                     old_dyld ? old_dyld : "/usr/lib");
            setenv("DYLD_FALLBACK_LIBRARY_PATH", new_dyld, 1);
        }

        setenv("WINE", base_name(wine), 1);
        setenv("WINEPREFIX", prefix, 1);
        chdir(wine_dir);
        execl(wine, base_name(wine), helper_path, helper_arg, (char *)NULL);
        _exit(127);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (!quiet) {
            fprintf(stderr, "Wine command failed through prefix %s (status %d).\n", prefix, status);
            fprintf(stderr, "Manual command:\n  WINEPREFIX=\"%s\" \"%s\" \"%s\" %s\n",
                    prefix, wine, helper_path, helper_arg);
        }
        return 1;
    }
    return 0;
}

/* Runs a helper inside a NotProton Steam prefix the way NotProton's own launcher does:
 * plain WINEPREFIX mode with its private CrossOver loader (not CrossOver's --bottle CLI). */
static int run_notproton_helper(const char *prefix, const char *wine,
                                const char *helper_path, const char *helper_arg, bool quiet) {
    char loader[PATH_MAX];
    char root[PATH_MAX];
    if (!notproton_runner_root_for_prefix(prefix, root, sizeof(root)) || !path_exists(wine)) {
        if (!quiet) fprintf(stderr, "NotProton runner not found for prefix: %s\n", prefix);
        return quiet ? 0 : 1;
    }
    /* Pick the loader matching the prefix architecture, like NotProton does. */
    bool arm = notproton_prefix_is_arm64(prefix);
    if (!notproton_loader_for_prefix(prefix, loader, sizeof(loader))) {
        if (!quiet) fprintf(stderr, "NotProton Wine loader not found under %s\n", root);
        return quiet ? 0 : 1;
    }

    char wine_unix[PATH_MAX];
    char wineserver[PATH_MAX];
    char dllpath[PATH_MAX * 2];
    char bin[PATH_MAX];
    snprintf(wine_unix, sizeof(wine_unix), "%s/lib/wine/%s", root, arm ? "aarch64-unix" : "x86_64-unix");
    snprintf(bin, sizeof(bin), "%s/bin", root);
    if (arm) {
        snprintf(wineserver, sizeof(wineserver), "%s/bin/wineserver-arm64", root);
    } else {
        snprintf(wineserver, sizeof(wineserver), "%s/bin/wineserver", root);
        if (!path_exists(wineserver)) snprintf(wineserver, sizeof(wineserver), "%s/bin/wineserver-x86", root);
    }
    snprintf(dllpath, sizeof(dllpath), "%s/lib/wine/x86_64-windows:%s", root, wine_unix);

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "fork failed: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        char d3d[PATH_MAX];
        snprintf(d3d, sizeof(d3d), "%s/lib64/apple_gptk/external/libd3dshared.dylib", root);
        if (path_exists(d3d)) setenv("CX_APPLEGPTK_LIBD3DSHARED_PATH", d3d, 1);

        const char *old_path = getenv("PATH");
        char new_path[PATH_MAX * 2];
        snprintf(new_path, sizeof(new_path), "%s:%s", bin,
                 old_path ? old_path : "/usr/bin:/bin:/usr/sbin:/sbin");
        setenv("PATH", new_path, 1);
        setenv("CX_ROOT", root, 1);
        setenv("WINELOADER", loader, 1);
        setenv("WINESERVER", wineserver, 1);
        setenv("WINEDLLPATH", dllpath, 1);
        setenv("WINEPREFIX", prefix, 1);
        setenv("WINEDEBUG", "-all", 1);
        execl(loader, "wine", helper_path, helper_arg, (char *)NULL);
        _exit(127);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (!quiet) {
            fprintf(stderr, "NotProton Wine command failed through prefix %s (status %d).\n", prefix, status);
            fprintf(stderr, "Make sure no NotProton game is mid-launch, then run `winecord setup` again.\n");
        }
        return 1;
    }
    return 0;
}

/* Runs a helper in a MacRunner bottle with the bundled engine's own environment. */
static int run_macrunner_helper(const char *prefix, const char *wine,
                                const char *helper_path, const char *helper_arg, bool quiet) {
    if (!path_exists(wine)) {
        if (!quiet) fprintf(stderr, "MacRunner engine not found: %s\n", wine);
        return quiet ? 0 : 1;
    }

    char data_dir[PATH_MAX];
    snprintf(data_dir, sizeof(data_dir), "%s/Library/Application Support/WineCord/macrunner-data", home_dir());
    mkdir_p(data_dir, 0755);

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "fork failed: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) { /* the engine prints a lot of diagnostics */
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            dup2(devnull, STDIN_FILENO);
        }
        if (macrunner_load_engine_env(wine, data_dir) == 0) _exit(126);
        setenv("PATH", "/usr/bin:/bin:/usr/sbin:/sbin", 1);
        setenv("WINEPREFIX", prefix, 1);
        execl(wine, "wine", helper_path, helper_arg, (char *)NULL);
        _exit(127);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (!quiet) {
            fprintf(stderr, "MacRunner Wine command failed through bottle %s (status %d).\n", prefix, status);
            if (WIFEXITED(status) && WEXITSTATUS(status) == 126) {
                fprintf(stderr, "Could not read the environment from the engine's ENGINE.json.\n");
            }
        }
        return 1;
    }
    return 0;
}

static int run_prefix_helper(const Config *cfg, const char *prefix, const char *wine_override,
                             const char *helper_path, const char *helper_arg, bool quiet,
                             char *used_wine, size_t used_wine_len) {
    const char *env_wine = getenv("WINECORD_WINE");
    if ((!wine_override || !*wine_override) && (!env_wine || !*env_wine)) {
        char whisky_path[PATH_MAX];
        char bottle_name[256];
        if (find_whisky_runner(prefix, whisky_path, sizeof(whisky_path), bottle_name, sizeof(bottle_name))) {
            if (used_wine && used_wine_len > 0) snprintf(used_wine, used_wine_len, "whisky:%s", bottle_name);
            if (run_whisky_helper(prefix, whisky_path, bottle_name, helper_path, helper_arg, quiet) == 0) {
                return 0;
            }
        }
    }

    char wine[PATH_MAX];
    if (!find_wine_runner(cfg, prefix, wine_override, wine, sizeof(wine))) {
        if (!quiet) {
            fprintf(stderr, "No Wine runner found for prefix: %s\n", prefix);
            fprintf(stderr, "Pass --wine /path/to/wine or set WINECORD_WINE.\n");
        }
        return 1;
    }
    if (used_wine && used_wine_len > 0) snprintf(used_wine, used_wine_len, "%s", wine);
    if (is_macrunner_engine_wine(wine)) {
        return run_macrunner_helper(prefix, wine, helper_path, helper_arg, quiet);
    }
    if (is_steam_compat_prefix(prefix) && is_notproton_runner_path(wine)) {
        return run_notproton_helper(prefix, wine, helper_path, helper_arg, quiet);
    }
    if (is_crossover_runner(wine)) return run_crossover_helper(prefix, wine, helper_path, helper_arg, quiet);
    return run_generic_wine_helper(prefix, wine, helper_path, helper_arg, quiet);
}

static int write_bottle_config(const Config *cfg, const char *bottle) {
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/drive_c/users/Public/WineCord", bottle);
    if (mkdir_p(dir, 0755) != 0) {
        fprintf(stderr, "Could not create %s: %s\n", dir, strerror(errno));
        return -1;
    }

    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/config.ini", dir);
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "Could not write %s: %s\n", path, strerror(errno));
        return -1;
    }
    fprintf(f, "host=%s\nport=%d\ntoken=%s\n", cfg->host, cfg->port, cfg->token);
    fclose(f);
    chmod(path, 0644);
    print_success("Wrote prefix config\n");
    print_note("  %s\n", path);
    return 0;
}

static int register_windows_service(const Config *cfg, const char *prefix,
                                    const char *wine, const char *helper_dest,
                                    char *used_wine, size_t used_wine_len) {
    if (run_prefix_helper(cfg, prefix, wine, helper_dest, "--install", false,
                          used_wine, used_wine_len) != 0) {
        return 1;
    }
    print_success("Registered WineCordBridge service\n");
    print_note("  %s\n", prefix);
    return 0;
}

static int install_one_prefix(Config *cfg, const char *prefix, const char *helper,
                              const char *wine, bool no_register, bool required) {
    if (!prefix || !is_wine_prefix(prefix)) {
        if (required) fprintf(stderr, "Wine prefix not found or not initialized: %s\n", prefix ? prefix : "<none>");
        return 1;
    }

    if (!no_register) {
        const char *env_wine = getenv("WINECORD_WINE");
        char runner[PATH_MAX];
        char whisky_path[PATH_MAX];
        char whisky_name[256];
        bool has_runner = find_wine_runner(cfg, prefix, wine, runner, sizeof(runner));
        if (!has_runner && (!wine || !*wine) && (!env_wine || !*env_wine)) {
            has_runner = find_whisky_runner(prefix, whisky_path, sizeof(whisky_path), whisky_name, sizeof(whisky_name));
        }
        if (!has_runner) {
            if (required) {
                fprintf(stderr, "No usable Wine runner found for prefix: %s\n", prefix);
                fprintf(stderr, "Pass --wine /path/to/wine if this prefix uses a custom runner.\n");
                return 1;
            }
            print_warning_stdout("Skipped prefix without a usable Wine runner\n");
            print_note("  %s\n", prefix);
            return 2;
        }
    }

    char helper_dest[PATH_MAX];
    snprintf(helper_dest, sizeof(helper_dest), "%s/drive_c/windows/winecord-bridge.exe", prefix);

    if (write_bottle_config(cfg, prefix) != 0) return 1;
    if (copy_file(helper, helper_dest, 0755) != 0) return 1;
    print_success("Installed helper\n");
    print_note("  %s\n", helper_dest);

    char used_wine[PATH_MAX] = "";
    if (!no_register) {
        if (register_windows_service(cfg, prefix, wine, helper_dest, used_wine, sizeof(used_wine)) != 0) {
            return 1;
        }
    } else {
        find_wine_runner(cfg, prefix, wine, used_wine, sizeof(used_wine));
        print_warning_stdout("Skipped service registration (--no-register).\n");
    }

    remember_bottle(cfg, prefix);
    if (used_wine[0] && path_exists(used_wine) && !is_crossover_runner(used_wine) &&
        !is_notproton_runner_path(used_wine) && !is_macrunner_engine_wine(used_wine)) {
        normalize_path_copy(cfg->wine_path, sizeof(cfg->wine_path), used_wine);
    }
    if (save_config(cfg) != 0) return 1;
    return 0;
}

static int install_bottle(Config *cfg, int argc, char **argv) {
    char explicit_prefix[PATH_MAX] = "";
    const char *wine = NULL;
    const char *helper = NULL;
    bool no_register = false;

    for (int i = 0; i < argc; i++) {
        if ((strcmp(argv[i], "--bottle") == 0 || strcmp(argv[i], "--prefix") == 0) && i + 1 < argc) {
            normalize_path_copy(explicit_prefix, sizeof(explicit_prefix), argv[++i]);
        } else if (strcmp(argv[i], "--wine") == 0 && i + 1 < argc) {
            wine = argv[++i];
        } else if (strcmp(argv[i], "--helper") == 0 && i + 1 < argc) {
            helper = argv[++i];
        } else if (strcmp(argv[i], "--no-register") == 0) {
            no_register = true;
        } else {
            fprintf(stderr, "Unknown setup option: %s\n", argv[i]);
            return 1;
        }
    }

    char helper_found[PATH_MAX];
    if (!helper) {
        if (!find_helper(helper_found, sizeof(helper_found))) {
            fprintf(stderr, "winecord-bridge.exe not found. Build it with `make windows-helper` or pass --helper PATH.\n");
            return 1;
        }
        helper = helper_found;
    }
    if (!path_exists(helper)) {
        fprintf(stderr, "Helper not found: %s\n", helper);
        return 1;
    }

    char prefixes[MAX_TRACKED_BOTTLES][PATH_MAX];
    int prefix_count = 0;
    if (explicit_prefix[0]) {
        add_prefix_candidate(prefixes, &prefix_count, explicit_prefix);
        if (prefix_count == 0) {
            fprintf(stderr, "This does not look like an initialized Wine prefix: %s\n", explicit_prefix);
            return 1;
        }
    } else {
        prefix_count = discover_wine_prefixes_ex(cfg, prefixes, MAX_TRACKED_BOTTLES, true);
    }

    if (prefix_count == 0) {
        fprintf(stderr,
                "No Wine prefix found. Open your Wine app once, or pass --prefix /path/to/prefix.\n");
        return 1;
    }

    int installed = 0;
    int skipped = 0;
    int failed = 0;
    for (int i = 0; i < prefix_count; i++) {
        print_header("Configuring Wine prefix");
        print_note("  %s\n", prefixes[i]);
        int result = install_one_prefix(cfg, prefixes[i], helper, wine, no_register, explicit_prefix[0] != '\0');
        if (result == 0) {
            installed++;
        } else if (result == 2) {
            skipped++;
        } else {
            failed++;
            if (explicit_prefix[0]) return 1;
        }
    }

    if (installed == 0) return 1;
    if (skipped > 0) {
        print_warning_stdout("WineCord configured %d prefix(es) and skipped %d prefix(es) without a usable runner.\n",
                             installed, skipped);
    }
    if (failed > 0) {
        fprintf(stderr, "\nWineCord configured %d prefix(es), but skipped %d prefix(es) with errors.\n", installed, failed);
    }
    return 0;
}

static bool remove_file_if_exists(const char *path) {
    if (unlink(path) == 0) {
        print_success("Removed\n");
        print_note("  %s\n", path);
        return true;
    } else if (errno != ENOENT) {
        fprintf(stderr, "Could not remove %s: %s\n", path, strerror(errno));
        return false;
    }
    return true;
}

static bool remove_dir_if_empty(const char *path) {
    if (rmdir(path) == 0) {
        print_success("Removed\n");
        print_note("  %s\n", path);
        return true;
    }
    if (errno == ENOENT) return true;
    fprintf(stderr, "Could not remove %s: %s\n", path, strerror(errno));
    return false;
}

static int remove_bottle_setup(const Config *cfg, const char *bottle, const char *wine) {
    if (!bottle || !is_wine_prefix(bottle)) return 1;
    int failures = 0;

    char helper_dest[PATH_MAX];
    snprintf(helper_dest, sizeof(helper_dest), "%s/drive_c/windows/winecord-bridge.exe", bottle);

    char helper_runner[PATH_MAX] = "";
    if (path_exists(helper_dest)) {
        snprintf(helper_runner, sizeof(helper_runner), "%s", helper_dest);
    } else if (!find_helper(helper_runner, sizeof(helper_runner))) {
        helper_runner[0] = '\0';
    }

    if (helper_runner[0]) {
        if (run_prefix_helper(cfg, bottle, wine, helper_runner, "--remove", false, NULL, 0) != 0) {
            fprintf(stderr, "Could not remove the WineCordBridge service from prefix: %s\n", bottle);
            failures++;
        }
    } else {
        fprintf(stderr, "Could not find winecord-bridge.exe to remove the Wine service in prefix: %s\n", bottle);
        failures++;
    }

    if (path_exists(helper_dest) && !remove_file_if_exists(helper_dest)) {
        failures++;
    }

    char file[PATH_MAX];
    snprintf(file, sizeof(file), "%s/drive_c/users/Public/WineCord/config.ini", bottle);
    if (!remove_file_if_exists(file)) failures++;
    snprintf(file, sizeof(file), "%s/drive_c/users/Public/WineCord/bridge.log", bottle);
    if (!remove_file_if_exists(file)) failures++;

    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/drive_c/users/Public/WineCord", bottle);
    if (!remove_dir_if_empty(dir)) failures++;

    if (failures == 0) {
        print_success("Cleaned prefix\n");
        print_note("  %s\n", bottle);
    }
    return failures == 0 ? 0 : 1;
}

static int setup_all(Config *cfg, int argc, char **argv) {
    print_header("Setting up WineCord");
    fflush(stdout);
    int agent_status = install_agent(cfg);
    int bottle_status = install_bottle(cfg, argc, argv);
    if (bottle_status != 0) return 1;
    if (agent_status != 0) {
        print_warning_stdout("Could not register the LaunchAgent with launchctl.\n");
        print_warning_stdout("If you are running in an SSH or non-GUI session, this is expected.\n");
        print_warning_stdout("Please run `winecord setup` again from a local terminal to enable background autostart.\n");
    } else {
        print_success("Done. Keep Discord for macOS open, then launch the Windows game from your Wine app.\n");
    }
    return 0;
}

static int uninstall_all(const Config *cfg, int argc, char **argv) {
    char bottle_targets[MAX_TRACKED_BOTTLES][PATH_MAX];
    int bottle_target_count = 0;
    const char *wine = NULL;
    bool keep_config = false;
    bool keep_logs = false;
    bool skip_bottle = false;

    for (int i = 0; i < argc; i++) {
        if ((strcmp(argv[i], "--bottle") == 0 || strcmp(argv[i], "--prefix") == 0) && i + 1 < argc) {
            add_path_target(bottle_targets, &bottle_target_count, argv[++i]);
        } else if (strcmp(argv[i], "--wine") == 0 && i + 1 < argc) {
            wine = argv[++i];
        } else if (strcmp(argv[i], "--keep-config") == 0) {
            keep_config = true;
        } else if (strcmp(argv[i], "--keep-logs") == 0) {
            keep_logs = true;
        } else if (strcmp(argv[i], "--no-bottle") == 0 || strcmp(argv[i], "--no-prefix") == 0) {
            skip_bottle = true;
        } else {
            fprintf(stderr, "Unknown uninstall option: %s\n", argv[i]);
            return 1;
        }
    }

    print_header("Uninstalling WineCord setup");
    fflush(stdout);

    int bottle_failures = 0;
    if (!skip_bottle) {
        if (bottle_target_count == 0) {
            for (int i = 0; i < cfg->bottle_count; i++) {
                add_path_target(bottle_targets, &bottle_target_count, cfg->bottle_paths[i]);
            }

            if (bottle_target_count == 0) {
                char discovered[MAX_TRACKED_BOTTLES][PATH_MAX];
                int discovered_count = discover_wine_prefixes_ex(cfg, discovered, MAX_TRACKED_BOTTLES, true);
                for (int i = 0; i < discovered_count; i++) {
                    add_path_target(bottle_targets, &bottle_target_count, discovered[i]);
                }
            }
        }

        if (bottle_target_count == 0) {
            print_warning_stdout("No Wine prefix recorded or discovered; skipped prefix cleanup.\n");
        }

        for (int i = 0; i < bottle_target_count; i++) {
            const char *target = bottle_targets[i];
            if (!is_wine_prefix(target)) {
                fprintf(stderr,
                        "Could not access the configured Wine prefix:\n"
                        "  %s\n"
                        "If this prefix is on an external volume, connect that volume and run `winecord uninstall` again.\n",
                        target);
                bottle_failures++;
                continue;
            }
            if (remove_bottle_setup(cfg, target, wine) != 0) bottle_failures++;
        }
    }

    uninstall_agent();

    if (bottle_failures > 0) {
        keep_config = true;
        keep_logs = true;
        fprintf(stderr,
                "\nWineCord uninstall is incomplete. Kept local config and logs so the remaining bottle cleanup can be retried.\n"
                "Reconnect any external volume that contains a Wine prefix, then run `winecord uninstall` again.\n");
    }

    if (!keep_config) {
        char state_path[PATH_MAX];
        state_path_for_config(cfg, state_path, sizeof(state_path));
        remove_file_if_exists(state_path);
        remove_file_if_exists(cfg->config_path);
        remove_dir_if_empty(cfg->app_dir);
    }

    if (!keep_logs) {
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/agent.log", cfg->log_dir);
        remove_file_if_exists(path);
        snprintf(path, sizeof(path), "%s/agent.err.log", cfg->log_dir);
        remove_file_if_exists(path);
        remove_dir_if_empty(cfg->log_dir);
    }

    if (bottle_failures > 0) return 1;

    print_success("WineCord setup removed. You can now run `brew uninstall winecord` to remove the package.\n");
    return 0;
}

static int version_compare(const char *a, const char *b) {
    const char *pa = a ? a : "";
    const char *pb = b ? b : "";

    while (*pa || *pb) {
        while (*pa && !isdigit((unsigned char)*pa)) pa++;
        while (*pb && !isdigit((unsigned char)*pb)) pb++;

        long va = 0;
        long vb = 0;
        while (*pa && isdigit((unsigned char)*pa)) {
            va = (va * 10) + (*pa - '0');
            pa++;
        }
        while (*pb && isdigit((unsigned char)*pb)) {
            vb = (vb * 10) + (*pb - '0');
            pb++;
        }

        if (va > vb) return 1;
        if (va < vb) return -1;
        if (!*pa && !*pb) return 0;
    }

    return 0;
}

static void update_cache_path(const Config *cfg, char *out, size_t out_len) {
    snprintf(out, out_len, "%s/update-check.ini", cfg->app_dir);
}

static bool read_update_cache(const Config *cfg, long *checked_at, char *latest, size_t latest_len) {
    char path[PATH_MAX];
    update_cache_path(cfg, path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) return false;

    if (checked_at) *checked_at = 0;
    if (latest && latest_len > 0) latest[0] = '\0';

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        chomp(line);
        char *p = trim(line);
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim(p);
        char *value = trim(eq + 1);
        if (strcmp(key, "checked_at") == 0 && checked_at) {
            *checked_at = strtol(value, NULL, 10);
        } else if (strcmp(key, "latest") == 0 && latest && latest_len > 0) {
            snprintf(latest, latest_len, "%s", value);
        }
    }
    fclose(f);
    return latest && latest[0] != '\0';
}

static void write_update_cache(const Config *cfg, const char *latest) {
    if (!latest || !*latest) return;
    if (mkdir_p(cfg->app_dir, 0700) != 0) return;

    char path[PATH_MAX];
    update_cache_path(cfg, path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "checked_at=%ld\nlatest=%s\n", (long)time(NULL), latest);
    fclose(f);
    chmod(path, 0600);
}

static void clear_update_cache(const Config *cfg) {
    char path[PATH_MAX];
    update_cache_path(cfg, path, sizeof(path));
    unlink(path);
}

static bool fetch_latest_version(char *out, size_t out_len) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "/usr/bin/curl -fsSL --connect-timeout 1 --max-time 2 %s 2>/dev/null | "
             "/usr/bin/sed -n 's/.*winecord-\\([0-9][0-9.]*\\)-macos-universal.*/\\1/p' | "
             "/usr/bin/head -n 1",
             WINECORD_FORMULA_URL);
    return command_capture(cmd, out, out_len) == 0;
}

static bool should_skip_update_notice(const char *cmd) {
    if (!cmd || !*cmd) return true;
    return strcmp(cmd, "agent") == 0 ||
           strcmp(cmd, "update") == 0 ||
           strcmp(cmd, "--version") == 0 ||
           strcmp(cmd, "version") == 0 ||
           strcmp(cmd, "--help") == 0 ||
           strcmp(cmd, "help") == 0;
}

static void maybe_print_update_notice(const Config *cfg, const char *cmd) {
    const char *disabled = getenv("WINECORD_NO_UPDATE_CHECK");
    if (disabled && *disabled && strcmp(disabled, "0") != 0) return;
    if (should_skip_update_notice(cmd)) return;
    if (!isatty(STDERR_FILENO)) return;

    char latest[64] = "";
    long checked_at = 0;
    time_t now = time(NULL);
    bool fresh = read_update_cache(cfg, &checked_at, latest, sizeof(latest)) &&
                 checked_at > 0 &&
                 now >= (time_t)checked_at &&
                 now - (time_t)checked_at < WINECORD_UPDATE_CHECK_INTERVAL;

    if (!fresh) {
        latest[0] = '\0';
        if (!fetch_latest_version(latest, sizeof(latest))) return;
        write_update_cache(cfg, latest);
    }

    if (version_compare(latest, WINECORD_VERSION) > 0) {
        styled_printf(stderr, "\033[1;33m",
                      "WARNING: You are using WineCord version %s; however, version %s is available.\n",
                      WINECORD_VERSION, latest);
        fprintf(stderr, "You should consider upgrading via the 'winecord update' command.\n\n");
    }
}

static int run_process_env(char *const argv[], bool homebrew_no_auto_update) {
    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "fork failed: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        if (homebrew_no_auto_update) {
            setenv("HOMEBREW_NO_AUTO_UPDATE", "1", 1);
            setenv("HOMEBREW_NO_ENV_HINTS", "1", 1);
        }
        execv(argv[0], argv);
        _exit(127);
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        fprintf(stderr, "waitpid failed: %s\n", strerror(errno));
        return 1;
    }
    if (!WIFEXITED(status)) return 1;
    return WEXITSTATUS(status);
}

static int run_process(char *const argv[]) {
    return run_process_env(argv, false);
}

static bool brew_prefix_for_winecord(const char *brew, char *out, size_t out_len) {
    char qbrew[PATH_MAX + 8];
    char cmd[(PATH_MAX * 2) + 64];
    if (shell_quote(brew, qbrew, sizeof(qbrew)) != 0) return false;
    snprintf(cmd, sizeof(cmd), "%s --prefix winecord 2>/dev/null", qbrew);
    return command_capture(cmd, out, out_len) == 0 && is_directory(out);
}

static bool brew_tap_repo(const char *brew, char *out, size_t out_len) {
    char qbrew[PATH_MAX + 8];
    char cmd[(PATH_MAX * 2) + 96];
    if (shell_quote(brew, qbrew, sizeof(qbrew)) != 0) return false;
    snprintf(cmd, sizeof(cmd), "%s --repo zard-studios/tap 2>/dev/null", qbrew);
    return command_capture(cmd, out, out_len) == 0 && is_directory(out);
}

static int ensure_zard_tap(const char *brew, char *tap_repo, size_t tap_repo_len) {
    if (brew_tap_repo(brew, tap_repo, tap_repo_len)) return 0;

    print_header("Installing Zard Studios tap");
    char *tap_argv[] = { (char *)brew, "tap", "zard-studios/tap", NULL };
    int status = run_process_env(tap_argv, true);
    if (status != 0) return status;

    if (brew_tap_repo(brew, tap_repo, tap_repo_len)) return 0;
    fprintf(stderr, "Could not locate zard-studios/tap after tapping it.\n");
    return 1;
}

static int refresh_zard_tap_only(const char *brew, char *tap_repo, size_t tap_repo_len) {
    int status = ensure_zard_tap(brew, tap_repo, tap_repo_len);
    if (status != 0) return status;

    char git[PATH_MAX];
    if (!command_path("git", git, sizeof(git))) {
        fprintf(stderr, "Git was not found. Homebrew taps need git to update.\n");
        return 1;
    }

    print_header("Refreshing Zard Studios tap");
    print_note("  %s\n", tap_repo);
    char *pull_argv[] = { git, "-C", tap_repo, "pull", "--ff-only", NULL };
    return run_process(pull_argv);
}

static int update_winecord(const Config *cfg, int argc, char **argv) {
    bool refresh_setup = true;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--no-setup") == 0) {
            refresh_setup = false;
        } else {
            fprintf(stderr, "Unknown update option: %s\n", argv[i]);
            return 1;
        }
    }

    char brew[PATH_MAX];
    if (!command_path("brew", brew, sizeof(brew))) {
        fprintf(stderr, "Homebrew was not found. Install WineCord with Homebrew to use `winecord update`.\n");
        return 1;
    }

    print_header("Updating WineCord");
    print_note("  This refreshes only zard-studios/tap, not Homebrew/core.\n");

    char tap_repo[PATH_MAX] = "";
    int tap_status = refresh_zard_tap_only(brew, tap_repo, sizeof(tap_repo));
    if (tap_status != 0) return tap_status;

    print_header("Upgrading WineCord package");
    char *upgrade_argv[] = { brew, "upgrade", "zard-studios/tap/winecord", NULL };
    int upgrade_status = run_process_env(upgrade_argv, true);
    if (upgrade_status != 0) return upgrade_status;

    clear_update_cache(cfg);
    if (!refresh_setup) {
        print_success("WineCord update complete.\n");
        return 0;
    }

    char updated_exe[PATH_MAX] = "";
    char brew_prefix[PATH_MAX] = "";
    if (brew_prefix_for_winecord(brew, brew_prefix, sizeof(brew_prefix))) {
        snprintf(updated_exe, sizeof(updated_exe), "%s/bin/winecord", brew_prefix);
    }
    if (!path_exists(updated_exe)) launch_executable(updated_exe, sizeof(updated_exe));

    print_header("Refreshing WineCord setup");
    char *setup_argv[] = { updated_exe, "setup", NULL };
    int setup_status = run_process(setup_argv);
    if (setup_status != 0) return setup_status;

    print_success("WineCord update complete.\n");
    return 0;
}

static void usage(FILE *out) {
    styled_printf(out, "\033[1;36m", "WineCord %s\n", WINECORD_VERSION);
    fprintf(out, "Created by Zard Studios. Copyright (c) 2026 Zard Studios.\n\n");

    styled_printf(out, "\033[1m", "Usage\n");
    styled_printf(out, "\033[1m", "  Setup\n");
    fprintf(out, "    winecord setup [--prefix PATH] [--wine PATH] [--helper PATH] [--no-register]\n");
    fprintf(out, "    winecord update [--no-setup]\n");
    fprintf(out, "    winecord uninstall [--prefix PATH] [--wine PATH] [--keep-config] [--keep-logs] [--no-prefix]\n\n");

    styled_printf(out, "\033[1m", "  Diagnostics\n");
    fprintf(out, "    winecord doctor\n");
    fprintf(out, "    winecord steam\n");
    fprintf(out, "    winecord logs [--follow] [--prefix PATH]\n");
    fprintf(out, "    winecord clear [--client-id ID] [--pid PID]\n\n");

    styled_printf(out, "\033[1m", "  Agent\n");
    fprintf(out, "    winecord start\n");
    fprintf(out, "    winecord stop\n");
    fprintf(out, "    winecord agent\n");
    fprintf(out, "    winecord install-agent\n");
    fprintf(out, "    winecord uninstall-agent\n\n");

    styled_printf(out, "\033[1m", "  Advanced\n");
    fprintf(out, "    winecord install-bottle [--prefix PATH] [--wine PATH] [--helper PATH] [--no-register]\n");
    fprintf(out, "    winecord install-prefix [--prefix PATH] [--wine PATH] [--helper PATH] [--no-register]\n");
    fprintf(out, "    winecord --version\n");
}

int main(int argc, char **argv) {
    Config cfg;
    if (load_config(&cfg) != 0) return 1;

    if (argc < 2) {
        usage(stdout);
        return 0;
    }

    const char *cmd = argv[1];
    maybe_print_update_notice(&cfg, cmd);

    if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "version") == 0) {
        printf("WineCord %s\n", WINECORD_VERSION);
        printf("Created by Zard Studios. Copyright (c) 2026 Zard Studios.\n");
        return 0;
    }
    if (strcmp(cmd, "setup") == 0) return setup_all(&cfg, argc - 2, argv + 2);
    if (strcmp(cmd, "uninstall") == 0) return uninstall_all(&cfg, argc - 2, argv + 2);
    if (strcmp(cmd, "agent") == 0) return run_agent(&cfg);
    if (strcmp(cmd, "doctor") == 0) return doctor(&cfg);
    if (strcmp(cmd, "steam") == 0) return steam_activity_command(&cfg);
    if (strcmp(cmd, "clear") == 0) return clear_activity_command(&cfg, argc - 2, argv + 2);
    if (strcmp(cmd, "logs") == 0) return show_logs(&cfg, argc - 2, argv + 2);
    if (strcmp(cmd, "install-agent") == 0) return install_agent(&cfg);
    if (strcmp(cmd, "uninstall-agent") == 0) return uninstall_agent();
    if (strcmp(cmd, "start") == 0) return start_agent(&cfg);
    if (strcmp(cmd, "stop") == 0) return stop_agent();
    if (strcmp(cmd, "update") == 0) return update_winecord(&cfg, argc - 2, argv + 2);
    if (strcmp(cmd, "install-bottle") == 0 || strcmp(cmd, "install-prefix") == 0) {
        return install_bottle(&cfg, argc - 2, argv + 2);
    }
    if (strcmp(cmd, "--help") == 0 || strcmp(cmd, "help") == 0) {
        usage(stdout);
        return 0;
    }

    fprintf(stderr, "Unknown command: %s\n\n", cmd);
    usage(stderr);
    return 1;
}
