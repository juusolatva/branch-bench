/*
 * fake_perf.c — LD_PRELOAD shim that fakes perf counters and cpufreq sysfs
 *
 * CI runners are VMs without a hardware PMU or cpufreq, so the code paths
 * that use them never run there.  This shim lets the coverage build reach
 * them anyway:
 *
 *  - perf_event_open(2) through syscall() returns a /dev/null fd instead of
 *    a real counter, for the generic events named in FAKE_PERF_EVENTS
 *    (comma-separated: branches, misses, cycles; default all three).  Other
 *    events fail with ENOENT.
 *  - ioctl() on the group leader enables, disables and resets the group, and
 *    read() (or __read_chk() under _FORTIFY_SOURCE) returns counts derived
 *    from the time the group was enabled: 1 branch and 3 cycles per ns, 1
 *    miss per 20 ns.  The first three reads exercise the error paths: a
 *    group that never ran, counters that were time-shared, and a short read.
 *  - fopen() of /proc/cpuinfo and of cpufreq's cpuinfo_max_freq returns
 *    fixed contents, and sysconf(_SC_NPROCESSORS_CONF) reports 4 CPUs, so
 *    every fake clock is read whatever the host's CPU count.
 *
 * Counts are for coverage only and mean nothing.  Not for measurements.
 *
 * Build: gcc -shared -fPIC -o fake_perf.so fake_perf.c -ldl
 *        (not -pedantic: casting dlsym()'s result to a function pointer is
 *        what POSIX requires but ISO C forbids)
 * Use:   LD_PRELOAD=$PWD/fake_perf.so ./branch_bench_cov ...
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>

#define MAX_FAKE 8

static int      n_fake = 0;
static int      leader = -1;
static uint64_t config_of[MAX_FAKE];
static uint64_t elapsed_ns = 0;     /* time enabled since the last reset */
static uint64_t total_enabled_ns = 0;
static uint64_t total_running_ns = 0;
static uint64_t trial_running_ns = 0;
static uint64_t enabled_at = 0;     /* 0 while disabled */
static int      reads = 0;
static int      sample_pending = 0;

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

typedef struct {
    uint64_t    config;
    const char *name;
    uint64_t    mul;
    uint64_t    div;
} FakeEvent;

static const FakeEvent fake_events[] = {
    { PERF_COUNT_HW_BRANCH_INSTRUCTIONS, "branches", 1,  1 },
    { PERF_COUNT_HW_BRANCH_MISSES,       "misses",   1, 20 },
    { PERF_COUNT_HW_CPU_CYCLES,          "cycles",   3,  1 },
};

#define NUM_FAKE_EVENTS ((int)(sizeof fake_events / sizeof fake_events[0]))

static const FakeEvent *find_event(uint64_t config)
{
    for (int i = 0; i < NUM_FAKE_EVENTS; i++)
        if (fake_events[i].config == config)
            return &fake_events[i];
    return NULL;
}

/* Whether p, a match inside the comma-separated list, starts an item. */
static int starts_item(const char *list, const char *p)
{
    return p == list || p[-1] == ',';
}

/* Whether c, the character after a match, ends an item. */
static int ends_item(char c)
{
    return c == ',' || c == '\0';
}

static int event_allowed(uint64_t config)
{
    const FakeEvent *ev = find_event(config);
    if (!ev) return 0;
    const char *list = getenv("FAKE_PERF_EVENTS");
    if (!list) return 1;
    size_t len = strlen(ev->name);
    for (const char *p = list; (p = strstr(p, ev->name)) != NULL; p += len)
        if (starts_item(list, p) && ends_item(p[len]))
            return 1;
    return 0;
}

/* A generic event named in FAKE_PERF_EVENTS, with room left, opened in the
 * group (the first one as its leader). */
static int can_open(const struct perf_event_attr *attr, int group_fd)
{
    if (attr->type != PERF_TYPE_HARDWARE) return 0;
    if (!event_allowed(attr->config)) return 0;
    if (n_fake == MAX_FAKE) return 0;
    return group_fd == leader;
}

