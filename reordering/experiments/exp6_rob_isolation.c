/* SPDX-License-Identifier: BSD-3-Clause */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dlb.h"

enum { PRODUCER, WORKER_1, WORKER_2, SINK, PORTS };
enum { IDLE, NORMAL, VARIABLE, UNORDERED, CONDITIONS };
enum { CQ = 8, STATE = 16, LDB = 512, DIR = 128, WINDOW = 64 };
static const char *const conditions[] = {"idle", "normal", "variable", "unordered"};

struct sample {
    uint64_t offered, enqueued, delivered;
    atomic_uint_fast64_t dequeued;
    unsigned rank;
    unsigned retries;
};

struct trial {
    atomic_bool stop, go;
    atomic_uint ready;
    uint64_t start, deadline, period;
};

struct lane {
    struct trial *trial;
    struct sample *samples;
    dlb_hdl_t device;
    dlb_domain_hdl_t domain;
    dlb_port_hdl_t port[PORTS];
    atomic_uint published, claimed, finished, consumed;
    atomic_uint *results;
    unsigned count, unit, window, received, order_errors, duplicates, invalid;
    uint64_t forward_retries[PORTS], empty[PORTS];
    int dev, domain_id, group, input, output, cpu[PORTS], observed[PORTS];
    bool ordered, variable, software;
};

struct endpoint {
    struct lane *lane;
    unsigned role;
};

static uint64_t ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC_RAW, &now);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

#define CHECK(call) do { if ((call) < 0) { perror(#call); return -1; } } while (0)

static int setup(struct lane *lane, unsigned group)
{
    dlb_dev_cap_t caps = {0};
    dlb_create_sched_domain_t config = {
        .num_ldb_queues = 2, .num_ldb_ports = PORTS,
        .num_ldb_event_state_entries = PORTS * STATE,
        .num_ldb_credits = LDB, .num_dir_credits = DIR,
        .num_ldb_credit_pools = 1, .num_dir_credit_pools = 1,
    };
    dlb_create_ldb_queue_t queue = {0};
    dlb_create_port_t port = {
        .cq_depth = CQ, .num_ldb_event_state_entries = STATE,
        .cos_id = DLB_PORT_COS_ID_ANY,
    };

    if (lane->software) {
        lane->window = lane->ordered ? WINDOW : 0;
        return 0;
    }

    CHECK(dlb_open(lane->dev, &lane->device));
    CHECK(dlb_get_dev_capabilities(lane->device, &caps));
    if (caps.combined_credits) {
        fprintf(stderr, "EXP6 requires DLB 2.0 separate credit pools\n");
        return -1;
    }

    /* Reserve the same slot even when the input queue is unordered. */
    int groups;
    CHECK(groups = dlb_get_num_ldb_sequence_number_groups(lane->device));
    if (group >= (unsigned)groups || group >= sizeof(config.num_sn_slots) / sizeof(config.num_sn_slots[0])) {
        fprintf(stderr, "Invalid sequence-number group %u\n", group);
        return -1;
    }
    CHECK(dlb_get_ldb_sequence_number_allocation(lane->device, group, &lane->window));
    if (lane->window != WINDOW) {
        fprintf(stderr, "dlb%d group %u has %u sequence numbers, expected %d\n",
                lane->dev, group, lane->window, WINDOW);
        return -1;
    }
    lane->group = group;
    config.num_sn_slots[group] = 1;
    CHECK(lane->domain_id = dlb_create_sched_domain(lane->device, &config));
    lane->domain = dlb_attach_sched_domain(lane->device, lane->domain_id);
    if (!lane->domain) {
        perror("dlb_attach_sched_domain");
        return -1;
    }
    int ldb_pool, dir_pool;
    CHECK(ldb_pool = dlb_create_ldb_credit_pool(lane->domain, LDB));
    CHECK(dir_pool = dlb_create_dir_credit_pool(lane->domain, DIR));
    port.ldb_credit_pool_id = ldb_pool;
    port.dir_credit_pool_id = dir_pool;
    queue.num_sequence_numbers = lane->ordered ? lane->window : 0;
    CHECK(lane->input = dlb_create_ldb_queue(lane->domain, &queue));
    queue.num_sequence_numbers = 0;
    CHECK(lane->output = dlb_create_ldb_queue(lane->domain, &queue));

    for (unsigned i = 0; i < PORTS; ++i) {
        int id;
        CHECK(id = dlb_create_ldb_port(lane->domain, &port));
        lane->port[i] = dlb_attach_ldb_port(lane->domain, id);
        if (!lane->port[i]) {
            perror("dlb_attach_ldb_port");
            return -1;
        }
    }
    CHECK(dlb_link_queue(lane->port[WORKER_1], lane->input, 0));
    CHECK(dlb_link_queue(lane->port[WORKER_2], lane->input, 0));
    CHECK(dlb_link_queue(lane->port[SINK], lane->output, 0));
    CHECK(dlb_launch_domain_alert_thread(lane->domain, NULL, NULL));
    CHECK(dlb_start_sched_domain(lane->domain));
    return 0;
}

