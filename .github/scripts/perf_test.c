/* Deterministic tests of the real perf code; no hardware PMU is needed.
 * Reads return Linux-style cumulative scheduling times.
 *
 * The #defines below rename every read() and ioctl() call in branch_bench.c,
 * so all of them reach the stubs, which serve only perf counter reads
 * (test_read asserts when it runs out of samples).  If branch_bench.c starts
 * calling read() or ioctl() for anything else, e.g. sysfs, make the stubs
 * pass those calls through.
 *
 * The system headers branch_bench.c uses are included first, so the renames
 * never reach them: with _FORTIFY_SOURCE, <unistd.h> defines an inline read()
 * wrapper that calls glibc directly, and renaming it to test_read made Clang
 * inline that wrapper instead of calling the stub.  Keep this list in sync
 * with branch_bench.c's includes. */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#undef _DEFAULT_SOURCE /* <features.h> redefined it; branch_bench.c defines it */

ssize_t test_read(int fd, void *buf, size_t count);
int test_ioctl(int fd, unsigned long request, ...);

#define main benchmark_main
#define read test_read
#define ioctl test_ioctl
#include "../../branch_bench.c"
#undef main
#undef read
#undef ioctl
#undef NDEBUG /* the asserts are the tests */
#include <assert.h>

static u64 samples[8][3 + CTR_COUNT];
static unsigned sample_count;
static unsigned sample_next;
static ssize_t sample_sizes[8];
static unsigned long ioctl_failure;

int test_ioctl(int fd, unsigned long request, ...)
{
    (void)fd;
    return request == ioctl_failure ? -1 : 0;
}

ssize_t test_read(int fd, void *buf, size_t count)
{
    (void)fd;
    assert(sample_next < sample_count);
    assert(count >= sizeof samples[0]);
    memcpy(buf, samples[sample_next], sizeof samples[0]);
    return sample_sizes[sample_next++];
}

static void sample(u64 enabled, u64 running, u64 value)
{
    assert(sample_count < sizeof samples / sizeof samples[0]);
    sample_sizes[sample_count] = sizeof samples[0];
    u64 *s = samples[sample_count++];
    s[0] = CTR_COUNT;
    s[1] = enabled;
    s[2] = running;
    for (int c = 0; c < CTR_COUNT; c++) s[3 + c] = value;
}

/* Runs fn with stdout pointed at a temporary file, which is returned. */
static FILE *capture_stdout(void (*fn)(void))
{
    FILE *out = tmpfile();
    assert(out);
    fflush(stdout);
    int saved = dup(STDOUT_FILENO);
    int redirected = saved >= 0 && dup2(fileno(out), STDOUT_FILENO) >= 0;
    assert(redirected);
    fn();
    fflush(stdout);
    int restored = dup2(saved, STDOUT_FILENO) >= 0;
    close(saved);
    assert(restored);
    return out;
}

/* print_miss_cost() and emit_ratio() take their arguments from here, so that
 * capture_stdout() can run them. */
static FILE *summary_report;
static Result summary_pred, summary_unpred;
static double ratio_num_ms, ratio_denom_ms;

static void print_summary_cost(void)
{
    print_miss_cost(summary_report, &summary_pred, &summary_unpred);
}

static void print_summary_ratio(void)
{
    static const RatioText text = {"", "ratio", ""};
    emit_ratio(summary_report, &text, ratio_num_ms, ratio_denom_ms);
}

/* Bytes the summary printed to stdout. */
static long summary_console_bytes(void (*fn)(void))
{
    FILE *out = capture_stdout(fn);
    long bytes = ftell(out);
    int closed = fclose(out);
    assert(closed == 0);
    return bytes;
}

/* Runs print_miss_cost() with stdout captured; returns the bytes printed. */
static long miss_cost_console_bytes(FILE *report, const Result *pred,
                                    const Result *unpred)
{
    summary_report = report;
    summary_pred = *pred;
    summary_unpred = *unpred;
    return summary_console_bytes(print_summary_cost);
}

