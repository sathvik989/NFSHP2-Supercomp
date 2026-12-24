/*
 * NFSHP2 on the PS5: the companion payload, nfshp2_log.elf (H151; the lead, 2026-12-15: "whenever i run the payload it
 * copies the game files (all at first, then only any updates we make), copies logs to usb when it detects i closed the
 * game. Notifications like copying, copy complete, log copy complete would be nice" - "for all the pkg names we install").
 *
 * Loaded once after the console starts, before any of the titles (as nfsprobe_log.elf was, ps5/probe). Plain file copies
 * and a look at whether a process still runs; no kernel access, no system settings, no other program's files:
 *   1. THE GAME'S FILES: /mnt/usb0/nfshp2/data -> /data/nfshp2/data by the stick's manifest.txt (ps5/game/make_manifest.py on
 *      the PC: size, CRC-32 and path a line): what is new or changed is copied and its CRC checked; a file the LAST manifest
 *      had and the new one has not is removed - only those, never anything it did not copy itself. The manifest is copied
 *      last: without it there the game says so and leaves. sync.txt on the stick says what was done.
 *   2. THE LOGS: every title writes its own to /data/nfshp2[_<title>]/logs (pid.txt: its process). When that process has
 *      ended - finished, crashed, closed from the PS button - they go to the stick's nfshp2/logs[_<title>] (the run before in
 *      prev/), with end.txt: how it ended. A run that was not copied (the console froze) is copied at the next start.
 * It runs until the console is switched off, or a file nfshp2/stop.txt is put on the stick. A second one leaves at once.
 * NFSHP2_TEST_ROOT (the PC build, ps5/game/test_log.sh): every path under that folder.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
static int g_test = 1;
#else
#include <sys/event.h>
#include <sys/time.h>
static int g_test = 0;
typedef struct {
    char unused[45];
    char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
#endif

static char R[512] = "";  /* the test's root; nothing on the console */
static char STICK[600], OURS[600], OWN[600];
static FILE *g_log;

static void say(const char *format, ...) {
    char line[700];
    va_list a;
    va_start(a, format);
    vsnprintf(line, sizeof line, format, a);
    va_end(a);
    printf("nfshp2_log: %s\n", line), fflush(stdout);
    if (g_log) {
        const time_t t = time(NULL);
        char when[32];
        strftime(when, sizeof when, "%H:%M:%S", localtime(&t));
        fprintf(g_log, "%s  %s\n", when, line), fflush(g_log);
    }
}
static void toast(const char *format, ...) {  /* a notification on the screen, and the line in the log */
    char line[400];
    va_list a;
    va_start(a, format);
    vsnprintf(line, sizeof line, format, a);
    va_end(a);
    say("[on screen] %s", line);
#ifndef __linux__
    notify_request_t req;
    memset(&req, 0, sizeof req);
    strncpy(req.message, line, sizeof req.message - 1);
    sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
#endif
}

static char ALIVE[700];
static void beat(void) {  /* alive.txt, every second: the titles and a second payload look at its time */
    static time_t last;
    if (time(NULL) == last) return;
    last = time(NULL);
    const int fd = open(ALIVE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    if (write(fd, "1\n", 2) < 0) {}
    close(fd);
}
static int there(const char *p) { struct stat st; return stat(p, &st) == 0; }
static void folders_of(const char *path) {  /* the folders above a file */
    char p[1200];
    snprintf(p, sizeof p, "%s", path);
    for (char *at = p + strlen(R) + 1; *at; ++at)
        if (*at == '/') *at = 0, mkdir(p, 0777), *at = '/';
}

static uint32_t g_crc[8][256];
static void crc_make(void) {
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        g_crc[0][i] = c;
    }
    for (int t = 1; t < 8; ++t)
        for (int i = 0; i < 256; ++i) g_crc[t][i] = g_crc[0][g_crc[t - 1][i] & 255] ^ (g_crc[t - 1][i] >> 8);
}
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) {
    c = ~c;
    for (; n >= 8; n -= 8, p += 8) {
        uint32_t a, b;
        memcpy(&a, p, 4), memcpy(&b, p + 4, 4);
        a ^= c;
        c = g_crc[7][a & 255] ^ g_crc[6][a >> 8 & 255] ^ g_crc[5][a >> 16 & 255] ^ g_crc[4][a >> 24] ^ g_crc[3][b & 255] ^ g_crc[2][b >> 8 & 255] ^
            g_crc[1][b >> 16 & 255] ^ g_crc[0][b >> 24];
    }
    while (n--) c = g_crc[0][(c ^ *p++) & 255] ^ (c >> 8);
    return ~c;
}