static int cleanup(struct lane *lane)
{
    int failed = 0;
    for (int i = PORTS - 1; i >= 0; --i) {
        if (lane->port[i] && dlb_detach_port(lane->port[i]) < 0) {
            perror("dlb_detach_port");
            failed = 1;
        }
    }
    if (lane->domain && dlb_detach_sched_domain(lane->domain) < 0) {
        perror("dlb_detach_sched_domain");
        failed = 1;
    }
    if (lane->domain_id >= 0 && dlb_reset_sched_domain(lane->device, lane->domain_id) < 0) {
        perror("dlb_reset_sched_domain");
        failed = 1;
    }
    if (lane->device && dlb_close(lane->device) < 0) {
        perror("dlb_close");
        failed = 1;
    }
    free(lane->samples);
    free(lane->results);
    return failed;
}

static bool running(struct trial *trial)
{
    if (atomic_load(&trial->stop))
        return false;
    if (ns() < trial->deadline)
        return true;
    if (!atomic_exchange(&trial->stop, true))
        fprintf(stderr, "Trial timed out\n");
    return false;
}

static void produce(struct lane *lane)
{
    for (unsigned id = 0; id < lane->count; ++id) {
        struct sample *sample = &lane->samples[id];
        sample->offered = lane->trial->start + id * lane->trial->period;
        while (ns() < sample->offered && running(lane->trial))
            ;
        dlb_event_t event = {0};
        event.send.queue_id = lane->input;
        event.send.sched_type = lane->ordered ? SCHED_ORDERED : SCHED_UNORDERED;
        event.send.udata64 = id;
        bool sent = false;
        while (running(lane->trial)) {
            uint64_t before = ns();
            if (lane->software) {
                if (id - atomic_load(&lane->consumed) < WINDOW) {
                    atomic_store(&lane->published, id + 1);
                    sent = true;
                }
            } else {
                int rc = dlb_send(lane->port[PRODUCER], 1, &event);
                if (rc < 0) {
                    perror("dlb_send");
                    atomic_store(&lane->trial->stop, true);
                    return;
                }
                sent = rc == 1;
            }
            if (sent) {
                sample->enqueued = before;
                break;
            }
            ++sample->retries;
        }
        if (!sent)
            return;
    }
}

static int receive(struct lane *lane, unsigned role, uint64_t *id)
{
    if (lane->software) {
        if (role == SINK) {
            unsigned result = atomic_load(&lane->results[lane->received]);
            if (!result)
                return 0;
            *id = result - 1;
            return 1;
        }
        unsigned next = atomic_load(&lane->claimed);
        if (next >= atomic_load(&lane->published) ||
            !atomic_compare_exchange_strong(&lane->claimed, &next, next + 1))
            return 0;
        *id = next;
        return 1;
    }

    dlb_event_t event;
    int rc = dlb_recv(lane->port[role], 1, false, &event);
    if (rc < 0)
        perror("dlb_recv");
    if (rc == 1) {
        *id = event.recv.udata64;
        if (event.recv.error) {
            *id = UINT64_MAX;
        }
    }
    return rc;
}

