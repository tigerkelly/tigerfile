/*
 * tigerfile.c — File System Access Monitor
 *
 * Watches files and directories for access, modification, and deletion
 * events using the Linux inotify API.
 *
 * Features:
 *   - Configuration file support  (tigerfile.conf)
 *   - Log directory with daily rotation (tigerfile_YYYYMMDD.log)
 *   - Colour-coded console output
 *   - Recursive directory watching
 *   - Auto-watch newly created subdirectories
 *   - UDP alert dispatch via configurable bash script (tigeralert.sh)
 *
 * Usage:
 *   tigerfile [OPTIONS]
 *   tigerfile -c /path/to/tigerfile.conf
 *   tigerfile -h
 *   tigerfile -V   (verbose: print events to stdout)
 *
 * Compile:
 *   gcc -Wall -Wextra -std=gnu11 -O2 -o tigerfile tigerfile.c
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>
#include <sys/inotify.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <dirent.h>
#include <limits.h>
#include <linux/limits.h>
#include <sys/wait.h>

/* ── Version ──────────────────────────────────────────────────────────────── */

#define TIGERFILE_VERSION    "2.3.0"

/* ── Defaults ─────────────────────────────────────────────────────────────── */

#define DEFAULT_CONFIG_FILE   "tigerfile.conf"
#define DEFAULT_LOG_DIR       "./logs"
#define DEFAULT_MAX_LOG_DAYS  7
#define MAX_WATCHES           1024
#define MAX_WATCH_PATHS       256
#define MAX_NOWATCH_PATHS     256
#define MAX_LINE              1024
#define ALERT_SCRIPT_DEFAULT  "tigeralert.sh"
#define LOG_FILENAME_PREFIX   "tigerfile_"
#define LOG_FILENAME_EXT      ".log"
#define EVENT_BUF_SIZE        (1024 * (sizeof(struct inotify_event) + NAME_MAX + 1))

/* ── Colours ──────────────────────────────────────────────────────────────── */

#define COLOR_RESET    "\033[0m"
#define COLOR_RED      "\033[1;31m"
#define COLOR_GREEN    "\033[1;32m"
#define COLOR_YELLOW   "\033[1;33m"
#define COLOR_CYAN     "\033[1;36m"
#define COLOR_MAGENTA  "\033[1;35m"
#define COLOR_BOLD     "\033[1m"
#define COLOR_DIM      "\033[2m"

/*
 * inotify event mask — covers reads, writes, deletes,
 * renames, attribute changes, and new file creation.
 */
#define WATCH_MASK ( IN_ACCESS      \
                   | IN_MODIFY      \
                   | IN_DELETE      \
                   | IN_DELETE_SELF \
                   | IN_CREATE      \
                   | IN_MOVED_FROM  \
                   | IN_MOVED_TO    \
                   | IN_ATTRIB      \
                   | IN_CLOSE_WRITE )

/* ── Types ────────────────────────────────────────────────────────────────── */

typedef struct {
    int  watchDescriptor;
    char path[PATH_MAX];
} WatchEntry;

typedef struct {
    char logDir[PATH_MAX];
    int  maxLogDays;
    char watchPaths[MAX_WATCH_PATHS][PATH_MAX];
    int  watchPathCount;
    char noWatchPaths[MAX_NOWATCH_PATHS][PATH_MAX];
    int  noWatchPathCount;
    int  verbose;
    char alertScript[PATH_MAX];  /* path to alert script; empty = disabled */
    char alertHost[256];         /* TIGER_ALERT_HOST override                 */
    char alertPort[16];          /* TIGER_ALERT_PORT override                 */
} TigerConfig;

typedef struct {
    int         inotifyFd;
    WatchEntry  watchTable[MAX_WATCHES];
    int         watchCount;
    long        eventCount;
    int         running;
    int         verbose;       /* 1 = print to stdout, 0 = silent */

    /* Alerts */
    char        alertScript[PATH_MAX];
    char        alertHost[256];
    char        alertPort[16];
    char        hostName[256];     /* cached result of gethostname()           */

    /* Exclusions — paths suppressed from events and directory walks */
    char        noWatchPaths[MAX_NOWATCH_PATHS][PATH_MAX];
    int         noWatchPathCount;

    /* Logging */
    FILE       *logFp;
    char        logDir[PATH_MAX];
    char        logFilePath[PATH_MAX];
    char        currentLogDate[9];   /* "YYYYMMDD\0" */
    int         maxLogDays;
} TigerContext;

/* ── Globals ──────────────────────────────────────────────────────────────── */

static TigerContext gCtx;

/* ── Verbose output helper ───────────────────────────────────────────────── */

/*
 * vout() — like printf() but only emits when verbose mode is on.
 * Always use vout() for informational stdout; errors go to stderr directly.
 */
#define vout(...) do { if (gCtx.verbose) printf(__VA_ARGS__); } while (0)