static uint8_t g_buffer[4 << 20];
typedef void (*progress_fn)(size_t bytes);
/* one file, under a .part name until it is whole; its CRC-32 in *sum; 0: copied */
static int copy(const char *from, const char *to, uint32_t *sum, progress_fn progress) {
    char part[1300];
    snprintf(part, sizeof part, "%s.part", to);
    const int in = open(from, O_RDONLY);
    if (in < 0) return -1;
    folders_of(to);
    const int out = open(part, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) return close(in), -1;
    uint32_t c = 0;
    ssize_t n;
    int bad = 0;
    while ((n = read(in, g_buffer, sizeof g_buffer)) > 0) {
        c = crc(c, g_buffer, (size_t)n);
        for (ssize_t at = 0; at < n && !bad;) {
            const ssize_t w = write(out, g_buffer + at, (size_t)(n - at));
            if (w <= 0) bad = 1;
            else at += w;
        }
        if (bad) break;
        if (progress) progress((size_t)n);
    }
    if (n < 0) bad = 1;
    if (fsync(out) != 0) bad = 1;
    close(in), close(out);
    if (bad || rename(part, to) != 0) return unlink(part), -1;
    if (sum) *sum = c;
    return 0;
}

/* --- 1. the game's files ------------------------------------------------------------------------------------------- */
typedef struct {
    unsigned long long size;
    uint32_t sum;
    char *path;
} item_t;
typedef struct {
    item_t *items;
    int count;
    unsigned long long bytes;
} manifest_t;
static int by_path(const void *a, const void *b) { return strcmp(((const item_t *)a)->path, ((const item_t *)b)->path); }
static int read_manifest(const char *file, manifest_t *m) {  /* "<size> <crc32 hex> <path>" a line, "end <files>" last */
    memset(m, 0, sizeof *m);
    FILE *f = fopen(file, "r");
    if (!f) return -1;
    char line[1200];
    int room = 0, whole = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long size;
        unsigned sum;
        int at = 0, n = 0;
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '#') continue;
        if (sscanf(line, "end %d", &n) == 1) { whole = n == m->count; break; }
        if (sscanf(line, "%llu %x %n", &size, &sum, &at) < 2 || !at || !line[at]) continue;
        if (line[at] == '/' || strstr(line + at, "..")) continue;  /* (only paths inside the data folder) */
        if (m->count == room) m->items = realloc(m->items, sizeof *m->items * (size_t)(room = room ? room * 2 : 1024));
        m->items[m->count++] = (item_t){size, sum, strdup(line + at)};
        m->bytes += size;
    }
    fclose(f);
    if (!whole) return -1;  /* (cut short: not to be trusted) */
    qsort(m->items, (size_t)m->count, sizeof *m->items, by_path);
    return 0;
}

static unsigned long long g_done, g_all;
static int g_told;
static void told(size_t bytes) {
    g_done += bytes, beat();
    const int quarter = g_all ? (int)(g_done * 4 / g_all) : 0;
    if (quarter > g_told && quarter < 4 && g_all > (256ull << 20)) g_told = quarter, toast("NFSHP2: copying the game files, %d %%", quarter * 25);
}

