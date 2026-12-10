#define _GNU_SOURCE
#include <dlb.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

/* Setup/pinning follow ISCA-2025-DLB's libdlb_bench examples. Use a
 * cross-core monotonic clock directly in ns, avoiding TSC/MSR calibration.
 * No software sorting is performed on events; only latency samples are sorted.
 */
#define N 100000u
#define MAX_WORKERS 64
#define WINDOW 256u
_Static_assert(sizeof(dlb_event_t) == 16, "DLB QE must be 16 bytes");
static atomic_bool stop, failed, go;
static atomic_uint ready, consumed;
static _Atomic uint64_t sent_at[N];
static uint64_t latency[N], completed_at[N], deadline, end_ns;
static int output_queue;
struct thread_arg { dlb_port_hdl_t port; int cpu; uint64_t count, checksum; };

static uint64_t now_ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &t)) { perror("clock_gettime"); abort(); }
    return (uint64_t)t.tv_sec * 1000000000ull + t.tv_nsec;
}
static void fail(const char *what)
{
    if (!atomic_exchange(&failed, true)) fprintf(stderr, "%s\n", what);
    atomic_store(&stop, true);
}
static int running(void)
{
    if (atomic_load(&stop)) return 0;
    if (now_ns() > deadline) { fail("Timed out after 60 seconds"); return 0; }
    return 1;
}
static int pin(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set); CPU_SET(cpu, &set);
    int err = pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
    if (err) { fprintf(stderr, "CPU %d: %s\n", cpu, strerror(err)); return -1; }
    return 0;
}
static int start_thread(struct thread_arg *a)
{
    if (pin(a->cpu)) fail("Thread affinity failed");
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&go) && !atomic_load(&stop)) _mm_pause();
    return !atomic_load(&stop);
}
/* A deterministic hash loop: udata16 specifies units of 64 iterations.
 * Every eighth event is deliberately much more expensive than its neighbors.
 */