static long fake_perf_event_open(const struct perf_event_attr *attr, int group_fd)
{
    if (!can_open(attr, group_fd)) {
        errno = ENOENT;
        return -1;
    }
    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    if (leader < 0) leader = fd;
    config_of[n_fake] = attr->config;
    n_fake++;
    return fd;
}

long syscall(long number, ...)
{
    va_list ap;
    va_start(ap, number);

    /* Read perf_event_open's arguments with their real types: callers pass
     * five (attr, pid, cpu, group_fd, flags), so reading six longs would
     * read past the end. */
    if (number == __NR_perf_event_open) {
        const struct perf_event_attr *attr = va_arg(ap, const struct perf_event_attr *);
        (void)va_arg(ap, int);              /* pid */
        (void)va_arg(ap, int);              /* cpu */
        int group_fd = va_arg(ap, int);
        va_end(ap);                         /* flags not needed */
        return fake_perf_event_open(attr, group_fd);
    }

    long a[6];
    for (int i = 0; i < 6; i++) a[i] = va_arg(ap, long);
    va_end(ap);

    static long (*real)(long, ...);
    if (!real) real = (long (*)(long, ...))dlsym(RTLD_NEXT, "syscall");
    return real(number, a[0], a[1], a[2], a[3], a[4], a[5]);
}

static int is_leader(int fd)
{
    return fd >= 0 && fd == leader;
}

static void reset_group(void)
{
    elapsed_ns = 0;
    trial_running_ns = 0;
    if (enabled_at) enabled_at = mono_ns();
}

static void enable_group(void)
{
    if (!enabled_at) enabled_at = mono_ns();
}

/* Time the group ran in the trial that just ended: not at all in the first,
 * half of it (time-shared) in the second, all of it after that. */
static uint64_t trial_running(void)
{
    if (reads == 1) return 0;
    if (reads == 2) return elapsed_ns / 2;
    return elapsed_ns;
}

static void disable_group(void)
{
    if (enabled_at) {
        elapsed_ns += mono_ns() - enabled_at;
        reads++;
        trial_running_ns = trial_running();
        total_enabled_ns += elapsed_ns;
        total_running_ns += trial_running_ns;
        sample_pending = 1;
    }
    enabled_at = 0;
}

static void group_ioctl(unsigned long request)
{
    if (request == PERF_EVENT_IOC_RESET)
        reset_group();
    else if (request == PERF_EVENT_IOC_ENABLE)
        enable_group();
    else if (request == PERF_EVENT_IOC_DISABLE)
        disable_group();
}

int ioctl(int fd, unsigned long request, ...)
{
    if (is_leader(fd)) {
        group_ioctl(request);
        return 0;
    }

    /* Read the third argument only to pass it on: the perf calls above pass
     * an int flag, not a pointer. */
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);

    static int (*real)(int, unsigned long, ...);
    if (!real) real = (int (*)(int, unsigned long, ...))dlsym(RTLD_NEXT, "ioctl");
    return real(fd, request, arg);
}

/* Member i's count for the time the group ran in the last trial. */
static uint64_t member_count(int i)
{
    const FakeEvent *ev = find_event(config_of[i]);
    return ev ? (trial_running_ns * ev->mul) / ev->div : 0;
}

/* The group read: nr, time_enabled, time_running, then one value per
 * member.  The read that ends the third trial comes up one value short. */
static ssize_t read_group(void *buf, size_t count)
{
    uint64_t v[3 + MAX_FAKE];
    size_t want = (size_t)(3 + n_fake) * sizeof(uint64_t);
    v[0] = (uint64_t)n_fake;
    v[1] = total_enabled_ns;
    v[2] = total_running_ns;
    for (int i = 0; i < n_fake; i++)
        v[3 + i] = member_count(i);
    if (sample_pending && reads == 3) want -= sizeof(uint64_t);
    sample_pending = 0;
    if (want > count) want = count;
    memcpy(buf, v, want);
    return (ssize_t)want;
}