/* ── String helpers ───────────────────────────────────────────────────────── */

static char *trimWhitespace(char *str)
{
    if (!str) return str;
    while (isspace((unsigned char)*str)) str++;
    if (*str == '\0') return str;
    char *end = str + strlen(str) - 1;
    while (end > str && isspace((unsigned char)*end)) end--;
    *(end + 1) = '\0';
    return str;
}

/* ── Logging ──────────────────────────────────────────────────────────────── */

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
#pragma GCC diagnostic ignored "-Wstringop-truncation"
static void buildLogFilePath(const char *logDir, const char *dateStr,
                              char *out, size_t outLen)
{
    strncpy(out, logDir, outLen - 1);
    out[outLen - 1] = 0;
    strncat(out, "/",                outLen - strlen(out) - 1);
    strncat(out, LOG_FILENAME_PREFIX, outLen - strlen(out) - 1);
    strncat(out, dateStr,             outLen - strlen(out) - 1);
    strncat(out, LOG_FILENAME_EXT,    outLen - strlen(out) - 1);
}
#pragma GCC diagnostic pop

static void pruneOldLogs(const char *logDir, int maxLogDays)
{
    DIR *dir = opendir(logDir);
    if (!dir) return;

    time_t         cutoff = time(NULL) - (time_t)maxLogDays * 86400;
    struct dirent *entry;

    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, LOG_FILENAME_PREFIX,
                    strlen(LOG_FILENAME_PREFIX)) != 0) continue;

        char fullPath[PATH_MAX];
        strncpy(fullPath, logDir, PATH_MAX - 2); fullPath[PATH_MAX-2]='\0'; strncat(fullPath, "/", PATH_MAX - strlen(fullPath) - 1); strncat(fullPath, entry->d_name, PATH_MAX - strlen(fullPath) - 1);

        struct stat st;
        if (stat(fullPath, &st) != 0) continue;

        if (st.st_mtime < cutoff) {
            remove(fullPath);
            vout("  [log] Pruned old log: %s\n", entry->d_name);
        }
    }
    closedir(dir);
}

static int rotateLogIfNeeded(void)
{
    time_t     now = time(NULL);
    struct tm *tm  = localtime(&now);
    char       dateStr[9];

    strftime(dateStr, sizeof(dateStr), "%Y%m%d", tm);

    if (strcmp(dateStr, gCtx.currentLogDate) == 0 && gCtx.logFp)
        return 0;

    if (gCtx.logFp) {
        fprintf(gCtx.logFp, "# Log rotated at %s\n", dateStr);
        fclose(gCtx.logFp);
        gCtx.logFp = NULL;
    }

    /* Ensure log directory exists. */
    struct stat dirSt;
    if (stat(gCtx.logDir, &dirSt) != 0) {
        if (mkdir(gCtx.logDir, 0755) != 0) {
            fprintf(stderr, "tigerfile: cannot create log dir '%s': %s\n",
                    gCtx.logDir, strerror(errno));
            return -1;
        }
    }

    buildLogFilePath(gCtx.logDir, dateStr, gCtx.logFilePath, sizeof(gCtx.logFilePath));
    gCtx.logFp = fopen(gCtx.logFilePath, "a");
    if (!gCtx.logFp) {
        fprintf(stderr, "tigerfile: cannot open log '%s': %s\n",
                gCtx.logFilePath, strerror(errno));
        return -1;
    }

    strncpy(gCtx.currentLogDate, dateStr, sizeof(gCtx.currentLogDate));

    /* Write header only for empty (new) files. */
    fseek(gCtx.logFp, 0, SEEK_END);
    if (ftell(gCtx.logFp) == 0)
        fprintf(gCtx.logFp,
                "# tigerfile v%s — log started %s\n"
                "# %-17s  %-12s  %-6s  PATH\n",
                TIGERFILE_VERSION, dateStr,
                "TIMESTAMP", "EVENT", "TYPE");

    fflush(gCtx.logFp);
    vout("  %s[log]%s Writing to: %s\n", COLOR_CYAN, COLOR_RESET, gCtx.logFilePath);

    pruneOldLogs(gCtx.logDir, gCtx.maxLogDays);
    return 0;
}

static void writeLogLine(const char *timestamp, const char *eventType,
                         const char *typeTag,   const char *path)
{
    if (!gCtx.logFp) return;
    fprintf(gCtx.logFp, "%-19s  %-12s  %-6s  %s\n",
            timestamp, eventType, typeTag, path);
    fflush(gCtx.logFp);
}

/* ── Event helpers ────────────────────────────────────────────────────────── */

