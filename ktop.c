/*
 * ktop - a small htop-style dashboard for headless Linux servers.
 *
 * CPU, memory, processes and (only when one is present) GPUs. No curses, no
 * threads, no child processes: /proc and /sys are read directly, NVIDIA GPUs
 * are queried through libnvidia-ml (loaded at run time, only if the driver is
 * there), AMD GPUs through amdgpu sysfs, and the screen is drawn with plain
 * ANSI escapes, rewriting only the cells that changed.
 *
 * Build: make            (or: make static, for a self-contained binary without NVIDIA support)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#ifndef NO_NVML
#include <dlfcn.h>
#endif

#define VERSION "2.1.0"

#define MAX_CPUS 1024
#define MAX_GPUS 32
#define MAX_GPU_PROCS 128
#define HISTORY 600
#define MIN_W 40
#define MIN_H 12
#define MAX_W 1000
#define MAX_H 500
#define MIN_DELAY 0.2
#define MAX_DELAY 3600.0

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

/* Read a whole (pseudo) file into buf, always NUL terminated. Returns length or -1. */
static ssize_t read_fd(int fd, char *buf, size_t cap)
{
    size_t len = 0;
    while (len + 1 < cap) {
        ssize_t n = pread(fd, buf + len, cap - 1 - len, (off_t)len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            break;
        len += (size_t)n;
    }
    buf[len] = '\0';
    return (ssize_t)len;
}

static ssize_t read_file(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        buf[0] = '\0';
        return -1;
    }
    ssize_t n = read_fd(fd, buf, cap);
    close(fd);
    if (n < 0)
        buf[0] = '\0';
    return n;
}

static int read_ll(const char *path, long long *out)
{
    char buf[64], *end;
    if (read_file(path, buf, sizeof buf) <= 0)
        return 0;
    errno = 0;
    long long v = strtoll(buf, &end, 10);
    if (end == buf || errno)
        return 0;
    *out = v;
    return 1;
}

static void rstrip(char *s)
{
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1]))
        s[--n] = '\0';
}

/* Text from the system goes to the terminal: never let it carry control or escape bytes. */
static void sanitize(char *s)
{
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '\t' || c == '\n')
            *s = ' ';
        else if (c < 0x20 || c >= 0x7f)
            *s = '?';
    }
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    size_t n = strnlen(src, cap - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static double mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static double clamp01(double v)
{
    return v > 0 ? (v < 1 ? v : 1) : 0;
}

/* htop-style compact size: 512B, 6.22G, 31.0G. Negative means unknown. */
static const char *human(double bytes, char *out, size_t cap)
{
    static const char units[] = "BKMGTP";
    int u = 0;
    if (bytes < 0) {
        snprintf(out, cap, "n/a");
        return out;
    }
    /* The thresholds sit where rounding would otherwise print "1024K" or "100.0G". */
    while (bytes >= 1023.5 && u < 5) {
        bytes /= 1024;
        u++;
    }
    int prec = u == 0 || bytes >= 99.95 ? 0 : bytes >= 9.995 ? 1 : 2;
    snprintf(out, cap, "%.*f%c", prec, bytes, units[u]);
    return out;
}

static void fmt_uptime(double seconds, char *out, size_t cap)
{
    unsigned long long s = seconds > 0 ? (unsigned long long)seconds : 0;
    unsigned long long d = s / 86400, h = s / 3600 % 24, m = s / 60 % 60;
    if (d)
        snprintf(out, cap, "%llu day%s, %02llu:%02llu:%02llu", d, d == 1 ? "" : "s", h, m, s % 60);
    else
        snprintf(out, cap, "%02llu:%02llu:%02llu", h, m, s % 60);
}

/* ------------------------------------------------------------------------- */
/* CPU and memory                                                            */
/* ------------------------------------------------------------------------- */

typedef struct {
    unsigned long long f[8]; /* user nice system idle iowait irq softirq steal */
} CpuTicks;

typedef struct {
    double user, nice, sys, steal;
} CpuUse;

typedef struct {
    unsigned long long total, used, buffers, cache, avail, swap_total, swap_used; /* KiB */
} Mem;

static double cpu_total(const CpuUse *u)
{
    return clamp01(u->user + u->nice + u->sys + u->steal);
}

static CpuUse cpu_use(const CpuTicks *prev, const CpuTicks *cur)
{
    CpuUse u = {0, 0, 0, 0};
    unsigned long long d[8], tot = 0;
    for (int i = 0; i < 8; i++) {
        d[i] = cur->f[i] > prev->f[i] ? cur->f[i] - prev->f[i] : 0; /* counters can step back */
        tot += d[i];
    }
    if (!tot)
        return u;
    u.user = (double)d[0] / (double)tot;
    u.nice = (double)d[1] / (double)tot;
    u.sys = (double)(d[2] + d[5] + d[6]) / (double)tot;
    u.steal = (double)d[7] / (double)tot;
    return u;
}

/*
 * Parse the "cpu" lines of /proc/stat. cores[] and ids[] receive the online CPUs
 * in file order; returns how many there are.
 */
static int parse_stat(const char *text, CpuTicks *total, CpuTicks *cores, int *ids, int max)
{
    int n = 0;
    memset(total, 0, sizeof *total);
    for (const char *p = text; p && !strncmp(p, "cpu", 3); p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        const char *q = p + 3;
        int id = -1;
        if (isdigit((unsigned char)*q)) {
            char *end;
            id = (int)strtol(q, &end, 10);
            q = end;
        }
        CpuTicks t = {{0}};
        for (int i = 0; i < 8; i++) {
            while (*q == ' ')
                q++;
            if (!isdigit((unsigned char)*q))
                break;
            char *end;
            t.f[i] = strtoull(q, &end, 10);
            q = end;
        }
        if (id < 0) {
            *total = t;
        } else if (n < max) {
            cores[n] = t;
            ids[n++] = id;
        }
    }
    return n;
}

static unsigned long long meminfo_field(const char *text, const char *key)
{
    size_t k = strlen(key);
    for (const char *p = text; p; p = strchr(p, '\n'), p = p ? p + 1 : NULL)
        if (!strncmp(p, key, k) && p[k] == ':')
            return strtoull(p + k + 1, NULL, 10);
    return 0;
}

static unsigned long long sub0(unsigned long long a, unsigned long long b)
{
    return a > b ? a - b : 0;
}

static Mem parse_meminfo(const char *text)
{
    Mem m;
    unsigned long long free_ = meminfo_field(text, "MemFree");
    m.total = meminfo_field(text, "MemTotal");
    m.buffers = meminfo_field(text, "Buffers");
    /* Same accounting as htop: reclaimable slab counts as cache, shmem as used. */
    m.cache = sub0(meminfo_field(text, "Cached") + meminfo_field(text, "SReclaimable"),
                   meminfo_field(text, "Shmem"));
    m.used = sub0(m.total, free_ + m.buffers + m.cache);
    m.avail = meminfo_field(text, "MemAvailable");
    if (!m.avail)
        m.avail = free_;
    m.swap_total = meminfo_field(text, "SwapTotal");
    m.swap_used = sub0(m.swap_total, meminfo_field(text, "SwapFree") + meminfo_field(text, "SwapCached"));
    return m;
}

static void parse_os_name(const char *text, char *out, size_t cap)
{
    copy_str(out, cap, "Linux");
    for (const char *p = text; p; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        if (strncmp(p, "PRETTY_NAME=", 12))
            continue;
        p += 12;
        if (*p == '"' || *p == '\'')
            p++;
        size_t n = strcspn(p, "\"'\n");
        snprintf(out, cap, "%.*s", (int)n, p);
        sanitize(out);
        return;
    }
}

static void remove_all(char *s, const char *junk)
{
    size_t k = strlen(junk);
    char *p;
    while ((p = strstr(s, junk)))
        memmove(p, p + k, strlen(p + k) + 1);
}

static void parse_cpu_model(const char *text, char *out, size_t cap)
{
    static const char *const keys[] = {"model name", "Hardware", "cpu model"};
    out[0] = '\0';
    for (const char *p = text; p && !out[0]; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
            if (strncasecmp(p, keys[i], strlen(keys[i])))
                continue;
            const char *c = p + strcspn(p, ":\n");
            if (*c == ':')
                snprintf(out, cap, "%.*s", (int)strcspn(c + 1, "\n"), c + 1);
            break;
        }
    }
    char *at = strstr(out, " @ ");
    if (at)
        *at = '\0';
    static const char *const junk[] = {"(R)", "(TM)", "(tm)", " CPU", " Processor"};
    for (size_t i = 0; i < sizeof junk / sizeof *junk; i++)
        remove_all(out, junk[i]);
    sanitize(out);
    /* collapse runs of spaces and trim */
    char *w = out;
    for (const char *r = out; *r; r++)
        if (*r != ' ' || (w != out && w[-1] != ' '))
            *w++ = *r;
    *w = '\0';
    rstrip(out);
    if (!out[0])
        copy_str(out, cap, "CPU");
}

/* Path of the package temperature sensor, or "" if there is none. */
static void find_cpu_temp(const char *root, char *out, size_t cap)
{
    static const char *const wanted[] = {"coretemp", "k10temp", "zenpower", "cpu_thermal", "soc_thermal"};
    int best = -1;
    out[0] = '\0';
    DIR *d = opendir(root);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d))) {
        int num;
        if (sscanf(e->d_name, "hwmon%d", &num) != 1 || (best >= 0 && num > best))
            continue;
        char path[512], name[64];
        snprintf(path, sizeof path, "%s/%s/name", root, e->d_name);
        read_file(path, name, sizeof name);
        rstrip(name);
        for (size_t i = 0; i < sizeof wanted / sizeof *wanted; i++) {
            if (!strcmp(name, wanted[i])) {
                best = num;
                snprintf(out, cap, "%s/%s/temp1_input", root, e->d_name);
                break;
            }
        }
    }
    closedir(d);
}

/* ------------------------------------------------------------------------- */
/* GPUs                                                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
    char name[96];
    double util;                       /* 0..1, <0 unknown */
    double mem_used, mem_total;        /* bytes, <0 unknown */
    double temp, power, power_limit;   /* C, W, W, <0 unknown */
    double fan, clock;                 /* %, MHz, <0 unknown */
} Gpu;

typedef struct {
    int gpu, pid;
    double mem; /* bytes, <0 unknown */
} GpuProc;

static Gpu gpus[MAX_GPUS];
static int ngpus;
static GpuProc gpu_procs[MAX_GPU_PROCS];
static int ngpu_procs;
static char gpu_error[160]; /* set only when a driver is present but unusable */

static void gpu_clear(Gpu *g)
{
    g->util = g->mem_used = g->mem_total = g->temp = -1;
    g->power = g->power_limit = g->fan = g->clock = -1;
}

static void add_gpu_proc(int gpu, int pid, double mem)
{
    for (int i = 0; i < ngpu_procs; i++) {
        if (gpu_procs[i].gpu == gpu && gpu_procs[i].pid == pid) {
            if (mem > gpu_procs[i].mem)
                gpu_procs[i].mem = mem;
            return;
        }
    }
    if (ngpu_procs < MAX_GPU_PROCS)
        gpu_procs[ngpu_procs++] = (GpuProc){gpu, pid, mem};
}

#ifndef NO_NVML
/* The handful of NVML declarations we need, so the NVIDIA headers are not required to build. */
typedef void *nvmlDevice_t;
typedef struct { unsigned int gpu, memory; } nvmlUtilization_t;
typedef struct { unsigned long long total, free, used; } nvmlMemory_t;
typedef struct {
    unsigned int version;
    unsigned long long total, reserved, free, used;
} nvmlMemory_v2_t;
typedef struct {
    unsigned int pid;
    unsigned long long usedGpuMemory;
    unsigned int gpuInstanceId, computeInstanceId;
} nvmlProcessInfo_t;

typedef int (*nv_procs_fn)(nvmlDevice_t, unsigned int *, nvmlProcessInfo_t *);