static bool release(struct lane *lane, unsigned role)
{
    if (lane->software || dlb_release(lane->port[role], 1) == 1)
        return true;
    perror("dlb_release");
    atomic_store(&lane->trial->stop, true);
    return false;
}

static void work(struct lane *lane, unsigned role)
{
    while (running(lane->trial) && atomic_load(&lane->consumed) < lane->count) {
        uint64_t id;
        int rc = receive(lane, role, &id);
        uint64_t now = ns();
        if (rc == 0) {
            ++lane->empty[role];
            continue;
        }
        if (rc < 0 || id >= lane->count ||
            atomic_exchange(&lane->samples[id].dequeued, now)) {
            if (rc > 0)
                release(lane, role);
            fprintf(stderr, "Invalid or duplicate worker event\n");
            atomic_store(&lane->trial->stop, true);
            return;
        }

        /* Equal iteration totals in each block of eight events. */
        unsigned multiplier = lane->variable ? (id % 8 == 0 ? 121 : 1) : 16;
        volatile uint32_t value = (uint32_t)id;
        for (unsigned i = 0; i < lane->unit * multiplier; ++i)
            value = value * UINT32_C(1664525) + UINT32_C(1013904223);

        if (lane->software) {
            unsigned rank = lane->ordered ? (unsigned)id : atomic_fetch_add(&lane->finished, 1);
            atomic_store(&lane->results[rank], (unsigned)id + 1);
            continue;
        }
        dlb_event_t result = {0};
        result.send.queue_id = lane->output;
        result.send.sched_type = SCHED_ATOMIC;
        result.send.flow_id = 1;
        result.send.udata64 = id;
        rc = 0;
        while (running(lane->trial)) {
            rc = dlb_forward(lane->port[role], 1, &result);
            if (rc != 0)
                break;
            ++lane->forward_retries[role];
        }
        if (rc == 1)
            continue;
        if (rc < 0)
            perror("dlb_forward");
        release(lane, role);
        atomic_store(&lane->trial->stop, true);
        return;
    }
}

static void consume(struct lane *lane)
{
    while (running(lane->trial) && lane->received < lane->count) {
        uint64_t id;
        int rc = receive(lane, SINK, &id);
        uint64_t now = ns();
        if (rc == 0) {
            ++lane->empty[SINK];
            continue;
        }
        if (rc < 0) {
            atomic_store(&lane->trial->stop, true);
            return;
        }
        if (id >= lane->count) {
            ++lane->invalid;
        } else if (lane->samples[id].delivered) {
            ++lane->duplicates;
        } else {
            lane->samples[id].delivered = now;
            lane->samples[id].rank = lane->received;
            lane->order_errors += lane->ordered && id != lane->received;
        }
        if (!release(lane, SINK))
            return;
        atomic_store(&lane->consumed, ++lane->received);
    }
}

static void *run_endpoint(void *arg)
{
    const struct endpoint *endpoint = arg;
    struct lane *lane = endpoint->lane;
    unsigned role = endpoint->role;
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(lane->cpu[role], &mask);
    int rc = pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask);
    if (rc) {
        fprintf(stderr, "CPU %d affinity error %d\n", lane->cpu[role], rc);
        atomic_store(&lane->trial->stop, true);
    }
    lane->observed[role] = sched_getcpu();
    atomic_fetch_add(&lane->trial->ready, 1);
    while (!atomic_load(&lane->trial->go) && !atomic_load(&lane->trial->stop))
        sched_yield();
    if (!lane->count || atomic_load(&lane->trial->stop))
        return NULL;
    if (role == PRODUCER)
        produce(lane);
    else if (role == SINK)
        consume(lane);
    else
        work(lane, role);
    return NULL;
}