static const char *resolveEventType(uint32_t mask, char *colorOut)
{
    if (mask & IN_ACCESS)      { *colorOut = 'G'; return "ACCESS";      }
    if (mask & IN_MODIFY)      { *colorOut = 'Y'; return "MODIFY";      }
    if (mask & IN_CLOSE_WRITE) { *colorOut = 'Y'; return "WRITE-CLOSE"; }
    if (mask & IN_DELETE)      { *colorOut = 'R'; return "DELETE";      }
    if (mask & IN_DELETE_SELF) { *colorOut = 'R'; return "DELETE-SELF"; }
    if (mask & IN_CREATE)      { *colorOut = 'C'; return "CREATE";      }
    if (mask & IN_MOVED_FROM)  { *colorOut = 'M'; return "MOVED-FROM";  }
    if (mask & IN_MOVED_TO)    { *colorOut = 'M'; return "MOVED-TO";    }
    if (mask & IN_ATTRIB)      { *colorOut = 'Y'; return "ATTRIB";      }
    *colorOut = '?';
    return "UNKNOWN";
}

static const char *colorForCode(char code)
{
    switch (code) {
        case 'G': return COLOR_GREEN;
        case 'Y': return COLOR_YELLOW;
        case 'R': return COLOR_RED;
        case 'C': return COLOR_CYAN;
        case 'M': return COLOR_MAGENTA;
        default:  return COLOR_RESET;
    }
}

static const char *lookupPath(int wd)
{
    for (int i = 0; i < gCtx.watchCount; i++) {
        if (gCtx.watchTable[i].watchDescriptor == wd)
            return gCtx.watchTable[i].path;
    }
    return "<unknown>";
}


/* ── Exclusion helpers ────────────────────────────────────────────────────── */

/*
 * Return 1 if 'path' matches or is a child of any nowatch entry.
 * Matching rules:
 *   - Exact match:        nowatch = /var/log/syslog  matches  /var/log/syslog
 *   - Prefix (dir) match: nowatch = /var/log/audit   matches  /var/log/audit/any/thing
 *   - Basename match:     nowatch = .git             matches  any path component named .git
 */
static int isExcluded(const char *path)
{
    for (int i = 0; i < gCtx.noWatchPathCount; i++) {
        const char *excl    = gCtx.noWatchPaths[i];
        size_t      exclLen = strlen(excl);

        /* Bare name (no slash) — match against every component of path. */
        if (strchr(excl, '/') == NULL) {
            /* Walk each '/' segment in path and compare the component. */
            const char *seg = path;
            while (*seg == '/') seg++;
            while (*seg) {
                const char *slash = strchr(seg, '/');
                size_t      segLen = slash ? (size_t)(slash - seg) : strlen(seg);
                if (segLen == exclLen && strncmp(seg, excl, segLen) == 0)
                    return 1;
                if (!slash) break;
                seg = slash + 1;
            }
            continue;
        }

        /* Absolute / relative path exclusion. */
        if (strcmp(path, excl) == 0)
            return 1;                           /* exact match */

        /* Prefix match — excl must be followed by '/' in path. */
        if (strncmp(path, excl, exclLen) == 0 &&
            (path[exclLen] == '/' || path[exclLen] == '\0'))
            return 1;
    }
    return 0;
}

/* ── Watch management ─────────────────────────────────────────────────────── */

static int addWatch(const char *path)
{
    if (isExcluded(path)) {
        vout("  %s-%s Excluded:  %s%s%s\n",
               COLOR_YELLOW, COLOR_RESET, COLOR_DIM, path, COLOR_RESET);
        return -1;
    }

    if (gCtx.watchCount >= MAX_WATCHES) {
        fprintf(stderr, "tigerfile: watch table full (max %d)\n", MAX_WATCHES);
        return -1;
    }

    int wd = inotify_add_watch(gCtx.inotifyFd, path, WATCH_MASK);
    if (wd < 0) {
        fprintf(stderr, "tigerfile: cannot watch '%s': %s\n",
                path, strerror(errno));
        return -1;
    }

    WatchEntry *entry = &gCtx.watchTable[gCtx.watchCount++];
    entry->watchDescriptor = wd;
    strncpy(entry->path, path, PATH_MAX - 1);
    entry->path[PATH_MAX - 1] = '\0';

    vout("  %s+%s Watching: %s%s%s\n",
           COLOR_GREEN, COLOR_RESET, COLOR_BOLD, path, COLOR_RESET);
    return wd;
}

static void addDirectoryTree(const char *dirPath)
{
    addWatch(dirPath);

    DIR *dir = opendir(dirPath);
    if (!dir) return;

    struct dirent *entry;
    char           subPath[PATH_MAX];

    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0) continue;

        snprintf(subPath, sizeof(subPath), "%s/%s", dirPath, entry->d_name);

        struct stat st;
        if (stat(subPath, &st) == 0 && S_ISDIR(st.st_mode))
            addDirectoryTree(subPath);
    }
    closedir(dir);
}

/* ── Alert dispatch ──────────────────────────────────────────────────────── */