static struct {
    void *lib;
    int (*Init)(void);
    int (*Shutdown)(void);
    const char *(*ErrorString)(int);
    int (*GetCount)(unsigned int *);
    int (*GetHandle)(unsigned int, nvmlDevice_t *);
    int (*GetName)(nvmlDevice_t, char *, unsigned int);
    int (*GetUtil)(nvmlDevice_t, nvmlUtilization_t *);
    int (*GetMem)(nvmlDevice_t, nvmlMemory_t *);
    int (*GetMem2)(nvmlDevice_t, nvmlMemory_v2_t *);
    int (*GetTemp)(nvmlDevice_t, int, unsigned int *);
    int (*GetPower)(nvmlDevice_t, unsigned int *);
    int (*GetPowerLimit)(nvmlDevice_t, unsigned int *);
    int (*GetFan)(nvmlDevice_t, unsigned int *);
    int (*GetClock)(nvmlDevice_t, int, unsigned int *);
    nv_procs_fn Compute, Graphics;
    nvmlDevice_t dev[MAX_GPUS];
    int count;
} nv;

#define NV_SYM(field, name) (*(void **)(&nv.field) = dlsym(nv.lib, name))

static void nvml_open(void)
{
    /* Do not even map the library on machines without a loaded NVIDIA driver. */
    int driver = !access("/proc/driver/nvidia", F_OK) || !access("/dev/nvidiactl", F_OK);
    if (!driver && access("/dev/dxg", F_OK))
        return;
    nv.lib = dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!nv.lib) {
        /* /dev/dxg is there under WSL2 whatever the GPU vendor, so alone it proves nothing. */
        if (driver)
            snprintf(gpu_error, sizeof gpu_error, "NVIDIA driver found but libnvidia-ml.so.1 is not installed");
        return;
    }
    NV_SYM(Init, "nvmlInit_v2");
    NV_SYM(Shutdown, "nvmlShutdown");
    NV_SYM(ErrorString, "nvmlErrorString");
    NV_SYM(GetCount, "nvmlDeviceGetCount_v2");
    NV_SYM(GetHandle, "nvmlDeviceGetHandleByIndex_v2");
    NV_SYM(GetName, "nvmlDeviceGetName");
    NV_SYM(GetUtil, "nvmlDeviceGetUtilizationRates");
    NV_SYM(GetMem, "nvmlDeviceGetMemoryInfo");
    NV_SYM(GetMem2, "nvmlDeviceGetMemoryInfo_v2");
    NV_SYM(GetTemp, "nvmlDeviceGetTemperature");
    NV_SYM(GetPower, "nvmlDeviceGetPowerUsage");
    NV_SYM(GetPowerLimit, "nvmlDeviceGetPowerManagementLimit");
    NV_SYM(GetFan, "nvmlDeviceGetFanSpeed");
    NV_SYM(GetClock, "nvmlDeviceGetClockInfo");
    /* Only the versions that share the 24-byte process record. */
    NV_SYM(Compute, "nvmlDeviceGetComputeRunningProcesses_v3");
    if (!nv.Compute)
        NV_SYM(Compute, "nvmlDeviceGetComputeRunningProcesses_v2");
    NV_SYM(Graphics, "nvmlDeviceGetGraphicsRunningProcesses_v3");
    if (!nv.Graphics)
        NV_SYM(Graphics, "nvmlDeviceGetGraphicsRunningProcesses_v2");

    if (!nv.Init || !nv.Shutdown || !nv.GetCount || !nv.GetHandle) {
        snprintf(gpu_error, sizeof gpu_error, "libnvidia-ml is too old");
        goto fail;
    }
    int rc = nv.Init();
    if (rc) {
        snprintf(gpu_error, sizeof gpu_error, "NVML: %s", nv.ErrorString ? nv.ErrorString(rc) : "init failed");
        goto fail;
    }
    unsigned int count = 0;
    rc = nv.GetCount(&count);
    if (rc) {
        snprintf(gpu_error, sizeof gpu_error, "NVML: %s", nv.ErrorString ? nv.ErrorString(rc) : "no devices");
        nv.Shutdown();
        goto fail;
    }
    for (unsigned int i = 0; i < count && nv.count < MAX_GPUS; i++)
        if (!nv.GetHandle(i, &nv.dev[nv.count]))
            nv.count++;
    return;
fail:
    sanitize(gpu_error);
    dlclose(nv.lib);
    nv.lib = NULL;
}

static void nvml_procs(nv_procs_fn fn, nvmlDevice_t dev, int index)
{
    static nvmlProcessInfo_t info[512]; /* NVML returns nothing at all if this is too small */
    unsigned int n = 512;
    if (!fn || fn(dev, &n, info))
        return;
    for (unsigned int i = 0; i < n && i < 512; i++)
        add_gpu_proc(index, (int)info[i].pid,
                     info[i].usedGpuMemory == ~0ULL ? -1 : (double)info[i].usedGpuMemory);
}

static void nvml_sample(int want_procs)
{
    for (int i = 0; i < nv.count && ngpus < MAX_GPUS; i++) {
        nvmlDevice_t d = nv.dev[i];
        Gpu *g = &gpus[ngpus];
        gpu_clear(g);
        if (!nv.GetName || nv.GetName(d, g->name, sizeof g->name))
            copy_str(g->name, sizeof g->name, "NVIDIA GPU");
        g->name[sizeof g->name - 1] = '\0';
        sanitize(g->name);

        nvmlUtilization_t ut;
        if (nv.GetUtil && !nv.GetUtil(d, &ut))
            g->util = clamp01(ut.gpu / 100.0);
        nvmlMemory_v2_t m2 = {.version = (unsigned int)(sizeof m2 | (2u << 24))};
        nvmlMemory_t m1;
        if (nv.GetMem2 && !nv.GetMem2(d, &m2)) {
            g->mem_used = (double)m2.used;
            g->mem_total = (double)m2.total;
        } else if (nv.GetMem && !nv.GetMem(d, &m1)) {
            g->mem_used = (double)m1.used;
            g->mem_total = (double)m1.total;
        }
        unsigned int v;
        if (nv.GetTemp && !nv.GetTemp(d, 0, &v))
            g->temp = v;
        if (nv.GetPower && !nv.GetPower(d, &v))
            g->power = v / 1000.0;
        if (nv.GetPowerLimit && !nv.GetPowerLimit(d, &v))
            g->power_limit = v / 1000.0;
        if (nv.GetFan && !nv.GetFan(d, &v))
            g->fan = v;
        if (nv.GetClock && !nv.GetClock(d, 0, &v))
            g->clock = v;
        if (want_procs) {
            nvml_procs(nv.Compute, d, ngpus);
            nvml_procs(nv.Graphics, d, ngpus);
        }
        ngpus++;
    }
}

static void nvml_close(void)
{
    if (nv.lib) {
        nv.Shutdown();
        dlclose(nv.lib);
        nv.lib = NULL;
    }
}
#else
static void nvml_open(void)
{
    if (!access("/proc/driver/nvidia", F_OK))
        snprintf(gpu_error, sizeof gpu_error, "NVIDIA GPU present: this static build has no NVIDIA support");
}
static void nvml_sample(int want_procs) { (void)want_procs; (void)add_gpu_proc; }
static void nvml_close(void) {}
#endif

typedef struct {
    int card;
    char dev[300], hwmon[600], name[96]; /* dev and hwmon are sysfs paths */
} AmdCard;

static AmdCard amd[MAX_GPUS];
static int namd;

static int cmp_card(const void *a, const void *b)
{
    return ((const AmdCard *)a)->card - ((const AmdCard *)b)->card;
}

static void amd_scan(const char *root)
{
    namd = 0;
    DIR *d = opendir(root);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d)) && namd < MAX_GPUS) {
        int card, used = 0;
        /* "card0" but not connectors such as "card0-DP-1" */
        if (sscanf(e->d_name, "card%d%n", &card, &used) != 1 || e->d_name[used])
            continue;
        AmdCard *c = &amd[namd];
        char path[700], buf[96];
        c->card = card;
        snprintf(c->dev, sizeof c->dev, "%s/%s/device", root, e->d_name);
        snprintf(path, sizeof path, "%s/vendor", c->dev);
        read_file(path, buf, sizeof buf);
        if (strncmp(buf, "0x1002", 6))
            continue;
        snprintf(path, sizeof path, "%s/product_name", c->dev);
        read_file(path, buf, sizeof buf);
        rstrip(buf);
        sanitize(buf);
        copy_str(c->name, sizeof c->name, buf[0] ? buf : "AMD Radeon GPU");
        c->hwmon[0] = '\0';
        snprintf(path, sizeof path, "%s/hwmon", c->dev);
        DIR *h = opendir(path);
        if (h) {
            struct dirent *he;
            while ((he = readdir(h))) {
                if (!strncmp(he->d_name, "hwmon", 5)) {
                    int len = snprintf(c->hwmon, sizeof c->hwmon, "%.320s/%.255s", path, he->d_name);
                    if (len < 0 || (size_t)len >= sizeof c->hwmon)
                        c->hwmon[0] = '\0';
                    break;
                }
            }
            closedir(h);
        }
        namd++;
    }
    closedir(d);
    qsort(amd, (size_t)namd, sizeof *amd, cmp_card);
}

static double sysfs_value(const char *dir, const char *file, double scale)
{
    char path[700];
    long long v;
    snprintf(path, sizeof path, "%s/%s", dir, file);
    return read_ll(path, &v) && v >= 0 ? (double)v / scale : -1;
}

static void amd_sample(void)
{
    for (int i = 0; i < namd && ngpus < MAX_GPUS; i++) {
        const AmdCard *c = &amd[i];
        Gpu *g = &gpus[ngpus++];
        gpu_clear(g);
        copy_str(g->name, sizeof g->name, c->name);
        double busy = sysfs_value(c->dev, "gpu_busy_percent", 100);
        g->util = busy < 0 ? -1 : clamp01(busy);
        g->mem_used = sysfs_value(c->dev, "mem_info_vram_used", 1);
        g->mem_total = sysfs_value(c->dev, "mem_info_vram_total", 1);
        if (c->hwmon[0]) {
            g->temp = sysfs_value(c->hwmon, "temp1_input", 1000);
            g->power = sysfs_value(c->hwmon, "power1_average", 1e6);
            if (g->power <= 0)
                g->power = sysfs_value(c->hwmon, "power1_input", 1e6);
            g->power_limit = sysfs_value(c->hwmon, "power1_cap", 1e6);
            double pwm = sysfs_value(c->hwmon, "pwm1", 2.55); /* 0..255 */
            g->fan = pwm < 0 ? -1 : MIN(pwm, 100.0);
            g->clock = sysfs_value(c->hwmon, "freq1_input", 1e6); /* Hz */
        }
    }
}

static void gpu_sample(int want_procs)
{
    ngpus = 0;
    ngpu_procs = 0;
    nvml_sample(want_procs);
    amd_sample();
}

/* ------------------------------------------------------------------------- */
/* Processes                                                                 */
/* ------------------------------------------------------------------------- */

typedef struct {
    int pid;
    unsigned int uid;
    unsigned long long ticks, start, rss; /* rss in pages */
    float cpu;                            /* percent of one core */
    char state;
    char comm[32];
} Proc;

typedef struct {
    Proc *v;
    int n, cap;
} ProcList;

static ProcList plist, pprev;
static int *porder;
static int porder_cap;
static DIR *procdir;
static double proc_time; /* when plist was taken, 0 = no usable previous sample */
static long clk_tck = 100, page_size = 4096;
static int sort_by_mem;

static int parse_pid_stat(const char *text, Proc *p)
{
    const char *open = strchr(text, '('), *close = strrchr(text, ')');
    if (!open || !close || close < open || close[1] != ' ' || !close[2])
        return 0;
    p->pid = (int)strtol(text, NULL, 10);
    snprintf(p->comm, sizeof p->comm, "%.*s", (int)(close - open - 1), open + 1);
    sanitize(p->comm);
    const char *q = close + 2; /* field 3: state */
    p->state = *q;
    unsigned long long utime = 0, stime = 0;
    for (int field = 3; field < 24; field++) {
        q = strchr(q, ' ');
        if (!q)
            return 0;
        q++;
        switch (field + 1) {
        case 14: utime = strtoull(q, NULL, 10); break;
        case 15: stime = strtoull(q, NULL, 10); break;
        case 22: p->start = strtoull(q, NULL, 10); break;
        case 24: p->rss = strtoull(q, NULL, 10); break;
        default: break;
        }
    }
    p->ticks = utime + stime;
    return p->pid > 0;
}