/* Runs emit_ratio() with stdout captured; returns the bytes printed. */
static long ratio_console_bytes(FILE *report, double num_ms, double denom_ms)
{
    summary_report = report;
    ratio_num_ms = num_ms;
    ratio_denom_ms = denom_ms;
    return summary_console_bytes(print_summary_ratio);
}

static void invalid_reporting(Result good)
{
    Result bad = {0};
    bad.time_ms = 1;
    bad.counts[CTR_CYCLES] = 1000; /* Invalid data must never affect clock. */
    good.counts[CTR_CYCLES] = 50000;
    good.counts[CTR_MISSES] = 5000;
    FILE *f = tmpfile();
    assert(f);
    assert(miss_cost_console_bytes(f, &bad, &good) == 0);
    assert(ftell(f) == 0);
    const Work work = {100, "elem"};
    Result no_branches = good; /* Miss % needs a nonzero branch count. */
    no_branches.counts[CTR_BRANCHES] = 0;
    const ReportRow rows[] = {{"invalid", bad}, {"valid", good},
                              {"no branches", no_branches}};
    const ReportSection section = {"test", NULL, rows, 3, &work};
    report_table(f, &section);
    rewind(f);
    char output[2048] = {0};
    size_t got = fread(output, 1, sizeof(output) - 1, f);
    assert(got > 0);
    assert(strstr(output, "| invalid | 1.0 | – | – | – | – | – |"));
    assert(strstr(output, "| valid |"));
    assert(strstr(output, "| 50000 | 0 | 5000 | – | 50.000 |"));
    int closed = fclose(f);
    assert(closed == 0);
    account_clock(&bad);
    assert(clock_cycles_sum == 0 && clock_ms_sum == 0);
    puts("ok   invalid counters excluded from report, miss cost and clock");
}

/* Cost per miss needs both counters in both results; a ratio needs nonzero
 * times.  The fake_perf.c runs reach only some of these combinations. */
static void skipped_summaries(Result good)
{
    Result base = good;
    base.counts[CTR_CYCLES] = 1000;
    base.counts[CTR_MISSES] = 0;
    good.counts[CTR_CYCLES] = 50000;
    good.counts[CTR_MISSES] = 5000;
    Result bad = good;
    bad.counts_valid = 0;
    FILE *f = tmpfile();
    assert(f);
    assert(miss_cost_console_bytes(f, &base, &bad) == 0);
    const int needed[] = {CTR_CYCLES, CTR_MISSES};
    for (int i = 0; i < 2; i++) {
        perf_open_mask &= ~(1u << needed[i]);
        assert(miss_cost_console_bytes(f, &base, &good) == 0);
        perf_open_mask |= 1u << needed[i];
    }
    assert(ratio_console_bytes(f, 1.0, 0.0) == 0);
    assert(ratio_console_bytes(f, 0.0, 1.0) == 0);
    assert(ftell(f) == 0);
    /* Misses near UINT64_MAX: base + 1000 would wrap and let a difference of
     * 10 through. */
    Result near_max = base, above = good;
    near_max.counts[CTR_MISSES] = UINT64_MAX - 10;
    above.counts[CTR_MISSES] = UINT64_MAX;
    assert(miss_cost_console_bytes(f, &near_max, &above) == 0);
    /* More misses but fewer cycles: no positive cost to report. */
    Result fewer_cycles = good;
    fewer_cycles.counts[CTR_CYCLES] = base.counts[CTR_CYCLES] - 1;
    assert(miss_cost_console_bytes(f, &base, &fewer_cycles) == 0);
    assert(ftell(f) == 0);
    /* The same results with all counters, and a ratio of nonzero times. */
    assert(miss_cost_console_bytes(f, &base, &good) > 0);
    assert(ratio_console_bytes(f, 2.0, 1.0) > 0);
    assert(ftell(f) > 0);
    int closed = fclose(f);
    assert(closed == 0);
    puts("ok   cost per miss and ratios skipped without data");
}

