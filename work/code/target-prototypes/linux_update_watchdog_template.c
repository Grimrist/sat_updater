/*
 * Linux update-chain watchdog template for an embedded payload computer.
 *
 * Intended role:
 *   - Own /dev/watchdog from userspace.
 *   - Feed the hardware watchdog only when update-chain health checks pass.
 *   - Allow the bootloader/OBC to recover by reset or rollback when checks fail.
 *
 * This is a template, not flight code. Replace the marker-file checks with
 * real OBC/COM, updater, bootloader, telemetry, and power/thermal interfaces.
 *
 * Example build:
 *   gcc -std=c11 -Wall -Wextra -O2 -o update-watchdog \
 *       work/code/target-prototypes/linux_update_watchdog_template.c
 *
 * Example dry run:
 *   ./update-watchdog --dry-run --state-dir /run/sat-update
 *
 * Example production-ish run:
 *   sudo ./update-watchdog --device /dev/watchdog --timeout 45 --interval 10
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/watchdog.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#ifndef ST_RDONLY
#define ST_RDONLY 1
#endif

enum update_phase {
    PHASE_NORMAL,
    PHASE_DOWNLOAD,
    PHASE_VERIFY,
    PHASE_INSTALL,
    PHASE_FIRST_BOOT,
    PHASE_ROLLBACK,
    PHASE_SAFE_MODE,
    PHASE_UNKNOWN
};

struct config {
    const char *watchdog_device;
    const char *state_dir;
    int watchdog_timeout_sec;
    int feed_interval_sec;
    int heartbeat_max_age_sec;
    unsigned long min_free_kib;
    bool dry_run;
    bool magic_close_on_exit;
};

struct update_context {
    enum update_phase phase;
    char active_slot[32];
    char expected_slot[32];
    char version[64];
    char expected_version[64];
    bool update_pending;
};

struct health_report {
    bool updater_state_ok;
    bool obc_heartbeat_ok;
    bool telemetry_ok;
    bool storage_ok;
    bool slot_ok;
    bool version_ok;
    bool phase_ok;
};

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int signo)
{
    (void)signo;
    g_stop = 1;
}

static void usage(const char *argv0)
{
    fprintf(stderr,
            "Usage: %s [options]\n"
            "\n"
            "Options:\n"
            "  --device PATH        Watchdog device, default /dev/watchdog\n"
            "  --state-dir PATH     Update state directory, default /run/sat-update\n"
            "  --timeout SEC        Hardware watchdog timeout, default 45\n"
            "  --interval SEC       Feed interval, default 10\n"
            "  --heartbeat-age SEC  Max OBC heartbeat age, default 30\n"
            "  --min-free-kib KIB   Minimum free KiB in state filesystem, default 16384\n"
            "  --dry-run            Do not open or feed /dev/watchdog\n"
            "  --magic-close        Try to disarm watchdog on clean exit if driver supports it\n"
            "  --help               Show this help\n",
            argv0);
}

static bool parse_int_arg(const char *s, int *out)
{
    char *end = NULL;
    long value;

    errno = 0;
    value = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || value <= 0 || value > INT_MAX) {
        return false;
    }

    *out = (int)value;
    return true;
}

static bool parse_ulong_arg(const char *s, unsigned long *out)
{
    char *end = NULL;
    unsigned long value;

    errno = 0;
    value = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        return false;
    }

    *out = value;
    return true;
}

static bool parse_args(int argc, char **argv, struct config *cfg)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
            cfg->watchdog_device = argv[++i];
        } else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
            cfg->state_dir = argv[++i];
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            if (!parse_int_arg(argv[++i], &cfg->watchdog_timeout_sec)) {
                return false;
            }
        } else if (strcmp(argv[i], "--interval") == 0 && i + 1 < argc) {
            if (!parse_int_arg(argv[++i], &cfg->feed_interval_sec)) {
                return false;
            }
        } else if (strcmp(argv[i], "--heartbeat-age") == 0 && i + 1 < argc) {
            if (!parse_int_arg(argv[++i], &cfg->heartbeat_max_age_sec)) {
                return false;
            }
        } else if (strcmp(argv[i], "--min-free-kib") == 0 && i + 1 < argc) {
            if (!parse_ulong_arg(argv[++i], &cfg->min_free_kib)) {
                return false;
            }
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            cfg->dry_run = true;
        } else if (strcmp(argv[i], "--magic-close") == 0) {
            cfg->magic_close_on_exit = true;
        } else if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            exit(EXIT_SUCCESS);
        } else {
            return false;
        }
    }

    return cfg->feed_interval_sec < cfg->watchdog_timeout_sec;
}

static int join_path(char *out, size_t out_size, const char *dir, const char *name)
{
    int written = snprintf(out, out_size, "%s/%s", dir, name);
    if (written < 0 || (size_t)written >= out_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

static bool read_first_line(const char *path, char *out, size_t out_size)
{
    FILE *fp;
    size_t len;

    if (out_size == 0) {
        return false;
    }
    out[0] = '\0';

    fp = fopen(path, "r");
    if (fp == NULL) {
        return false;
    }

    if (fgets(out, (int)out_size, fp) == NULL) {
        fclose(fp);
        return false;
    }
    fclose(fp);

    len = strcspn(out, "\r\n");
    out[len] = '\0';
    return len > 0;
}

static bool read_state_line(const struct config *cfg, const char *name,
                            char *out, size_t out_size)
{
    char path[PATH_MAX];

    if (join_path(path, sizeof(path), cfg->state_dir, name) != 0) {
        return false;
    }
    return read_first_line(path, out, out_size);
}

static bool marker_exists(const struct config *cfg, const char *name)
{
    char path[PATH_MAX];

    if (join_path(path, sizeof(path), cfg->state_dir, name) != 0) {
        return false;
    }
    return access(path, F_OK) == 0;
}

static bool marker_recent(const struct config *cfg, const char *name, int max_age_sec)
{
    char path[PATH_MAX];
    struct stat st;
    struct timespec now;
    time_t age;

    if (join_path(path, sizeof(path), cfg->state_dir, name) != 0) {
        return false;
    }
    if (stat(path, &st) != 0) {
        return false;
    }
    if (clock_gettime(CLOCK_REALTIME, &now) != 0) {
        return false;
    }

    age = now.tv_sec - st.st_mtime;
    return age >= 0 && age <= max_age_sec;
}

static enum update_phase parse_phase(const char *s)
{
    if (strcmp(s, "normal") == 0) {
        return PHASE_NORMAL;
    }
    if (strcmp(s, "download") == 0) {
        return PHASE_DOWNLOAD;
    }
    if (strcmp(s, "verify") == 0) {
        return PHASE_VERIFY;
    }
    if (strcmp(s, "install") == 0) {
        return PHASE_INSTALL;
    }
    if (strcmp(s, "first_boot") == 0) {
        return PHASE_FIRST_BOOT;
    }
    if (strcmp(s, "rollback") == 0) {
        return PHASE_ROLLBACK;
    }
    if (strcmp(s, "safe_mode") == 0) {
        return PHASE_SAFE_MODE;
    }
    return PHASE_UNKNOWN;
}

static const char *phase_name(enum update_phase phase)
{
    switch (phase) {
    case PHASE_NORMAL:
        return "normal";
    case PHASE_DOWNLOAD:
        return "download";
    case PHASE_VERIFY:
        return "verify";
    case PHASE_INSTALL:
        return "install";
    case PHASE_FIRST_BOOT:
        return "first_boot";
    case PHASE_ROLLBACK:
        return "rollback";
    case PHASE_SAFE_MODE:
        return "safe_mode";
    default:
        return "unknown";
    }
}

static struct update_context load_update_context(const struct config *cfg)
{
    struct update_context ctx;
    char phase[32];

    memset(&ctx, 0, sizeof(ctx));
    ctx.phase = PHASE_UNKNOWN;

    if (read_state_line(cfg, "phase", phase, sizeof(phase))) {
        ctx.phase = parse_phase(phase);
    }
    read_state_line(cfg, "active_slot", ctx.active_slot, sizeof(ctx.active_slot));
    read_state_line(cfg, "expected_slot", ctx.expected_slot, sizeof(ctx.expected_slot));
    read_state_line(cfg, "version", ctx.version, sizeof(ctx.version));
    read_state_line(cfg, "expected_version", ctx.expected_version,
                    sizeof(ctx.expected_version));
    ctx.update_pending = marker_exists(cfg, "update_pending");

    return ctx;
}

static bool filesystem_has_margin(const struct config *cfg)
{
    struct statvfs vfs;
    unsigned long free_kib;

    if (statvfs(cfg->state_dir, &vfs) != 0) {
        return false;
    }
    if ((vfs.f_flag & ST_RDONLY) != 0) {
        return false;
    }

    free_kib = (unsigned long)((uint64_t)vfs.f_bavail * vfs.f_frsize / 1024U);
    return free_kib >= cfg->min_free_kib;
}

static bool update_phase_allows_feeding(enum update_phase phase)
{
    switch (phase) {
    case PHASE_NORMAL:
    case PHASE_DOWNLOAD:
    case PHASE_VERIFY:
    case PHASE_INSTALL:
    case PHASE_FIRST_BOOT:
    case PHASE_ROLLBACK:
    case PHASE_SAFE_MODE:
        return true;
    case PHASE_UNKNOWN:
    default:
        return false;
    }
}

static bool slot_matches_context(const struct update_context *ctx)
{
    if (ctx->expected_slot[0] == '\0') {
        return true;
    }
    return strcmp(ctx->active_slot, ctx->expected_slot) == 0;
}

static bool version_matches_context(const struct update_context *ctx)
{
    if (ctx->expected_version[0] == '\0') {
        return true;
    }
    return strcmp(ctx->version, ctx->expected_version) == 0;
}

static bool first_boot_health_ok(const struct config *cfg)
{
    /*
     * Template first-boot gate.
     *
     * In a real system, replace this with checks such as:
     *   - updater verified the signed manifest and security counter
     *   - payload app entered a known operational or intentionally-disabled mode
     *   - OBC/COM status packet round-trip succeeded
     *   - bootloader says candidate slot is still in probation
     */
    return marker_exists(cfg, "first_boot_validated");
}