/*
 * fireAlert() — set env vars and exec the alert script in a child process.
 *
 * Environment variables exported to the script:
 *   TIGER_TIMESTAMP  event timestamp  "YYYY-MM-DD HH:MM:SS"
 *   TIGER_EVENT      event name       e.g. "MODIFY"
 *   TIGER_TYPE       target type      "[FILE]" or "[DIR] "
 *   TIGER_PATH       full target path
 *   TIGER_HOST       this machine's hostname
 *   TIGER_PID        tigerfile's PID (as string)
 *   TIGER_ALERT_HOST UDP destination host  (from config / default)
 *   TIGER_ALERT_PORT UDP destination port  (from config / default)
 */
static void fireAlert(const char *timestamp, const char *eventType,
                      const char *typeTag,   const char *path)
{
    if (gCtx.alertScript[0] == '\0') return;  /* alerts not configured */

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "tigerfile: fork() failed for alert: %s\n", strerror(errno));
        return;
    }

    if (pid == 0) {
        /* ── Child process ─────────────────────────────────────────────── */
        char pidStr[32];
        snprintf(pidStr, sizeof(pidStr), "%d", (int)getppid());

        setenv("TIGER_TIMESTAMP",  timestamp,           1);
        setenv("TIGER_EVENT",      eventType,           1);
        setenv("TIGER_TYPE",       typeTag,             1);
        setenv("TIGER_PATH",       path,                1);
        setenv("TIGER_HOST",       gCtx.hostName,       1);
        setenv("TIGER_PID",        pidStr,              1);

        /* Host/port: use config values if set, otherwise let the script
         * fall back to its own defaults via the ": ${VAR:=default}" idiom. */
        if (gCtx.alertHost[0] != '\0')
            setenv("TIGER_ALERT_HOST", gCtx.alertHost, 1);
        if (gCtx.alertPort[0] != '\0')
            setenv("TIGER_ALERT_PORT", gCtx.alertPort, 1);

        execl("/bin/bash", "bash", gCtx.alertScript, (char *)NULL);

        /* execl only returns on error. */
        fprintf(stderr, "tigerfile: cannot exec alert script '%s': %s\n",
                gCtx.alertScript, strerror(errno));
        _exit(EXIT_FAILURE);
    }

    /* ── Parent: reap child without blocking (WNOHANG) ─────────────────── */
    waitpid(pid, NULL, WNOHANG);
}

/* ── Event processing ─────────────────────────────────────────────────────── */

static void processEvent(const struct inotify_event *event)
{
    rotateLogIfNeeded();

    char        colorCode;
    const char *eventType = resolveEventType(event->mask, &colorCode);
    const char *watchPath = lookupPath(event->wd);

    /* Build full path early so we can check exclusions. */
    char fullPath[PATH_MAX];
    if (event->len > 0)
        snprintf(fullPath, sizeof(fullPath), "%s/%s", watchPath, event->name);
    else
        snprintf(fullPath, sizeof(fullPath), "%s", watchPath);

    /* Drop the event silently if the path is excluded. */
    if (isExcluded(fullPath)) return;


    const char *color     = colorForCode(colorCode);
    const char *typeTag   = (event->mask & IN_ISDIR) ? "[DIR] " : "[FILE]";

    time_t     now = time(NULL);
    struct tm *tm  = localtime(&now);
    char       tsStr[32];
    strftime(tsStr, sizeof(tsStr), "%Y-%m-%d %H:%M:%S", tm);

    gCtx.eventCount++;

    /* Console — coloured. */
    vout("%s%s%s  %s%-12s%s  %s%s%s  %s%s%s\n",
           COLOR_DIM,  tsStr,     COLOR_RESET,
           color,      eventType, COLOR_RESET,
           COLOR_DIM,  typeTag,   COLOR_RESET,
           COLOR_BOLD, fullPath,  COLOR_RESET);
    fflush(stdout);

    /* Log file — plain text. */
    writeLogLine(tsStr, eventType, typeTag, fullPath);

    /* UDP alert — fire-and-forget child process. */
    fireAlert(tsStr, eventType, typeTag, fullPath);

    /* Auto-watch new subdirectories. */
    if ((event->mask & IN_CREATE) && (event->mask & IN_ISDIR) && event->len > 0) {
        char newDir[PATH_MAX];
        snprintf(newDir, sizeof(newDir), "%s/%s", watchPath, event->name);
        addDirectoryTree(newDir);
    }
}

/* ── Configuration file ───────────────────────────────────────────────────── */

/*
 * Parse tigerfile.conf.
 *
 * Supported keys:
 *   log_dir      = <path>
 *   max_log_days = <integer>
 *   watch        = <file or directory path>
 */