/* One way a measurement can fail: a changed word or read size in the
 * baseline (0) or final (1) sample, or a failing control call. */
typedef struct {
    int           index;         /* sample to change */
    int           word;          /* word to set, or -1 */
    u64           value;         /* that word's new value */
    ssize_t       size;          /* the read's result; 0 keeps the full size */
    unsigned long ioctl_failure; /* request that fails, or 0 */
} Failure;

#define SHORT_READ ((ssize_t)(sizeof samples[0] - sizeof(u64)))

static const Failure failures[] = {
    { 0, -1,   0, SHORT_READ, 0 },              /* baseline short read */
    { 1, -1,   0, SHORT_READ, 0 },              /* final short read */
    { 1, -1,   0, -1, 0 },                      /* failed read */
    { 1,  2,  50, 0, 0 },                       /* this trial never ran */
    { 1,  0,   0, 0, 0 },                       /* wrong group size */
    { 1, -1,   0, 0, PERF_EVENT_IOC_RESET },
    { 1, -1,   0, 0, PERF_EVENT_IOC_ENABLE },
    { 1, -1,   0, 0, PERF_EVENT_IOC_DISABLE },
    { 1,  1,  99, 0, 0 },                       /* invalid cumulative times */
    { 1,  2,  49, 0, 0 },                       /* running went backwards */
    { 1,  2, 160, 0, 0 },                       /* ran longer than enabled */
};

/* A baseline sample with zero counts and a final one with final_count, for
 * a trial that ran all of its 100 ns. */
static void two_samples(u64 baseline_enabled, u64 final_count)
{
    ioctl_failure = 0;
    sample_count = 0;
    sample_next = 0;
    sample(baseline_enabled, baseline_enabled - 50, 0);
    sample(baseline_enabled + 100, baseline_enabled + 50, final_count);
}

static void apply_failure(const Failure *fl)
{
    if (fl->word >= 0)
        samples[fl->index][fl->word] = fl->value;
    if (fl->size)
        sample_sizes[fl->index] = fl->size;
    ioctl_failure = fl->ioctl_failure;
}

/* Later measurements recover. Successfully read zero counts are valid. */
static void recovered_measurement(void)
{
    two_samples(200, 0);
    Result zero = {0};
    zero.time_ms = 1;
    perf_start();
    perf_stop(&zero);
    assert(zero.counts_valid);
    account_clock(&zero);
    assert(clock_cycles_sum == 0 && clock_ms_sum == 1);
    clock_ms_sum = 0;
}

static void failed_measurements(void)
{
    for (size_t i = 0; i < ARRAY_LEN(failures); i++) {
        two_samples(100, 100);
        apply_failure(&failures[i]);
        Result r = {0};
        r.counts_valid = 1; /* failure must also invalidate a reused result */
        perf_start();
        perf_stop(&r);
        assert(!r.counts_valid);
    }
    recovered_measurement();
    puts("ok   failed reads, unscheduled trials, ioctl errors and recovery");
}

/* Exact counts when the counters ran the whole trial, rounded ones when
 * they were time-shared, and no overflow for an extreme ratio. */
static void count_scaling(void)
{
    const u64 big = (1ULL << 53) + 1;   /* not representable as a double */
    assert(perf_scaled_count(big, 10, 10) == big);
    assert(perf_scaled_count(5, 3, 2) == 8);   /* 7.5 rounds up; was 7 */
    assert(perf_scaled_count(4, 3, 2) == 6);
    assert(perf_scaled_count(UINT64_MAX / 2, 4, 1) == UINT64_MAX);
    puts("ok   counts exact unless scaled, rounded and capped when scaled");
}