static ssize_t fake_read(int fd, void *buf, size_t count)
{
    if (is_leader(fd))
        return read_group(buf, count);

    static ssize_t (*real)(int, void *, size_t);
    if (!real) real = (ssize_t (*)(int, void *, size_t))dlsym(RTLD_NEXT, "read");
    return real(fd, buf, count);
}

ssize_t read(int fd, void *buf, size_t count)
{
    return fake_read(fd, buf, count);
}

/* With _FORTIFY_SOURCE (e.g. clang -O2 -D_FORTIFY_SOURCE=2), calls whose
 * buffer size the compiler knows can go to glibc's __read_chk() instead of
 * read(). */
ssize_t __read_chk(int fd, void *buf, size_t count, size_t buflen)
{
    if (count > buflen) abort();    /* glibc's __chk_fail() aborts too */
    return fake_read(fd, buf, count);
}

/* branch_bench.c prefers Model over model name over Hardware, whatever their
 * order, and skips empty values and keys that only start with a known one.
 * The flags line is longer than branch_bench.c's 256-byte line buffer, and
 * its second chunk starts with "Model": that text is not at the start of a
 * line, so it must be skipped.  The escape character in the winning value
 * must become a space, and its " @ " base clock must be replaced by the
 * cpufreq maximum: CI checks the report heading for "Fake Board @ 3.60 GHz". */
#define FLAGS_CHUNK 255 /* bytes one fgets() into char[256] reads */
static char cpuinfo[1024];

static void build_cpuinfo(void)
{
    char flags[FLAGS_CHUNK + 1];
    int n = snprintf(flags, sizeof flags, "flags\t\t: ");
    memset(flags + n, 'f', FLAGS_CHUNK - (size_t)n);
    flags[FLAGS_CHUNK] = '\0';
    snprintf(cpuinfo, sizeof cpuinfo,
             "processor\t: 0\n"
             "model name\t: Fake CPU 1234 @ 2.40GHz\n"
             "Hardware\t: Fake SoC\n"
             "%sModel\t\t: Second chunk of the flags line\n"
             "Model name\t: Not a Model entry\n"
             "Model\t\t: \n"
             "Model\t\t: Fake\x1b" "Board @ 2.40GHz\n"
             "Model\t\t: Not used after the first Model\n", flags);
}

/* Per-CPU maximum clock in kHz: a lower value, a higher one, an unparsable
 * one, then lower ones again (FAKE_CPUS of them; see sysconf()). */
#define FAKE_CPUS 4
static char khz_low[]  = "2400000\n";
static char khz_high[] = "3600000\n";
static char khz_bad[]  = "n/a\n";

/* branch_bench.c reads the clock of each of _SC_NPROCESSORS_CONF CPUs.  The
 * real count would skip cpu1's higher clock on a one-CPU host and fail CI's
 * "Fake Board @ 3.60 GHz" check. */
long sysconf(int name)
{
    static long (*real)(int);
    if (name == _SC_NPROCESSORS_CONF)
        return FAKE_CPUS;
    if (!real) real = (long (*)(int))dlsym(RTLD_NEXT, "sysconf");
    return real(name);
}

FILE *fopen(const char *path, const char *mode)
{
    long cpu;
    char tail[32];
    if (strcmp(path, "/proc/cpuinfo") == 0) {
        build_cpuinfo();
        return fmemopen(cpuinfo, strlen(cpuinfo), "r");
    }
    if (sscanf(path, "/sys/devices/system/cpu/cpu%ld/cpufreq/%31s", &cpu, tail) == 2 &&
        strcmp(tail, "cpuinfo_max_freq") == 0) {
        char *s = cpu == 1 ? khz_high : cpu == 2 ? khz_bad : khz_low;
        return fmemopen(s, strlen(s), "r");
    }

    static FILE *(*real)(const char *, const char *);
    if (!real) real = (FILE *(*)(const char *, const char *))dlsym(RTLD_NEXT, "fopen");
    return real(path, mode);
}