static struct health_report evaluate_health(const struct config *cfg,
                                            const struct update_context *ctx)
{
    struct health_report h;

    memset(&h, 0, sizeof(h));
    h.updater_state_ok = marker_exists(cfg, "updater_ready");
    h.obc_heartbeat_ok = marker_recent(cfg, "obc_heartbeat",
                                       cfg->heartbeat_max_age_sec);
    h.telemetry_ok = marker_recent(cfg, "telemetry_heartbeat",
                                   cfg->heartbeat_max_age_sec);
    h.storage_ok = filesystem_has_margin(cfg);
    h.slot_ok = slot_matches_context(ctx);
    h.version_ok = version_matches_context(ctx);
    h.phase_ok = update_phase_allows_feeding(ctx->phase);

    if (ctx->phase == PHASE_FIRST_BOOT) {
        h.version_ok = h.version_ok && first_boot_health_ok(cfg);
    }

    /*
     * During a rollback, expected_slot/version may intentionally lag while the
     * bootloader converges. Keep the hardware watchdog alive if OBC, telemetry,
     * updater state, and storage are healthy enough to complete rollback.
     */
    if (ctx->phase == PHASE_ROLLBACK) {
        h.slot_ok = true;
        h.version_ok = true;
    }

    return h;
}

static bool health_is_good(const struct health_report *h)
{
    return h->updater_state_ok &&
           h->obc_heartbeat_ok &&
           h->telemetry_ok &&
           h->storage_ok &&
           h->slot_ok &&
           h->version_ok &&
           h->phase_ok;
}

