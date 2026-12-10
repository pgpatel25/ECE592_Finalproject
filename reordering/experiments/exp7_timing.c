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
enum { SOFTWARE, UNORDERED, ORDERED, CONSTANT, MODES };
enum { CQ = 8, STATE = 16, LDB = 512, DIR = 128, WINDOW = 64 };
static const char *const modes[] = {"software", "unordered", "ordered", "constant"};

struct sample {
    uint64_t offered, enqueued, delivered;
    atomic_uint_fast64_t dequeued;
    uint64_t compute_start, compute_end;
    unsigned rank, worker;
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
    atomic_uint published, claimed, consumed;
    atomic_uint *results;
    unsigned count, unit, phase, window, received, order_errors, duplicates, invalid;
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
        fprintf(stderr, "EXP7 requires DLB 2.0 separate credit pools\n");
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

static unsigned input_class(const struct lane *lane, uint64_t id)
{
    return (id + lane->phase) % 2;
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
        uint_fast64_t unset = 0;
        if (rc < 0 || id >= lane->count ||
            !atomic_compare_exchange_strong(&lane->samples[id].dequeued, &unset, now)) {
            if (rc > 0)
                release(lane, role);
            fprintf(stderr, "Invalid or duplicate worker event\n");
            atomic_store(&lane->trial->stop, true);
            return;
        }

        /* The class controls synthetic work only. Both modes average 16 units. */
        unsigned units = lane->variable ? 1 + 30 * input_class(lane, id) : 16;
        struct sample *sample = &lane->samples[id];
        sample->worker = role;
        volatile uint32_t value = (uint32_t)id;
        sample->compute_start = ns();
        for (unsigned i = 0; i < lane->unit * units; ++i)
            value = value * UINT32_C(1664525) + UINT32_C(1013904223);
        sample->compute_end = ns();

        if (lane->software) {
            atomic_store(&lane->results[id], (unsigned)id + 1);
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
    for (unsigned i = 0; i < PORTS; ++i) {
        char *item = strsep(&text, ",");
        if (!item) {
            fprintf(stderr, "Supply four distinct Linux CPU IDs\n");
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
        fprintf(stderr, "Supply exactly four CPU IDs\n");
        exit(EXIT_FAILURE);
    }
}

static int report(FILE *raw, FILE *summary, const struct lane *lane, unsigned mode,
                  unsigned trial, uint64_t *metrics[3])
{
    unsigned valid = 0, missing = 0, timing_errors = 0;
    uint64_t first = UINT64_MAX, last = 0, retries = 0;
    bool write_rows = trial != 0;
    for (unsigned id = 0; id < lane->count; ++id) {
        const struct sample *sample = &lane->samples[id];
        uint64_t dequeue = atomic_load(&sample->dequeued);
        missing += !sample->delivered;
        retries += sample->retries;
        if (write_rows)
            fprintf(raw, "%s,%u,%u,%u,%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64
                    ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%u,%u",
                    modes[mode], trial, id, input_class(lane, id), sample->worker,
                    sample->offered, sample->enqueued, dequeue, sample->compute_start,
                    sample->compute_end, sample->delivered, sample->retries, sample->rank);
        if (sample->enqueued && dequeue >= sample->enqueued &&
            sample->compute_start >= dequeue && sample->compute_end >= sample->compute_start &&
            sample->delivered >= sample->compute_end) {
            metrics[0][valid] = sample->compute_end - sample->compute_start;
            metrics[1][valid] = dequeue - sample->enqueued;
            metrics[2][valid] = sample->delivered - sample->enqueued;
            if (write_rows)
                fprintf(raw, ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
                        metrics[0][valid], metrics[1][valid], metrics[2][valid]);
            ++valid;
            if (sample->enqueued < first)
                first = sample->enqueued;
            if (sample->delivered > last)
                last = sample->delivered;
        } else {
            timing_errors += sample->delivered != 0;
            if (write_rows)
                fputs(",,,\n", raw);
        }
    }

    bool pass = !atomic_load(&lane->trial->stop) && !missing && !timing_errors &&
                !lane->duplicates && !lane->invalid && !lane->order_errors;
    if (!pass)
        fprintf(stderr, "%s %s %u failed (missing=%u duplicates=%u invalid=%u order=%u timing=%u)\n",
                modes[mode], write_rows ? "trial" : "warm-up", trial,
                missing, lane->duplicates, lane->invalid, lane->order_errors, timing_errors);
    if (!write_rows)
        return !pass;

    fprintf(summary, "%s,%u,%s,%u,%u,%u,%u,%u,%u,%u",
            modes[mode], trial, pass ? "PASS" : "FAIL", lane->count, valid,
            missing, lane->duplicates, lane->invalid, lane->order_errors, timing_errors);
    for (unsigned metric = 0; metric < 3; ++metric)
        percentiles(summary, metrics[metric], valid);

    double throughput = valid && last > first ? valid * 1e9 / (last - first) : 0.0;
    fprintf(summary, ",%.3f,%" PRIu64 ",%" PRIu64 ",%u,%" PRIu64 ",%d,%d,%u,%u,%u,%u,%u",
            throughput, retries, lane->forward_retries[WORKER_1] + lane->forward_retries[WORKER_2],
            lane->unit, lane->trial->period, lane->dev, lane->group,
            lane->ordered ? lane->window : 0, lane->software ? 0 : CQ,
            lane->software ? 0 : STATE, lane->software ? 0 : LDB, lane->software ? 0 : DIR);
    for (unsigned role = 0; role < PORTS; ++role)
        fprintf(summary, ",%d", lane->observed[role]);
    fputc('\n', summary);
    int raw_status = fflush(raw);
    int summary_status = fflush(summary);
    if (raw_status || summary_status) {
        perror("CSV write");
        return 1;
    }
    return !pass;
}

struct config {
    int device, cpus[PORTS];
    unsigned count, unit, period, group, warmups, trials;
};

static int run_trial(FILE *raw, FILE *summary, const struct config *config,
                     unsigned mode, unsigned phase, unsigned trial_id, uint64_t *metrics[3])
{
    struct trial trial = {.period = config->period};
    struct lane lane = {
        .trial = &trial, .count = config->count, .unit = config->unit, .phase = phase,
        .ordered = mode != UNORDERED, .variable = mode != CONSTANT, .software = mode == SOFTWARE,
        .dev = mode == SOFTWARE ? -1 : config->device, .domain_id = -1, .group = -1,
    };
    pthread_t threads[PORTS];
    struct endpoint endpoints[PORTS];
    unsigned started = 0;
    int failed = 1;

    lane.samples = calloc(lane.count, sizeof(*lane.samples));
    if (lane.software)
        lane.results = calloc(lane.count, sizeof(*lane.results));
    if (!lane.samples || (lane.software && !lane.results)) {
        perror("calloc");
        goto done;
    }
    for (unsigned id = 0; id < lane.count; ++id) {
        atomic_init(&lane.samples[id].dequeued, 0);
        if (lane.software)
            atomic_init(&lane.results[id], 0);
    }
    if (setup(&lane, config->group) < 0)
        goto done;

    for (unsigned role = 0; role < PORTS; ++role) {
        lane.cpu[role] = config->cpus[role];
        lane.observed[role] = -1;
    }
    for (unsigned role = 0; role < PORTS; ++role) {
        endpoints[role] = (struct endpoint){&lane, role};
        int rc = pthread_create(&threads[role], NULL, run_endpoint, &endpoints[role]);
        if (rc) {
            fprintf(stderr, "pthread_create: %s\n", strerror(rc));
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
    trial.deadline = trial.start + UINT64_C(5000000000) + lane.count * trial.period;
    atomic_store(&trial.go, true);
    for (unsigned i = 0; i < started; ++i)
        pthread_join(threads[i], NULL);

    /* Catch extra results already visible after the expected stream drains. */
    if (!lane.software && !atomic_load(&trial.stop)) {
        uint64_t id;
        int rc = receive(&lane, SINK, &id);
        if (rc == 1) {
            if (id < lane.count && lane.samples[id].delivered)
                ++lane.duplicates;
            else
                ++lane.invalid;
            release(&lane, SINK);
        } else if (rc < 0) {
            atomic_store(&trial.stop, true);
        }
    }
    failed = report(raw, summary, &lane, mode, trial_id, metrics);

done:
    return failed | cleanup(&lane);
}

int main(int argc, char **argv)
{
    if (argc != 10) {
        fprintf(stderr, "Usage: %s DEVICE|sw CPUS WARMUPS TRIALS EVENTS UNIT PERIOD_NS GROUP PREFIX\n",
                argv[0]);
        return EXIT_FAILURE;
    }

    struct config config = {
        .device = strcmp(argv[1], "sw") ? (int)number(argv[1], 0, 255) : -1,
        .warmups = number(argv[3], 0, 10), .trials = number(argv[4], 1, 100),
        .count = number(argv[5], 2, 65536), .unit = number(argv[6], 1, 10000),
        .period = number(argv[7], 0, 1000000), .group = number(argv[8], 0, 1),
    };
    cpu_list(argv[2], config.cpus);
    if (config.count % 2 || (uint64_t)config.count * config.period > UINT64_C(5000000000)) {
        fprintf(stderr, "EVENTS must be even and the offered schedule must fit in five seconds\n");
        return EXIT_FAILURE;
    }

    char *raw_path = NULL, *summary_path = NULL;
    FILE *raw = NULL, *summary = NULL;
    uint64_t *storage = malloc(3 * config.count * sizeof(*storage));
    int failed = 1;
    if (!storage || asprintf(&raw_path, "%s_raw.csv", argv[9]) < 0 ||
        asprintf(&summary_path, "%s_summary.csv", argv[9]) < 0) {
        perror("allocate output");
        goto done;
    }
    uint64_t *metrics[] = {storage, storage + config.count, storage + 2 * config.count};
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
    fputs("mode,trial,event,input_class,worker,offered_ns,enqueue_ns,dequeue_ns,compute_start_ns,"
          "compute_end_ns,delivery_ns,enqueue_retries,delivery_rank,compute_ns,queue_ns,e2e_ns\n", raw);
    fputs("mode,trial,status,requested,samples,missing,duplicates,invalid,order_errors,timing_errors,"
          "compute_median_ns,compute_p95_ns,compute_p99_ns,queue_median_ns,queue_p95_ns,queue_p99_ns,"
          "e2e_median_ns,e2e_p95_ns,e2e_p99_ns,events_per_s,enqueue_retries,forward_retries,work_unit,"
          "period_ns,device,group,queue_window,cq_depth,event_state_per_port,ldb_credits,dir_credits,"
          "producer_cpu,worker1_cpu,worker2_cpu,sink_cpu\n", summary);

    unsigned mode_count = config.device < 0 ? 1 : MODES;
    failed = 0;
    for (unsigned round = 0; round < config.warmups + config.trials && !failed; ++round) {
        unsigned trial_id = round < config.warmups ? 0 : round - config.warmups + 1;
        for (unsigned i = 0; i < mode_count && !failed; ++i) {
            unsigned mode = (i + round) % mode_count;
            failed = run_trial(raw, summary, &config, mode, round % 2, trial_id, metrics);
        }
    }
done:
    if (raw && fclose(raw))
        failed = 1;
    if (summary && fclose(summary))
        failed = 1;
    free(raw_path);
    free(summary_path);
    free(storage);
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