static int parseConfig(const char *configPath, TigerConfig *cfg)
{
    FILE *fp = fopen(configPath, "r");
    if (!fp) {
        fprintf(stderr, "tigerfile: cannot open config '%s': %s\n",
                configPath, strerror(errno));
        return -1;
    }

    char line[MAX_LINE];
    int  lineNo = 0;

    while (fgets(line, sizeof(line), fp)) {
        lineNo++;
        char *p = trimWhitespace(line);
        if (*p == '\0' || *p == '#') continue;

        char *eq = strchr(p, '=');
        if (!eq) {
            fprintf(stderr, "tigerfile: config line %d: missing '=' — skipped\n", lineNo);
            continue;
        }

        *eq = '\0';
        char *key = trimWhitespace(p);
        char *val = trimWhitespace(eq + 1);

        if (strcmp(key, "log_dir") == 0) {
            strncpy(cfg->logDir, val, PATH_MAX - 1);

        } else if (strcmp(key, "max_log_days") == 0) {
            cfg->maxLogDays = atoi(val);
            if (cfg->maxLogDays < 1) cfg->maxLogDays = 1;

        } else if (strcmp(key, "watch") == 0) {
            if (cfg->watchPathCount >= MAX_WATCH_PATHS) {
                fprintf(stderr, "tigerfile: too many watch paths (max %d)\n",
                        MAX_WATCH_PATHS);
            } else {
                strncpy(cfg->watchPaths[cfg->watchPathCount], val, PATH_MAX - 1);
                cfg->watchPathCount++;
            }
        } else if (strcmp(key, "alert_script") == 0) {
            strncpy(cfg->alertScript, val, PATH_MAX - 1);

        } else if (strcmp(key, "alert_host") == 0) {
            strncpy(cfg->alertHost, val, sizeof(cfg->alertHost) - 1);

        } else if (strcmp(key, "alert_port") == 0) {
            strncpy(cfg->alertPort, val, sizeof(cfg->alertPort) - 1);

        } else if (strcmp(key, "verbose") == 0) {
            cfg->verbose = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcmp(val, "yes") == 0);

        } else if (strcmp(key, "nowatch") == 0) {
            if (cfg->noWatchPathCount >= MAX_NOWATCH_PATHS) {
                fprintf(stderr, "tigerfile: too many nowatch paths (max %d)\n",
                        MAX_NOWATCH_PATHS);
            } else {
                strncpy(cfg->noWatchPaths[cfg->noWatchPathCount], val, PATH_MAX - 1);
                cfg->noWatchPathCount++;
            }
        } else {
            fprintf(stderr,
                    "tigerfile: config line %d: unknown key '%s' — skipped\n",
                    lineNo, key);
        }
    }

    fclose(fp);
    return 0;
}

static void writeDefaultConfig(const char *configPath)
{
    FILE *fp = fopen(configPath, "w");
    if (!fp) {
        fprintf(stderr, "tigerfile: cannot write config '%s': %s\n",
                configPath, strerror(errno));
        return;
    }

    fprintf(fp,
        "# ─────────────────────────────────────────────────────────────────\n"
        "# tigerfile.conf — File System Monitor Configuration\n"
        "# ─────────────────────────────────────────────────────────────────\n"
        "\n"
        "# Directory where daily log files are written.\n"
        "# Log files are named:  tigerfile_YYYYMMDD.log\n"
        "log_dir = ./logs\n"
        "\n"
        "# Number of daily log files to keep before automatically pruning.\n"
        "max_log_days = 7\n"
        "\n"
        "# Print events and status messages to stdout.\n"
        "# When false, output goes to the log file only.\n"
        "# Can also be enabled at runtime with -V / --verbose.\n"
        "verbose = false\n"
        "\n"
        "# Paths to monitor — one entry per line.\n"
        "# Files are watched directly; directories are watched recursively.\n"
        "# Newly created subdirectories are picked up automatically.\n"
        "#\n"
        "# Examples:\n"
        "#   watch = /etc\n"
        "#   watch = /var/log\n"
        "#   watch = /home/user/documents\n"
        "#   watch = /home/user/secret.txt\n"
        "\n"
        "watch = /tmp\n"
        "\n"
        "# UDP alert script — path to the script that sends alert packets.\n"
        "# Leave commented out to disable alerting.\n"
        "# alert_script = ./tigeralert.sh\n"
        "\n"
        "# UDP destination for alerts (used by tigeralert.sh as env var defaults).\n"
        "# alert_host = 127.0.0.1\n"
        "# alert_port = 5140\n"
        "\n"
        "# Paths to ignore within watched directories (files, dirs, or bare names).\n"
        "# Bare names match anywhere in the path (e.g., .git matches /any/path/.git).\n"
        "# Full paths match that exact location or anything beneath it.\n"
        "#\n"
        "# Examples:\n"
        "#   nowatch = .git\n"
        "#   nowatch = .svn\n"
        "#   nowatch = /tmp/cache\n"
        "#   nowatch = /tmp/scratch.tmp\n");

    fclose(fp);
    vout("  %s[config]%s Default config written to: %s\n",
           COLOR_CYAN, COLOR_RESET, configPath);
}

/* ── Signal handler ───────────────────────────────────────────────────────── */

static void handleSignal(int sig)
{
    (void)sig;
    gCtx.running = 0;
}