static void log_health(const struct update_context *ctx,
                       const struct health_report *h)
{
    fprintf(stderr,
            "phase=%s pending=%d slot=%s expected_slot=%s version=%s "
            "expected_version=%s health={updater=%d obc=%d tlm=%d storage=%d "
            "slot=%d version=%d phase=%d}\n",
            phase_name(ctx->phase),
            ctx->update_pending ? 1 : 0,
            ctx->active_slot[0] ? ctx->active_slot : "-",
            ctx->expected_slot[0] ? ctx->expected_slot : "-",
            ctx->version[0] ? ctx->version : "-",
            ctx->expected_version[0] ? ctx->expected_version : "-",
            h->updater_state_ok ? 1 : 0,
            h->obc_heartbeat_ok ? 1 : 0,
            h->telemetry_ok ? 1 : 0,
            h->storage_ok ? 1 : 0,
            h->slot_ok ? 1 : 0,
            h->version_ok ? 1 : 0,
            h->phase_ok ? 1 : 0);
}

static int open_watchdog(const struct config *cfg)
{
    int fd;
    int timeout;

    if (cfg->dry_run) {
        fprintf(stderr, "dry-run: not opening %s\n", cfg->watchdog_device);
        return -1;
    }

    fd = open(cfg->watchdog_device, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        perror("open watchdog");
        return -1;
    }

    timeout = cfg->watchdog_timeout_sec;
    if (ioctl(fd, WDIOC_SETTIMEOUT, &timeout) == 0) {
        fprintf(stderr, "watchdog timeout set to %d seconds\n", timeout);
    } else {
        perror("WDIOC_SETTIMEOUT");
        fprintf(stderr, "continuing with driver default watchdog timeout\n");
    }

    return fd;
}