static void sync_data(void) {
    char from[900], to[900], mark[900], report[900];
    manifest_t now, was;
    snprintf(from, sizeof from, "%s/data/manifest.txt", STICK), snprintf(mark, sizeof mark, "%s/data/manifest.txt", OURS);
    snprintf(report, sizeof report, "%s/sync.txt", STICK);
    if (read_manifest(from, &now) != 0) {
        const int old = there(mark);
        toast(old ? "NFSHP2: no game files on the USB drive, keeping the ones copied before" : "NFSHP2: THE GAME FILES ARE NOT ON THE USB DRIVE (nfshp2/data/manifest.txt)");
        return;
    }
    const int had = read_manifest(mark, &was) == 0;
    const time_t start = time(NULL);
    char *need = calloc((size_t)now.count + 1, 1);
    int files = 0, removed = 0, failed = 0;
    g_all = g_done = 0, g_told = 0;
    for (int i = 0; i < now.count; ++i) {
        struct stat st;
        snprintf(to, sizeof to, "%s/data/%s", OURS, now.items[i].path);
        const item_t *old = had ? bsearch(&now.items[i], was.items, (size_t)was.count, sizeof *was.items, by_path) : NULL;
        const int same = old && old->sum == now.items[i].sum && old->size == now.items[i].size && stat(to, &st) == 0 && (unsigned long long)st.st_size == now.items[i].size;
        if (!same) need[i] = 1, ++files, g_all += now.items[i].size;
    }
    FILE *out = fopen(report, "w");
    if (out) fprintf(out, "the game's files, the USB drive -> the console's own drive: %d of %d to copy, %.1f MB\n", files, now.count, g_all / 1048576.0);
    struct statvfs space;
    if (files && statvfs(OURS, &space) == 0 && (unsigned long long)space.f_bavail * space.f_frsize < g_all + (2ull << 30)) {
        const double free_gb = (double)space.f_bavail * (double)space.f_frsize / 1073741824.0;
        toast("NFSHP2: NOT ENOUGH SPACE on the console: %.1f GB needed, %.1f GB free", g_all / 1073741824.0 + 2.0, free_gb);
        if (out) fprintf(out, "NOT DONE: %.1f GB free\n", free_gb), fclose(out);
        return;
    }
    if (files) {
        toast("NFSHP2: copying %s, %d files, %.0f MB", had ? "the updated game files" : "the game files", files, g_all / 1048576.0);
        unlink(mark);  /* (the game does not start on half a copy) */
    }
    for (int i = 0; i < now.count; ++i) {
        if (!need[i]) continue;
        uint32_t sum = 0;
        snprintf(from, sizeof from, "%s/data/%s", STICK, now.items[i].path), snprintf(to, sizeof to, "%s/data/%s", OURS, now.items[i].path);
        int ok = copy(from, to, &sum, told) == 0 && sum == now.items[i].sum;
        if (!ok) ok = copy(from, to, &sum, NULL) == 0 && sum == now.items[i].sum;  /* (once more) */
        if (!ok) ++failed, say("FAILED: %s (errno %d, sum %08x, the manifest's %08x)", now.items[i].path, errno, sum, now.items[i].sum);
        if (out) fprintf(out, "%s %s (%.1f MB)\n", ok ? "copied" : "FAILED", now.items[i].path, now.items[i].size / 1048576.0);
    }
    for (int i = 0; had && !failed && i < was.count; ++i)
        if (!bsearch(&was.items[i], now.items, (size_t)now.count, sizeof *now.items, by_path)) {
            snprintf(to, sizeof to, "%s/data/%s", OURS, was.items[i].path);
            if (unlink(to) == 0 && ++removed && out) fprintf(out, "removed %s\n", was.items[i].path);
        }
    const int seconds = (int)(time(NULL) - start);
    snprintf(from, sizeof from, "%s/data/manifest.txt", STICK);
    if (!failed && (files || removed || !had)) failed += copy(from, mark, NULL, NULL) != 0;
    /* the switches file, changed by hand on the stick: always the stick's */
    snprintf(from, sizeof from, "%s/data/launch.ini", STICK), snprintf(to, sizeof to, "%s/data/launch.ini", OURS);
    if (there(from)) copy(from, to, NULL, NULL);
    else unlink(to);
    if (out) {
        fprintf(out, "%s: %d copied, %d removed, %d failed, %d s\n", failed ? "NOT COMPLETE" : "complete", files - failed, removed, failed, seconds);
        fflush(out), fsync(fileno(out)), fclose(out);
    }
    if (failed) toast("NFSHP2: COPY FAILED for %d files - see nfshp2/sync.txt on the USB drive", failed);
    else if (files) toast("NFSHP2: copy complete (%d files, %.0f MB, %d s)", files, g_all / 1048576.0, seconds);
    else toast("NFSHP2: the game files are up to date");
    free(need);
}