static int cmp_pid(const void *a, const void *b)
{
    int x = ((const Proc *)a)->pid, y = ((const Proc *)b)->pid;
    return (x > y) - (x < y);
}

static int cmp_order(const void *a, const void *b)
{
    const Proc *x = &plist.v[*(const int *)a], *y = &plist.v[*(const int *)b];
    if (!sort_by_mem && x->cpu != y->cpu)
        return x->cpu < y->cpu ? 1 : -1;
    if (x->rss != y->rss)
        return x->rss < y->rss ? 1 : -1;
    return cmp_pid(x, y);
}

static void procs_sort(void)
{
    if (plist.n > porder_cap) {
        int *p = realloc(porder, (size_t)plist.cap * sizeof *p);
        if (!p) {
            plist.n = porder_cap;
        } else {
            porder = p;
            porder_cap = plist.cap;
        }
    }
    for (int i = 0; i < plist.n; i++)
        porder[i] = i;
    if (plist.n)
        qsort(porder, (size_t)plist.n, sizeof *porder, cmp_order);
}

static void procs_sample(void)
{
    if (!procdir && !(procdir = opendir("/proc")))
        return;
    rewinddir(procdir);
    ProcList tmp = pprev;
    pprev = plist;
    plist = tmp;
    plist.n = 0;

    double now = mono_now();
    double elapsed = proc_time > 0 ? now - proc_time : 0;
    proc_time = now;

    struct dirent *e;
    char path[280], buf[1024];
    while ((e = readdir(procdir))) {
        if (!isdigit((unsigned char)e->d_name[0]))
            continue;
        size_t len = strlen(e->d_name);
        if (len + sizeof "/stat" > sizeof path)
            continue;
        memcpy(path, e->d_name, len);
        memcpy(path + len, "/stat", sizeof "/stat");
        int fd = openat(dirfd(procdir), path, O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            continue; /* exited meanwhile */
        struct stat st;
        ssize_t n;
        do /* a single read: the kernel hands this file over in one piece */
            n = read(fd, buf, sizeof buf - 1);
        while (n < 0 && errno == EINTR);
        int owned = fstat(fd, &st) == 0;
        close(fd);
        if (n <= 0)
            continue;
        buf[n] = '\0';
        Proc p = {0};
        if (!parse_pid_stat(buf, &p))
            continue;
        p.uid = owned ? st.st_uid : (unsigned int)-1;
        if (plist.n == plist.cap) {
            int cap = plist.cap ? plist.cap * 2 : 256;
            Proc *v = realloc(plist.v, (size_t)cap * sizeof *v);
            if (!v)
                break;
            plist.v = v;
            plist.cap = cap;
        }
        plist.v[plist.n++] = p;
    }
    if (plist.n)
        qsort(plist.v, (size_t)plist.n, sizeof *plist.v, cmp_pid);

    /* Both lists are ordered by pid, so one merge pass finds each previous sample. */
    for (int i = 0, j = 0; elapsed > 0 && i < plist.n; i++) {
        Proc *p = &plist.v[i];
        while (j < pprev.n && pprev.v[j].pid < p->pid)
            j++;
        if (j < pprev.n && pprev.v[j].pid == p->pid && pprev.v[j].start == p->start &&
            p->ticks >= pprev.v[j].ticks)
            p->cpu = (float)(100.0 * (double)(p->ticks - pprev.v[j].ticks) / (double)clk_tck / elapsed);
    }
    procs_sort();
}

static void procs_reset(void)
{
    plist.n = pprev.n = 0;
    proc_time = 0;
}

/* --demo: a simulated machine stands in for /proc, /etc/passwd and the GPU drivers (see below). */
static int demo_mode;
static const char *demo_user(unsigned int uid);
static unsigned int demo_uid(int pid);
static void demo_cmdline(int pid, char *out, size_t cap);

static const char *user_name(unsigned int uid)
{
    if (demo_mode)
        return demo_user(uid);
    static struct { unsigned int uid; char name[24]; } cache[64];
    static int used, next;
    for (int i = 0; i < used; i++)
        if (cache[i].uid == uid)
            return cache[i].name;
    int slot = used < 64 ? used++ : next++ % 64;
    cache[slot].uid = uid;
    snprintf(cache[slot].name, sizeof cache[slot].name, "%u", uid);
    /* Read /etc/passwd directly: getpwuid() would pull in NSS modules just for a label. */
    FILE *f = fopen("/etc/passwd", "re");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char *c1 = strchr(line, ':');
            char *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
            if (c2 && isdigit((unsigned char)c2[1]) && strtoul(c2 + 1, NULL, 10) == uid) {
                *c1 = '\0';
                sanitize(line);
                copy_str(cache[slot].name, sizeof cache[slot].name, line);
                break;
            }
        }
        fclose(f);
    }
    return cache[slot].name;
}

/* Full command line of a process; empty if unavailable (kernel threads, exited). */
static void read_cmdline(int pid, char *out, size_t cap)
{
    if (demo_mode) {
        demo_cmdline(pid, out, cap);
        return;
    }
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/cmdline", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : read(fd, out, cap - 1);
    if (fd >= 0)
        close(fd);
    if (n < 0)
        n = 0;
    while (n && !out[n - 1])
        n--;
    for (ssize_t i = 0; i < n; i++)
        if (!out[i])
            out[i] = ' ';
    out[n] = '\0';
    sanitize(out);
}

/* ------------------------------------------------------------------------- */
/* Snapshot                                                                  */
/* ------------------------------------------------------------------------- */

typedef struct {
    float v[HISTORY];
    int len, head;
} History;

static void hist_push(History *h, double v)
{
    h->v[h->head] = (float)clamp01(v);
    h->head = (h->head + 1) % HISTORY;
    if (h->len < HISTORY)
        h->len++;
}

/* age 0 = newest */
static double hist_get(const History *h, int age)
{
    return h->v[(h->head - 1 - age + 2 * HISTORY) % HISTORY];
}

static struct {
    char host[65], kernel[65], os[96], cpu_model[96], temp_path[512];
    int ncores, ids[MAX_CPUS];
    CpuUse total, cores[MAX_CPUS];
    Mem mem;
    double load[3], uptime, cpu_temp;
    int tasks_running, tasks_total;
    char clock[16];
} sys;

static History hist_cpu, hist_mem, hist_gpu[MAX_GPUS];

static struct {
    CpuTicks total, cores[MAX_CPUS];
    int ids[MAX_CPUS], n;
} last;

static int fd_stat = -1, fd_mem = -1, fd_load = -1, fd_up = -1;

static struct {
    double delay;
    int blocks, graphs, procs, gpu, color, ascii, help, paused, scroll, once;
} opt = {.delay = 1.0, .graphs = 1, .procs = 1, .gpu = 1, .color = 1};

/* The cpu lines come first in /proc/stat; this holds them for well over MAX_CPUS. */
static char statbuf[128 * 1024];

static void read_cpu_ticks(CpuTicks *total, CpuTicks *cores, int *ids, int *n)
{
    if (read_fd(fd_stat, statbuf, sizeof statbuf) <= 0)
        statbuf[0] = '\0';
    *n = parse_stat(statbuf, total, cores, ids, MAX_CPUS);
}

static void sys_init(void)
{
    struct utsname u = {0};
    static char buf[8192];
    if (!uname(&u)) {
        copy_str(sys.host, sizeof sys.host, u.nodename);
        copy_str(sys.kernel, sizeof sys.kernel, u.release);
        sanitize(sys.host);
        sanitize(sys.kernel);
    }
    read_file("/etc/os-release", buf, sizeof buf);
    parse_os_name(buf, sys.os, sizeof sys.os);
    read_file("/proc/cpuinfo", buf, sizeof buf);
    parse_cpu_model(buf, sys.cpu_model, sizeof sys.cpu_model);
    if (!strcmp(sys.cpu_model, "CPU") && u.machine[0]) /* e.g. most ARM boards */
        copy_str(sys.cpu_model, sizeof sys.cpu_model, u.machine);
    find_cpu_temp("/sys/class/hwmon", sys.temp_path, sizeof sys.temp_path);
    clk_tck = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;
    page_size = sysconf(_SC_PAGESIZE) > 0 ? sysconf(_SC_PAGESIZE) : 4096;
    fd_stat = open("/proc/stat", O_RDONLY | O_CLOEXEC);
    fd_mem = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    fd_load = open("/proc/loadavg", O_RDONLY | O_CLOEXEC);
    fd_up = open("/proc/uptime", O_RDONLY | O_CLOEXEC);
    read_cpu_ticks(&last.total, last.cores, last.ids, &last.n);
}

/* Read the real machine: CPU, memory, load and uptime from /proc. */
static void sys_read(void)
{
    static CpuTicks total, cores[MAX_CPUS];
    static int ids[MAX_CPUS];
    int n;
    read_cpu_ticks(&total, cores, ids, &n);
    sys.total = cpu_use(&last.total, &total);
    for (int i = 0, j = 0; i < n; i++) {
        /* match by CPU number: cores can go offline between samples */
        while (j < last.n && last.ids[j] < ids[i])
            j++;
        const CpuTicks *prev = j < last.n && last.ids[j] == ids[i] ? &last.cores[j] : &cores[i];
        sys.cores[i] = cpu_use(prev, &cores[i]);
        sys.ids[i] = ids[i];
    }
    sys.ncores = n;
    last.total = total;
    last.n = n;
    memcpy(last.cores, cores, (size_t)n * sizeof *cores);
    memcpy(last.ids, ids, (size_t)n * sizeof *ids);

    char buf[8192];
    if (read_fd(fd_mem, buf, sizeof buf) <= 0)
        buf[0] = '\0';
    sys.mem = parse_meminfo(buf);

    if (read_fd(fd_load, buf, sizeof buf) <= 0 ||
        sscanf(buf, "%lf %lf %lf %d/%d", &sys.load[0], &sys.load[1], &sys.load[2],
               &sys.tasks_running, &sys.tasks_total) != 5) {
        sys.load[0] = sys.load[1] = sys.load[2] = 0;
        sys.tasks_running = sys.tasks_total = 0;
    }
    sys.uptime = read_fd(fd_up, buf, sizeof buf) > 0 ? strtod(buf, NULL) : 0;

    long long t;
    sys.cpu_temp = sys.temp_path[0] && read_ll(sys.temp_path, &t) ? (double)t / 1000 : -1000;

}

/* ------------------------------------------------------------------------- */
/* Demo mode                                                                 */
/* ------------------------------------------------------------------------- */

/*
 * `ktop --demo` replaces every data source with a simulated GPU server: a training
 * job on eight cores and one GPU, an inference server on the other GPU, and the usual
 * background services. Everything is a smooth function of the time since start, so it
 * needs no state, no libm and no files, and the whole UI behaves as it does live.
 */

typedef struct {
    int pid;
    unsigned int uid;
    const char *comm, *cmd;
    double cpu; /* typical CPU%, of one core */
    double mib; /* typical resident size */
} DemoProc;

#define DEMO_TRAIN_CMD "python3 train.py --config configs/vit-l16.yaml --epochs 90 --amp"
#define DEMO_WORKER_PID 48220
#define DEMO_WORKERS 6
#define DEMO_KWORKERS 40