/* ── Banner & Help ────────────────────────────────────────────────────────── */

static void printBanner(void)
{ /* ALWAYS_PRINT */
    vout("\n%s", COLOR_BOLD);
    vout("  ████████╗██╗ ██████╗ ███████╗██████╗ ███████╗██╗██╗     ███████╗\n");
    vout("     ██╔══╝██║██╔════╝ ██╔════╝██╔══██╗██╔════╝██║██║     ██╔════╝\n");
    vout("     ██║   ██║██║  ███╗█████╗  ██████╔╝█████╗  ██║██║     █████╗  \n");
    vout("     ██║   ██║██║   ██║██╔══╝  ██╔══██╗██╔══╝  ██║██║     ██╔══╝  \n");
    vout("     ██║   ██║╚██████╔╝███████╗██║  ██║██║     ██║███████╗███████╗\n");
    vout("     ╚═╝   ╚═╝ ╚═════╝ ╚══════╝╚═╝  ╚═╝╚═╝     ╚═╝╚══════╝╚══════╝\n");
    vout("%s", COLOR_RESET);
    vout("%s       File System Access Monitor  v%s%s\n\n",
           COLOR_CYAN, TIGERFILE_VERSION, COLOR_RESET);
}

static void printHelp(const char *progName)
{ /* ALWAYS_PRINT */
    printBanner();
    printf("%sUSAGE%s\n", COLOR_BOLD, COLOR_RESET);
    printf("  %s [OPTIONS]\n\n", progName);

    printf("%sOPTIONS%s\n", COLOR_BOLD, COLOR_RESET);
    printf("  %-26s  %s\n", "-c, --config <file>",
           "Path to config file  (default: " DEFAULT_CONFIG_FILE ")");
    printf("  %-26s  %s\n", "-l, --logdir <dir>",
           "Override log directory from config");
    printf("  %-26s  %s\n", "-d, --days <n>",
           "Override log retention days");
    printf("  %-26s  %s\n", "    --init",
           "Write a starter config file and exit");
    printf("  %-26s  %s\n", "-h, --help",
           "Show this help and exit");
    printf("  %-26s  %s\n", "-v, --version",
           "Show version and exit");
    printf("  %-26s  %s\n", "-V, --verbose",
           "Print events and status to stdout (default: silent)");
    printf("\n");

    printf("%sCONFIG FILE%s  (default: %s)\n", COLOR_BOLD, COLOR_RESET, DEFAULT_CONFIG_FILE);
    printf("  %-16s  %s\n", "log_dir",       "Directory for daily log files");
    printf("  %-16s  %s\n", "max_log_days",  "Days of logs to retain (default: 7)");
    printf("  %-16s  %s\n", "watch",         "File or directory to monitor (repeatable)");
    printf("  %-16s  %s\n", "nowatch",       "Path/name to exclude from watching (repeatable)");
    printf("  %-16s  %s\n", "verbose",       "Print events to stdout: true/false (default: false)");
    printf("  %-16s  %s\n", "alert_script",  "Path to alert script (optional; disables alerts if absent)");
    printf("  %-16s  %s\n", "alert_host",    "UDP destination host for alerts (default: 127.0.0.1)");
    printf("  %-16s  %s\n", "alert_port",    "UDP destination port for alerts (default: 5140)");
    printf("\n");
    printf("  Example config:\n");
    printf("    log_dir      = /var/log/tigerfile\n");
    printf("    max_log_days = 30\n");
    printf("    watch        = /etc\n");
    printf("    watch        = /var/log\n");
    printf("    watch        = /home/user/secret.txt\n");
    printf("    nowatch      = .git\n");
    printf("    nowatch      = /etc/ssl/private\n");
    printf("\n");

    printf("%sLOGGING%s\n", COLOR_BOLD, COLOR_RESET);
    printf("  A new log file is opened each day:  tigerfile_YYYYMMDD.log\n");
    printf("  Files older than max_log_days are pruned automatically on rotation.\n");
    printf("\n");

    printf("%sEVENT TYPES%s\n", COLOR_BOLD, COLOR_RESET);
    printf("  %sACCESS%s        File was read\n",              COLOR_GREEN,   COLOR_RESET);
    printf("  %sMODIFY%s        File contents changed\n",      COLOR_YELLOW,  COLOR_RESET);
    printf("  %sWRITE-CLOSE%s   File closed after write\n",    COLOR_YELLOW,  COLOR_RESET);
    printf("  %sATTRIB%s        Permissions/timestamps changed\n", COLOR_YELLOW, COLOR_RESET);
    printf("  %sCREATE%s        New file or directory created\n",  COLOR_CYAN,  COLOR_RESET);
    printf("  %sDELETE%s        File or directory deleted\n",  COLOR_RED,     COLOR_RESET);
    printf("  %sDELETE-SELF%s   Watched path itself deleted\n",COLOR_RED,     COLOR_RESET);
    printf("  %sMOVED-FROM%s    File moved away\n",            COLOR_MAGENTA, COLOR_RESET);
    printf("  %sMOVED-TO%s      File moved in\n",              COLOR_MAGENTA, COLOR_RESET);
    printf("\n");

    printf("%sEXAMPLES%s\n", COLOR_BOLD, COLOR_RESET);
    printf("  %s                              # use ./tigerfile.conf\n", progName);
    printf("  %s -c /etc/tigerfile.conf\n", progName);
    printf("  %s -c myconf.conf -l /var/log/tiger -d 30\n", progName);
    printf("  %s --init                        # generate a starter config\n\n", progName);
}