static int compare_ns(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void percentiles(FILE *out, uint64_t *values, unsigned count)
{
    if (!count) {
        fputs(",,,", out);
        return;
    }
    qsort(values, count, sizeof(*values), compare_ns);
    double median = values[(count - 1) / 2] / 2.0 + values[count / 2] / 2.0;
    fprintf(out, ",%.1f,%" PRIu64 ",%" PRIu64, median,
            values[(95 * count + 99) / 100 - 1], values[(99 * count + 99) / 100 - 1]);
}

static bool report(FILE *raw, FILE *summary, struct lane *lane, const char *backend,
                   unsigned trial, unsigned condition, unsigned which, bool stopped,
                   uint64_t overlap, uint64_t *queue, uint64_t *total)
{
    const char *name = which ? "victim" : "probe";
    unsigned valid = 0, missing = 0, timing_errors = 0;
    uint64_t retries = 0, first = UINT64_MAX, last = 0;
    for (unsigned id = 0; id < lane->count; ++id) {
        const struct sample *s = &lane->samples[id];
        uint64_t dequeued = atomic_load(&s->dequeued);
        retries += s->retries;
        missing += !s->delivered;
        fprintf(raw, "%s,%u,%s,%s,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%u,",
                backend, trial, conditions[condition], name, id, s->offered,
                s->enqueued, dequeued, s->delivered, s->retries);
        if (s->delivered)
            fprintf(raw, "%u", s->rank);
        if (s->enqueued && dequeued >= s->enqueued && s->delivered >= dequeued) {
            queue[valid] = dequeued - s->enqueued;
            total[valid] = s->delivered - s->enqueued;
            fprintf(raw, ",%" PRIu64 ",%" PRIu64 "\n", queue[valid], total[valid]);
            ++valid;
            if (s->enqueued < first)
                first = s->enqueued;
            if (s->delivered > last)
                last = s->delivered;
        } else {
            fputs(",,\n", raw);
            timing_errors += s->delivered != 0;
        }
    }

    bool passed = !stopped && !missing && !lane->duplicates && !lane->invalid &&
                  !lane->order_errors && !timing_errors;
    fprintf(summary, "%s,%u,%s,%s,%s,%u,%u,%u,%u,%u,%u,%u",
            backend, trial, conditions[condition], name, passed ? "PASS" : "FAIL",
            lane->count, valid, missing, lane->duplicates, lane->invalid,
            lane->order_errors, timing_errors);
    percentiles(summary, queue, valid);
    percentiles(summary, total, valid);
    fprintf(summary, ",%.3f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64,
            valid && last > first ? valid * 1e9 / (last - first) : 0.0,
            retries, lane->forward_retries[WORKER_1] + lane->forward_retries[WORKER_2],
            lane->empty[WORKER_1] + lane->empty[WORKER_2], lane->empty[SINK], overlap);
    fprintf(summary, ",%" PRIu64 ",%u,%d,%d,%d,%u,%u,%u,%u,%u,%u",
            lane->trial->period, lane->unit, lane->dev, lane->domain_id, lane->group,
            lane->ordered ? lane->window : 0, lane->software ? 0 : lane->window,
            lane->software ? 0 : CQ, lane->software ? 0 : STATE, lane->software ? 0 : LDB,
            lane->software ? 0 : DIR);
    for (unsigned i = 0; i < PORTS; ++i)
        fprintf(summary, ",%d", lane->cpu[i]);
    for (unsigned i = 0; i < PORTS; ++i)
        fprintf(summary, ",%d", lane->observed[i]);
    fputc('\n', summary);
    return passed;
}

static unsigned number(const char *text, unsigned low, unsigned high)
{
    char *end;
    errno = 0;
    unsigned long value = strtoul(text, &end, 10);
    if (errno || !*text || *end || value < low || value > high) {
        fprintf(stderr, "Invalid argument '%s' (expected %u through %u)\n", text, low, high);
        exit(EXIT_FAILURE);
    }
    return (unsigned)value;
}

static void cpu_list(char *text, int *cpus)
{
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof(allowed), &allowed) < 0) {
        perror("sched_getaffinity");
        exit(EXIT_FAILURE);
    }
    for (unsigned i = 0; i < 2 * PORTS; ++i) {
        char *item = strsep(&text, ",");
        if (!item) {
            fprintf(stderr, "Supply eight distinct Linux CPU IDs\n");
            exit(EXIT_FAILURE);
        }
        cpus[i] = number(item, 0, CPU_SETSIZE - 1);
        if (!CPU_ISSET(cpus[i], &allowed)) {
            fprintf(stderr, "CPU %d is outside the process affinity mask\n", cpus[i]);
            exit(EXIT_FAILURE);
        }
        for (unsigned j = 0; j < i; ++j) {
            if (cpus[j] == cpus[i]) {
                fprintf(stderr, "CPU IDs must be distinct\n");
                exit(EXIT_FAILURE);
            }
        }
    }
    if (text) {
        fprintf(stderr, "Supply exactly eight CPU IDs\n");
        exit(EXIT_FAILURE);
    }
}