static const DemoProc demo_table[] = {
    {48211, 1000, "python3", DEMO_TRAIN_CMD, 390, 14800},
    {48377, 1000, "python3",
     "python3 -m vllm.entrypoints.openai.api_server --model meta-llama/Llama-3.1-8B-Instruct --port 8000", 62, 6200},
    {48501, 1000, "python3", "python3 eval.py --ckpt runs/vit-l16/latest.pt --split val", 18, 3400},
    {51022, 1000, "ollama", "/usr/local/bin/ollama serve", 1.4, 820},
    {49011, 1001, "rsync", "rsync -a --info=progress2 /data/datasets/ backup:/mnt/data/", 12, 9},
    {52144, 1000, "jupyter-lab", "/usr/bin/python3 /usr/local/bin/jupyter-lab --no-browser --port 8888", 0.7, 215},
    {53301, 1000, "ktop", "ktop --demo", 0.5, 2.3},
    {52010, 1000, "tmux: server", "tmux new -s train", 0, 6},
    {52011, 1000, "bash", "-bash", 0, 5},
    {3560, 0, "dcgm-exporter", "/usr/bin/dcgm-exporter", 1.9, 64},
    {3412, 0, "prometheus-node", "/usr/bin/prometheus-node-exporter", 0.6, 28},
    {2977, 1001, "node", "node /srv/app/server.js", 4.2, 310},
    {1398, 33, "nginx", "nginx: worker process", 0.4, 22},
    {1399, 0, "nginx", "nginx: master process /usr/sbin/nginx -g daemon on; master_process on;", 0, 11},
    {1342, 999, "postgres",
     "/usr/lib/postgresql/16/bin/postgres -D /var/lib/postgresql/16/main -c config_file=/etc/postgresql/16/main/postgresql.conf",
     0.3, 148},
    {1311, 0, "sshd", "sshd: /usr/sbin/sshd -D [listener] 0 of 10-100 startups", 0, 9},
    {1260, 0, "dockerd", "/usr/bin/dockerd -H fd:// --containerd=/run/containerd/containerd.sock", 1.8, 142},
    {1184, 0, "containerd", "/usr/bin/containerd", 1.1, 118},
    {742, 0, "systemd-udevd", "/usr/lib/systemd/systemd-udevd", 0, 14},
    {688, 0, "systemd-journal", "/usr/lib/systemd/systemd-journald", 0.2, 92},
    {3105, 0, "cron", "/usr/sbin/cron -f -P", 0, 3},
    {1, 0, "systemd", "/sbin/init splash", 0.1, 13},
    {2, 0, "kthreadd", "", 0, 0},
    {16, 0, "rcu_sched", "", 0.2, 0},
};

static double demo_t0;

static double demo_time(void)
{
    double t = mono_now() - demo_t0;
    return t > 0 ? t : 0;
}

/* Deterministic pseudo-random number in [0, 1). */
static double demo_hash(unsigned int seed, long long i)
{
    unsigned long long x = (unsigned long long)i * 0x9E3779B97F4A7C15ULL +
                           (unsigned long long)seed * 0xBF58476D1CE4E5B9ULL + 0x94D049BB133111EBULL;
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31;
    return (double)(x >> 11) / 9007199254740992.0; /* 2^53 */
}

/* Smooth noise in [0, 1]: random values at whole numbers, eased in between. */
static double demo_noise(unsigned int seed, double t)
{
    long long i = (long long)t;
    double f = t - (double)i;
    double a = demo_hash(seed, i), b = demo_hash(seed, i + 1);
    f = f * f * (3 - 2 * f);
    return a + (b - a) * f;
}

static const DemoProc *demo_find(int pid)
{
    for (size_t i = 0; i < sizeof demo_table / sizeof *demo_table; i++)
        if (demo_table[i].pid == pid)
            return &demo_table[i];
    return NULL;
}

static int demo_is_worker(int pid)
{
    return pid >= DEMO_WORKER_PID && pid < DEMO_WORKER_PID + DEMO_WORKERS;
}

static unsigned int demo_uid(int pid)
{
    const DemoProc *d = demo_find(pid);
    return d ? d->uid : demo_is_worker(pid) ? 1000 : 0;
}

static const char *demo_user(unsigned int uid)
{
    switch (uid) {
    case 0: return "root";
    case 33: return "www-data";
    case 999: return "postgres";
    case 1000: return "maya";
    case 1001: return "deploy";
    default: return "?";
    }
}

static void demo_cmdline(int pid, char *out, size_t cap)
{
    const DemoProc *d = demo_find(pid);
    copy_str(out, cap, d ? d->cmd : demo_is_worker(pid) ? DEMO_TRAIN_CMD : "");
}

static void demo_init(void)
{
    demo_mode = 1;
    copy_str(sys.host, sizeof sys.host, "demo-gpu-box");
    copy_str(sys.kernel, sizeof sys.kernel, "6.8.0-45-generic");
    copy_str(sys.os, sizeof sys.os, "Ubuntu 24.04.1 LTS");
    copy_str(sys.cpu_model, sizeof sys.cpu_model, "AMD Ryzen 7 7700X 8-Core");
    sys.temp_path[0] = '\0';
    clk_tck = 100;
    page_size = 4096;
    demo_t0 = mono_now();
}

static void demo_sys(void)
{
    enum { N = 16 };
    double t = demo_time(), sum = 0;
    sys.ncores = N;
    for (int i = 0; i < N; i++) {
        /* eight cores carry the training job, the other eight idle along */
        double base = i < 8 ? 0.6 + 0.35 * demo_noise(100 + (unsigned)i, t / 6)
                            : 0.04 + 0.2 * demo_noise(100 + (unsigned)i, t / 3);
        double u = clamp01(base + 0.1 * (demo_noise(200 + (unsigned)i, t * 2) - 0.5));
        sys.ids[i] = i;
        sys.cores[i] = (CpuUse){u * 0.74, u * 0.04, u * 0.20, u * 0.02};
        sum += u;
    }
    double avg = sum / N;
    sys.total = (CpuUse){avg * 0.74, avg * 0.04, avg * 0.20, avg * 0.02};

    Mem *m = &sys.mem; /* KiB */
    m->total = 131072000ULL; /* 125 GiB */
    m->used = (unsigned long long)((41.0 + 3.0 * demo_noise(300, t / 20)) * 1048576.0);
    m->buffers = 900000ULL;
    m->cache = 54525952ULL; /* 52 GiB */
    m->avail = m->total - m->used;
    m->swap_total = 16777216ULL; /* 16 GiB */
    m->swap_used = (unsigned long long)(300000.0 + 40000.0 * demo_noise(310, t / 30));

    sys.load[0] = avg * N * 1.05;
    sys.load[1] = sys.load[0] * 0.93 + 0.35;
    sys.load[2] = sys.load[0] * 0.85 + 0.9;
    sys.tasks_total = 412 + (int)(demo_noise(400, t / 9) * 6);
    sys.tasks_running = 1 + (int)(demo_noise(401, t) * 5);
    sys.uptime = 1058273.0 + t;
    sys.cpu_temp = 44 + 34 * avg;
}

static void demo_gpus(void)
{
    double t = demo_time(), mib = 1048576.0;
    double train = (20400.0 + 800.0 * demo_noise(520, t / 15)) * mib;
    double serve = (8000.0 + 1200.0 * demo_noise(530, t / 12)) * mib;
    double ollama = 900.0 * mib;
    ngpus = 0;
    ngpu_procs = 0;
    for (int i = 0; i < 2; i++) {
        Gpu *g = &gpus[ngpus++];
        double u = i == 0 ? 0.86 + 0.13 * demo_noise(500, t / 2) : 0.1 + 0.8 * demo_noise(510, t / 4);
        gpu_clear(g);
        copy_str(g->name, sizeof g->name, "NVIDIA GeForce RTX 4090");
        g->util = clamp01(u);
        g->mem_total = 24564.0 * mib;
        g->mem_used = (i == 0 ? train : serve + ollama) + 350.0 * mib;
        g->temp = 36 + 44 * g->util;
        g->power = 70 + 330 * g->util;
        g->power_limit = 450;
        g->fan = 30 + 45 * g->util;
        g->clock = 2100 + 450 * g->util;
    }
    add_gpu_proc(0, 48211, train);
    add_gpu_proc(1, 48377, serve);
    add_gpu_proc(1, 51022, ollama);
}

static void demo_fill(Proc *p, int pid, unsigned int uid, const char *comm, double cpu, double mib, double t)
{
    memset(p, 0, sizeof *p);
    p->pid = pid;
    p->uid = uid;
    p->start = (unsigned long long)pid;
    p->cpu = (float)(cpu * (0.55 + 0.9 * demo_noise((unsigned)pid, t / 2)));
    p->state = p->cpu >= 25.0f ? 'R' : 'S';
    p->ticks = (unsigned long long)(pid % 1009 + 50) * 10 * (unsigned long long)clk_tck +
               (unsigned long long)(t * cpu * (double)clk_tck / 100.0);
    p->rss = (unsigned long long)(mib * (0.97 + 0.06 * demo_noise((unsigned)pid + 7, t / 5)) * 1048576.0 /
                                  (double)page_size);
    copy_str(p->comm, sizeof p->comm, comm);
}

static void demo_procs(void)
{
    enum { CAP = 128 };
    if (plist.cap < CAP) {
        Proc *v = realloc(plist.v, CAP * sizeof *v);
        if (!v)
            return;
        plist.v = v;
        plist.cap = CAP;
    }
    double t = demo_time();
    int n = 0;
    for (size_t i = 0; i < sizeof demo_table / sizeof *demo_table; i++, n++)
        demo_fill(&plist.v[n], demo_table[i].pid, demo_table[i].uid, demo_table[i].comm, demo_table[i].cpu,
                  demo_table[i].mib, t);
    for (int i = 0; i < DEMO_WORKERS; i++, n++) /* data-loader workers of the training job */
        demo_fill(&plist.v[n], DEMO_WORKER_PID + i, 1000, "python3", 28 + 3 * i, 2400, t);
    for (int i = 0; i < DEMO_KWORKERS; i++, n++) {
        char comm[48];
        snprintf(comm, sizeof comm, "kworker/%d:%d-events", i % 16, i / 16);
        demo_fill(&plist.v[n], 600 + 13 * i, 0, comm, 0.1 + 0.3 * demo_hash(7, i), 0, t);
        plist.v[n].state = 'I';
    }
    plist.n = n;
    procs_sort();
}

static void sample_procs(void)
{
    if (demo_mode)
        demo_procs();
    else
        procs_sample();
}

static void sys_sample(void)
{
    if (demo_mode)
        demo_sys();
    else
        sys_read();
    if (opt.gpu) {
        if (demo_mode)
            demo_gpus();
        else
            gpu_sample(1);
    }
    if (opt.procs)
        sample_procs();

    time_t now = time(NULL);
    struct tm tm;
    if (localtime_r(&now, &tm))
        strftime(sys.clock, sizeof sys.clock, "%H:%M:%S", &tm);

    hist_push(&hist_cpu, cpu_total(&sys.total));
    hist_push(&hist_mem, sys.mem.total ? (double)sys.mem.used / (double)sys.mem.total : 0);
    for (int i = 0; i < ngpus; i++)
        hist_push(&hist_gpu[i], gpus[i].util);
}

/* ------------------------------------------------------------------------- */
/* Canvas                                                                    */
/* ------------------------------------------------------------------------- */

enum {
    S_NONE, S_BRAND, S_BOLD, S_CLOCK, S_DIM, S_SECTION, S_LABEL, S_USER, S_NICE, S_SYS, S_STEAL,
    S_BUF, S_CACHE, S_SWAP, S_OK, S_WARN, S_CRIT, S_VRAM, S_COLHDR, S_FLABEL, S_PAUSED, S_COUNT
};

/* SGR parameters with colour, and the monochrome fallback. */
static const char *const sgr_color[S_COUNT] = {
    [S_NONE] = "", [S_BRAND] = "1;30;46", [S_BOLD] = "1", [S_CLOCK] = "1;36", [S_DIM] = "90",
    [S_SECTION] = "1;36", [S_LABEL] = "36", [S_USER] = "32", [S_NICE] = "1;34", [S_SYS] = "31",
    [S_STEAL] = "36", [S_BUF] = "1;34", [S_CACHE] = "33", [S_SWAP] = "31", [S_OK] = "32",
    [S_WARN] = "33", [S_CRIT] = "1;31", [S_VRAM] = "35", [S_COLHDR] = "30;42", [S_FLABEL] = "30;46",
    [S_PAUSED] = "1;37;41",
};
static const char *const sgr_mono[S_COUNT] = {
    [S_BRAND] = "1;7", [S_BOLD] = "1", [S_CLOCK] = "1", [S_SECTION] = "1", [S_NICE] = "1",
    [S_BUF] = "1", [S_CRIT] = "1", [S_COLHDR] = "7", [S_FLABEL] = "7", [S_PAUSED] = "1;7",
};