/* ── Main ─────────────────────────────────────────────────────────────────── */

int main(int argc, char *argv[])
{
    const char *configPath   = DEFAULT_CONFIG_FILE;
    const char *overrideLog  = NULL;
    int         overrideDays = 0;
    int         doInit       = 0;
    int         overrideVerbose = 0;

    /* ── Argument parsing ─────────────────────────────────────────────────── */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printHelp(argv[0]);
            return EXIT_SUCCESS;

        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("tigerfile v%s\n", TIGERFILE_VERSION);
            return EXIT_SUCCESS;

        } else if (strcmp(argv[i], "--init") == 0) {
            doInit = 1;

        } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "tigerfile: %s requires an argument\n", argv[i - 1]);
                return EXIT_FAILURE;
            }
            configPath = argv[i];

        } else if (strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "--logdir") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "tigerfile: %s requires an argument\n", argv[i - 1]);
                return EXIT_FAILURE;
            }
            overrideLog = argv[i];

        } else if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--days") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "tigerfile: %s requires an argument\n", argv[i - 1]);
                return EXIT_FAILURE;
            }
            overrideDays = atoi(argv[i]);
            if (overrideDays < 1) overrideDays = 1;

        } else if (strcmp(argv[i], "-V") == 0 || strcmp(argv[i], "--verbose") == 0) {
            /* Set now; will be reinforced after config load. */
            /* Store as sentinel -1 meaning "CLI override". */
            overrideVerbose = 1;

        } else {
            fprintf(stderr, "tigerfile: unknown option '%s'\n", argv[i]);
            fprintf(stderr, "  Run '%s --help' for usage.\n", argv[0]);
            return EXIT_FAILURE;
        }
    }

    /* ── --init: write starter config and exit ────────────────────────────── */
    if (doInit) {
        printBanner();
        writeDefaultConfig(configPath);
        return EXIT_SUCCESS;
    }

    /* ── Load configuration ───────────────────────────────────────────────── */
    TigerConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    strncpy(cfg.logDir, DEFAULT_LOG_DIR, PATH_MAX - 1);
    cfg.maxLogDays = DEFAULT_MAX_LOG_DAYS;

    if (parseConfig(configPath, &cfg) != 0) {
        fprintf(stderr, "  Hint: run '%s --init' to generate a starter config.\n",
                argv[0]);
        return EXIT_FAILURE;
    }

    /* Command-line overrides take precedence over config file. */
    if (overrideLog)  strncpy(cfg.logDir, overrideLog, PATH_MAX - 1);
    if (overrideDays) cfg.maxLogDays = overrideDays;

    if (overrideVerbose) cfg.verbose = 1;

    if (cfg.watchPathCount == 0) {
        fprintf(stderr, "tigerfile: no 'watch' entries in '%s'.\n", configPath);
        fprintf(stderr, "  Add at least:  watch = /path/to/monitor\n");
        return EXIT_FAILURE;
    }

    /* ── Initialise runtime context ───────────────────────────────────────── */
    memset(&gCtx, 0, sizeof(gCtx));
    gCtx.running    = 1;
    gCtx.maxLogDays = cfg.maxLogDays;
    memcpy(gCtx.logDir, cfg.logDir, PATH_MAX); gCtx.logDir[PATH_MAX-1] = 0;
    gCtx.verbose          = cfg.verbose;
    memcpy(gCtx.alertScript, cfg.alertScript, PATH_MAX);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-truncation"
    strncpy(gCtx.alertHost, cfg.alertHost, sizeof(gCtx.alertHost) - 1);
    strncpy(gCtx.alertPort, cfg.alertPort, sizeof(gCtx.alertPort) - 1);