static uint16_t workload(uint64_t seq)
{
    return seq % 8 == 0 ? 2048 : (uint16_t)(1 + (seq * 17 % 16));
}
static void *worker(void *ptr)
{
    struct thread_arg *a = ptr;
    if (!start_thread(a)) return NULL;
    while (running()) {
        dlb_event_t in = {0}, out = {0};
        int ret = dlb_recv(a->port, 1, false, &in);
        if (ret < 0) { fail("Worker dlb_recv failed"); break; }
        if (!ret) { _mm_pause(); continue; }
        uint64_t seq = in.recv.udata64;
        if (in.recv.error || seq >= N || in.recv.udata16 != workload(seq)) {
            fail("Worker received invalid QE"); break;
        }
        uint64_t hash = seq + 1;
        for (uint32_t i = 0; i < (uint32_t)in.recv.udata16 * 64; ++i) {
            hash ^= hash >> 12; hash ^= hash << 25; hash ^= hash >> 27;
            hash *= UINT64_C(2685821657736338717);
        }
        a->checksum ^= hash;
        completed_at[seq] = now_ns();
        out.send.udata64 = seq;
        out.send.udata16 = in.recv.udata16;
        out.send.queue_id = output_queue;
        out.send.sched_type = SCHED_DIRECTED;
        /* Forward on the SAME port: consumes the oldest outstanding ordered
         * context. One event at a time preserves per-port completion order.
         * dlb_recv already pops the CQ token; do not release again here. */
        do {
            ret = dlb_forward(a->port, 1, &out);
            if (ret < 0) { fail("dlb_forward failed"); break; }
            if (!ret) _mm_pause();
        } while (!ret && running());
        if (ret == 1) ++a->count;
    }
    return NULL;
}
static void *consumer(void *ptr)
{
    struct thread_arg *a = ptr;
    if (!start_thread(a)) return NULL;
    for (uint64_t expected = 0; expected < N && running();) {
        dlb_event_t ev = {0};
        int ret = dlb_recv(a->port, 1, false, &ev);
        if (ret < 0) { fail("Consumer dlb_recv failed"); break; }
        if (!ret) { _mm_pause(); continue; }
        uint64_t received = now_ns();
        /* Always enabled, including builds using -DNDEBUG. */
        if (ev.recv.error || ev.recv.udata64 != expected ||
            ev.recv.udata16 != workload(expected)) {
            fprintf(stderr, "ORDER ASSERTION: expected %" PRIu64 ", got %" PRIu64 "\n",
                    expected, ev.recv.udata64);
            fail("Consumer ordering/payload assertion failed"); break;
        }
        latency[expected] = received - atomic_load_explicit(&sent_at[expected], memory_order_acquire);
        ++expected;
        atomic_store(&consumed, (unsigned)expected);
        if (expected == N) end_ns = received;
        /* Directed receives require no load-balanced release. */
    }
    atomic_store(&stop, true);
    return NULL;
}
static int compare(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
#define CHECK(call) do { if ((call) < 0) { perror(#call); goto cleanup; } } while (0)
#define HANDLE(h) do { if (!(h)) { perror(#h); goto cleanup; } } while (0)

int main(int argc, char **argv)
{
    int workers = 4, opt, rc = EXIT_FAILURE, domain_id = -1;
    while ((opt = getopt(argc, argv, "w:h")) != -1) {
        if (opt == 'h') { printf("Usage: %s [-w workers] (default 4, N=100000, device /dev/dlb0)\n", argv[0]); return 0; }
        if (opt != 'w') return EXIT_FAILURE;
        char *end; errno = 0;
        long value = strtol(optarg, &end, 10);
        if (errno || *end || end == optarg || value < 1 || value > MAX_WORKERS) {
            fprintf(stderr, "Workers must be 1..%d\n", MAX_WORKERS); return EXIT_FAILURE;
        }
        workers = (int)value;
    }
    if (optind != argc) { fprintf(stderr, "Unexpected positional argument\n"); return EXIT_FAILURE; }
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof(allowed), &allowed)) { perror("sched_getaffinity"); return EXIT_FAILURE; }
    int cpus[MAX_WORKERS + 2], ncpu = 0;
    for (int c = 0; c < CPU_SETSIZE && ncpu < workers + 2; ++c)
        if (CPU_ISSET(c, &allowed)) cpus[ncpu++] = c;
    if (ncpu < workers + 2) { fprintf(stderr, "Need %d allowed CPUs (workers + producer + consumer)\n", workers + 2); return EXIT_FAILURE; }

    dlb_hdl_t dev = NULL;
    dlb_domain_hdl_t domain = NULL;
    dlb_port_hdl_t producer = NULL;
    struct thread_arg args[MAX_WORKERS + 1] = {0};
    pthread_t threads[MAX_WORKERS + 1];
    int launched = 0;
    dlb_dev_cap_t cap;
    dlb_resources_t res;
    CHECK(dlb_open(0, &dev));
    CHECK(dlb_get_dev_capabilities(dev, &cap));
    CHECK(dlb_get_num_resources(dev, &res));
    int group = res.num_sn_slots[0] ? 0 : 1;
    unsigned int sns;
    if (!res.num_sn_slots[group]) { fprintf(stderr, "No free ORDERED sequence-number slots\n"); goto cleanup; }
    CHECK(dlb_get_ldb_sequence_number_allocation(dev, group, &sns));
    if (sns <= 0) { fprintf(stderr, "No configured sequence numbers\n"); goto cleanup; }
    dlb_create_sched_domain_t cfg = {0};
    cfg.num_ldb_queues = 1;
    cfg.num_ldb_ports = workers;
    cfg.num_dir_ports = 2; /* producer port and directed consumer port */
    cfg.num_ldb_event_state_entries = workers * 16;
    cfg.num_sn_slots[group] = 1; /* Preserve existing device-wide SN allocation. */
    if (cap.combined_credits) {
        cfg.num_credits = 4096; cfg.num_credit_pools = 1;
    } else {
        cfg.num_ldb_credits = 4096; cfg.num_dir_credits = 4096;
        cfg.num_ldb_credit_pools = cfg.num_dir_credit_pools = 1;
    }
    CHECK(domain_id = dlb_create_sched_domain(dev, &cfg));
    domain = dlb_attach_sched_domain(dev, domain_id); HANDLE(domain);
    dlb_create_port_t pcfg = {0};
    int lp, dp;
    if (cap.combined_credits) {
        CHECK(lp = dlb_create_credit_pool(domain, cfg.num_credits));
        pcfg.credit_pool_id = lp;
    } else {
        CHECK(lp = dlb_create_ldb_credit_pool(domain, cfg.num_ldb_credits));
        CHECK(dp = dlb_create_dir_credit_pool(domain, cfg.num_dir_credits));
        pcfg.ldb_credit_pool_id = lp; pcfg.dir_credit_pool_id = dp;
    }
    dlb_create_ldb_queue_t qcfg = {0};
    qcfg.num_sequence_numbers = sns;
    int input_queue, pid;
    CHECK(input_queue = dlb_create_ldb_queue(domain, &qcfg));
    CHECK(output_queue = dlb_create_dir_queue(domain, -1));
    pcfg.cq_depth = 128;
    CHECK(pid = dlb_create_dir_port(domain, &pcfg, output_queue));
    args[workers].port = dlb_attach_dir_port(domain, pid); HANDLE(args[workers].port);
    pcfg.cq_depth = 8; pcfg.is_producer = true;
    CHECK(pid = dlb_create_dir_port(domain, &pcfg, -1));
    producer = dlb_attach_dir_port(domain, pid); HANDLE(producer);
    pcfg.num_ldb_event_state_entries = 16; pcfg.cos_id = DLB_PORT_COS_ID_ANY;
    for (int i = 0; i < workers; ++i) {
        CHECK(pid = dlb_create_ldb_port(domain, &pcfg));
        args[i].port = dlb_attach_ldb_port(domain, pid); HANDLE(args[i].port);
        CHECK(dlb_link_queue(args[i].port, input_queue, 0));
    }
    CHECK(dlb_launch_domain_alert_thread(domain, NULL, NULL));
    CHECK(dlb_start_sched_domain(domain));
    printf("/dev/dlb0: N=%u, QE=%zu bytes, workers=%d, sequence numbers=%u\n", N, sizeof(dlb_event_t), workers, sns);
    printf("CPU affinity: producer=%d consumer=%d workers=", cpus[0], cpus[workers + 1]);
    for (int i = 0; i < workers; ++i) printf("%s%d", i ? "," : "", cpus[i + 1]);
    puts("");
    for (int i = 0; i <= workers; ++i) {
        args[i].cpu = cpus[i + 1];
        int err = pthread_create(&threads[i], NULL, i == workers ? consumer : worker, &args[i]);
        if (err) { fprintf(stderr, "pthread_create: %s\n", strerror(err)); goto cleanup; }
        ++launched;
    }
    if (pin(cpus[0])) goto cleanup;
    while (atomic_load(&ready) != (unsigned)(workers + 1) && !atomic_load(&stop)) sched_yield();
    uint64_t begin = now_ns();
    deadline = begin + UINT64_C(60000000000);
    atomic_store(&go, true);
    for (uint64_t seq = 0; seq < N && running(); ++seq) {
        /* Bound in-flight events to avoid credit exhaustion and unbounded
         * queueing. Latency starts after this admission gate, before the first
         * send attempt, and includes any send-credit retries and all work. */
        while (seq - atomic_load(&consumed) >= WINDOW && running()) _mm_pause();
        if (!running()) break;
        dlb_event_t ev = {0};
        ev.send.udata64 = seq; ev.send.udata16 = workload(seq);
        ev.send.queue_id = input_queue; ev.send.sched_type = SCHED_ORDERED;
        atomic_store_explicit(&sent_at[seq], now_ns(), memory_order_release);
        int ret;
        do {
            ret = dlb_send(producer, 1, &ev);
            if (ret < 0) { fail("Producer dlb_send failed"); break; }
            if (!ret) _mm_pause();
        } while (!ret && running());
    }
    for (int i = 0; i < launched; ++i) pthread_join(threads[i], NULL);
    launched = 0;
    if (atomic_load(&failed) || atomic_load(&consumed) != N) goto cleanup;
    uint64_t inversions = 0, latest = 0, checksum = 0, processed = 0;
    long double sum = 0;
    for (unsigned i = 0; i < N; ++i) {
        sum += latency[i];
        if (completed_at[i] < latest) ++inversions;
        if (completed_at[i] > latest) latest = completed_at[i];
    }
    for (int i = 0; i < workers; ++i) { checksum ^= args[i].checksum; processed += args[i].count; }
    if (processed != N) { fprintf(stderr, "Worker count mismatch\n"); goto cleanup; }
    qsort(latency, N, sizeof(latency[0]), compare);
    printf("Ordering PASS: all %u events received in strict 0..%u order\n", N, N - 1);
    printf("Out-of-order worker completions: %" PRIu64 " (checksum=%" PRIx64 ")\n", inversions, checksum);
    if (workers > 1 && !inversions) puts("NOTE: this run did not exercise out-of-order completion");
    printf("Total throughput: %.2f events/sec\n", (double)N * 1e9 / (double)(end_ns - begin));
    printf("Average latency: %.2Lf ns\np95 latency: %" PRIu64 " ns\np99 latency: %" PRIu64 " ns\n",
           sum / N, latency[(95u * N + 99) / 100 - 1], latency[(99u * N + 99) / 100 - 1]);
    puts("Latency: first send attempt to consumer receive; admission window=256; nearest-rank percentiles.");
    rc = EXIT_SUCCESS;
cleanup:
    atomic_store(&stop, true);
    for (int i = 0; i < launched; ++i) pthread_join(threads[i], NULL);
    /* Reset only the domain created by this process. */
    for (int i = 0; i <= workers; ++i)
        if (args[i].port && dlb_detach_port(args[i].port)) { perror("dlb_detach_port"); rc = EXIT_FAILURE; }
    if (producer && dlb_detach_port(producer)) { perror("dlb_detach_port producer"); rc = EXIT_FAILURE; }
    if (domain && dlb_detach_sched_domain(domain)) { perror("dlb_detach_sched_domain"); rc = EXIT_FAILURE; }
    if (domain_id >= 0 && dlb_reset_sched_domain(dev, domain_id)) { perror("dlb_reset_sched_domain"); rc = EXIT_FAILURE; }
    if (dev && dlb_close(dev)) { perror("dlb_close"); rc = EXIT_FAILURE; }
    return rc;
}