/* True if the file, read from its start, has a line equal to want. */
static int has_line(FILE *f, const char *want)
{
    char line[256];
    rewind(f);
    while (fgets(line, sizeof line, f))
        if (strcmp(line, want) == 0) return 1;
    return 0;
}

/* main()'s first trial was time-shared, so the report must say so. */
static void scaled_note(void)
{
    const char *note = "_Hardware counters were time-shared in 1 measured trial(s); "
                       "their counts are scaled estimates._\n";
    assert(perf_scaled_trials == 1);
    FILE *report = tmpfile();
    assert(report);
    report_scaled_note(report);
    assert(has_line(report, note));
    fclose(report);

    perf_scaled_trials = 0;
    report = tmpfile();
    assert(report);
    report_scaled_note(report);
    assert(ftell(report) == 0);
    fclose(report);
    report_scaled_note(NULL);
    puts("ok   report notes scaled counts");
}

static void print_aligned_rows(void)
{
    const Work work = {100, "elem"};
    Result r = {0};
    r.time_ms = 1;
    print_row("Plain ASCII label", &r, &work);
    print_row("Label — with — dashes", &r, &work);
}

/* printf pads by bytes; rows whose labels have multibyte UTF-8 characters
 * must still put the time in the same column. */
static void label_alignment(void)
{
    FILE *out = capture_stdout(print_aligned_rows);
    char a[256], b[256];
    rewind(out);
    int read_both = fgets(a, sizeof a, out) && fgets(b, sizeof b, out);
    assert(read_both);
    fclose(out);
    const char *ta = strstr(a, "1.0 ms"), *tb = strstr(b, "1.0 ms");
    assert(ta && tb);
    /* Columns before the time: bytes minus continuation bytes. */
    int ca = (int)(ta - a), cb = (int)(tb - b);
    for (const char *s = b; s < tb; s++)
        if (((unsigned char)*s & 0xC0u) == 0x80u) cb--;
    assert(ca == cb);
    puts("ok   console rows aligned with UTF-8 labels");
}

static void print_empty_banner(void) { print_banner(""); }

/* On ARM a counter can open only as its raw PMU event; the banner and report
 * must say which ones did. */
static void raw_event_reporting(void)
{
    perf_raw_mask = (1u << CTR_BRANCHES) | (1u << CTR_CYCLES);
    char list[96];
    raw_events_list(list, sizeof list);
    assert(strcmp(list, "branches (0x12), cycles (0x11)") == 0);

    FILE *report = tmpfile();
    assert(report);
    write_report_header(report, "");
    assert(has_line(report, "_Raw ARM PMU events (generic events failed): "
                            "branches (0x12), cycles (0x11)_\n"));
    fclose(report);

    FILE *banner = capture_stdout(print_empty_banner);
    assert(has_line(banner, "  Raw PMU events:  branches (0x12), cycles (0x11) "
                            "(generic events failed)\n"));
    fclose(banner);

    perf_raw_mask = 0;
    puts("ok   raw PMU events named in banner and report");
}

int main(void)
{
    perf_leader = 42;
    perf_members = CTR_COUNT;
    perf_open_mask = (1u << CTR_COUNT) - 1;
    for (int c = 0; c < CTR_COUNT; c++) perf_slot[c] = c;

    /* Lifetime scaling incorrectly inflates the second trial to 133. */
    sample(0, 0, 0);
    sample(100, 50, 50);
    sample(100, 50, 0);
    sample(200, 150, 100);
    Result first = {0}, second = {0};
    perf_start();
    perf_stop(&first);
    perf_start();
    perf_stop(&second);
    for (int c = 0; c < CTR_COUNT; c++) {
        assert(first.counts[c] == 100);
        assert(second.counts[c] == 100);
    }
    assert(sample_next == sample_count);
    puts("ok   per-trial perf scaling with changing multiplexing");
    invalid_reporting(first);
    skipped_summaries(first);
    failed_measurements();
    count_scaling();
    scaled_note();
    label_alignment();
    raw_event_reporting();
    return 0;
}