#pragma GCC diagnostic pop
    /* Cache hostname once at startup. */
    if (gethostname(gCtx.hostName, sizeof(gCtx.hostName) - 1) != 0)
        strncpy(gCtx.hostName, "unknown", sizeof(gCtx.hostName) - 1);
    gCtx.noWatchPathCount = cfg.noWatchPathCount;
    for (int i = 0; i < cfg.noWatchPathCount; i++)
        memcpy(gCtx.noWatchPaths[i], cfg.noWatchPaths[i], PATH_MAX);

    signal(SIGINT,  handleSignal);
    signal(SIGTERM, handleSignal);

    /* Open today's log file before printing the banner so the path is known. */
    if (rotateLogIfNeeded() != 0)
        return EXIT_FAILURE;

    /* Create inotify instance. */
    gCtx.inotifyFd = inotify_init();
    if (gCtx.inotifyFd < 0) {
        perror("tigerfile: inotify_init");
        return EXIT_FAILURE;
    }

    printBanner();

    /* ── Register watches ─────────────────────────────────────────────────── */
    vout("%sConfig:%s  %s\n",   COLOR_BOLD, COLOR_RESET, configPath);
    vout("%sLog:   %s  %s\n",   COLOR_BOLD, COLOR_RESET, gCtx.logFilePath);
    if (gCtx.alertScript[0] != '\0')
        vout("%sAlerts:%s  %s  →  %s:%s\n", COLOR_BOLD, COLOR_RESET,
             gCtx.alertScript,
             gCtx.alertHost[0] ? gCtx.alertHost : "127.0.0.1",
             gCtx.alertPort[0] ? gCtx.alertPort : "5140");
    vout("\n");
    /* Show active exclusions. */
    if (gCtx.noWatchPathCount > 0) {
        vout("%sExclusions:%s\n", COLOR_BOLD, COLOR_RESET);
        for (int i = 0; i < gCtx.noWatchPathCount; i++)
            vout("  %s-%s Excluded:  %s%s%s\n",
                   COLOR_YELLOW, COLOR_RESET,
                   COLOR_DIM, gCtx.noWatchPaths[i], COLOR_RESET);
        vout("\n");
    }

    vout("%sRegistering watches:%s\n", COLOR_BOLD, COLOR_RESET);

    for (int i = 0; i < cfg.watchPathCount; i++) {
        struct stat st;
        if (stat(cfg.watchPaths[i], &st) != 0) {
            fprintf(stderr, "  tigerfile: cannot stat '%s': %s\n",
                    cfg.watchPaths[i], strerror(errno));
            continue;
        }
        if (S_ISDIR(st.st_mode))
            addDirectoryTree(cfg.watchPaths[i]);
        else
            addWatch(cfg.watchPaths[i]);
    }

    if (gCtx.watchCount == 0) {
        fprintf(stderr, "tigerfile: no valid paths to watch. Exiting.\n");
        close(gCtx.inotifyFd);
        return EXIT_FAILURE;
    }

    vout("\n%sMonitoring %d path(s).  Retention: %d days.  Ctrl+C to stop.%s\n\n",
           COLOR_CYAN, gCtx.watchCount, gCtx.maxLogDays, COLOR_RESET);

    vout("%-19s  %-12s  %-6s  %sPATH%s\n",
           "TIMESTAMP", "EVENT", "TYPE", COLOR_BOLD, COLOR_RESET);
    vout("%.19s  %.12s  %.6s  %s\n",
           "───────────────────", "────────────", "──────",
           "──────────────────────────────────────");

    /* ── Main event loop ──────────────────────────────────────────────────── */
    char eventBuf[EVENT_BUF_SIZE]
        __attribute__((aligned(__alignof__(struct inotify_event))));

    while (gCtx.running) {
        /*
         * Use select() with a 1-second timeout instead of blocking read().
         * This lets the signal handler's gCtx.running = 0 take effect
         * promptly when the user presses Ctrl+C.
         */
        fd_set         readFds;
        struct timeval timeout;

        FD_ZERO(&readFds);
        FD_SET(gCtx.inotifyFd, &readFds);
        timeout.tv_sec  = 1;
        timeout.tv_usec = 0;

        int ready = select(gCtx.inotifyFd + 1, &readFds, NULL, NULL, &timeout);

        if (ready < 0) {
            if (errno == EINTR) continue;   /* signal received — re-check running */
            perror("tigerfile: select");
            break;
        }

        if (ready == 0) continue;           /* timeout — loop back, check running  */

        ssize_t bytesRead = read(gCtx.inotifyFd, eventBuf, sizeof(eventBuf));

        if (bytesRead < 0) {
            if (errno == EINTR) continue;
            perror("tigerfile: read");
            break;
        }

        const char *ptr = eventBuf;
        const char *end = eventBuf + bytesRead;

        while (ptr < end) {
            const struct inotify_event *ev =
                (const struct inotify_event *)ptr;
            processEvent(ev);
            ptr += sizeof(struct inotify_event) + ev->len;
        }
    }

    /* ── Shutdown ─────────────────────────────────────────────────────────── */
    vout("\n%stigerfile stopped.  Total events captured: %ld%s\n\n",
           COLOR_CYAN, gCtx.eventCount, COLOR_RESET);

    if (gCtx.logFp) {
        fprintf(gCtx.logFp, "# tigerfile stopped — total events: %ld\n",
                gCtx.eventCount);
        fclose(gCtx.logFp);
    }

    close(gCtx.inotifyFd);
    return EXIT_SUCCESS;
}