typedef struct {
    uint16_t ch; /* every glyph used is a single-width BMP character */
    uint8_t st;
} Cell;

typedef struct {
    Cell *c;
    int w, h;
    int limit; /* rows >= limit are not drawn into (keeps the footer clear) */
} Canvas;

typedef struct {
    uint16_t bar, block, shade, rule, deg, dot, v, h, tl, tr, bl, br;
    uint16_t eighths[9];
} Glyphs;

static const Glyphs glyphs_utf8 = {
    '|', 0x2588, 0x2591, 0x2500, 0xB0, 0xB7, 0x2502, 0x2500, 0x256D, 0x256E, 0x2570, 0x256F,
    {' ', 0x2581, 0x2582, 0x2583, 0x2584, 0x2585, 0x2586, 0x2587, 0x2588},
};
static const Glyphs glyphs_ascii = {
    '|', '#', '.', '-', 0, '-', '|', '-', '+', '+', '+', '+',
    {' ', '.', ',', ':', ';', '=', '+', '*', '#'},
};
static const Glyphs *gl = &glyphs_utf8;

static void canvas_clear(Canvas *cv)
{
    for (int i = 0; i < cv->w * cv->h; i++)
        cv->c[i] = (Cell){' ', S_NONE};
}

static void put(Canvas *cv, int x, int y, int st, uint16_t ch)
{
    if (x >= 0 && x < cv->w && y >= 0 && y < cv->limit && ch)
        cv->c[y * cv->w + x] = (Cell){ch, (uint8_t)st};
}

/* Draw ASCII text, clipped at column `end`. Returns the column after the text (unclipped). */
static int text_to(Canvas *cv, int x, int y, int end, int st, const char *s)
{
    for (; *s; s++, x++)
        if (x < end)
            put(cv, x, y, st, (unsigned char)*s);
    return x;
}

static int text(Canvas *cv, int x, int y, int st, const char *s)
{
    return text_to(cv, x, y, cv->w, st, s);
}

__attribute__((format(printf, 5, 6)))
static int textf(Canvas *cv, int x, int y, int st, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return text(cv, x, y, st, buf);
}

static void fill(Canvas *cv, int x, int y, int n, int st, uint16_t ch)
{
    for (int i = 0; i < n; i++)
        put(cv, x + i, y, st, ch);
}

/* "key value   " pair; returns the next column. */
static int kv(Canvas *cv, int x, int y, const char *key, int st, const char *value)
{
    x = text(cv, x, y, S_DIM, key) + 1;
    return text(cv, x, y, st, value) + 3;
}

static int level_style(double frac)
{
    return frac < 0.6 ? S_OK : frac < 0.85 ? S_WARN : S_CRIT;
}

static int temp_style(double t)
{
    return t < 65 ? S_OK : t < 82 ? S_WARN : S_CRIT;
}

typedef struct {
    double frac;
    int st;
} Seg;

/* htop-style meter `label[||||||     42.0%]`, exactly `width` columns. */
static void bar(Canvas *cv, int x, int y, int width, const char *label, int lw,
                const Seg *segs, int nsegs, const char *value)
{
    int end = x + width, inner = width - lw - 2;
    char head[32];
    snprintf(head, sizeof head, "%*.*s", lw, lw, label);
    text_to(cv, x, y, end, S_LABEL, head);
    if (x + lw < end)
        put(cv, x + lw, y, S_BOLD, '[');
    if (inner <= 0)
        return;
    int x0 = x + lw + 1, pos = 0;
    fill(cv, x0, y, inner, opt.blocks ? S_DIM : S_NONE, opt.blocks ? gl->shade : ' ');
    double acc = 0;
    for (int i = 0; i < nsegs; i++) {
        acc += segs[i].frac > 0 ? segs[i].frac : 0;
        int to = (int)(MIN(acc, 1.0) * inner + 0.5);
        if (to > pos) {
            fill(cv, x0 + pos, y, to - pos, segs[i].st, opt.blocks ? gl->block : gl->bar);
            pos = to;
        }
    }
    char val[64];
    int n = snprintf(val, sizeof val, "%s%s", opt.blocks ? " " : "", value);
    if (n < inner)
        text(cv, x0 + inner - n, y, S_DIM, val);
    put(cv, x0 + inner, y, S_BOLD, ']');
}

static void section(Canvas *cv, int y, const char *title, const char *extra)
{
    int x = text(cv, 1, y, S_SECTION, title);
    int room = cv->w - (int)strlen(title) - 8;
    if (extra[0] && room > 0) {
        int end = x + 1 + room;
        x = MIN(text_to(cv, x + 1, y, end, S_DIM, extra), end);
    }
    fill(cv, x + 1, y, cv->w - x - 2, S_DIM, gl->rule);
}

/* ------------------------------------------------------------------------- */
/* Panels: each draws from row y and returns the next free row               */
/* ------------------------------------------------------------------------- */

static void draw_header(Canvas *cv)
{
    char up[64];
    fmt_uptime(sys.uptime, up, sizeof up);
    int rlen = 3 + (int)strlen(up) + 2 + (int)strlen(sys.clock) + 1;
    int need = 10 + (int)strlen(sys.host);
    int full = need + 6 + (int)strlen(sys.os) + (int)strlen(sys.kernel);
    int show_os = full + rlen + 1 <= cv->w;
    int show_up = (show_os ? full : need) + rlen + 1 <= cv->w;
    int clen = (int)strlen(sys.clock) + 1;
    int rstart = cv->w - (show_up ? rlen : clen);

    int x = text(cv, 0, 0, S_BRAND, " ktop ") + 1;
    x = text_to(cv, x, 0, rstart - 1, S_BOLD, sys.host);
    if (show_os) {
        const char *parts[] = {sys.os, sys.kernel};
        for (int i = 0; i < 2; i++) {
            if (!parts[i][0])
                continue;
            put(cv, x + 1, 0, S_DIM, gl->dot);
            x = text(cv, x + 3, 0, S_DIM, parts[i]);
        }
    }
    x = rstart;
    if (show_up) {
        x = text(cv, x, 0, S_DIM, "up ");
        x = text(cv, x, 0, S_BOLD, up) + 2;
    }
    text(cv, x, 0, S_CLOCK, sys.clock);
}

static void cpu_bar(Canvas *cv, int x, int y, int width, const char *label, int lw, const CpuUse *u)
{
    Seg segs[] = {{u->nice, S_NICE}, {u->user, S_USER}, {u->sys, S_SYS}, {u->steal, S_STEAL}};
    char val[32];
    snprintf(val, sizeof val, "%.1f%%", cpu_total(u) * 100);
    bar(cv, x, y, width, label, lw, segs, 4, val);
}

/* Width of the left-hand meters when text sits beside them (w >= 90): half the
 * screen, narrowed if needed so the figures on the right are not cut off. */
static int left_width(int w)
{
    return MIN((w - 2) / 2, w - 63);
}

static int draw_cpu(Canvas *cv, int y, int height)
{
    int w = cv->w, n = sys.ncores, inner = w - 2;
    char extra[160];
    snprintf(extra, sizeof extra, "%s - %d threads", sys.cpu_model, n);
    section(cv, y++, "CPU", extra);
    if (n) {
        int cols = MAX(1, MIN(MIN(4, n), inner / 26));
        int max_cols = MAX(1, MIN(n, inner / 18));
        int budget = MAX(4, ((height ? height : 999) - 14) / 2);
        while (cols < max_cols && (n + cols - 1) / cols > budget)
            cols++;
        int rows = (n + cols - 1) / cols;
        cols = (n + rows - 1) / rows; /* rebalance so the last column isn't nearly empty */
        int col_w = (inner - (cols - 1) * 2) / cols;
        int lw = snprintf(NULL, 0, "%d", sys.ids[n - 1]);
        for (int i = 0; i < n; i++) {
            char label[16];
            snprintf(label, sizeof label, "%d", sys.ids[i]);
            cpu_bar(cv, 1 + (i / rows) * (col_w + 2), y + i % rows, col_w, label, lw, &sys.cores[i]);
        }
        y += rows;
    }
    int wide = w >= 90, left = left_width(w);
    cpu_bar(cv, 1, y, wide ? left : w - 2, "Avg", 3, &sys.total);
    int x = wide ? 3 + left : 1;
    if (!wide)
        y++;
    char v[64];
    snprintf(v, sizeof v, "%.2f %.2f %.2f", sys.load[0], sys.load[1], sys.load[2]);
    x = kv(cv, x, y, "Load", S_BOLD, v);
    snprintf(v, sizeof v, "%d, %d running", sys.tasks_total, sys.tasks_running);
    x = kv(cv, x, y, "Tasks", S_BOLD, v);
    if (sys.cpu_temp > -999) {
        x = text(cv, x, y, S_DIM, "Temp") + 1;
        x = textf(cv, x, y, temp_style(sys.cpu_temp), "%.0f", sys.cpu_temp);
        if (gl->deg)
            put(cv, x++, y, temp_style(sys.cpu_temp), gl->deg);
        text(cv, x, y, temp_style(sys.cpu_temp), "C");
    }
    return y + 1;
}

static int draw_mem(Canvas *cv, int y)
{
    const Mem *m = &sys.mem;
    int w = cv->w, wide = w >= 90, left = left_width(w);
    char a[32], b[32], v[80];
    snprintf(v, sizeof v, "%s total", human((double)m->total * 1024, a, sizeof a));
    section(cv, y++, "Memory", v);
    double t = m->total ? (double)m->total : 1, st = m->swap_total ? (double)m->swap_total : 1;
    Seg ms[] = {{(double)m->used / t, S_USER}, {(double)m->buffers / t, S_BUF}, {(double)m->cache / t, S_CACHE}};
    snprintf(v, sizeof v, "%s/%s", human((double)m->used * 1024, a, sizeof a),
             human((double)m->total * 1024, b, sizeof b));
    bar(cv, 1, y, wide ? left : w - 2, "Mem", 3, ms, 3, v);
    Seg ss = {(double)m->swap_used / st, S_SWAP};
    snprintf(v, sizeof v, "%s/%s", human((double)m->swap_used * 1024, a, sizeof a),
             human((double)m->swap_total * 1024, b, sizeof b));
    bar(cv, 1, y + 1, wide ? left : w - 2, "Swp", 3, &ss, 1, v);

    int ly = wide ? y : y + 2, x = wide ? 3 + left : 1;
    x = kv(cv, x, ly, "used", S_USER, human((double)m->used * 1024, a, sizeof a));
    x = kv(cv, x, ly, "buffers", S_BUF, human((double)m->buffers * 1024, a, sizeof a));
    x = kv(cv, x, ly, "cache", S_CACHE, human((double)m->cache * 1024, a, sizeof a));
    kv(cv, x, ly, "avail", S_BOLD, human((double)m->avail * 1024, a, sizeof a));
    if (wide) {
        if (m->swap_total) {
            snprintf(v, sizeof v, "%.1f%% in use", 100 * (double)m->swap_used / st);
            kv(cv, 3 + left, y + 1, "swap", m->swap_used ? S_SWAP : S_BOLD, v);
        } else {
            text(cv, 3 + left, y + 1, S_DIM, "no swap configured");
        }
    }
    return y + (wide ? 2 : 3);
}