static int run_trial(FILE *raw, FILE *summary, const char *backend, const int *cpus,
                     const int *devices, unsigned trial_id, unsigned condition,
                     unsigned count, unsigned unit, unsigned period, unsigned group,
                     uint64_t *queue, uint64_t *total)
{
    struct trial trial = {.period = period};
    bool software = devices[0] < 0;
    struct lane lanes[2] = {
        {.trial = &trial, .count = count, .unit = unit, .ordered = true,
         .software = software, .dev = devices[0], .domain_id = -1, .group = -1},
        {.trial = &trial, .count = condition == IDLE ? 0 : count, .unit = unit,
         .ordered = condition != UNORDERED, .variable = condition >= VARIABLE,
         .software = software, .dev = devices[1], .domain_id = -1, .group = -1},
    };
    pthread_t threads[2 * PORTS];
    struct endpoint endpoints[2 * PORTS];
    unsigned started = 0;
    int failed = 1;
    for (unsigned i = 0; i < 2; ++i) {
        struct lane *lane = &lanes[i];
        lane->samples = calloc(count, sizeof(*lane->samples));
        if (software)
            lane->results = calloc(count, sizeof(*lane->results));
        if (!lane->samples || (software && !lane->results)) {
            perror("calloc");
            goto done;
        }
        for (unsigned id = 0; id < count; ++id) {
            atomic_init(&lane->samples[id].dequeued, 0);
            if (software)
                atomic_init(&lane->results[id], 0);
        }
        if (setup(lane, group) < 0)
            goto done;
        for (unsigned role = 0; role < PORTS; ++role) {
            lane->cpu[role] = cpus[i * PORTS + role];
            lane->observed[role] = -1;
        }
    }
    for (unsigned i = 0; i < 2 * PORTS; ++i) {
        endpoints[i] = (struct endpoint){&lanes[i / PORTS], i % PORTS};
        int rc = pthread_create(&threads[i], NULL, run_endpoint, &endpoints[i]);
        if (rc) {
            fprintf(stderr, "pthread_create error %d\n", rc);
            atomic_store(&trial.stop, true);
            break;
        }
        ++started;
    }
    uint64_t ready_deadline = ns() + UINT64_C(2000000000);
    while (atomic_load(&trial.ready) < started && !atomic_load(&trial.stop)) {
        if (ns() >= ready_deadline) {
            fprintf(stderr, "Thread start timed out\n");
            atomic_store(&trial.stop, true);
        }
        sched_yield();
    }
    trial.start = ns();
    trial.deadline = trial.start + UINT64_C(5000000000) + count * trial.period;
    atomic_store(&trial.go, true);
    for (unsigned i = 0; i < started; ++i)
        pthread_join(threads[i], NULL);

    uint64_t end[2] = {0};
    for (unsigned i = 0; i < 2; ++i)
        for (unsigned id = 0; id < lanes[i].count; ++id)
            if (lanes[i].samples[id].delivered > end[i])
                end[i] = lanes[i].samples[id].delivered;
    uint64_t from = lanes[0].samples[0].enqueued;
    if (lanes[1].samples[0].enqueued > from)
        from = lanes[1].samples[0].enqueued;
    uint64_t until = end[0] < end[1] ? end[0] : end[1];
    uint64_t overlap = from && until > from ? until - from : 0;
    failed = 0;
    for (unsigned i = 0; i < 2; ++i)
        failed |= !report(raw, summary, &lanes[i], backend, trial_id, condition, i,
                          atomic_load(&trial.stop), overlap, queue, total);
    int raw_status = fflush(raw);
    int summary_status = fflush(summary);
    if (raw_status || summary_status) {
        perror("CSV write");
        failed = 1;
    }

done:
    for (int i = 1; i >= 0; --i)
        failed |= cleanup(&lanes[i]);
    return failed;
}