/* --- 2. the logs --------------------------------------------------------------------------------------------------- */
typedef struct {
    const char *suffix, *name;
    int pid;           /* the run being watched; 0: none */
    time_t since;      /* its pid.txt's time */
    int status;        /* the process's end as the system gave it; -1: not known */
    int watched;       /* the payload saw it run */
    int tried, tries;  /* a run whose copy did not work: told once, tried again when the stick is (back) there, 3 times at most */
    int no_stick;
    char base[700];    /* (2026-12-24) the title's own folder where its pid.txt was found: /data/nfshp2[_<title>], else the package's
                          private space /user/download/PPSA20363/nfshp2[_<title>] (the release package could not make /data/nfshp2) */
} title_t;
static title_t g_titles[] = {{"", "NFSHP2 (PPSA20363)", 0, 0, -1, 0, 0, 0, 0}, {"_day", "NFSHP2 Day", 0, 0, -1, 0, 0, 0, 0}, {"_night", "NFSHP2 Night", 0, 0, -1, 0, 0, 0, 0}, {"_audit", "NFSHP2 Audit", 0, 0, -1, 0, 0, 0, 0}};
#define TITLES (int)(sizeof g_titles / sizeof g_titles[0])
static char ALT[600];  /* the package's /download0 seen from here */
static const char *folder_of(const title_t *t) {
    static char p[700];
    if (t->base[0]) return t->base;
    snprintf(p, sizeof p, "%s%s", OURS, t->suffix);
    return p;
}

static int each_file(const char *folder, void (*fn)(const char *path, const char *name, void *), void *context) {
    DIR *d = opendir(folder);
    if (!d) return 0;
    char names[512][128];
    int n = 0;
    const struct dirent *e;
    while (n < 512 && (e = readdir(d))) {
        char p[1200];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", folder, e->d_name);
        if (e->d_name[0] != '.' && strlen(e->d_name) < 128 && stat(p, &st) == 0 && S_ISREG(st.st_mode)) strcpy(names[n++], e->d_name);
    }
    closedir(d);
    for (int i = 0; i < n; ++i) {
        char p[1200];
        snprintf(p, sizeof p, "%s/%s", folder, names[i]);
        fn(p, names[i], context);
    }
    return n;
}
static void remove_one(const char *path, const char *name, void *c) { (void)name, (void)c, unlink(path); }
static void to_prev(const char *path, const char *name, void *folder) {
    char p[1200];
    snprintf(p, sizeof p, "%s/prev/%s", (const char *)folder, name);
    rename(path, p);
}
typedef struct {
    const char *to;
    time_t since;
    int files, failed;
    unsigned long long bytes;
} logs_t;
static void log_out(const char *path, const char *name, void *context) {
    logs_t *l = context;
    struct stat st;
    char to[1200];
    if (stat(path, &st) != 0 || st.st_mtime + 5 < l->since || !strcmp(name, "copied.txt")) return;  /* (an older run's) */
    snprintf(to, sizeof to, "%s/%s", l->to, name);
    if (copy(path, to, NULL, NULL) == 0) ++l->files, l->bytes += (unsigned long long)st.st_size;
    else ++l->failed, say("FAILED: %s", path);
}