static int draw_gpus(Canvas *cv, int y)
{
    int w = cv->w, wide = w >= 90, left = (w - 2) / 2;
    if (!ngpus) {
        section(cv, y++, "GPU", "");
        text(cv, 1, y++, S_DIM, gpu_error);
        return y;
    }
    for (int i = 0; i < ngpus; i++) {
        const Gpu *g = &gpus[i];
        char title[16], v[80], a[32], b[32];
        snprintf(title, sizeof title, "GPU%d", i);
        section(cv, y++, title, g->name);
        Seg us = {g->util, level_style(g->util)};
        if (g->util < 0)
            snprintf(v, sizeof v, "n/a");
        else
            snprintf(v, sizeof v, "%.0f%%", g->util * 100);
        bar(cv, 1, y, wide ? left : w - 2, "Util", 4, &us, 1, v);
        Seg vs = {g->mem_used >= 0 && g->mem_total > 0 ? g->mem_used / g->mem_total : 0, S_VRAM};
        snprintf(v, sizeof v, "%s/%s", human(g->mem_used, a, sizeof a), human(g->mem_total, b, sizeof b));
        bar(cv, 1, y + 1, wide ? left : w - 2, "VRAM", 4, &vs, 1, v);

        int x = wide ? 3 + left : 1, ry = wide ? y : y + 2;
        if (g->temp >= 0) {
            x = text(cv, x, ry, S_DIM, "Temp") + 1;
            x = textf(cv, x, ry, temp_style(g->temp), "%.0f", g->temp);
            if (gl->deg)
                put(cv, x++, ry, temp_style(g->temp), gl->deg);
            x = text(cv, x, ry, temp_style(g->temp), "C") + 3;
        }
        if (g->fan >= 0) {
            snprintf(v, sizeof v, "%.0f%%", g->fan);
            x = kv(cv, x, ry, "Fan", S_BOLD, v);
        }
        if (g->clock >= 0) {
            snprintf(v, sizeof v, "%.0f MHz", g->clock);
            x = kv(cv, x, ry, "Clock", S_BOLD, v);
        }
        if (wide) {
            x = 3 + left;
            ry = y + 1;
        }
        if (g->power >= 0) {
            if (g->power_limit > 0)
                snprintf(v, sizeof v, "%.0fW / %.0fW", g->power, g->power_limit);
            else
                snprintf(v, sizeof v, "%.0fW", g->power);
            x = kv(cv, x, ry, "Power", g->power_limit > 0 ? level_style(g->power / g->power_limit) : S_BOLD, v);
        }
        int np = 0;
        for (int p = 0; p < ngpu_procs; p++)
            np += gpu_procs[p].gpu == i;
        snprintf(v, sizeof v, "%d", np);
        kv(cv, x, ry, "Procs", S_BOLD, v);
        y += wide ? 2 : 3;
    }
    return y;
}

static void column_header(Canvas *cv, int y, const char *s)
{
    fill(cv, 0, y, cv->w, S_COLHDR, ' ');
    text(cv, 0, y, S_COLHDR, s);
}

static int cmp_gpu_proc(const void *a, const void *b)
{
    const GpuProc *x = a, *y = b;
    if (x->mem != y->mem)
        return x->mem < y->mem ? 1 : -1;
    return x->pid != y->pid ? x->pid - y->pid : x->gpu - y->gpu;
}

static int draw_gpu_procs(Canvas *cv, int y, int max_rows)
{
    if (!ngpu_procs || max_rows < 2)
        return y;
    qsort(gpu_procs, (size_t)ngpu_procs, sizeof *gpu_procs, cmp_gpu_proc);
    column_header(cv, y++, " GPU      PID USER           VRAM  COMMAND");
    for (int i = 0; i < ngpu_procs && i < max_rows - 1; i++, y++) {
        const GpuProc *p = &gpu_procs[i];
        char path[64], cmd[512], mem[32];
        struct stat st;
        snprintf(path, sizeof path, "/proc/%d", p->pid);
        const char *user = demo_mode ? demo_user(demo_uid(p->pid))
                           : stat(path, &st) ? "?" : user_name(st.st_uid);
        read_cmdline(p->pid, cmd, sizeof cmd);
        cmd[strcspn(cmd, " ")] = '\0'; /* argv[0] only */
        char *slash = strrchr(cmd, '/');
        const char *name = slash && slash[1] ? slash + 1 : cmd;
        if (!name[0]) {
            snprintf(path, sizeof path, "/proc/%d/comm", p->pid);
            read_file(path, cmd, sizeof cmd);
            rstrip(cmd);
            sanitize(cmd);
            name = cmd[0] ? cmd : "?";
        }
        textf(cv, 1, y, S_DIM, "%3d", p->gpu);
        textf(cv, 5, y, S_NONE, "%8d", p->pid);
        textf(cv, 14, y, S_DIM, "%-10.10s", user);
        textf(cv, 25, y, S_VRAM, "%8s", human(p->mem, mem, sizeof mem));
        text(cv, 35, y, S_BOLD, name);
    }
    return y;
}

static void fmt_cputime(unsigned long long ticks, char *out, size_t cap)
{
    unsigned long long cs = ticks * 100 / (unsigned long long)clk_tck, s = cs / 100;
    if (s >= 3600)
        snprintf(out, cap, "%lluh%02llu:%02llu", s / 3600, s / 60 % 60, s % 60);
    else
        snprintf(out, cap, "%llu:%02llu.%02llu", s / 60, s % 60, cs % 100);
}

static int draw_procs(Canvas *cv, int y, int max_rows)
{
    if (max_rows < 2 || !plist.n)
        return y;
    int rows = MIN(max_rows - 1, plist.n);
    opt.scroll = MAX(0, MIN(opt.scroll, plist.n - rows));
    column_header(cv, y, sort_by_mem ? "     PID USER      S  CPU%  MEM%*   RES     TIME+  COMMAND"
                                     : "     PID USER      S  CPU%* MEM%    RES     TIME+  COMMAND");
    y++;
    for (int i = 0; i < rows; i++, y++) {
        const Proc *p = &plist.v[porder[opt.scroll + i]];
        double rss = (double)p->rss * (double)page_size;
        double pct = sys.mem.total ? 100 * rss / ((double)sys.mem.total * 1024) : 0;
        char res[32], t[32], cmd[512];
        textf(cv, 1, y, S_NONE, "%7d", p->pid);
        textf(cv, 9, y, S_DIM, "%-9.9s", user_name(p->uid));
        textf(cv, 19, y, p->state == 'R' ? S_OK : p->state == 'D' || p->state == 'Z' ? S_CRIT : S_DIM, "%c",
              p->state);
        textf(cv, 20, y, p->cpu >= 0.05f ? S_BOLD : S_DIM, "%6.1f", (double)p->cpu);
        textf(cv, 26, y, S_NONE, "%6.1f", pct);
        textf(cv, 32, y, S_CACHE, "%7s", human(rss, res, sizeof res));
        fmt_cputime(p->ticks, t, sizeof t);
        textf(cv, 39, y, S_DIM, "%10s", t);
        read_cmdline(p->pid, cmd, sizeof cmd);
        if (cmd[0])
            text(cv, 51, y, S_NONE, cmd);
        else
            textf(cv, 51, y, S_DIM, "[%s]", p->comm);
    }
    return y;
}

static void draw_graph(Canvas *cv, int x, int y, int width, int height, const History *h)
{
    int w = width - 5;
    for (int r = 0; r < height; r++) {
        int level = height - 1 - r; /* 0 = bottom */
        const char *axis = r == 0 ? "100%" : level == 0 ? "  0%" : "    ";
        text_to(cv, x, y + r, x + MIN(width, 4), S_DIM, axis);
        if (width > 4)
            put(cv, x + 4, y + r, S_DIM, gl->v);
        int st = level_style((level + 0.5) / height);
        for (int i = 0; i < w && i < h->len; i++) { /* newest sample at the right edge */
            double v = hist_get(h, i), fill_ = v * height * 8 - level * 8;
            uint16_t ch = ' ';
            if (fill_ >= 8)
                ch = gl->eighths[8];
            else if (fill_ > 0)
                ch = gl->eighths[MAX(1, (int)fill_)];
            else if (level == 0 && v > 0)
                ch = gl->eighths[1];
            put(cv, x + 5 + w - 1 - i, y + r, ch == ' ' ? S_NONE : st, ch);
        }
    }
}

static int draw_graphs(Canvas *cv, int y, int height)
{
    if (height < 4)
        return y;
    int total = 2 + ngpus, inner = cv->w - 2;
    int k = MAX(1, MIN(total, (inner + 2) / 32));
    int gw = (inner - (k - 1) * 2) / k;
    for (int c = 0; c < k; c++) {
        /* order: CPU, each GPU, memory */
        char title[16];
        const History *h;
        int prec = 1;
        if (c == 0) {
            snprintf(title, sizeof title, "CPU");
            h = &hist_cpu;
        } else if (c <= ngpus) {
            snprintf(title, sizeof title, "GPU%d", c - 1);
            h = &hist_gpu[c - 1];
            prec = 0;
        } else {
            snprintf(title, sizeof title, "Mem");
            h = &hist_mem;
        }
        int x = 1 + c * (gw + 2);
        double cur = h->len ? hist_get(h, 0) : 0;
        int tx = text(cv, x, y, S_SECTION, title) + 1;
        textf(cv, tx, y, level_style(cur), "%.*f%%", prec, cur * 100);
        draw_graph(cv, x, y + 1, gw, height - 1, h);
    }
    return y + height;
}

static void draw_footer(Canvas *cv)
{
    char delay[16];
    snprintf(delay, sizeof delay, "%.1fs", opt.delay);
    const char *keys[][2] = {{"F1", "Help"}, {"F2", "Bars"}, {"F3", "Graphs"}, {"F4", "Procs"},
                             {"P/M", "Sort"}, {"+-", delay}, {"Spc", "Pause"}, {"F10", "Quit"}};
    int y = cv->h - 1, x = 0;
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
        x = text(cv, x, y, S_NONE, keys[i][0]);
        x = textf(cv, x, y, S_FLABEL, "%-*s", MAX(6, (int)strlen(keys[i][1]) + 1), keys[i][1]);
    }
    if (opt.paused)
        x = text(cv, x + 1, y, S_PAUSED, " PAUSED ");
    if (demo_mode)
        x = text(cv, x + 1, y, S_PAUSED, " DEMO ");
    const char *ver = "ktop " VERSION " ";
    if (x + (int)strlen(ver) <= cv->w)
        text(cv, cv->w - (int)strlen(ver), y, S_DIM, ver);
}

static void draw_help(Canvas *cv)
{
    static const char *const rows[][2] = {
        {"h  F1  ?", "toggle this help"},
        {"b  F2", "bar style: htop | blocks"},
        {"g  F3", "show/hide history graphs"},
        {"t  F4", "show/hide process list"},
        {"P  M", "sort processes by CPU / memory"},
        {"arrows PgUp PgDn", "scroll processes (Home/End)"},
        {"+  -", "change refresh delay"},
        {"space", "pause / resume sampling"},
        {"q  F10  Esc", "quit"},
    };
    int n = (int)(sizeof rows / sizeof *rows);
    int bw = MIN(cv->w - 2, 56), bh = MIN(cv->h - 2, n + 9);
    int x = (cv->w - bw) / 2, y = (cv->h - bh) / 2, end = x + bw - 2;
    for (int r = 0; r < bh; r++)
        fill(cv, x, y + r, bw, S_NONE, ' ');
    fill(cv, x, y, bw, S_LABEL, gl->h);
    fill(cv, x, y + bh - 1, bw, S_LABEL, gl->h);
    for (int r = 1; r < bh - 1; r++) {
        put(cv, x, y + r, S_LABEL, gl->v);
        put(cv, x + bw - 1, y + r, S_LABEL, gl->v);
    }
    put(cv, x, y, S_LABEL, gl->tl);
    put(cv, x + bw - 1, y, S_LABEL, gl->tr);
    put(cv, x, y + bh - 1, S_LABEL, gl->bl);
    put(cv, x + bw - 1, y + bh - 1, S_LABEL, gl->br);

    int limit = cv->limit;
    cv->limit = y + bh - 1; /* keep rows inside the box */
    int cx = x + 2, cy = y + 1;
    text_to(cv, cx, cy++, end, S_SECTION, "ktop " VERSION);
    static const struct { const char *label; struct { const char *s; int st; } p[4]; } legend[] = {
        {"CPU bars", {{"user", S_USER}, {"nice", S_NICE}, {"system", S_SYS}, {"steal", S_STEAL}}},
        {"Mem bars", {{"used", S_USER}, {"buffers", S_BUF}, {"cache", S_CACHE}, {NULL, 0}}},
        {"GPU bars", {{"<60%", S_OK}, {"<85%", S_WARN}, {">=85%", S_CRIT}, {"VRAM", S_VRAM}}},
    };
    for (int i = 0; i < 3; i++, cy++) {
        int lx = text_to(cv, cx, cy, end, S_DIM, legend[i].label) + 3;
        for (int j = 0; j < 4 && legend[i].p[j].s; j++)
            lx = text_to(cv, lx, cy, end, legend[i].p[j].st, legend[i].p[j].s) + 1;
    }
    cy++;
    for (int i = 0; i < n; i++, cy++) {
        text_to(cv, cx, cy, end, S_SECTION, rows[i][0]);
        text_to(cv, cx + 18, cy, end, S_NONE, rows[i][1]);
    }
    text_to(cv, cx, cy + 1, end, S_DIM, "press any key to close");
    cv->limit = limit;
}