int main(int argc, char **argv)
{
    if (argc != 10) {
        fprintf(stderr, "Usage: %s PROBE_DEV VICTIM_DEV CPUS TRIALS EVENTS UNIT PERIOD_NS GROUP PREFIX\n"
                "Use sw sw for software, or two numeric DLB IDs. EVENTS must be a multiple of 8.\n",
                argv[0]);
        return EXIT_FAILURE;
    }
    bool software = !strcmp(argv[1], "sw") && !strcmp(argv[2], "sw");
    int devices[2] = {-1, -1};
    if (!software) {
        devices[0] = number(argv[1], 0, 255);
        devices[1] = number(argv[2], 0, 255);
    }
    const char *backend = software ? "software" : devices[0] == devices[1] ? "shared" : "separate";
    int cpus[2 * PORTS];
    cpu_list(argv[3], cpus);
    unsigned trials = number(argv[4], 1, 100);
    unsigned count = number(argv[5], 8, 65536);
    unsigned unit = number(argv[6], 1, 10000);
    unsigned period = number(argv[7], 0, 1000000);
    unsigned group = number(argv[8], 0, 1);
    if (count % 8 || (uint64_t)count * period > UINT64_C(5000000000)) {
        fprintf(stderr, "EVENTS must be divisible by 8 and the offered schedule must fit in 5 seconds\n");
        return EXIT_FAILURE;
    }

    char *raw_path = NULL, *summary_path = NULL;
    uint64_t *queue = malloc(count * sizeof(*queue));
    uint64_t *total = malloc(count * sizeof(*total));
    FILE *raw = NULL, *summary = NULL;
    int failed = 1;
    if (!queue || !total || asprintf(&raw_path, "%s_raw.csv", argv[9]) < 0 ||
        asprintf(&summary_path, "%s_summary.csv", argv[9]) < 0) {
        perror("allocate output");
        goto done;
    }
    raw = fopen(raw_path, "wx");
    if (!raw) {
        perror(raw_path);
        goto done;
    }
    summary = fopen(summary_path, "wx");
    if (!summary) {
        perror(summary_path);
        goto done;
    }
    fputs("backend,trial,condition,workload,event,offered_ns,enqueue_ns,dequeue_ns,delivery_ns,"
          "enqueue_retries,delivery_rank,queue_ns,e2e_ns\n", raw);
    fputs("backend,trial,condition,workload,status,requested,samples,missing,duplicates,invalid,"
          "order_errors,timing_errors,queue_median_ns,queue_p95_ns,queue_p99_ns,e2e_median_ns,"
          "e2e_p95_ns,e2e_p99_ns,events_per_s,enqueue_retries,forward_retries,worker_empty_polls,"
          "sink_empty_polls,overlap_ns,period_ns,work_unit,device,domain,group,queue_window,"
          "reserved_slot_size,cq_depth,event_state_per_port,ldb_credits,dir_credits,"
          "producer_cpu,worker1_cpu,worker2_cpu,sink_cpu,"
          "producer_observed,worker1_observed,worker2_observed,sink_observed\n", summary);
    failed = 0;
    for (unsigned t = 0; t < trials && !failed; ++t)
        for (unsigned c = 0; c < CONDITIONS && !failed; ++c)
            failed = run_trial(raw, summary, backend, cpus, devices, t + 1,
                               (t + c) % CONDITIONS, count, unit, period, group, queue, total);
done:
    if (raw && fclose(raw))
        failed = 1;
    if (summary && fclose(summary))
        failed = 1;
    free(raw_path);
    free(summary_path);
    free(queue);
    free(total);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