/* the title's last mark (host/ps5.cpp title_copy_out): it came to its own end; the shell then kills it, as it does every
 * title it closes - boot 10's end.txt said "killed by the system" of two that had finished */
static int finished(const title_t *t) {
    char p[800], line[600];
    int found = 0;
    snprintf(p, sizeof p, "%s/logs/ps5_boot.txt", folder_of(t));
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) found = found || strstr(line, "the run's end") != NULL;
    fclose(f);
    return found;
}
static void ended_how(const title_t *t, char *out, size_t size) {
    if (t->status < 0 && t->watched) snprintf(out, size, "ended (the system did not say how)");
    else if (t->status < 0) snprintf(out, size, "ended while the payload was not watching (the console restarted, or the payload was not loaded)");
    else if (WIFSIGNALED(t->status) && WTERMSIG(t->status) == SIGKILL)
        snprintf(out, size, finished(t) ? "finished by itself, then closed by the home screen" : "closed before its end (the PS button, or it did not answer)");
    else if (WIFSIGNALED(t->status)) snprintf(out, size, "CRASHED: signal %d%s", WTERMSIG(t->status), WTERMSIG(t->status) == SIGSEGV ? " (SIGSEGV)" : WTERMSIG(t->status) == SIGABRT ? " (SIGABRT)" : "");
    else snprintf(out, size, "quit by itself, status %d", WEXITSTATUS(t->status));
}
/* (2026-12-24, the lead: the release package on the console read none of data/'s files - events, the cars' fit, the snow icon)
 * with the logs, what is in the title's own folder: every file under files/ (the copies that win over the package's own,
 * launch.cpp resolve), settings.ini and launch.ini - the list (path, size, time) and the two small files themselves */
static void list_tree(const char *folder, int depth, FILE *out) {
    DIR *d = opendir(folder);
    if (!d) return;
    const struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[1200];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s", folder, e->d_name);
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            fprintf(out, "%s/\n", p);
            if (depth < 8) list_tree(p, depth + 1, out);
        } else
            fprintf(out, "%s %lld %lld\n", p, (long long)st.st_size, (long long)st.st_mtime);
    }
    closedir(d);
}
static void copy_small(const char *from, const char *to) {
    FILE *in = fopen(from, "rb");
    if (!in) return;
    FILE *out = fopen(to, "wb");
    if (out) {
        char b[4096];
        size_t n;
        while ((n = fread(b, 1, sizeof b, in)) > 0) fwrite(b, 1, n, out);
        fflush(out), fsync(fileno(out)), fclose(out);
    }
    fclose(in);
}
static void copy_folder_state(title_t *t, const char *stick) {
    char ours[700], p[800], q[800];
    snprintf(ours, sizeof ours, "%s", folder_of(t));
    snprintf(q, sizeof q, "%s/folder_list.txt", stick);
    FILE *out = fopen(q, "w");
    if (out) {
        fprintf(out, "# %s's folder on the console: every file (path, bytes, time); files/ holds the copies that win over the package's\n", ours);
        list_tree(ours, 0, out);
        fflush(out), fsync(fileno(out)), fclose(out);
    }
    snprintf(p, sizeof p, "%s/settings.ini", ours), snprintf(q, sizeof q, "%s/console_settings.ini", stick), copy_small(p, q);
    snprintf(p, sizeof p, "%s/launch.ini", ours), snprintf(q, sizeof q, "%s/console_launch.ini", stick), copy_small(p, q);
    snprintf(p, sizeof p, "%s/data/launch.ini", ours), snprintf(q, sizeof q, "%s/console_data_launch.ini", stick), copy_small(p, q);
}