static bool feed_watchdog(int fd, bool dry_run)
{
    if (dry_run) {
        fprintf(stderr, "dry-run: would feed watchdog\n");
        return true;
    }

    if (ioctl(fd, WDIOC_KEEPALIVE, 0) == 0) {
        return true;
    }

    perror("WDIOC_KEEPALIVE");
    return false;
}

static void sleep_seconds(int seconds)
{
    struct timespec req;

    req.tv_sec = seconds;
    req.tv_nsec = 0;

    while (!g_stop && nanosleep(&req, &req) != 0) {
        if (errno != EINTR) {
            return;
        }
    }
}

int main(int argc, char **argv)
{
    struct config cfg = {
        .watchdog_device = "/dev/watchdog",
        .state_dir = "/run/sat-update",
        .watchdog_timeout_sec = 45,
        .feed_interval_sec = 10,
        .heartbeat_max_age_sec = 30,
        .min_free_kib = 16384,
        .dry_run = false,
        .magic_close_on_exit = false,
    };
    int watchdog_fd;
    struct sigaction sa;

    if (!parse_args(argc, argv, &cfg)) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    watchdog_fd = open_watchdog(&cfg);
    if (!cfg.dry_run && watchdog_fd < 0) {
        return EXIT_FAILURE;
    }

    while (!g_stop) {
        struct update_context ctx = load_update_context(&cfg);
        struct health_report h = evaluate_health(&cfg, &ctx);

        log_health(&ctx, &h);

        if (health_is_good(&h)) {
            if (!feed_watchdog(watchdog_fd, cfg.dry_run)) {
                break;
            }
        } else {
            /*
             * Do not feed the hardware watchdog.
             *
             * This is intentional: the bootloader/OBC recovery path should now
             * reset the payload computer, count the failed boot/update attempt,
             * and eventually fall back to a known-good slot or safe mode.
             */
            fprintf(stderr, "health gate failed; withholding watchdog keepalive\n");
        }

        sleep_seconds(cfg.feed_interval_sec);
    }

    if (!cfg.dry_run && watchdog_fd >= 0) {
        if (cfg.magic_close_on_exit) {
            /*
             * Many production systems should avoid this and use nowayout.
             * It is useful during lab testing to avoid surprise resets.
             */
            (void)write(watchdog_fd, "V", 1);
        }
        close(watchdog_fd);
    }

    return EXIT_SUCCESS;
}