static int show_gpu_panel(void)
{
    return opt.gpu && (ngpus || gpu_error[0]);
}

/* Lay out the interactive screen. */
static void render(Canvas *cv)
{
    canvas_clear(cv);
    cv->limit = cv->h;
    if (cv->w < MIN_W || cv->h < MIN_H) {
        char msg[96];
        snprintf(msg, sizeof msg, "Terminal too small (%dx%d, need %dx%d)", cv->w, cv->h, MIN_W, MIN_H);
        text(cv, MAX(0, (cv->w - (int)strlen(msg)) / 2), cv->h / 2, S_CRIT, msg);
        return;
    }
    draw_header(cv);
    int bottom = cv->h - 1; /* footer row */
    cv->limit = bottom;
    int y = draw_cpu(cv, 2, cv->h) + 1;
    y = draw_mem(cv, y);
    if (show_gpu_panel()) {
        y = draw_gpus(cv, y + 1);
        int room = bottom - y - 1;
        if (ngpu_procs && room >= 2) {
            int rows = MIN(ngpu_procs + 1, opt.graphs || opt.procs ? MIN(6, room) : room);
            y = draw_gpu_procs(cv, y + 1, rows);
        }
    }
    int room = bottom - y - 1; /* after a spacer row */
    if (opt.graphs && room >= 4) {
        /* the process list keeps at least a header and four rows */
        int gh = opt.procs ? MIN(MIN(8, room / 2), room - 6) : room;
        if (gh >= 4)
            y = draw_graphs(cv, y + 1, gh);
    }
    if (opt.procs)
        draw_procs(cv, y + 1, bottom - y - 1);
    cv->limit = cv->h;
    draw_footer(cv);
    if (opt.help)
        draw_help(cv);
}

/* Unbounded layout for --once. Returns the number of rows used. */
static int render_once(Canvas *cv)
{
    canvas_clear(cv);
    cv->limit = cv->h;
    draw_header(cv);
    int y = draw_cpu(cv, 2, 0) + 1;
    y = draw_mem(cv, y);
    if (show_gpu_panel()) {
        y = draw_gpus(cv, y + 1);
        if (ngpu_procs)
            y = draw_gpu_procs(cv, y + 1, ngpu_procs + 1);
    }
    if (opt.procs)
        y = draw_procs(cv, y + 1, 11);
    return MIN(y, cv->h);
}

/* ------------------------------------------------------------------------- */
/* Output                                                                    */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *p;
    size_t len, cap;
} Buf;

static void buf_add(Buf *b, const char *s, size_t n)
{
    if (b->len + n > b->cap) {
        size_t cap = (b->len + n) * 2 + 4096;
        char *p = realloc(b->p, cap);
        if (!p)
            return;
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
}

static void buf_str(Buf *b, const char *s)
{
    buf_add(b, s, strlen(s));
}

static void buf_glyph(Buf *b, uint16_t c)
{
    char u[3];
    if (c < 0x80) {
        u[0] = (char)c;
        buf_add(b, u, 1);
    } else if (c < 0x800) {
        u[0] = (char)(0xC0 | (c >> 6));
        u[1] = (char)(0x80 | (c & 63));
        buf_add(b, u, 2);
    } else {
        u[0] = (char)(0xE0 | (c >> 12));
        u[1] = (char)(0x80 | ((c >> 6) & 63));
        u[2] = (char)(0x80 | (c & 63));
        buf_add(b, u, 3);
    }
}

static void buf_style(Buf *b, int st)
{
    const char *s = opt.color ? sgr_color[st] : sgr_mono[st];
    buf_str(b, "\033[0");
    if (s && s[0]) {
        buf_str(b, ";");
        buf_str(b, s);
    }
    buf_str(b, "m");
}

/* Emit only the cells that differ from what is on screen (all of them if `full`). */
static void diff_frame(Buf *out, const Canvas *cv, Cell *shown, int full)
{
    int cx = -1, cy = -1, st = -1;
    if (full)
        buf_str(out, "\033[0m\033[2J");
    for (int y = 0; y < cv->h; y++) {
        for (int x = 0; x < cv->w; x++) {
            int i = y * cv->w + x;
            Cell c = cv->c[i];
            if (!full && c.ch == shown[i].ch && c.st == shown[i].st)
                continue;
            shown[i] = c;
            if (full && c.ch == ' ' && c.st == S_NONE)
                continue;
            if (x != cx || y != cy) {
                const Cell *row = &cv->c[y * cv->w];
                int gap = y == cy ? x - cx : 0, j = cx; /* unchanged cells skipped on this row */
                if (gap > 0 && gap <= 3)
                    while (j < x && row[j].st == st && row[j].ch < 0x80)
                        j++;
                if (gap > 0 && j == x) {
                    /* a short gap in the current style: repeating it is shorter than any jump */
                    for (j = cx; j < x; j++)
                        buf_glyph(out, row[j].ch);
                } else {
                    char seq[32];
                    int n = gap > 0 ? snprintf(seq, sizeof seq, "\033[%dG", x + 1)
                                    : snprintf(seq, sizeof seq, "\033[%d;%dH", y + 1, x + 1);
                    buf_add(out, seq, (size_t)n);
                }
            }
            if (c.st != st)
                buf_style(out, st = c.st);
            buf_glyph(out, c.ch);
            cx = x + 1;
            cy = y;
        }
    }
    if (st >= 0)
        buf_str(out, "\033[0m");
}

static void print_rows(Buf *out, const Canvas *cv, int rows, int color)
{
    for (int y = 0; y < rows; y++) {
        const Cell *r = &cv->c[y * cv->w];
        int end = cv->w;
        while (end && r[end - 1].ch == ' ' && (!color || r[end - 1].st != S_COLHDR))
            end--;
        int st = S_NONE;
        for (int x = 0; x < end; x++) {
            if (color && r[x].st != st)
                buf_style(out, st = r[x].st);
            buf_glyph(out, r[x].ch);
        }
        if (st != S_NONE)
            buf_str(out, "\033[0m");
        buf_str(out, "\n");
    }
}

/* ------------------------------------------------------------------------- */
/* Terminal                                                                  */
/* ------------------------------------------------------------------------- */

static volatile sig_atomic_t got_quit, got_winch, got_stop, got_cont;
static int sigpipe_fd[2] = {-1, -1};
static struct termios term_orig;
static int term_active;

static void on_signal(int sig)
{
    int saved = errno;
    if (sig == SIGWINCH)
        got_winch = 1;
    else if (sig == SIGTSTP)
        got_stop = 1;
    else if (sig == SIGCONT)
        got_cont = 1;
    else
        got_quit = 1;
    if (write(sigpipe_fd[1], "", 1) < 0) {
        /* pipe full: a wake-up is already pending */
    }
    errno = saved;
}

static void set_handler(int sig, void (*fn)(int))
{
    struct sigaction sa = {0};
    sa.sa_handler = fn; /* no SA_RESTART: a blocked write must return */
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, NULL);
}

/* Write everything; gives up if a quit was requested while the terminal is stalled. */
static int write_all(const char *p, size_t n, int restoring)
{
    while (n) {
        struct pollfd pf = {STDOUT_FILENO, POLLOUT, 0};
        int r = poll(&pf, 1, restoring ? 500 : 200);
        if (!restoring && got_quit)
            return -1;
        if (r == 0) {
            if (restoring)
                return -1;
            continue;
        }
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        ssize_t w = write(STDOUT_FILENO, p, MIN(n, (size_t)4096));
        if (w < 0) {
            if (errno == EINTR || errno == EAGAIN)
                continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static int term_enter(void)
{
    struct termios t = term_orig;
    t.c_lflag &= (tcflag_t)~(ICANON | ECHO | IEXTEN);
    t.c_iflag &= (tcflag_t)~(ICRNL);
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &t))
        return -1;
    term_active = 1;
    /* alternate screen, hide cursor, no auto-wrap (so the last cell can be written) */
    static const char s[] = "\033[?1049h\033[?25l\033[?7l";
    return write_all(s, sizeof s - 1, 0);
}

static void term_leave(void)
{
    if (!term_active)
        return;
    static const char s[] = "\033[0m\033[?7h\033[?25h\033[?1049l";
    write_all(s, sizeof s - 1, 1);
    tcsetattr(STDIN_FILENO, TCSANOW, &term_orig);
    term_active = 0;
}

static void term_size(int *w, int *h)
{
    struct winsize ws;
    *w = 80;
    *h = 24;
    if (!ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) && ws.ws_col && ws.ws_row) {
        *w = ws.ws_col;
        *h = ws.ws_row;
    }
    *w = MIN(*w, MAX_W);
    *h = MIN(*h, MAX_H);
}

/* ------------------------------------------------------------------------- */
/* Input                                                                     */
/* ------------------------------------------------------------------------- */

enum {
    K_NONE = 0, K_ESC = 27, K_F1 = 256, K_F2, K_F3, K_F4, K_F10,
    K_UP, K_DOWN, K_PGUP, K_PGDN, K_HOME, K_END, K_OTHER
};

/*
 * Decode one key from s[0..n). Returns the number of bytes consumed, or 0 if the
 * buffer ends inside an escape sequence.
 */
static int parse_key(const unsigned char *s, int n, int *key)
{
    if (n <= 0)
        return 0;
    if (s[0] != 27) {
        *key = s[0];
        return 1;
    }
    if (n < 2)
        return 0;
    *key = K_OTHER;
    if (s[1] == 'O') { /* SS3 */
        if (n < 3)
            return 0;
        switch (s[2]) {
        case 'P': *key = K_F1; break;
        case 'Q': *key = K_F2; break;
        case 'R': *key = K_F3; break;
        case 'S': *key = K_F4; break;
        case 'A': *key = K_UP; break;
        case 'B': *key = K_DOWN; break;
        case 'H': *key = K_HOME; break;
        case 'F': *key = K_END; break;
        default: break;
        }
        return 3;
    }
    if (s[1] != '[') {
        if (s[1] == 27) { /* two escapes: the first one stands alone */
            *key = K_ESC;
            return 1;
        }
        return 2; /* Alt+key: ignore */
    }
    if (n < 3)
        return 0;
    if (s[2] == '[') { /* Linux console F1-F5 */
        if (n < 4)
            return 0;
        if (s[3] >= 'A' && s[3] <= 'D')
            *key = K_F1 + (s[3] - 'A');
        return 4;
    }
    int i = 2;
    while (i < n && s[i] >= 0x20 && s[i] < 0x40)
        i++;
    if (i >= n)
        return n >= 32 ? n : 0;
    int num = isdigit(s[2]) ? atoi((const char *)s + 2) : 0; /* terminated by s[i] */
    switch (s[i]) {
    case 'A': *key = K_UP; break;
    case 'B': *key = K_DOWN; break;
    case 'H': *key = K_HOME; break;
    case 'F': *key = K_END; break;
    case '~':
        switch (num) {
        case 1: case 7: *key = K_HOME; break;
        case 4: case 8: *key = K_END; break;
        case 5: *key = K_PGUP; break;
        case 6: *key = K_PGDN; break;
        case 11: *key = K_F1; break;
        case 12: *key = K_F2; break;
        case 13: *key = K_F3; break;
        case 14: *key = K_F4; break;
        case 21: *key = K_F10; break;
        default: break;
        }
        break;
    default: break;
    }
    return i + 1;
}