static void copy_logs(title_t *t) {
    char ours[700], telemetry[700], stick[700], prev[720], p[800], how[200];
    snprintf(ours, sizeof ours, "%s/logs", folder_of(t)), snprintf(telemetry, sizeof telemetry, "%s/telemetry", folder_of(t));
    snprintf(stick, sizeof stick, "%s/logs%s", STICK, t->suffix), snprintf(prev, sizeof prev, "%s/prev", stick);
    ended_how(t, how, sizeof how);
    if (!there(STICK)) {  /* (no stick: kept, tried again at the next start) */
        toast("%s closed, but the USB drive is not there: its logs stay on the console until it is", t->name);
        t->tried = t->pid, t->no_stick = 1;
        return;
    }
    toast("%s closed, copying its logs", t->name);
    mkdir(stick, 0777), mkdir(prev, 0777);
    each_file(prev, remove_one, NULL), each_file(stick, to_prev, stick);
    logs_t l = {stick, t->since, 0, 0, 0};
    each_file(ours, log_out, &l), each_file(telemetry, log_out, &l);
    copy_folder_state(t, stick);
    snprintf(p, sizeof p, "%s/end.txt", stick);
    FILE *f = fopen(p, "w");
    if (f) {
        fprintf(f, "%s (process %d): %s\n%d files, %llu bytes copied, %d failed\n", t->name, t->pid, how, l.files, l.bytes, l.failed);
        fflush(f), fsync(fileno(f)), fclose(f);
    }
    snprintf(p, sizeof p, "%s/copied.txt", ours);  /* (this run is done with) */
    if (!l.failed && (f = fopen(p, "w"))) fprintf(f, "%d %lld\n", t->pid, (long long)t->since), fclose(f);
    t->no_stick = 0;
    if (l.failed) t->tries = t->tried == t->pid ? t->tries + 1 : 1, t->tried = t->pid;
    if (l.failed) toast("%s: LOG COPY FAILED for %d files", t->name, l.failed);
    else toast("%s: log copy complete (%d files, %.1f MB)", t->name, l.files, l.bytes / 1048576.0);
}