/* Apply a key press. Returns 0 to quit, 1 to continue, 2 to continue and resample soon. */
static int handle_key(int key, int page)
{
    if (opt.help) {
        opt.help = 0;
        return 1;
    }
    switch (key) {
    case 'q': case 'Q': case K_ESC: case K_F10:
        return 0;
    case 'h': case '?': case K_F1:
        opt.help = 1;
        break;
    case 'b': case K_F2:
        opt.blocks = !opt.blocks;
        break;
    case 'g': case K_F3:
        opt.graphs = !opt.graphs;
        break;
    case 't': case K_F4:
        opt.procs = !opt.procs;
        procs_reset(); /* not scanned at all while hidden */
        opt.scroll = 0;
        if (opt.procs)
            sample_procs(); /* list at once; CPU% follows with the next sample */
        return opt.procs && !opt.paused ? 2 : 1;
    case 'P': case 'M': case 'p': case 'm':
        sort_by_mem = key == 'M' || key == 'm';
        procs_sort();
        opt.scroll = 0;
        break;
    case K_UP: case 'k':
        opt.scroll = MAX(0, opt.scroll - 1);
        break;
    case K_DOWN: case 'j': /* draw_procs() clamps these to the last page */
        opt.scroll = MIN(opt.scroll + 1, plist.n);
        break;
    case K_PGUP:
        opt.scroll = MAX(0, opt.scroll - page);
        break;
    case K_PGDN:
        opt.scroll = MIN(opt.scroll + page, plist.n);
        break;
    case K_HOME:
        opt.scroll = 0;
        break;
    case K_END:
        opt.scroll = plist.n;
        break;
    case '+': case '=':
        if (opt.delay < 10) /* a longer --delay is left alone */
            opt.delay = MIN(10.0, opt.delay + (opt.delay < 0.95 ? 0.1 : 0.5));
        break;
    case '-': case '_':
        opt.delay -= opt.delay > 1.05 ? 0.5 : 0.1;
        opt.delay = MAX(opt.delay, MIN_DELAY);
        break;
    case ' ':
        opt.paused = !opt.paused;
        return opt.paused ? 1 : 2;
    default:
        break;
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Main loops                                                                */
/* ------------------------------------------------------------------------- */

static int run_tui(void)
{
    if (tcgetattr(STDIN_FILENO, &term_orig)) {
        perror("ktop: tcgetattr");
        return 1;
    }
    if (pipe2(sigpipe_fd, O_NONBLOCK | O_CLOEXEC)) {
        perror("ktop: pipe");
        return 1;
    }
    static const int sigs[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGWINCH, SIGTSTP, SIGCONT};
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++)
        set_handler(sigs[i], on_signal);
    signal(SIGPIPE, SIG_IGN);

    Canvas cv = {0};
    Cell *shown = NULL;
    Buf out = {0};
    unsigned char in[128];
    int inlen = 0, status = 0, resize = 1, full = 1, dirty = 1;
    double esc_deadline = 0;

    sys_sample();
    double next = mono_now() + MIN(0.3, opt.delay); /* quick second sample: first real rates */
    if (term_enter()) {
        status = got_quit ? 0 : 1;
        goto done;
    }

    while (!got_quit) {
        if (got_stop) {
            got_stop = 0;
            term_leave();
            signal(SIGTSTP, SIG_DFL);
            raise(SIGTSTP); /* stops here until SIGCONT */
            set_handler(SIGTSTP, on_signal);
            got_cont = 1;
        }
        if (got_cont) {
            got_cont = 0;
            if (term_enter())
                break;
            resize = 1;
        }
        if (got_winch) {
            got_winch = 0;
            resize = 1;
        }
        if (resize) {
            resize = 0;
            term_size(&cv.w, &cv.h);
            free(cv.c);
            free(shown);
            cv.c = malloc((size_t)cv.w * (size_t)cv.h * sizeof *cv.c);
            shown = malloc((size_t)cv.w * (size_t)cv.h * sizeof *shown);
            if (!cv.c || !shown) {
                status = 1;
                break;
            }
            full = dirty = 1;
        }
        double now = mono_now();
        if (now >= next) {
            if (!opt.paused) {
                sys_sample();
                dirty = 1;
            }
            now = mono_now();
            next = now + opt.delay;
        }
        if (dirty) {
            render(&cv);
            out.len = 0;
            diff_frame(&out, &cv, shown, full);
            if (write_all(out.p, out.len, 0)) {
                status = got_quit ? 0 : 1;
                break;
            }
            full = dirty = 0;
        }
        if (got_winch || got_stop || got_cont || got_quit)
            continue;

        double wait = next - mono_now();
        if (inlen && esc_deadline - mono_now() < wait)
            wait = esc_deadline - mono_now();
        struct pollfd pf[2] = {{STDIN_FILENO, POLLIN, 0}, {sigpipe_fd[0], POLLIN, 0}};
        /* round up so we do not wake early and spin */
        int r = poll(pf, 2, wait > 0 ? (int)(wait * 1000) + 1 : 0);
        if (r < 0 && errno != EINTR) {
            status = 1;
            break;
        }
        if (r > 0 && (pf[1].revents & POLLIN)) {
            char drain[64];
            while (read(sigpipe_fd[0], drain, sizeof drain) > 0)
                ;
        }
        int got_input = 0;
        if (r > 0 && (pf[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(STDIN_FILENO, in + inlen, sizeof in - 1 - (size_t)inlen);
            if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN))
                break; /* terminal went away */
            if (n > 0) {
                inlen += (int)n;
                got_input = 1;
            }
        }
        int expired = inlen && !got_input && mono_now() >= esc_deadline;
        int used = 0;
        while (used < inlen) {
            int key = K_NONE;
            int k = parse_key(in + used, inlen - used, &key);
            if (!k) {
                if (!expired)
                    break;
                /* a lone Esc, or a truncated sequence which is dropped */
                key = inlen - used == 1 ? K_ESC : K_OTHER;
                k = inlen - used;
            }
            used += k;
            int act = handle_key(key, MAX(1, cv.h / 3));
            if (!act)
                goto done;
            if (act == 2)
                next = mono_now() + (opt.paused ? opt.delay : MIN(0.3, opt.delay));
            dirty = 1;
        }
        memmove(in, in + used, (size_t)(inlen - used));
        inlen -= used;
        if (inlen && got_input)
            esc_deadline = mono_now() + 0.1;
    }
done:
    term_leave();
    free(cv.c);
    free(shown);
    free(out.p);
    return status;
}

static int run_once(void)
{
    sys_sample();
    struct timespec ts = {0, 500000000L};
    while (nanosleep(&ts, &ts) && errno == EINTR)
        ;
    sys_sample();

    int w = 0;
    struct winsize ws;
    const char *cols = getenv("COLUMNS");
    if (cols)
        w = atoi(cols);
    if (w <= 0 && !ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws))
        w = ws.ws_col;
    if (w <= 0)
        w = 100;
    w = MAX(MIN_W, MIN(w, MAX_W));

    Canvas cv = {.w = w, .h = 40 + sys.ncores + ngpus * 5 + ngpu_procs};
    cv.c = malloc((size_t)cv.w * (size_t)cv.h * sizeof *cv.c);
    if (!cv.c)
        return 1;
    int rows = render_once(&cv);
    Buf out = {0};
    print_rows(&out, &cv, rows, opt.color && isatty(STDOUT_FILENO));
    int bad = fwrite(out.p, 1, out.len, stdout) != out.len || fflush(stdout);
    free(out.p);
    free(cv.c);
    return bad ? 1 : 0;
}

static void usage(FILE *f)
{
    fputs("usage: ktop [options]\n"
          "  -d, --delay SEC   refresh interval in seconds (default 1.0, minimum 0.2)\n"
          "      --blocks      solid block bars instead of htop-style |||| bars\n"
          "      --no-graphs   hide the history graphs\n"
          "      --no-procs    no process list (and no /proc scan: lowest CPU use)\n"
          "      --no-gpu      skip GPU detection (lowest memory use)\n"
          "  -m, --sort-mem    sort processes by memory instead of CPU\n"
          "      --no-color    disable colors (NO_COLOR is honoured too)\n"
          "      --ascii       plain ASCII glyphs (automatic on non-UTF-8 locales)\n"
          "      --once        print one snapshot to stdout and exit\n"
          "      --demo        show a simulated GPU server instead of this machine\n"
          "  -V, --version     show the version\n"
          "  -h, --help        show this help\n",
          f);
}

static int locale_is_utf8(void)
{
    /* Look at the environment rather than calling setlocale(), which maps the locale archive. */
    const char *names[] = {"LC_ALL", "LC_CTYPE", "LANG"};
    for (int i = 0; i < 3; i++) {
        const char *v = getenv(names[i]);
        if (v && v[0])
            return strcasestr(v, "utf-8") || strcasestr(v, "utf8");
    }
    return 0;
}

#ifndef KTOP_TEST
int main(int argc, char **argv)
{
    enum { O_BLOCKS = 1000, O_NOGRAPHS, O_NOPROCS, O_NOGPU, O_NOCOLOR, O_ASCII, O_ONCE, O_DEMO };
    static const struct option longs[] = {
        {"delay", required_argument, 0, 'd'},   {"blocks", no_argument, 0, O_BLOCKS},
        {"no-graphs", no_argument, 0, O_NOGRAPHS}, {"no-procs", no_argument, 0, O_NOPROCS},
        {"no-gpu", no_argument, 0, O_NOGPU},    {"no-color", no_argument, 0, O_NOCOLOR},
        {"ascii", no_argument, 0, O_ASCII},     {"once", no_argument, 0, O_ONCE},
        {"demo", no_argument, 0, O_DEMO},
        {"sort-mem", no_argument, 0, 'm'},      {"version", no_argument, 0, 'V'},
        {"help", no_argument, 0, 'h'},          {0, 0, 0, 0},
    };
    int c, want_demo = 0;
    opt.ascii = !locale_is_utf8();
    while ((c = getopt_long(argc, argv, "d:mVh", longs, NULL)) != -1) {
        switch (c) {
        case 'd': {
            char *end;
            double d = strtod(optarg, &end);
            if (end == optarg || *end || !(d >= 0 && d <= MAX_DELAY)) {
                fprintf(stderr, "ktop: invalid delay '%s'\n", optarg);
                return 2;
            }
            opt.delay = MAX(d, MIN_DELAY);
            break;
        }
        case O_BLOCKS: opt.blocks = 1; break;
        case O_NOGRAPHS: opt.graphs = 0; break;
        case O_NOPROCS: opt.procs = 0; break;
        case O_NOGPU: opt.gpu = 0; break;
        case O_NOCOLOR: opt.color = 0; break;
        case O_ASCII: opt.ascii = 1; break;
        case O_ONCE: opt.once = 1; break;
        case O_DEMO: want_demo = 1; break;
        case 'm': sort_by_mem = 1; break;
        case 'V': puts("ktop " VERSION); return 0;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "ktop: unexpected argument '%s'\n", argv[optind]);
        return 2;
    }
    const char *no_color = getenv("NO_COLOR");
    if (no_color && no_color[0]) /* per no-color.org, an empty value does not count */
        opt.color = 0;
    gl = opt.ascii ? &glyphs_ascii : &glyphs_utf8;

    if (!opt.once && (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))) {
        fputs("ktop: not a terminal (use --once for a snapshot)\n", stderr);
        return 1;
    }
    if (want_demo) {
        demo_init(); /* nothing below touches /proc, /sys or a GPU driver */
    } else {
        sys_init();
        if (fd_stat < 0 || fd_mem < 0) {
            fputs("ktop: cannot read /proc\n", stderr);
            return 1;
        }
        if (opt.gpu) {
            nvml_open();
            amd_scan("/sys/class/drm");
        }
    }
    int status = opt.once ? run_once() : run_tui();
    nvml_close();
    return status;
}
#endif