static int runs(int pid) { return kill(pid, 0) == 0 || errno == EPERM; }
static void look(title_t *t, int queue, int first) {
    char p[800];
    struct stat st;
    int pid = 0;
    if (!t->pid) {
        t->base[0] = 0;
        snprintf(p, sizeof p, "%s%s/logs/pid.txt", OURS, t->suffix);
        if (stat(p, &st) != 0) {
            snprintf(p, sizeof p, "%s%s/logs/pid.txt", ALT, t->suffix);
            if (stat(p, &st) != 0) return;
            snprintf(t->base, sizeof t->base, "%s%s", ALT, t->suffix);
        }
        FILE *f = fopen(p, "r");
        if (!f) return;
        const int got = fscanf(f, "%d", &pid);
        fclose(f);
        if (got != 1 || pid <= 1) return;
        int done = 0;
        long long done_at = 0;
        snprintf(p, sizeof p, "%s/logs/copied.txt", folder_of(t));
        if ((f = fopen(p, "r"))) {
            if (fscanf(f, "%d %lld", &done, &done_at) != 2) done = 0;
            fclose(f);
        }
        if (done == pid && done_at == (long long)st.st_mtime) return;
        if (t->tried == pid && (t->no_stick ? !there(STICK) : t->tries >= 3)) return;
        t->pid = pid, t->since = st.st_mtime, t->status = -1, t->watched = 0;
        /* a number left by an earlier start of the console may be another program's now: a live title writes its log every 5 s */
        snprintf(p, sizeof p, "%s/logs/ps5_log.txt", folder_of(t));
        const int fresh = time(NULL) - t->since < 30 || (stat(p, &st) == 0 && time(NULL) - st.st_mtime < 30);
        if (!runs(pid) || (first && !fresh)) {
            copy_logs(t), t->pid = 0;
            return;
        }
        say("%s runs (process %d)", t->name, pid), t->watched = 1;
#ifndef __linux__
        struct kevent e;
        EV_SET(&e, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, t);
        if (kevent(queue, &e, 1, NULL, 0, NULL) != 0) say("%s: the system will not say how it ends (errno %d)", t->name, errno);
#else
        (void)queue;
#endif
        return;
    }
    if (!runs(t->pid)) {
        sleep(1);  /* (its last writes) */
        copy_logs(t), t->pid = 0;
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    const char *root = getenv("NFSHP2_TEST_ROOT");
    if (g_test && !root) return fprintf(stderr, "NFSHP2_TEST_ROOT=<folder>\n"), 2;
    if (g_test) snprintf(R, sizeof R, "%s", root);
    snprintf(STICK, sizeof STICK, "%s/mnt/usb0/nfshp2", R), snprintf(OURS, sizeof OURS, "%s/data/nfshp2", R), snprintf(OWN, sizeof OWN, "%s/data/nfshp2_log", R);
    snprintf(ALT, sizeof ALT, "%s/user/download/PPSA20363/nfshp2", R);
    crc_make();
    mkdir(OURS, 0777), mkdir(OWN, 0777);
    char p[700];
    struct stat st;
    snprintf(ALIVE, sizeof ALIVE, "%s/alive.txt", OWN);
    if (stat(ALIVE, &st) == 0 && time(NULL) - st.st_mtime < 10) {
        toast("NFSHP2: the log payload is running already");
        return 0;
    }
    snprintf(p, sizeof p, "%s/payload.txt", OWN);
    g_log = fopen(p, "w");
    say("started, process %d", (int)getpid()), beat();
    int queue = -1;
#ifndef __linux__
    queue = kqueue();
#endif
    for (int i = 0; i < TITLES; ++i) look(&g_titles[i], queue, 1);  /* (a run the last time left) */
    sync_data();
    {   /* (2026-12-24) what is there: the folders a title's own files can be in, to the stick (elf_found.txt) */
        char q[700];
        snprintf(q, sizeof q, "%s/elf_found.txt", STICK);
        FILE *out = fopen(q, "w");
        if (out) {
            const char *const places[] = {"/data", "/user/download", "/user/download/PPSA20363", "/user/download/PPSA20363/nfshp2", "/user/download/PPSA20363/nfshp2/logs", "/data/nfshp2", "/data/nfshp2/logs"};
            for (int i = 0; i < (int)(sizeof places / sizeof places[0]); ++i) {
                char where[700];
                snprintf(where, sizeof where, "%s%s", R, places[i]);
                fprintf(out, "== %s\n", where);
                DIR *d = opendir(where);
                if (!d) { fprintf(out, "   (cannot open: %s)\n", strerror(errno)); continue; }
                const struct dirent *e;
                int n = 0;
                while ((e = readdir(d)) && n < 200)
                    if (e->d_name[0] != '.') fprintf(out, "   %s\n", e->d_name), ++n;
                closedir(d);
            }
            fflush(out), fsync(fileno(out)), fclose(out);
        }
    }
    snprintf(p, sizeof p, "%s/stop.txt", STICK);
    while (!there(p)) {
        beat();
#ifndef __linux__
        struct kevent e;
        const struct timespec none = {0, 0};
        while (queue >= 0 && kevent(queue, NULL, 0, &e, 1, &none) == 1)
            if (e.filter == EVFILT_PROC && e.udata) ((title_t *)e.udata)->status = (int)e.data;
#endif
        for (int i = 0; i < TITLES; ++i) look(&g_titles[i], queue, 0);
        sleep(1);
    }
    toast("NFSHP2: the log payload ends");
    unlink(ALIVE);
    return 0;
}
